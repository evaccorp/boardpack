#include "src/io/native/non_blocking_stream.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <cerrno>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>

namespace iroh::io::native_detail {

namespace {

constexpr size_t kMaxStreamWriteBufferBytes = 16 * 1024 * 1024;
constexpr size_t kWriteBufCompactThreshold = 64 * 1024;
constexpr size_t kMaxReadsPerTurn = 32;

bool SetNonBlocking(SocketFd fd) {
#ifdef _WIN32
  u_long mode = 1;
  return ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &mode) == 0;
#else
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return false;
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

void ConfigureSocketOptions(SocketFd fd) {
  int opt = 1;
#ifdef _WIN32
  setsockopt(static_cast<SOCKET>(fd), IPPROTO_TCP, TCP_NODELAY,
             reinterpret_cast<const char*>(&opt), sizeof(opt));
#else
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
#  ifdef SO_NOSIGPIPE
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt));
#  endif
#endif
}

void CloseSocketFd(SocketFd fd) {
  if (fd == kInvalidSocketFd) return;
#ifdef _WIN32
  closesocket(static_cast<SOCKET>(fd));
#else
  ::close(fd);
#endif
}

int LastSocketError() {
#ifdef _WIN32
  return WSAGetLastError();
#else
  return errno;
#endif
}

bool IsWouldBlock(int err) {
#ifdef _WIN32
  return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
  return err == EAGAIN || err == EWOULDBLOCK || err == EINPROGRESS;
#endif
}

bool IsConnectInProgress(int err) {
#ifdef _WIN32
  return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
  return err == EINPROGRESS || err == EAGAIN || err == EWOULDBLOCK ||
         err == EINTR;
#endif
}

bool IsIpAddressLiteral(const std::string& host, bool is_ipv6) {
  if (is_ipv6) {
    in6_addr v6{};
    return inet_pton(AF_INET6, host.c_str(), &v6) == 1;
  }
  in_addr v4{};
  return inet_pton(AF_INET, host.c_str(), &v4) == 1;
}

bool IsResolvedAddrDisallowed(const DnsResolvedAddr& ra) {
  if (ra.family == AF_INET) {
    if (ra.sockaddr_bytes.size() < sizeof(sockaddr_in)) return true;
    sockaddr_in sin4{};
    std::memcpy(&sin4, ra.sockaddr_bytes.data(), sizeof(sin4));
    std::array<uint8_t, 4> ip{};
    std::memcpy(ip.data(), &sin4.sin_addr, 4);
    return IsDisallowedPeerIpv4(ip);
  }
  if (ra.family == AF_INET6) {
    if (ra.sockaddr_bytes.size() < sizeof(sockaddr_in6)) return true;
    sockaddr_in6 sin6{};
    std::memcpy(&sin6, ra.sockaddr_bytes.data(), sizeof(sin6));
    std::array<uint8_t, 16> ip{};
    std::memcpy(ip.data(), &sin6.sin6_addr, 16);
    return IsDisallowedPeerIpv6(ip);
  }
  // Any non-AF_INET/AF_INET6 family fails closed under SSRF blocking.
  return true;
}

#if !defined(_WIN32) && !defined(SO_NOSIGPIPE) && defined(MSG_NOSIGNAL)
// Custom OpenSSL socket BIO for Linux that passes MSG_NOSIGNAL on ::send(),
// retries EINTR internally, and maintains OpenSSL 3+/4.1.1 BIO_FLAGS_IN_EOF
// and BIO_CTRL_EOF semantics so TLS writes/SSL_shutdown never trigger SIGPIPE.
int NoSigpipeBioCreate(BIO* b) {
  BIO_set_init(b, 0);
  BIO_set_data(b, nullptr);
  BIO_set_flags(b, 0);
  return 1;
}

int NoSigpipeBioDestroy(BIO* b) {
  if (!b) return 0;
  if (BIO_get_shutdown(b)) {
    if (BIO_get_init(b)) {
      const int fd =
          static_cast<int>(reinterpret_cast<intptr_t>(BIO_get_data(b)));
      if (fd >= 0) ::close(fd);
    }
    BIO_set_init(b, 0);
    BIO_set_flags(b, 0);
  }
  return 1;
}

