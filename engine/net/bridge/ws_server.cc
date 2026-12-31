#include "engine/net/bridge/ws_server.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <utility>

#include "engine/net/bridge/json_util.h"
#include "iroh/base/encoding.hpp"
#include "iroh/io/codec.hpp"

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
#  include <arpa/inet.h>
#  include <cerrno>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace bp::bridge {

namespace {

constexpr size_t kMaxConcurrentWsClients = 16;
constexpr size_t kMaxHttpUpgradeBytes = 16 * 1024;
constexpr size_t kMaxWsMessageBytes = 256 * 1024;
constexpr size_t kMaxOutboundQueueBytes = 1024 * 1024;

void CloseRawSocket(iroh::io::SocketFd fd) {
  if (fd == iroh::io::kInvalidSocketFd) return;
#ifdef _WIN32
  ::closesocket(static_cast<SOCKET>(fd));
#else
  ::close(fd);
#endif
}

bool SetNonBlockingAndNoSigpipe(iroh::io::SocketFd fd, bool is_tcp_stream) {
#ifdef _WIN32
  u_long mode = 1;
  if (::ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &mode) != 0) {
    return false;
  }
  if (is_tcp_stream) {
    BOOL nodelay = TRUE;
    (void)::setsockopt(static_cast<SOCKET>(fd), IPPROTO_TCP, TCP_NODELAY,
                       reinterpret_cast<const char*>(&nodelay),
                       sizeof(nodelay));
  }
  return true;
#else
  const int fl = ::fcntl(fd, F_GETFL, 0);
  if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
    return false;
  }
  const int fdfl = ::fcntl(fd, F_GETFD, 0);
  if (fdfl >= 0) {
    (void)::fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
  }
#  ifdef SO_NOSIGPIPE
  int one = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#  endif
  if (is_tcp_stream) {
    int nodelay = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
  }
  return true;
#endif
}

bool IsSocketWouldBlock() {
#ifdef _WIN32
  const int e = ::WSAGetLastError();
  return e == WSAEWOULDBLOCK;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

}  // namespace

struct LoopbackWsServer::ClientState {
  ConnId id = 0;
  iroh::io::SocketFd fd = iroh::io::kInvalidSocketFd;
  bool upgraded = false;
  bool authenticated = false;
  bool notified_open = false;
  bool closing_after_flush = false;
  iroh::io::TimerId auth_timer = iroh::io::kInvalidTimerId;

  std::vector<uint8_t> rx_buf;
  size_t rx_pos = 0;

  bool in_fragment = false;
  uint8_t fragment_opcode = 0;
  std::vector<uint8_t> fragment_buf;

  std::deque<std::vector<uint8_t>> tx_queue;
  size_t tx_head_offset = 0;
  size_t tx_queued_bytes = 0;
};

LoopbackWsServer::LoopbackWsServer(iroh::io::NativeEventLoop& loop,
                                   Callbacks callbacks, int64_t auth_timeout_ms)
    : loop_(loop),
      callbacks_(std::move(callbacks)),
      auth_timeout_ms_(std::max<int64_t>(250, auth_timeout_ms)) {}

LoopbackWsServer::~LoopbackWsServer() { Stop(); }

bool LoopbackWsServer::IsLoopbackHostHeader(std::string_view host_value) {
  std::string_view s = TrimAsciiWhitespace(host_value);
  if (s.empty() || s.size() > 64) return false;
  for (char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c <= 0x20 || c >= 0x7F) return false;
  }
  std::string_view host = s;
  const size_t colon = s.find(':');
  if (colon != std::string_view::npos) {
    host = s.substr(0, colon);
    const std::string_view port_sv = s.substr(colon + 1);
    if (port_sv.empty() || port_sv.size() > 5 ||
        port_sv.find_first_not_of("0123456789") != std::string_view::npos) {
      return false;
    }
    uint32_t p = 0;
    auto [ptr, ec] =
        std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), p);
    if (ec != std::errc{} || ptr != port_sv.data() + port_sv.size() ||
        p == 0 || p > 65535) {
      return false;
    }
  }
  return host == "127.0.0.1" || iroh::io::AsciiEqualsIgnoreCase(host, "localhost");
}

