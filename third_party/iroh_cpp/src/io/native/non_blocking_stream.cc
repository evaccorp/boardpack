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
  if (is_ipv6) return true;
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

  if (timeout_ms > 0) {
    std::weak_ptr<NonBlockingStream> weak = self;
    timeout_timer_ = loop_->schedule_after(timeout_ms, [weak]() {
      if (auto s = weak.lock()) {
        if (s->state_ != State::kClosed && s->state_ != State::kOpen) {
          s->fail(IoError::Make(IoErrorCode::kTimeout,
                                "Connection/TLS handshake timed out"));
        }
      }
    });
  }

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;

  const std::string port_str = std::to_string(url.port);
  addrinfo* res = nullptr;
  // Pass host with trailing dot stripped if needed; both work on Windows/POSIX.
  const int gai = getaddrinfo(sni_host_.c_str(), port_str.c_str(), &hints, &res);
  if (gai != 0 || res == nullptr) {
    fail(IoError::Make(IoErrorCode::kDnsFailed,
                       "DNS lookup failed for " + sni_host_ + ": " +
                           gai_strerror(gai)));
    return;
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

  addrs_.clear();
  addrs_.insert(addrs_.end(), std::make_move_iterator(v4_addrs.begin()),
                std::make_move_iterator(v4_addrs.end()));
  addrs_.insert(addrs_.end(), std::make_move_iterator(other_addrs.begin()),
                std::make_move_iterator(other_addrs.end()));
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

  if (!is_ip_literal_) {
    SSL_set_tlsext_host_name(ssl_, sni_host_.c_str());
  }

  if (!insecure_skip_verify_) {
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
  if (state_ != State::kOpen) return false;
  if (data.empty()) return true;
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
  if (state_ != State::kOpen) return;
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
        update_watch_events(kPollRead | kPollWrite);
        return;
      }
      if (ssl_err == SSL_ERROR_WANT_READ) {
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
  uint8_t buf[16384];
  while (state_ == State::kOpen) {
    if (use_tls_) {
      ERR_clear_error();
      const int n = SSL_read(ssl_, buf, sizeof(buf));
      if (n > 0) {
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
      if (ssl_err == SSL_ERROR_ZERO_RETURN ||
          (ssl_err == SSL_ERROR_SYSCALL && n == 0)) {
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
}

void NonBlockingStream::update_watch_events(uint32_t events) {
  if (fd_ == kInvalidSocketFd || events == watched_events_) return;
  watched_events_ = events;
  loop_->update_socket(fd_, events);
}

void NonBlockingStream::fail(IoError err) {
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