int NoSigpipeBioRead(BIO* b, char* out, int outl) {
  if (!b || !out || outl <= 0 || !BIO_get_init(b)) return 0;
  const int fd = static_cast<int>(reinterpret_cast<intptr_t>(BIO_get_data(b)));
  BIO_clear_retry_flags(b);
  BIO_clear_flags(b, BIO_FLAGS_IN_EOF);
  ssize_t n = 0;
  do {
    errno = 0;
    n = ::recv(fd, out, static_cast<size_t>(outl), 0);
  } while (n < 0 && errno == EINTR);
  if (n == 0) {
    BIO_set_flags(b, BIO_FLAGS_IN_EOF);
    return 0;
  }
  if (n < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      BIO_set_retry_read(b);
    }
    return -1;
  }
  return static_cast<int>(n);
}

int NoSigpipeBioWrite(BIO* b, const char* in, int inl) {
  if (!b || !in || inl <= 0 || !BIO_get_init(b)) return 0;
  const int fd = static_cast<int>(reinterpret_cast<intptr_t>(BIO_get_data(b)));
  BIO_clear_retry_flags(b);
  ssize_t n = 0;
  do {
    errno = 0;
    n = ::send(fd, in, static_cast<size_t>(inl), MSG_NOSIGNAL);
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      BIO_set_retry_write(b);
    }
    return -1;
  }
  return static_cast<int>(n);
}

long NoSigpipeBioCtrl(BIO* b, int cmd, long num, void* ptr) {
  switch (cmd) {
    case BIO_C_SET_FD:
      NoSigpipeBioDestroy(b);
      if (ptr) {
        const int fd = *reinterpret_cast<const int*>(ptr);
        BIO_set_data(b, reinterpret_cast<void*>(static_cast<intptr_t>(fd)));
        BIO_set_shutdown(b, static_cast<int>(num));
        BIO_set_init(b, 1);
        BIO_clear_flags(b, BIO_FLAGS_IN_EOF);
      }
      return 1;
    case BIO_C_GET_FD:
      if (BIO_get_init(b)) {
        const int fd =
            static_cast<int>(reinterpret_cast<intptr_t>(BIO_get_data(b)));
        if (ptr) *reinterpret_cast<int*>(ptr) = fd;
        return static_cast<long>(fd);
      }
      return -1;
    case BIO_CTRL_GET_CLOSE:
      return BIO_get_shutdown(b);
    case BIO_CTRL_SET_CLOSE:
      BIO_set_shutdown(b, static_cast<int>(num));
      return 1;
    case BIO_CTRL_FLUSH:
      return 1;
    case BIO_CTRL_EOF:
      return BIO_test_flags(b, BIO_FLAGS_IN_EOF) != 0 ? 1 : 0;
    default:
      return 0;
  }
}

const BIO_METHOD* GetNoSigpipeSocketBioMethod() {
  static const BIO_METHOD* method = []() -> const BIO_METHOD* {
    BIO_METHOD* m = BIO_meth_new(BIO_TYPE_SOCKET, "iroh_nosigpipe_sock");
    if (!m) return nullptr;
    BIO_meth_set_write(m, &NoSigpipeBioWrite);
    BIO_meth_set_read(m, &NoSigpipeBioRead);
    BIO_meth_set_ctrl(m, &NoSigpipeBioCtrl);
    BIO_meth_set_create(m, &NoSigpipeBioCreate);
    BIO_meth_set_destroy(m, &NoSigpipeBioDestroy);
    return m;
  }();
  return method;
}
#endif

}  // namespace

NonBlockingStream::NonBlockingStream(NativeEventLoop* loop, Callbacks callbacks)
    : loop_control_(loop ? loop->loop_control() : nullptr),
      callbacks_(std::move(callbacks)) {}

NonBlockingStream::~NonBlockingStream() { close(); }

