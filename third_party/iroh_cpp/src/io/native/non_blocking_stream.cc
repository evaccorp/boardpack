#include "src/io/native/non_blocking_stream.hpp"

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

void SetTcpNoDelay(SocketFd fd) {
  int opt = 1;
#ifdef _WIN32
  setsockopt(static_cast<SOCKET>(fd), IPPROTO_TCP, TCP_NODELAY,
             reinterpret_cast<const char*>(&opt), sizeof(opt));
#else
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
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

bool IsIpAddressLiteral(const std::string& host, bool is_ipv6) {
  if (is_ipv6) {
    in6_addr v6{};
    return inet_pton(AF_INET6, host.c_str(), &v6) == 1;
  }
  in_addr v4{};
  return inet_pton(AF_INET, host.c_str(), &v4) == 1;
}

}  // namespace

NonBlockingStream::NonBlockingStream(NativeEventLoop* loop, Callbacks callbacks)
    : loop_(loop), callbacks_(std::move(callbacks)) {}

NonBlockingStream::~NonBlockingStream() { close(); }

void NonBlockingStream::connect(const ParsedUrl& url, int64_t timeout_ms,
                                bool insecure_skip_verify) {
  auto self = shared_from_this();
  use_tls_ = url.is_tls();
  insecure_skip_verify_ = insecure_skip_verify;
  sni_host_ = url.sni_host();
  is_ip_literal_ = IsIpAddressLiteral(sni_host_, url.is_ipv6);

  if (sni_host_.empty() || (url.is_ipv6 && !is_ip_literal_)) {
    fail(IoError::Make(IoErrorCode::kInvalidUrl, "Invalid URL host"));
    return;
  }

  if (timeout_ms > 0) {
    std::weak_ptr<NonBlockingStream> weak = self;
    timeout_timer_ = loop_->schedule_after(timeout_ms, [weak]() {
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
    // blocking getaddrinfo() on the event loop thread.
    if (url.is_ipv6) {
      sockaddr_in6 sin6{};
      sin6.sin6_family = AF_INET6;
      sin6.sin6_port = htons(url.port);
      if (inet_pton(AF_INET6, sni_host_.c_str(), &sin6.sin6_addr) != 1) {
        fail(IoError::Make(IoErrorCode::kInvalidUrl,
                           "Invalid IPv6 address literal"));
        return;
      }
      ResolvedAddr ra;
      ra.family = AF_INET6;
      ra.socktype = SOCK_STREAM;
      ra.protocol = IPPROTO_TCP;
      ra.sockaddr_bytes.resize(sizeof(sin6));
      std::memcpy(ra.sockaddr_bytes.data(), &sin6, sizeof(sin6));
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
      ResolvedAddr ra;
      ra.family = AF_INET;
      ra.socktype = SOCK_STREAM;
      ra.protocol = IPPROTO_TCP;
      ra.sockaddr_bytes.resize(sizeof(sin4));
      std::memcpy(ra.sockaddr_bytes.data(), &sin4, sizeof(sin4));
      addrs_.push_back(std::move(ra));
    }
  } else {
    const int64_t dns_start_us = loop_->now_monotonic_us();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    const std::string port_str = std::to_string(url.port);
    addrinfo* res = nullptr;
    const int gai =
        getaddrinfo(sni_host_.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || res == nullptr) {
      fail(IoError::Make(IoErrorCode::kDnsFailed,
                         "DNS lookup failed for " + sni_host_ + ": " +
                             gai_strerror(gai)));
      return;
    }

    if (timeout_ms > 0) {
      const int64_t elapsed_ms =
          (loop_->now_monotonic_us() - dns_start_us) / 1000LL;
      if (elapsed_ms >= timeout_ms) {
        freeaddrinfo(res);
        fail(IoError::Make(IoErrorCode::kTimeout,
                           "DNS lookup timed out for " + sni_host_));
        return;
      }
    }

    // Prefer IPv4 first if both exist, falling back to IPv6 (avoids slow broken
    // IPv6 routes on IPv4-only networks while preserving full IPv6 support).
    std::vector<ResolvedAddr> v4_addrs;
    std::vector<ResolvedAddr> other_addrs;
    for (addrinfo* cur = res; cur != nullptr; cur = cur->ai_next) {
      ResolvedAddr ra;
      ra.family = cur->ai_family;
      ra.socktype = cur->ai_socktype;
      ra.protocol = cur->ai_protocol;
      ra.sockaddr_bytes.resize(static_cast<size_t>(cur->ai_addrlen));
      std::memcpy(ra.sockaddr_bytes.data(), cur->ai_addr,
                  static_cast<size_t>(cur->ai_addrlen));
      if (cur->ai_family == AF_INET) {
        v4_addrs.push_back(std::move(ra));
      } else {
        other_addrs.push_back(std::move(ra));
      }
    }
    freeaddrinfo(res);

    addrs_.insert(addrs_.end(), std::make_move_iterator(v4_addrs.begin()),
                  std::make_move_iterator(v4_addrs.end()));
    addrs_.insert(addrs_.end(), std::make_move_iterator(other_addrs.begin()),
                  std::make_move_iterator(other_addrs.end()));
  }
  next_addr_index_ = 0;

  if (!try_next_address()) {
    fail(IoError::Make(IoErrorCode::kConnectFailed,
                       "Failed to initiate TCP connect to " + sni_host_));
  }
}

bool NonBlockingStream::try_next_address() {
  cleanup_socket();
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
    SetTcpNoDelay(fd_);

    const int rc = ::connect(
        static_cast<decltype(s)>(fd_),
        reinterpret_cast<const sockaddr*>(ra.sockaddr_bytes.data()),
        static_cast<int>(ra.sockaddr_bytes.size()));

    if (rc == 0) {
      state_ = State::kConnecting;
      std::weak_ptr<NonBlockingStream> weak = shared_from_this();
      loop_->watch_socket(fd_, kPollRead | kPollWrite, [weak](uint32_t rev) {
        if (auto self = weak.lock()) self->on_socket_event(rev);
      });
      watched_events_ = kPollRead | kPollWrite;
      if (use_tls_) {
        start_tls_handshake();
      } else {
        if (timeout_timer_ != kInvalidTimerId) {
          loop_->cancel_timer(timeout_timer_);
          timeout_timer_ = kInvalidTimerId;
        }
        state_ = State::kOpen;
        update_watch_events(kPollRead);
        auto on_connected = callbacks_.on_connected;
        if (on_connected) on_connected();
      }
      return true;
    }

    const int err = LastSocketError();
    if (IsWouldBlock(err)) {
      state_ = State::kConnecting;
      std::weak_ptr<NonBlockingStream> weak = shared_from_this();
      loop_->watch_socket(fd_, kPollWrite, [weak](uint32_t rev) {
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
  getsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_ERROR,
             reinterpret_cast<char*>(&so_err), &optlen);
#else
  socklen_t optlen = sizeof(so_err);
  getsockopt(fd_, SOL_SOCKET, SO_ERROR, &so_err, &optlen);
#endif

  if (so_err != 0 || ((revents & (kPollError | kPollHup)) != 0 &&
                      (revents & kPollWrite) == 0)) {
    // Try next resolved address if available.
    if (try_next_address()) {
      return;
    }
    fail(IoError::Make(
        IoErrorCode::kConnectFailed,
        "TCP connect failed to " + sni_host_ + " (errno=" +
            std::to_string(so_err) + ")"));
    return;
  }

  if (use_tls_) {
    start_tls_handshake();
  } else {
    if (timeout_timer_ != kInvalidTimerId) {
      loop_->cancel_timer(timeout_timer_);
      timeout_timer_ = kInvalidTimerId;
    }
    state_ = State::kOpen;
    update_watch_events(kPollRead);
    if (callbacks_.on_connected) callbacks_.on_connected();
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
    SSL_set_hostflags(ssl_, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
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

  BIO* bio = BIO_new_socket(static_cast<int>(fd_), BIO_NOCLOSE);
  if (!bio) {
    fail(IoError::Make(IoErrorCode::kTlsHandshakeFailed,
                       "BIO_new_socket failed"));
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
    if (timeout_timer_ != kInvalidTimerId) {
      loop_->cancel_timer(timeout_timer_);
      timeout_timer_ = kInvalidTimerId;
    }
    state_ = State::kOpen;
    update_watch_events(kPollRead);
    if (callbacks_.on_connected) callbacks_.on_connected();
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

  const long verify_res = SSL_get_verify_result(ssl_);
  const IoErrorCode code =
      (verify_res != X509_V_OK) ? IoErrorCode::kTlsVerifyFailed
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
  if ((revents & kPollWrite) != 0 || want_write_for_read_) {
    if (write_offset_ < write_buf_.size()) {
      flush_writes();
      if (state_ != State::kOpen) return;
    }
    if (want_write_for_read_) {
      want_write_for_read_ = false;
      drain_reads();
      if (state_ != State::kOpen) return;
    }
  }
  if ((revents & (kPollRead | kPollHup | kPollError)) != 0 ||
      want_read_for_write_) {
    if (want_read_for_write_) {
      want_read_for_write_ = false;
      flush_writes();
      if (state_ != State::kOpen) return;
    }
    drain_reads();
  }
}

void NonBlockingStream::flush_writes() {
  auto self = weak_from_this().lock();
  if (state_ != State::kOpen) return;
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
    const int chunk = static_cast<int>(
        remaining > 65536 ? 65536 : remaining);

    if (use_tls_) {
      ERR_clear_error();
      const int n = SSL_write(ssl_, ptr, chunk);
      if (n > 0) {
        write_offset_ += static_cast<size_t>(n);
        continue;
      }
      const int ssl_err = SSL_get_error(ssl_, n);
      if (ssl_err == SSL_ERROR_WANT_WRITE) {
        maybe_compact_prefix();
        update_watch_events(kPollRead | kPollWrite);
        return;
      }
      if (ssl_err == SSL_ERROR_WANT_READ) {
        maybe_compact_prefix();
        want_read_for_write_ = true;
        update_watch_events(kPollRead);
        return;
      }
      fail(IoError::Make(IoErrorCode::kIoFailure,
                         "SSL_write failed: " + LastOpenSslErrorString()));
      return;
    } else {
#ifdef _WIN32
      const int n = ::send(static_cast<SOCKET>(fd_),
                           reinterpret_cast<const char*>(ptr), chunk, 0);
#else
      const ssize_t n = ::send(fd_, ptr, static_cast<size_t>(chunk), MSG_NOSIGNAL);
#endif
      if (n > 0) {
        write_offset_ += static_cast<size_t>(n);
        continue;
      }
      const int err = LastSocketError();
      if (IsWouldBlock(err)) {
        maybe_compact_prefix();
        update_watch_events(kPollRead | kPollWrite);
        return;
      }
      fail(IoError::Make(IoErrorCode::kIoFailure,
                         "TCP send failed (errno=" + std::to_string(err) + ")"));
      return;
    }
  }

  write_buf_.clear();
  write_offset_ = 0;
  update_watch_events(kPollRead | (want_write_for_read_ ? kPollWrite : 0));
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
        ++reads_this_turn;
        auto on_data = callbacks_.on_data;
        if (on_data) {
          on_data(std::span<const uint8_t>(buf, static_cast<size_t>(n)));
        }
        continue;
      }
      const int ssl_err = SSL_get_error(ssl_, n);
      if (ssl_err == SSL_ERROR_WANT_READ) {
        update_watch_events(
            kPollRead | ((write_offset_ < write_buf_.size()) ? kPollWrite : 0));
        return;
      }
      if (ssl_err == SSL_ERROR_WANT_WRITE) {
        want_write_for_read_ = true;
        update_watch_events(kPollRead | kPollWrite);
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
      fail(IoError::Make(IoErrorCode::kIoFailure,
                         "SSL_read failed: " + LastOpenSslErrorString()));
      return;
    } else {
#ifdef _WIN32
      const int n = ::recv(static_cast<SOCKET>(fd_),
                           reinterpret_cast<char*>(buf), sizeof(buf), 0);
#else
      const ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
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
                         "TCP recv failed (errno=" + std::to_string(err) + ")"));
      return;
    }
  }

  // If we hit the per-turn budget while OpenSSL still has decrypted record
  // bytes buffered internally (which may not trigger OS socket readability),
  // schedule an async continuation on the next loop turn.
  if (state_ == State::kOpen && use_tls_ && ssl_ &&
      SSL_has_pending(ssl_) == 1 && !read_continue_posted_) {
    read_continue_posted_ = true;
    std::weak_ptr<NonBlockingStream> weak = weak_from_this();
    loop_->post([weak]() {
      if (auto s = weak.lock()) {
        s->read_continue_posted_ = false;
        if (s->state_ == State::kOpen) {
          s->drain_reads();
        }
      }
    });
  }
}

void NonBlockingStream::update_watch_events(uint32_t events) {
  if (fd_ == kInvalidSocketFd || events == watched_events_) return;
  watched_events_ = events;
  loop_->update_socket(fd_, events);
}

void NonBlockingStream::fail(IoError err) {
  auto self = weak_from_this().lock();
  auto on_error = std::move(callbacks_.on_error);
  close();
  if (on_error) on_error(std::move(err));
}

void NonBlockingStream::cleanup_socket() {
  if (ssl_) {
    SSL_free(ssl_);
    ssl_ = nullptr;
  }
  ssl_ctx_.reset();
  if (fd_ != kInvalidSocketFd) {
    loop_->unwatch_socket(fd_);
    CloseSocketFd(fd_);
    fd_ = kInvalidSocketFd;
    watched_events_ = 0;
  }
}

void NonBlockingStream::close() {
  if (state_ == State::kClosed) return;
  state_ = State::kClosed;
  if (timeout_timer_ != kInvalidTimerId) {
    loop_->cancel_timer(timeout_timer_);
    timeout_timer_ = kInvalidTimerId;
  }
  cleanup_socket();
  callbacks_ = {};
  write_buf_.clear();
  write_offset_ = 0;
}

}  // namespace iroh::io::native_detail