std::vector<uint8_t> LoopbackWsServer::EncodeServerFrame(
    uint8_t opcode, std::span<const uint8_t> payload, bool fin) {
  std::vector<uint8_t> out;
  out.reserve(10 + payload.size());
  out.push_back(static_cast<uint8_t>((fin ? 0x80U : 0x00U) | (opcode & 0x0FU)));
  if (payload.size() < 126) {
    out.push_back(static_cast<uint8_t>(payload.size()));
  } else if (payload.size() <= 0xFFFFU) {
    out.push_back(126U);
    out.push_back(static_cast<uint8_t>((payload.size() >> 8) & 0xFFU));
    out.push_back(static_cast<uint8_t>(payload.size() & 0xFFU));
  } else {
    out.push_back(127U);
    const uint64_t len64 = static_cast<uint64_t>(payload.size());
    for (int shift = 56; shift >= 0; shift -= 8) {
      out.push_back(static_cast<uint8_t>((len64 >> shift) & 0xFFU));
    }
  }
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

bool LoopbackWsServer::Start(uint16_t port, std::string& err_out) {
  Stop();

#ifdef _WIN32
  SOCKET raw_sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (raw_sock == INVALID_SOCKET) {
    err_out = "socket(AF_INET, SOCK_STREAM) failed";
    return false;
  }
  const iroh::io::SocketFd fd = static_cast<iroh::io::SocketFd>(raw_sock);
#  ifdef SO_EXCLUSIVEADDRUSE
  BOOL excl = TRUE;
  (void)::setsockopt(raw_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&excl), sizeof(excl));
#  endif
#else
  const int raw_sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (raw_sock < 0) {
    err_out = "socket(AF_INET, SOCK_STREAM) failed";
    return false;
  }
  const iroh::io::SocketFd fd = raw_sock;
  if (port != 0) {
    int reuse = 1;
    (void)::setsockopt(raw_sock, SOL_SOCKET, SO_REUSEADDR, &reuse,
                       sizeof(reuse));
  }
#endif

  if (!SetNonBlockingAndNoSigpipe(fd, /*is_tcp_stream=*/false)) {
    CloseRawSocket(fd);
    err_out = "Failed to set listening socket non-blocking";
    return false;
  }

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // Strictly 127.0.0.1 ONLY!
  addr.sin_port = htons(port);

  if (::bind(
#ifdef _WIN32
          static_cast<SOCKET>(fd),
#else
          fd,
#endif
          reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    CloseRawSocket(fd);
    err_out = "Failed to bind 127.0.0.1:" + std::to_string(port);
    return false;
  }

  sockaddr_in bound{};
#ifdef _WIN32
  int addr_len = sizeof(bound);
  if (::getsockname(static_cast<SOCKET>(fd),
                    reinterpret_cast<sockaddr*>(&bound), &addr_len) != 0)
#else
  socklen_t addr_len = sizeof(bound);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &addr_len) != 0)
#endif
  {
    CloseRawSocket(fd);
    err_out = "getsockname failed on loopback WebSocket server";
    return false;
  }

  if (::listen(
#ifdef _WIN32
          static_cast<SOCKET>(fd),
#else
          fd,
#endif
          8) != 0) {
    CloseRawSocket(fd);
    err_out = "listen() failed on loopback WebSocket server";
    return false;
  }

  listen_fd_ = fd;
  bound_port_ = ntohs(bound.sin_port);
  loop_.watch_socket(listen_fd_, iroh::io::kPollRead, [this](uint32_t) {
    OnAcceptReady();
  });
  return true;
}

void LoopbackWsServer::Stop() {
  if (listen_fd_ != iroh::io::kInvalidSocketFd) {
    loop_.unwatch_socket(listen_fd_);
    CloseRawSocket(listen_fd_);
    listen_fd_ = iroh::io::kInvalidSocketFd;
  }
  bound_port_ = 0;

  std::vector<ConnId> ids;
  ids.reserve(clients_.size());
  for (const auto& [id, _] : clients_) {
    ids.push_back(id);
  }
  for (ConnId id : ids) {
    DestroyClient(id, /*notify_close=*/false);
  }
  clients_.clear();
}