void NonBlockingStream::connect(const ParsedUrl& url, int64_t timeout_ms,
                                bool insecure_skip_verify,
                                bool block_private_ips) {
  auto self = shared_from_this();
  NativeEventLoop* lp = live_loop();
  if (!lp) {
    fail(IoError::Make(IoErrorCode::kClosed, "NativeEventLoop is not alive"));
    return;
  }

  use_tls_ = url.is_tls();
  insecure_skip_verify_ = insecure_skip_verify;
  block_private_ips_ = block_private_ips;
  sni_host_ = url.sni_host();
  is_ip_literal_ = IsIpAddressLiteral(sni_host_, url.is_ipv6);

  if (sni_host_.empty() || (url.is_ipv6 && !is_ip_literal_)) {
    fail(IoError::Make(IoErrorCode::kInvalidUrl, "Invalid URL host"));
    return;
  }

  // Pre-DNS SSRF check: reject localhost/*.localhost and disallowed IP literals
  // before touching the resolver or opening a socket.
  if (block_private_ips_ && IsDisallowedPeerHost(url.host, url.is_ipv6)) {
    fail(IoError::Make(IoErrorCode::kConnectFailed,
                       "Blocked private/disallowed peer host: " + sni_host_));
    return;
  }

  if (timeout_ms > 0) {
    std::weak_ptr<NonBlockingStream> weak = self;
    timeout_timer_ = lp->schedule_after(timeout_ms, [weak]() {
      if (auto s = weak.lock()) {
        s->timeout_timer_ = kInvalidTimerId;
        if (s->state_ != State::kClosed && s->state_ != State::kOpen) {
          s->fail(IoError::Make(IoErrorCode::kTimeout,
                                "Connection/TLS handshake timed out"));
        }
      }
    });
  }

  addrs_.clear();
  if (is_ip_literal_) {
    // Fast-path numeric IPv4/IPv6 literals via inet_pton without invoking
    // the async DNS worker pool.
    if (url.is_ipv6) {
      sockaddr_in6 sin6{};
      sin6.sin6_family = AF_INET6;
      sin6.sin6_port = htons(url.port);
      if (inet_pton(AF_INET6, sni_host_.c_str(), &sin6.sin6_addr) != 1) {
        fail(IoError::Make(IoErrorCode::kInvalidUrl,
                           "Invalid IPv6 address literal"));
        return;
      }
      DnsResolvedAddr ra;
      ra.family = AF_INET6;
      ra.socktype = SOCK_STREAM;
      ra.protocol = IPPROTO_TCP;
      ra.sockaddr_bytes.resize(sizeof(sin6));
      std::memcpy(ra.sockaddr_bytes.data(), &sin6, sizeof(sin6));
      if (block_private_ips_ && IsResolvedAddrDisallowed(ra)) {
        fail(IoError::Make(IoErrorCode::kConnectFailed,
                           "Blocked private/disallowed IPv6 peer: " +
                               sni_host_));
        return;
      }
      addrs_.push_back(std::move(ra));
    } else {
      sockaddr_in sin4{};
      sin4.sin_family = AF_INET;
      sin4.sin_port = htons(url.port);
      if (inet_pton(AF_INET, sni_host_.c_str(), &sin4.sin_addr) != 1) {
        fail(IoError::Make(IoErrorCode::kInvalidUrl,
                           "Invalid IPv4 address literal"));
        return;
      }
      DnsResolvedAddr ra;
      ra.family = AF_INET;
      ra.socktype = SOCK_STREAM;
      ra.protocol = IPPROTO_TCP;
      ra.sockaddr_bytes.resize(sizeof(sin4));
      std::memcpy(ra.sockaddr_bytes.data(), &sin4, sizeof(sin4));
      if (block_private_ips_ && IsResolvedAddrDisallowed(ra)) {
        fail(IoError::Make(IoErrorCode::kConnectFailed,
                           "Blocked private/disallowed IPv4 peer: " +
                               sni_host_));
        return;
      }
      addrs_.push_back(std::move(ra));
    }
    next_addr_index_ = 0;
    if (!try_next_address()) {
      fail(IoError::Make(IoErrorCode::kConnectFailed,
                         "Failed to initiate TCP connect to " + sni_host_));
    }
    return;
  }

  // Non-IP hostname: dispatch off-thread async DNS lookup (IO-28) so
  // getaddrinfo() never stalls the event loop thread.
  state_ = State::kResolvingDns;
  std::weak_ptr<NonBlockingStream> weak = self;
  dns_job_id_ = loop_control_->submit_dns_lookup(
      loop_control_, sni_host_, url.port, [weak](DnsCompletion comp) {
        if (auto s = weak.lock()) {
          s->on_dns_complete(std::move(comp));
        }
      });
  if (dns_job_id_ == 0) {
    fail(IoError::Make(IoErrorCode::kDnsFailed,
                       "Async DNS resolver queue full for " + sni_host_));
  }
}

