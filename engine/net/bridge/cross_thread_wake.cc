#include "engine/net/bridge/cross_thread_wake.h"

#include <utility>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <unistd.h>
#endif

namespace bp::bridge {

namespace {

void CloseWakePair(iroh::io::SocketFd read_fd, iroh::io::SocketFd write_fd) {
#ifdef _WIN32
  if (read_fd != iroh::io::kInvalidSocketFd) {
    ::closesocket(static_cast<SOCKET>(read_fd));
  }
  (void)write_fd;
#else
  if (read_fd != iroh::io::kInvalidSocketFd) {
    ::close(read_fd);
  }
  if (write_fd != iroh::io::kInvalidSocketFd && write_fd != read_fd) {
    ::close(write_fd);
  }
#endif
}

bool CreateWakePair(iroh::io::SocketFd& out_read,
                    iroh::io::SocketFd& out_write,
                    std::string* err_out) {
  out_read = iroh::io::kInvalidSocketFd;
  out_write = iroh::io::kInvalidSocketFd;
#ifdef _WIN32
  // NativeEventLoop constructor has already called WSAStartup(2, 2).
  SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s == INVALID_SOCKET) {
    if (err_out) *err_out = "Failed to create loopback UDP wake socket";
    return false;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::closesocket(s);
    if (err_out) *err_out = "Failed to bind loopback UDP wake socket";
    return false;
  }
  sockaddr_in bound{};
  int len = sizeof(bound);
  if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len) != 0) {
    ::closesocket(s);
    if (err_out) *err_out = "getsockname failed on wake socket";
    return false;
  }
  if (::connect(s, reinterpret_cast<const sockaddr*>(&bound), sizeof(bound)) !=
      0) {
    ::closesocket(s);
    if (err_out) *err_out = "connect failed on wake socket";
    return false;
  }
  u_long nonblock = 1;
  if (::ioctlsocket(s, FIONBIO, &nonblock) != 0) {
    ::closesocket(s);
    if (err_out) *err_out = "ioctlsocket(FIONBIO) failed on wake socket";
    return false;
  }
  out_read = static_cast<iroh::io::SocketFd>(s);
  out_write = static_cast<iroh::io::SocketFd>(s);
  return true;
#else
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) {
    if (err_out) *err_out = "pipe() failed for CrossThreadWakeQueue";
    return false;
  }
  for (int i = 0; i < 2; ++i) {
    const int fl = ::fcntl(fds[i], F_GETFL, 0);
    if (fl < 0 || ::fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) != 0) {
      ::close(fds[0]);
      ::close(fds[1]);
      if (err_out) *err_out = "fcntl(O_NONBLOCK) failed on wake pipe";
      return false;
    }
    const int fdfl = ::fcntl(fds[i], F_GETFD, 0);
    if (fdfl >= 0) {
      (void)::fcntl(fds[i], F_SETFD, fdfl | FD_CLOEXEC);
    }
  }
  out_read = fds[0];
  out_write = fds[1];
  return true;
#endif
}

}  // namespace

CrossThreadWakeQueue::~CrossThreadWakeQueue() { Detach(); }

bool CrossThreadWakeQueue::Attach(iroh::io::NativeEventLoop& loop,
                                  std::string* err_out) {
  Detach();
  iroh::io::SocketFd rfd = iroh::io::kInvalidSocketFd;
  iroh::io::SocketFd wfd = iroh::io::kInvalidSocketFd;
  if (!CreateWakePair(rfd, wfd, err_out)) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mtx_);
    loop_ = &loop;
    read_fd_ = rfd;
    write_fd_ = wfd;
    signaled_ = false;
    attached_ = true;
  }
  loop.watch_socket(rfd, iroh::io::kPollRead, [this](uint32_t) {
    OnReadable();
  });
  return true;
}

void CrossThreadWakeQueue::Detach() {
  iroh::io::NativeEventLoop* loop_ptr = nullptr;
  iroh::io::SocketFd rfd = iroh::io::kInvalidSocketFd;
  iroh::io::SocketFd wfd = iroh::io::kInvalidSocketFd;
  std::deque<std::function<void()>> leftover;
  {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!attached_) return;
    attached_ = false;
    signaled_ = false;
    loop_ptr = loop_;
    loop_ = nullptr;
    rfd = read_fd_;
    wfd = write_fd_;
    read_fd_ = iroh::io::kInvalidSocketFd;
    write_fd_ = iroh::io::kInvalidSocketFd;
    leftover.swap(queue_);
  }
  if (loop_ptr && rfd != iroh::io::kInvalidSocketFd) {
    loop_ptr->unwatch_socket(rfd);
  }
  CloseWakePair(rfd, wfd);
  leftover.clear();
}

void CrossThreadWakeQueue::Post(std::function<void()> cb) {
  if (!cb) return;
  std::lock_guard<std::mutex> lock(mtx_);
  if (!attached_) return;
  queue_.push_back(std::move(cb));
  if (!signaled_ && write_fd_ != iroh::io::kInvalidSocketFd) {
    signaled_ = true;
    const char byte = 1;
#ifdef _WIN32
    (void)::send(static_cast<SOCKET>(write_fd_), &byte, 1, 0);
#else
    ssize_t r = 0;
    do {
      r = ::write(write_fd_, &byte, 1);
    } while (r < 0 && errno == EINTR);
#endif
  }
}

void CrossThreadWakeQueue::OnReadable() {
  std::deque<std::function<void()>> batch;
  {
    std::lock_guard<std::mutex> lock(mtx_);
    if (attached_ && read_fd_ != iroh::io::kInvalidSocketFd) {
      char buf[64];
      for (int i = 0; i < 64; ++i) {
#ifdef _WIN32
        const int n =
            ::recv(static_cast<SOCKET>(read_fd_), buf, sizeof(buf), 0);
        if (n <= 0) break;
#else
        ssize_t n = 0;
        do {
          n = ::read(read_fd_, buf, sizeof(buf));
        } while (n < 0 && errno == EINTR);
        if (n <= 0) break;
#endif
      }
    }
    signaled_ = false;
    batch.swap(queue_);
  }
  while (!batch.empty()) {
    auto fn = std::move(batch.front());
    batch.pop_front();
    if (fn) fn();
  }
}

}  // namespace bp::bridge