void LoopbackWsServer::MarkAuthenticated(ConnId conn_id) {
  auto it = clients_.find(conn_id);
  if (it == clients_.end()) return;
  it->second->authenticated = true;
  if (it->second->auth_timer != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(it->second->auth_timer);
    it->second->auth_timer = iroh::io::kInvalidTimerId;
  }
}

bool LoopbackWsServer::IsConnected(ConnId conn_id) const {
  auto it = clients_.find(conn_id);
  return it != clients_.end() && it->second->upgraded &&
         !it->second->closing_after_flush;
}

bool LoopbackWsServer::SendText(ConnId conn_id, std::string_view utf8_text) {
  auto it = clients_.find(conn_id);
  if (it == clients_.end() || !it->second->upgraded ||
      it->second->closing_after_flush) {
    return false;
  }
  const std::span<const uint8_t> bytes(
      reinterpret_cast<const uint8_t*>(utf8_text.data()), utf8_text.size());
  QueueRawBytes(
      *it->second,
      EncodeServerFrame(static_cast<uint8_t>(iroh::io::WsOpcode::kText), bytes));
  return clients_.find(conn_id) != clients_.end();
}

void LoopbackWsServer::CloseConn(ConnId conn_id, uint16_t close_code,
                                 std::string_view reason) {
  auto it = clients_.find(conn_id);
  if (it == clients_.end()) return;
  auto client = it->second;
  if (!client->upgraded) {
    DestroyClient(conn_id, /*notify_close=*/client->notified_open);
    return;
  }
  if (!client->closing_after_flush) {
    client->closing_after_flush = true;
    const auto payload = iroh::io::EncodeWsClosePayload(close_code, reason);
    QueueRawBytes(*client,
                  EncodeServerFrame(
                      static_cast<uint8_t>(iroh::io::WsOpcode::kClose),
                      payload));
  }
  if (clients_.find(conn_id) != clients_.end() && client->tx_queue.empty()) {
    DestroyClient(conn_id, /*notify_close=*/client->notified_open);
  }
}

void LoopbackWsServer::OnAcceptReady() {
  for (int iter = 0; iter < 16; ++iter) {
    if (listen_fd_ == iroh::io::kInvalidSocketFd) return;
    sockaddr_in peer{};
#ifdef _WIN32
    int peer_len = sizeof(peer);
    SOCKET cfd_raw = ::accept(static_cast<SOCKET>(listen_fd_),
                              reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (cfd_raw == INVALID_SOCKET) return;
    const iroh::io::SocketFd cfd = static_cast<iroh::io::SocketFd>(cfd_raw);
#else
    socklen_t peer_len = sizeof(peer);
    const int cfd_raw = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer),
                                 &peer_len);
    if (cfd_raw < 0) return;
    const iroh::io::SocketFd cfd = cfd_raw;
#endif

    // Belt-and-suspenders check: peer MUST be IPv4 127.0.0.0/8 loopback.
    const uint32_t peer_ip = ntohl(peer.sin_addr.s_addr);
    if (peer.sin_family != AF_INET || ((peer_ip >> 24) & 0xFFU) != 127U ||
        clients_.size() >= kMaxConcurrentWsClients ||
        !SetNonBlockingAndNoSigpipe(cfd, /*is_tcp_stream=*/true)) {
      CloseRawSocket(cfd);
      continue;
    }

    const ConnId cid = next_conn_id_++;
    auto st = std::make_shared<ClientState>();
    st->id = cid;
    st->fd = cfd;
    st->auth_timer = loop_.schedule_after(auth_timeout_ms_, [this, cid]() {
      auto it = clients_.find(cid);
      if (it == clients_.end()) return;
      it->second->auth_timer = iroh::io::kInvalidTimerId;
      if (!it->second->authenticated) {
        DestroyClient(cid, /*notify_close=*/it->second->notified_open);
      }
    });
    clients_.emplace(cid, st);

    loop_.watch_socket(cfd, iroh::io::kPollRead,
                       [this, cid](uint32_t revents) {
                         OnClientEvents(cid, revents);
                       });
  }
}