void NonBlockingStream::on_dns_complete(DnsCompletion comp) {
  auto self = shared_from_this();
  dns_job_id_ = 0;
  if (state_ != State::kResolvingDns) return;

  if (comp.gai_error != 0 || comp.addrs.empty()) {
    fail(IoError::Make(IoErrorCode::kDnsFailed,
                       "DNS lookup failed for " + sni_host_ + ": " +
                           (comp.error_msg.empty() ? "no addresses returned"
                                                   : comp.error_msg)));
    return;
  }

  // Post-DNS SSRF check: fail closed if ANY resolved address is disallowed or
  // non-AF_INET/AF_INET6 (prevents multi-A-record fallback SSRF).
  if (block_private_ips_) {
    for (const auto& ra : comp.addrs) {
      if (IsResolvedAddrDisallowed(ra)) {
        fail(IoError::Make(
            IoErrorCode::kConnectFailed,
            "DNS resolution returned disallowed private/reserved IP for " +
                sni_host_));
        return;
      }
    }
  }

  addrs_ = std::move(comp.addrs);
  next_addr_index_ = 0;
  if (!try_next_address()) {
    fail(IoError::Make(IoErrorCode::kConnectFailed,
                       "Failed to initiate TCP connect to " + sni_host_));
  }
}

bool NonBlockingStream::try_next_address() {
  cleanup_socket();
  NativeEventLoop* lp = live_loop();
  if (!lp) return false;

  while (next_addr_index_ < addrs_.size()) {
    const auto& ra = addrs_[next_addr_index_++];
#ifdef _WIN32
    SOCKET s = ::socket(ra.family, ra.socktype, ra.protocol);
    if (s == INVALID_SOCKET) continue;
    fd_ = static_cast<SocketFd>(s);
#else
    int s = ::socket(ra.family, ra.socktype, ra.protocol);
    if (s < 0) continue;
    fd_ = s;
#endif
    if (!SetNonBlocking(fd_)) {
      cleanup_socket();
      continue;
    }
    ConfigureSocketOptions(fd_);

    const int rc = ::connect(
        static_cast<decltype(s)>(fd_),
        reinterpret_cast<const sockaddr*>(ra.sockaddr_bytes.data()),
        static_cast<int>(ra.sockaddr_bytes.size()));

    if (rc == 0) {
      state_ = State::kConnecting;
      std::weak_ptr<NonBlockingStream> weak = shared_from_this();
      lp->watch_socket(fd_, kPollRead | kPollWrite, [weak](uint32_t rev) {
        if (auto self = weak.lock()) self->on_socket_event(rev);
      });
      watched_events_ = kPollRead | kPollWrite;
      if (use_tls_) {
        start_tls_handshake();
      } else {
        if (timeout_timer_ != kInvalidTimerId) {
          lp->cancel_timer(timeout_timer_);
          timeout_timer_ = kInvalidTimerId;
        }
        state_ = State::kOpen;
        update_io_watch_events();
        auto on_connected = callbacks_.on_connected;
        if (on_connected) on_connected();
      }
      return true;
    }

    const int err = LastSocketError();
    if (IsConnectInProgress(err)) {
      state_ = State::kConnecting;
      std::weak_ptr<NonBlockingStream> weak = shared_from_this();
      lp->watch_socket(fd_, kPollWrite, [weak](uint32_t rev) {
        if (auto self = weak.lock()) self->on_socket_event(rev);
      });
      watched_events_ = kPollWrite;
      return true;
    }

    cleanup_socket();
  }
  return false;
}

void NonBlockingStream::on_socket_event(uint32_t revents) {
  auto self = shared_from_this();
  if (state_ == State::kClosed) return;
  if (state_ == State::kConnecting) {
    handle_connect_event(revents);
  } else if (state_ == State::kTlsHandshake) {
    handle_tls_handshake();
  } else if (state_ == State::kOpen) {
    handle_io(revents);
  }
}

void NonBlockingStream::handle_connect_event(uint32_t revents) {
  int so_err = 0;
#ifdef _WIN32
  int optlen = sizeof(so_err);
  const int gs_rc = getsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_ERROR,
                               reinterpret_cast<char*>(&so_err), &optlen);
#else
  socklen_t optlen = sizeof(so_err);
  const int gs_rc = getsockopt(fd_, SOL_SOCKET, SO_ERROR, &so_err, &optlen);
#endif
  if (gs_rc != 0) {
    so_err = LastSocketError();
    if (so_err == 0) so_err = -1;
  }

  if (so_err != 0 || ((revents & (kPollError | kPollHup)) != 0 &&
                      (revents & kPollWrite) == 0)) {
    // Try next resolved address if available.
    if (try_next_address()) {
      return;
    }
    fail(IoError::Make(IoErrorCode::kConnectFailed,
                       "TCP connect failed to " + sni_host_ + " (errno=" +
                           std::to_string(so_err) + ")"));
    return;
  }

  if (use_tls_) {
    start_tls_handshake();
  } else {
    if (timeout_timer_ != kInvalidTimerId) {
      if (auto* lp = live_loop()) lp->cancel_timer(timeout_timer_);
      timeout_timer_ = kInvalidTimerId;
    }
    state_ = State::kOpen;
    update_io_watch_events();
    // Copy locally before invoking to prevent active-closure UAF (D11).
    auto on_connected = callbacks_.on_connected;
    if (on_connected) on_connected();
  }
}