void LoopbackWsServer::OnClientEvents(ConnId conn_id, uint32_t revents) {
  auto it = clients_.find(conn_id);
  if (it == clients_.end()) return;
  auto client = it->second;

  if ((revents & iroh::io::kPollError) != 0) {
    DestroyClient(conn_id, /*notify_close=*/client->notified_open);
    return;
  }
  if ((revents & (iroh::io::kPollRead | iroh::io::kPollHup)) != 0) {
    if (!PumpClientRead(*client)) {
      return;
    }
  }
  if (clients_.find(conn_id) == clients_.end()) return;
  if ((revents & iroh::io::kPollWrite) != 0 && !client->tx_queue.empty()) {
    FlushClientWrites(*client);
  }
}

bool LoopbackWsServer::PumpClientRead(ClientState& client) {
  uint8_t tmp[8192];
  for (int iter = 0; iter < 8; ++iter) {
#ifdef _WIN32
    const int n = ::recv(static_cast<SOCKET>(client.fd),
                         reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
#else
    const ssize_t n = ::recv(client.fd, tmp, sizeof(tmp), 0);
#endif
    if (n > 0) {
      client.rx_buf.insert(client.rx_buf.end(), tmp,
                           tmp + static_cast<size_t>(n));
      if (!client.upgraded) {
        if (!PumpClientHttpUpgrade(client)) return false;
      }
      if (clients_.find(client.id) == clients_.end()) return false;
      if (client.upgraded && client.rx_pos < client.rx_buf.size()) {
        if (!PumpClientWsFrames(client)) return false;
      }
      if (clients_.find(client.id) == clients_.end()) return false;
    } else if (n == 0) {
      DestroyClient(client.id, /*notify_close=*/client.notified_open);
      return false;
    } else {
      if (IsSocketWouldBlock()) break;
      DestroyClient(client.id, /*notify_close=*/client.notified_open);
      return false;
    }
  }
  return true;
}

bool LoopbackWsServer::PumpClientHttpUpgrade(ClientState& client) {
  const std::string_view view(
      reinterpret_cast<const char*>(client.rx_buf.data() + client.rx_pos),
      client.rx_buf.size() - client.rx_pos);
  const size_t hdr_end = view.find("\r\n\r\n");
  if (hdr_end == std::string_view::npos) {
    if (view.size() > kMaxHttpUpgradeBytes) {
      DestroyClient(client.id, /*notify_close=*/false);
      return false;
    }
    return true;
  }
  if (hdr_end > kMaxHttpUpgradeBytes) {
    DestroyClient(client.id, /*notify_close=*/false);
    return false;
  }

  auto reject_http = [&](std::string_view status_line) -> bool {
    std::string resp(status_line);
    resp.append("\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
    client.closing_after_flush = true;
    QueueRawBytes(client, std::vector<uint8_t>(resp.begin(), resp.end()));
    if (clients_.find(client.id) != clients_.end() && client.tx_queue.empty()) {
      DestroyClient(client.id, /*notify_close=*/false);
    }
    return false;
  };

  const std::string_view hdr_block = view.substr(0, hdr_end);
  const size_t first_crlf = hdr_block.find("\r\n");
  if (first_crlf == std::string_view::npos) {
    return reject_http("HTTP/1.1 400 Bad Request");
  }
  const std::string_view req_line = hdr_block.substr(0, first_crlf);
  // Require: GET <origin-form-target> HTTP/1.1
  if (req_line.size() < 14 || req_line.substr(0, 4) != "GET " ||
      req_line.substr(req_line.size() - 9) != " HTTP/1.1") {
    return reject_http("HTTP/1.1 400 Bad Request");
  }
  const std::string_view target =
      req_line.substr(4, req_line.size() - 4 - 9);
  if (target.empty() || target.front() != '/' ||
      target.find(' ') != std::string_view::npos) {
    return reject_http("HTTP/1.1 400 Bad Request");
  }

  bool saw_host = false;
  bool host_ok = false;
  bool upgrade_ok = false;
  bool conn_ok = false;
  bool version_ok = false;
  std::string sec_ws_key;

  size_t pos = first_crlf + 2;
  while (pos <= hdr_block.size()) {
    const size_t next_crlf = hdr_block.find("\r\n", pos);
    const std::string_view line =
        (next_crlf == std::string_view::npos)
            ? hdr_block.substr(pos)
            : hdr_block.substr(pos, next_crlf - pos);
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) {
      return reject_http("HTTP/1.1 400 Bad Request");
    }
    const std::string_view name = line.substr(0, colon);
    const std::string_view val = TrimAsciiWhitespace(line.substr(colon + 1));

    if (iroh::io::AsciiEqualsIgnoreCase(name, "Host")) {
      if (saw_host) return reject_http("HTTP/1.1 400 Bad Request");
      saw_host = true;
      host_ok = IsLoopbackHostHeader(val);
    } else if (iroh::io::AsciiEqualsIgnoreCase(name, "Upgrade")) {
      if (iroh::io::AsciiContainsTokenIgnoreCase(val, "websocket")) {
        upgrade_ok = true;
      }
    } else if (iroh::io::AsciiEqualsIgnoreCase(name, "Connection")) {
      if (iroh::io::AsciiContainsTokenIgnoreCase(val, "Upgrade")) {
        conn_ok = true;
      }
    } else if (iroh::io::AsciiEqualsIgnoreCase(name, "Sec-WebSocket-Version")) {
      version_ok = (val == "13");
    } else if (iroh::io::AsciiEqualsIgnoreCase(name, "Sec-WebSocket-Key")) {
      if (!sec_ws_key.empty()) return reject_http("HTTP/1.1 400 Bad Request");
      sec_ws_key = std::string(val);
    }

    if (next_crlf == std::string_view::npos) break;
    pos = next_crlf + 2;
  }

  if (!saw_host || !host_ok) {
    return reject_http("HTTP/1.1 403 Forbidden");
  }
  if (!upgrade_ok || !conn_ok || !version_ok || sec_ws_key.empty()) {
    return reject_http("HTTP/1.1 400 Bad Request");
  }
  auto key_decoded = iroh::base::base64_decode(sec_ws_key);
  if (key_decoded.is_err() || key_decoded.value().size() != 16) {
    return reject_http("HTTP/1.1 400 Bad Request");
  }

  client.rx_pos += hdr_end + 4;
  client.upgraded = true;

  const std::string accept_val = iroh::io::ComputeWebSocketAccept(sec_ws_key);
  std::string hs =
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Accept: ";
  hs.append(accept_val);
  hs.append("\r\n\r\n");
  QueueRawBytes(client, std::vector<uint8_t>(hs.begin(), hs.end()));
  if (clients_.find(client.id) == clients_.end()) return false;

  client.notified_open = true;
  if (callbacks_.on_open) {
    callbacks_.on_open(client.id);
  }
  return clients_.find(client.id) != clients_.end();
}

bool LoopbackWsServer::PumpClientWsFrames(ClientState& client) {
  const ConnId cid = client.id;
  while (clients_.find(cid) != clients_.end() &&
         !client.closing_after_flush) {
    const size_t avail = client.rx_buf.size() - client.rx_pos;
    if (avail < 2) break;

    const uint8_t b0 = client.rx_buf[client.rx_pos];
    const uint8_t b1 = client.rx_buf[client.rx_pos + 1];
    const bool fin = (b0 & 0x80U) != 0;
    const uint8_t rsv = (b0 & 0x70U);
    const uint8_t op = (b0 & 0x0FU);
    const bool masked = (b1 & 0x80U) != 0;
    uint64_t payload_len = (b1 & 0x7FU);

    // RFC 6455 §5.1: server MUST close connection on unmasked client frame!
    if (rsv != 0 || !masked) {
      CloseConn(cid, 1002, "Protocol error");
      return false;
    }

    size_t hdr_len = 2;
    if (payload_len == 126) {
      if (avail < 4) break;
      payload_len =
          (static_cast<uint64_t>(client.rx_buf[client.rx_pos + 2]) << 8) |
          static_cast<uint64_t>(client.rx_buf[client.rx_pos + 3]);
      if (payload_len < 126) {
        CloseConn(cid, 1002, "Non-minimal frame length");
        return false;
      }
      hdr_len = 4;
    } else if (payload_len == 127) {
      if (avail < 10) break;
      payload_len = 0;
      for (int i = 0; i < 8; ++i) {
        payload_len =
            (payload_len << 8) | client.rx_buf[client.rx_pos + 2 + i];
      }
      if ((payload_len & (1ULL << 63)) != 0 || payload_len <= 0xFFFFULL) {
        CloseConn(cid, 1002, "Invalid 64-bit frame length");
        return false;
      }
      hdr_len = 10;
    }

    const bool is_control = (op & 0x08U) != 0;
    if (is_control) {
      if (!fin || payload_len > 125) {
        CloseConn(cid, 1002, "Invalid control frame");
        return false;
      }
    } else if (payload_len > kMaxWsMessageBytes) {
      CloseConn(cid, 1009, "Message too big");
      return false;
    }

    if (avail < hdr_len + 4) break;
    if (avail - hdr_len - 4 < payload_len) break;

    std::array<uint8_t, 4> mask_key{};
    std::memcpy(mask_key.data(), client.rx_buf.data() + client.rx_pos + hdr_len,
                4);
    const uint8_t* src = client.rx_buf.data() + client.rx_pos + hdr_len + 4;
    const size_t plen = static_cast<size_t>(payload_len);
    std::vector<uint8_t> payload(plen);
    for (size_t i = 0; i < plen; ++i) {
      payload[i] = src[i] ^ mask_key[i & 3U];
    }
    client.rx_pos += hdr_len + 4 + plen;

    if (op == static_cast<uint8_t>(iroh::io::WsOpcode::kPing)) {
      QueueRawBytes(
          client,
          EncodeServerFrame(static_cast<uint8_t>(iroh::io::WsOpcode::kPong),
                            payload));
    } else if (op == static_cast<uint8_t>(iroh::io::WsOpcode::kPong)) {
      // Heartbeat response; nothing to do.
    } else if (op == static_cast<uint8_t>(iroh::io::WsOpcode::kClose)) {
      if (payload.size() == 1) {
        CloseConn(cid, 1002, "Invalid close payload");
        return false;
      }
      uint16_t code = 1000;
      if (payload.size() >= 2) {
        code = static_cast<uint16_t>((static_cast<uint16_t>(payload[0]) << 8) |
                                     payload[1]);
        const std::string_view reason(
            reinterpret_cast<const char*>(payload.data() + 2),
            payload.size() - 2);
        if (!iroh::io::IsValidWsWireCloseCode(code) ||
            !iroh::io::IsValidUtf8(reason)) {
          CloseConn(cid, 1002, "Invalid close frame");
          return false;
        }
      }
      CloseConn(cid, code, "");
      return false;
    } else if (op == static_cast<uint8_t>(iroh::io::WsOpcode::kText)) {
      if (client.in_fragment) {
        CloseConn(cid, 1002, "Interleaved data frame before FIN");
        return false;
      }
      if (fin) {
        const std::string_view text(
            reinterpret_cast<const char*>(payload.data()), payload.size());
        if (!iroh::io::IsValidUtf8(text)) {
          CloseConn(cid, 1007, "Invalid UTF-8");
          return false;
        }
        if (callbacks_.on_text_message) {
          callbacks_.on_text_message(cid, text);
        }
      } else {
        client.in_fragment = true;
        client.fragment_opcode = op;
        client.fragment_buf = std::move(payload);
      }
    } else if (op == static_cast<uint8_t>(iroh::io::WsOpcode::kBinary)) {
      CloseConn(cid, 1003, "Text frames required");
      return false;
    } else if (op == static_cast<uint8_t>(iroh::io::WsOpcode::kContinuation)) {
      if (!client.in_fragment) {
        CloseConn(cid, 1002, "Unexpected continuation frame");
        return false;
      }
      if (payload.size() > kMaxWsMessageBytes ||
          client.fragment_buf.size() > kMaxWsMessageBytes - payload.size()) {
        CloseConn(cid, 1009, "Fragmented message too big");
        return false;
      }
      client.fragment_buf.insert(client.fragment_buf.end(), payload.begin(),
                                 payload.end());
      if (fin) {
        const uint8_t orig_op = client.fragment_opcode;
        client.in_fragment = false;
        client.fragment_opcode = 0;
        std::vector<uint8_t> msg_bytes = std::move(client.fragment_buf);
        client.fragment_buf.clear();
        if (orig_op != static_cast<uint8_t>(iroh::io::WsOpcode::kText)) {
          CloseConn(cid, 1003, "Text frames required");
          return false;
        }
        const std::string_view text(
            reinterpret_cast<const char*>(msg_bytes.data()), msg_bytes.size());
        if (!iroh::io::IsValidUtf8(text)) {
          CloseConn(cid, 1007, "Invalid UTF-8");
          return false;
        }
        if (callbacks_.on_text_message) {
          callbacks_.on_text_message(cid, text);
        }
      }
    } else {
      CloseConn(cid, 1002, "Unsupported opcode");
      return false;
    }
  }

  if (clients_.find(cid) != clients_.end() && client.rx_pos > 0 &&
      (client.rx_pos == client.rx_buf.size() || client.rx_pos >= 32768)) {
    client.rx_buf.erase(
        client.rx_buf.begin(),
        client.rx_buf.begin() + static_cast<std::ptrdiff_t>(client.rx_pos));
    client.rx_pos = 0;
  }
  return clients_.find(cid) != clients_.end();
}

void LoopbackWsServer::QueueRawBytes(ClientState& client,
                                     std::vector<uint8_t> bytes) {
  if (bytes.empty()) return;
  if (bytes.size() > kMaxOutboundQueueBytes ||
      client.tx_queued_bytes > kMaxOutboundQueueBytes - bytes.size()) {
    DestroyClient(client.id, /*notify_close=*/client.notified_open);
    return;
  }
  client.tx_queued_bytes += bytes.size();
  client.tx_queue.push_back(std::move(bytes));
  FlushClientWrites(client);
}

void LoopbackWsServer::FlushClientWrites(ClientState& client) {
  const ConnId cid = client.id;
  while (!client.tx_queue.empty()) {
    const auto& front = client.tx_queue.front();
    const uint8_t* ptr = front.data() + client.tx_head_offset;
    const size_t rem = front.size() - client.tx_head_offset;
#ifdef _WIN32
    const int sent =
        ::send(static_cast<SOCKET>(client.fd),
               reinterpret_cast<const char*>(ptr), static_cast<int>(rem), 0);
#else
    int send_flags = 0;
#  ifdef MSG_NOSIGNAL
    send_flags |= MSG_NOSIGNAL;
#  endif
    const ssize_t sent = ::send(client.fd, ptr, rem, send_flags);
#endif
    if (sent > 0) {
      const size_t n = static_cast<size_t>(sent);
      client.tx_head_offset += n;
      if (client.tx_queued_bytes >= n) {
        client.tx_queued_bytes -= n;
      } else {
        client.tx_queued_bytes = 0;
      }
      if (client.tx_head_offset >= front.size()) {
        client.tx_queue.pop_front();
        client.tx_head_offset = 0;
      }
    } else if (sent < 0 && IsSocketWouldBlock()) {
      break;
    } else {
      DestroyClient(cid, /*notify_close=*/client.notified_open);
      return;
    }
  }

  if (clients_.find(cid) == clients_.end()) return;
  if (client.tx_queue.empty() && client.closing_after_flush) {
    DestroyClient(cid, /*notify_close=*/client.notified_open);
    return;
  }
  uint32_t events = client.closing_after_flush ? 0U : iroh::io::kPollRead;
  if (!client.tx_queue.empty()) {
    events |= iroh::io::kPollWrite;
  }
  loop_.update_socket(client.fd, events);
}

void LoopbackWsServer::DestroyClient(ConnId conn_id, bool notify_close) {
  auto it = clients_.find(conn_id);
  if (it == clients_.end()) return;
  auto client = std::move(it->second);
  clients_.erase(it);

  if (client->auth_timer != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(client->auth_timer);
    client->auth_timer = iroh::io::kInvalidTimerId;
  }
  if (client->fd != iroh::io::kInvalidSocketFd) {
    loop_.unwatch_socket(client->fd);
    CloseRawSocket(client->fd);
    client->fd = iroh::io::kInvalidSocketFd;
  }
  if (notify_close && callbacks_.on_close) {
    callbacks_.on_close(conn_id);
  }
}

}  // namespace bp::bridge