void NonBlockingStream::start_tls_handshake() {
  std::string err;
  ssl_ctx_ = CreateNativeTlsClientContext(insecure_skip_verify_, &err);
  if (!ssl_ctx_) {
    fail(IoError::Make(IoErrorCode::kTlsHandshakeFailed, err));
    return;
  }

  ssl_ = SSL_new(ssl_ctx_.get());
  if (!ssl_) {
    fail(IoError::Make(IoErrorCode::kTlsHandshakeFailed,
                       "SSL_new failed: " + LastOpenSslErrorString()));
    return;
  }

  SSL_set_mode(ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE |
                         SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

  if (sni_host_.empty()) {
    fail(IoError::Make(IoErrorCode::kTlsVerifyFailed,
                       "Empty TLS hostname is invalid"));
    return;
  }

  if (!is_ip_literal_) {
    if (SSL_set_tlsext_host_name(ssl_, sni_host_.c_str()) != 1) {
      fail(IoError::Make(IoErrorCode::kTlsHandshakeFailed,
                         "SSL_set_tlsext_host_name failed for " + sni_host_));
      return;
    }
  }

  if (!insecure_skip_verify_) {
    // Enforce RFC 9525: strict SAN-only matching (never fall back to CN, IO-3).
    SSL_set_hostflags(ssl_, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS |
                                X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
    if (is_ip_literal_) {
      X509_VERIFY_PARAM* param = SSL_get0_param(ssl_);
      if (X509_VERIFY_PARAM_set1_ip_asc(param, sni_host_.c_str()) != 1) {
        fail(IoError::Make(IoErrorCode::kTlsVerifyFailed,
                           "Failed to set expected TLS IP " + sni_host_));
        return;
      }
    } else {
      if (SSL_set1_host(ssl_, sni_host_.c_str()) != 1) {
        fail(IoError::Make(IoErrorCode::kTlsVerifyFailed,
                           "SSL_set1_host failed for " + sni_host_));
        return;
      }
    }
  }

#if !defined(_WIN32) && !defined(SO_NOSIGPIPE) && defined(MSG_NOSIGNAL)
  const BIO_METHOD* bio_meth = GetNoSigpipeSocketBioMethod();
  BIO* bio = bio_meth ? BIO_new(bio_meth) : nullptr;
  if (bio) {
    int raw_fd = static_cast<int>(fd_);
    BIO_set_fd(bio, raw_fd, BIO_NOCLOSE);
  }
#else
  BIO* bio = BIO_new_socket(static_cast<int>(fd_), BIO_NOCLOSE);
#endif
  if (!bio) {
    fail(IoError::Make(IoErrorCode::kTlsHandshakeFailed,
                       "TLS socket BIO allocation failed"));
    return;
  }
  SSL_set_bio(ssl_, bio, bio);
  SSL_set_connect_state(ssl_);

  state_ = State::kTlsHandshake;
  handle_tls_handshake();
}

void NonBlockingStream::handle_tls_handshake() {
  if (state_ != State::kTlsHandshake || !ssl_) return;

  ERR_clear_error();
  const int rc = SSL_do_handshake(ssl_);
  if (rc == 1) {
    tls_handshake_done_ = true;
    if (timeout_timer_ != kInvalidTimerId) {
      if (auto* lp = live_loop()) lp->cancel_timer(timeout_timer_);
      timeout_timer_ = kInvalidTimerId;
    }
    state_ = State::kOpen;
    update_io_watch_events();
    // Copy locally before invoking to prevent active-closure UAF (D11).
    auto on_connected = callbacks_.on_connected;
    if (on_connected) on_connected();
    return;
  }

  const int ssl_err = SSL_get_error(ssl_, rc);
  if (ssl_err == SSL_ERROR_WANT_READ) {
    update_watch_events(kPollRead);
    return;
  }
  if (ssl_err == SSL_ERROR_WANT_WRITE) {
    update_watch_events(kPollWrite);
    return;
  }

  tls_fatal_error_ = true;
  const long verify_res = SSL_get_verify_result(ssl_);
  const IoErrorCode code = (verify_res != X509_V_OK)
                               ? IoErrorCode::kTlsVerifyFailed
                               : IoErrorCode::kTlsHandshakeFailed;
  std::string msg = "TLS handshake failed with " + sni_host_ + ": " +
                    LastOpenSslErrorString();
  if (verify_res != X509_V_OK) {
    msg += " (verify: ";
    msg += X509_verify_cert_error_string(verify_res);
    msg += ")";
  }
  fail(IoError::Make(code, std::move(msg)));
}

bool NonBlockingStream::write(std::span<const uint8_t> data) {
  auto self = weak_from_this().lock();
  if (state_ != State::kOpen) return false;
  if (data.empty()) return true;
  const size_t pending = write_buf_.size() - write_offset_;
  if (data.size() > kMaxStreamWriteBufferBytes ||
      pending > kMaxStreamWriteBufferBytes - data.size()) {
    fail(IoError::Make(IoErrorCode::kFrameTooLarge,
                       "Stream write buffer exceeded maximum capacity"));
    return false;
  }
  write_buf_.insert(write_buf_.end(), data.begin(), data.end());
  flush_writes();
  return state_ == State::kOpen;
}

void NonBlockingStream::handle_io(uint32_t revents) {
  const bool readable = (revents & (kPollRead | kPollHup | kPollError)) != 0;
  const bool writable = (revents & (kPollWrite | kPollError)) != 0;

  if (writable) {
    if (write_offset_ < write_buf_.size() && !want_read_for_write_) {
      flush_writes();
      if (state_ != State::kOpen) return;
    }
    if (want_write_for_read_) {
      want_write_for_read_ = false;
      drain_reads();
      if (state_ != State::kOpen) return;
    }
  }
  if (readable) {
    if (want_read_for_write_) {
      want_read_for_write_ = false;
      flush_writes();
      if (state_ != State::kOpen) return;
    }
    if (!want_write_for_read_) {
      drain_reads();
      if (state_ != State::kOpen) return;
    }
  }
  update_io_watch_events();
}

void NonBlockingStream::flush_writes() {
  auto self = weak_from_this().lock();
  if (state_ != State::kOpen) return;
  const bool had_pending = (write_offset_ < write_buf_.size());
  auto maybe_compact_prefix = [&]() {
    if (write_offset_ >= kWriteBufCompactThreshold) {
      write_buf_.erase(
          write_buf_.begin(),
          write_buf_.begin() + static_cast<std::ptrdiff_t>(write_offset_));
      write_offset_ = 0;
    }
  };

  while (write_offset_ < write_buf_.size()) {
    const uint8_t* ptr = write_buf_.data() + write_offset_;
    const size_t remaining = write_buf_.size() - write_offset_;

    if (use_tls_) {
      // Pin retry length across SSL_ERROR_WANT_READ/WANT_WRITE (IO-5).
      size_t req_len = pending_tls_write_len_ > 0
                           ? pending_tls_write_len_
                           : std::min<size_t>(remaining, 65536);
      if (req_len > remaining) req_len = remaining;
      const int chunk = static_cast<int>(req_len);

      ERR_clear_error();
      const int n = SSL_write(ssl_, ptr, chunk);
      if (n > 0) {
        write_offset_ += static_cast<size_t>(n);
        pending_tls_write_len_ = 0;
        want_read_for_write_ = false;
        continue;
      }
      const int ssl_err = SSL_get_error(ssl_, n);
      if (ssl_err == SSL_ERROR_WANT_WRITE) {
        pending_tls_write_len_ = req_len;
        want_read_for_write_ = false;
        maybe_compact_prefix();
        update_io_watch_events();
        return;
      }
      if (ssl_err == SSL_ERROR_WANT_READ) {
        pending_tls_write_len_ = req_len;
        want_read_for_write_ = true;
        maybe_compact_prefix();
        update_io_watch_events();
        return;
      }
      tls_fatal_error_ = true;
      fail(IoError::Make(IoErrorCode::kIoFailure,
                         "SSL_write failed: " + LastOpenSslErrorString()));
      return;
    } else {
      const int chunk = static_cast<int>(remaining > 65536 ? 65536 : remaining);
#ifdef _WIN32
      const int n = ::send(static_cast<SOCKET>(fd_),
                           reinterpret_cast<const char*>(ptr), chunk, 0);
#else
      ssize_t n = 0;
      do {
        n = ::send(fd_, ptr, static_cast<size_t>(chunk), MSG_NOSIGNAL);
      } while (n < 0 && errno == EINTR);
#endif
      if (n > 0) {
        write_offset_ += static_cast<size_t>(n);
        continue;
      }
      const int err = LastSocketError();
      if (IsWouldBlock(err)) {
        maybe_compact_prefix();
        update_io_watch_events();
        return;
      }
      fail(IoError::Make(IoErrorCode::kIoFailure,
                         "TCP send failed (errno=" + std::to_string(err) +
                             ")"));
      return;
    }
  }

  write_buf_.clear();
  write_offset_ = 0;
  pending_tls_write_len_ = 0;
  want_read_for_write_ = false;
  update_io_watch_events();
  if (had_pending && state_ == State::kOpen && callbacks_.on_write_drained) {
    auto cb = callbacks_.on_write_drained;
    cb();
  }
}

void NonBlockingStream::drain_reads() {
  auto self = weak_from_this().lock();
  uint8_t buf[16384];
  size_t reads_this_turn = 0;
  while (state_ == State::kOpen && reads_this_turn < kMaxReadsPerTurn) {
    if (use_tls_) {
      ERR_clear_error();
      const int n = SSL_read(ssl_, buf, sizeof(buf));
      if (n > 0) {
        want_write_for_read_ = false;
        ++reads_this_turn;
        auto on_data = callbacks_.on_data;
        if (on_data) {
          on_data(std::span<const uint8_t>(buf, static_cast<size_t>(n)));
        }
        continue;
      }
      const int ssl_err = SSL_get_error(ssl_, n);
      if (ssl_err == SSL_ERROR_WANT_READ) {
        want_write_for_read_ = false;
        update_io_watch_events();
        return;
      }
      if (ssl_err == SSL_ERROR_WANT_WRITE) {
        want_write_for_read_ = true;
        update_io_watch_events();
        return;
      }
      // Accept only authenticated TLS close_notify (SSL_ERROR_ZERO_RETURN) as
      // clean EOF to prevent unauthenticated TCP FIN truncation attacks.
      if (ssl_err == SSL_ERROR_ZERO_RETURN) {
        auto on_eof = std::move(callbacks_.on_eof);
        close();
        if (on_eof) on_eof();
        return;
      }
      tls_fatal_error_ = true;
      fail(IoError::Make(IoErrorCode::kIoFailure,
                         "SSL_read failed: " + LastOpenSslErrorString()));
      return;
    } else {
#ifdef _WIN32
      const int n = ::recv(static_cast<SOCKET>(fd_),
                           reinterpret_cast<char*>(buf), sizeof(buf), 0);
#else
      ssize_t n = 0;
      do {
        n = ::recv(fd_, buf, sizeof(buf), 0);
      } while (n < 0 && errno == EINTR);
#endif
      if (n > 0) {
        ++reads_this_turn;
        auto on_data = callbacks_.on_data;
        if (on_data) {
          on_data(std::span<const uint8_t>(buf, static_cast<size_t>(n)));
        }
        continue;
      }
      if (n == 0) {
        auto on_eof = std::move(callbacks_.on_eof);
        close();
        if (on_eof) on_eof();
        return;
      }
      const int err = LastSocketError();
      if (IsWouldBlock(err)) {
        return;
      }
      fail(IoError::Make(IoErrorCode::kIoFailure,
                         "TCP recv failed (errno=" + std::to_string(err) +
                             ")"));
      return;
    }
  }

  // If we hit the per-turn budget while OpenSSL still has decrypted record
  // bytes buffered internally (which may not trigger OS socket readability),
  // schedule an async continuation on the next loop turn.
  if (state_ == State::kOpen && use_tls_ && ssl_ &&
      SSL_has_pending(ssl_) == 1 && !read_continue_posted_) {
    if (auto* lp = live_loop()) {
      read_continue_posted_ = true;
      std::weak_ptr<NonBlockingStream> weak = weak_from_this();
      lp->post([weak]() {
        if (auto s = weak.lock()) {
          s->read_continue_posted_ = false;
          if (s->state_ == State::kOpen) {
            s->drain_reads();
          }
        }
      });
    }
  }
}

void NonBlockingStream::update_io_watch_events() {
  if (state_ != State::kOpen) return;
  const bool has_pending = (write_offset_ < write_buf_.size());
  uint32_t events = kPollRead;
  if (want_write_for_read_ || (has_pending && !want_read_for_write_)) {
    events |= kPollWrite;
  }
  update_watch_events(events);
}

void NonBlockingStream::update_watch_events(uint32_t events) {
  if (fd_ == kInvalidSocketFd || events == watched_events_) return;
  watched_events_ = events;
  if (auto* lp = live_loop()) {
    lp->update_socket(fd_, events);
  }
}

void NonBlockingStream::fail(IoError err) {
  auto self = weak_from_this().lock();
  auto on_error = std::move(callbacks_.on_error);
  close();
  if (on_error) on_error(std::move(err));
}

void NonBlockingStream::cleanup_socket() {
  if (ssl_) {
    // Best-effort non-blocking TLS close_notify when handshake succeeded
    // without a fatal TLS error (D3; SIGPIPE-safe via D12).
    if (tls_handshake_done_ && !tls_fatal_error_) {
      ERR_clear_error();
      (void)SSL_shutdown(ssl_);
      ERR_clear_error();
    }
    SSL_free(ssl_);
    ssl_ = nullptr;
  }
  tls_handshake_done_ = false;
  tls_fatal_error_ = false;
  ssl_ctx_.reset();
  if (fd_ != kInvalidSocketFd) {
    if (auto* lp = live_loop()) {
      lp->unwatch_socket(fd_);
    }
    CloseSocketFd(fd_);
    fd_ = kInvalidSocketFd;
    watched_events_ = 0;
  }
}

void NonBlockingStream::close() {
  if (state_ == State::kClosed) return;
  state_ = State::kClosed;
  if (dns_job_id_ != 0) {
    if (loop_control_ && loop_control_->alive) {
      loop_control_->cancel_dns_lookup(dns_job_id_);
    }
    dns_job_id_ = 0;
  }
  if (timeout_timer_ != kInvalidTimerId) {
    if (auto* lp = live_loop()) {
      lp->cancel_timer(timeout_timer_);
    }
    timeout_timer_ = kInvalidTimerId;
  }
  cleanup_socket();
  Callbacks old_cbs = std::move(callbacks_);
  callbacks_ = {};
  write_buf_.clear();
  write_offset_ = 0;
  pending_tls_write_len_ = 0;
  want_write_for_read_ = false;
  want_read_for_write_ = false;
  (void)old_cbs;
}

}  // namespace iroh::io::native_detail
