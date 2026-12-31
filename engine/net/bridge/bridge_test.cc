#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "engine/net/bridge/bridge_tokens.h"
#include "engine/net/bridge/cross_thread_wake.h"
#include "engine/net/bridge/engine_worker.h"
#include "engine/net/bridge/headless_guest.h"
#include "engine/net/bridge/headless_host.h"
#include "engine/net/bridge/json_util.h"
#include "engine/net/bridge/paired_session.h"
#include "engine/net/bridge/turn_clock.h"
#include "engine/net/bridge/ws_server.h"
#include "engine/net/bridge_protocols/protocol_adapter.h"
#include "engine/net/bridge_protocols/subprocess.h"
#include "engine/net/bridge_rules/bridge_rules.h"
#include "iroh/io/codec.hpp"
#include "iroh/iroh.hpp"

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
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace {

using namespace bp::bridge;

int g_failures = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #cond    \
                << "\n";                                                     \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

#define CHECK_EQ(a, b)                                                       \
  do {                                                                       \
    const auto _va = (a);                                                    \
    const auto _vb = (b);                                                    \
    if (!(_va == _vb)) {                                                     \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #a       \
                << " (" << _va << ") != " #b << " (" << _vb << ")\n";        \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

std::string GetEnvStr(const char* name) {
#ifdef _WIN32
  char* buf = nullptr;
  size_t len = 0;
  if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) return {};
  std::string out(buf);
  std::free(buf);
  return out;
#else
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string();
#endif
}

std::string ResolveFixturePath(std::string_view filename) {
  namespace fs = std::filesystem;
  const std::string rel =
      "engine/net/bridge_fixtures/" + std::string(filename);
  if (fs::exists(rel)) return fs::absolute(rel).string();

  const std::string srcdir = GetEnvStr("TEST_SRCDIR");
  if (!srcdir.empty()) {
    for (const std::string& cand : {
             srcdir + "/_main/" + rel,
             srcdir + "/boardpack/" + rel,
             srcdir + "/" + rel,
         }) {
      if (fs::exists(cand)) return cand;
    }
  }

  const std::string manifest = GetEnvStr("RUNFILES_MANIFEST_FILE");
  if (!manifest.empty()) {
    std::ifstream in(manifest);
    std::string line;
    const std::string suffix = "/" + rel;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const size_t sp = line.find(' ');
      if (sp == std::string::npos) continue;
      const std::string key = line.substr(0, sp);
      if (key == rel ||
          (key.size() >= suffix.size() &&
           key.compare(key.size() - suffix.size(), suffix.size(), suffix) ==
               0)) {
        return line.substr(sp + 1);
      }
    }
  }
  return rel;
}

std::vector<std::string> FindPythonPrefix() {
  std::vector<std::vector<std::string>> candidates;
  if (const std::string env_py = GetEnvStr("PYTHON3"); !env_py.empty()) {
    candidates.push_back({env_py});
  }
  if (const std::string env_py = GetEnvStr("PYTHON"); !env_py.empty()) {
    candidates.push_back({env_py});
  }
#ifdef _WIN32
  candidates.push_back({"python"});
  candidates.push_back({"python3"});
  candidates.push_back({"py", "-3"});
#else
  candidates.push_back({"python3"});
  candidates.push_back({"python"});
#endif

  for (const auto& prefix : candidates) {
    std::vector<std::string> argv = prefix;
    argv.push_back("-c");
    argv.push_back("print('PY_OK')");
    Subprocess p;
    std::string err;
    if (!p.Start(argv, err)) continue;
    std::string line;
    if (p.ReadLine(line, 5000) == ReadLineStatus::kOk && line == "PY_OK") {
      p.Terminate(100);
      return prefix;
    }
    p.Terminate(100);
  }
  return {};
}

std::vector<std::string> BuildBotArgv(
    const std::vector<std::string>& py_prefix, std::string_view fixture,
    const std::vector<std::string>& extra_args = {}) {
  std::vector<std::string> argv = py_prefix;
  argv.push_back("-u");
  argv.push_back(ResolveFixturePath(fixture));
  for (const auto& a : extra_args) argv.push_back(a);
  return argv;
}

// Drives `loop.poll_once` until `pred()` is true or `timeout_ms` elapses.
bool RunLoopUntil(iroh::io::NativeEventLoop& loop,
                  const std::function<bool()>& pred,
                  int64_t timeout_ms = 8000) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeout_ms);
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return pred();
    }
    loop.poll_once(15);
  }
  return true;
}

void RunLoopFor(iroh::io::NativeEventLoop& loop, int64_t duration_ms) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(duration_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    loop.poll_once(10);
  }
}

// Minimal non-blocking RFC 6455 loopback WebSocket test client supporting
// masked TEXT frames (`WsOpcode::kText`) + raw frame injection on `NativeEventLoop`.
class TestLoopbackWsTextClient {
 public:
  struct Callbacks {
    std::function<void()> on_open;
    std::function<void(std::string_view)> on_text;
    std::function<void(uint16_t)> on_close;
  };

  TestLoopbackWsTextClient(iroh::io::NativeEventLoop& loop, Callbacks cb)
      : loop_(loop), cb_(std::move(cb)), decoder_(256 * 1024, false) {}

  ~TestLoopbackWsTextClient() { CloseRaw(); }

  bool Connect(uint16_t port, std::string_view host_header = "127.0.0.1") {
    CloseRaw();
#ifdef _WIN32
    SOCKET raw = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (raw == INVALID_SOCKET) return false;
    u_long nb = 1;
    (void)::ioctlsocket(raw, FIONBIO, &nb);
    fd_ = static_cast<iroh::io::SocketFd>(raw);
#else
    int raw = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (raw < 0) return false;
    const int fl = ::fcntl(raw, F_GETFL, 0);
    (void)::fcntl(raw, F_SETFL, fl | O_NONBLOCK);
    fd_ = raw;
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    (void)::connect(
#ifdef _WIN32
        static_cast<SOCKET>(fd_),
#else
        fd_,
#endif
        reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));

    std::string req =
        "GET / HTTP/1.1\r\n"
        "Host: " +
        std::string(host_header) + ":" + std::to_string(port) +
        "\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    tx_buf_.assign(req.begin(), req.end());
    loop_.watch_socket(fd_, iroh::io::kPollRead | iroh::io::kPollWrite,
                       [this](uint32_t rev) { OnEvents(rev); });
    return true;
  }

  void SendText(std::string_view text) {
    const std::array<uint8_t, 4> mask = {0x37, 0xFA, 0x21, 0x3D};
    const auto frame = iroh::io::EncodeWsClientFrame(
        iroh::io::WsOpcode::kText,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()),
                                 text.size()),
        mask, /*fin=*/true);
    QueueRaw(frame);
  }

  void QueueRaw(std::span<const uint8_t> raw_bytes) {
    if (fd_ == iroh::io::kInvalidSocketFd) return;
    tx_buf_.insert(tx_buf_.end(), raw_bytes.begin(), raw_bytes.end());
    FlushWrites();
  }

  void Close(uint16_t code = 1000, std::string_view reason = {}) {
    if (fd_ == iroh::io::kInvalidSocketFd) return;
    if (upgraded_) {
      const auto payload = iroh::io::EncodeWsClosePayload(code, reason);
      const std::array<uint8_t, 4> mask = {0x11, 0x22, 0x33, 0x44};
      const auto frame = iroh::io::EncodeWsClientFrame(
          iroh::io::WsOpcode::kClose, payload, mask, true);
      QueueRaw(frame);
    }
    CloseRaw();
  }

  void CloseRaw() {
    if (fd_ != iroh::io::kInvalidSocketFd) {
      const auto old_fd = fd_;
      fd_ = iroh::io::kInvalidSocketFd;
      loop_.unwatch_socket(old_fd);
#ifdef _WIN32
      ::closesocket(static_cast<SOCKET>(old_fd));
#else
      ::close(old_fd);
#endif
    }
  }

 private:
  void OnEvents(uint32_t rev) {
    if ((rev & iroh::io::kPollError) != 0) {
      NotifyClosed(1006);
      return;
    }
    if ((rev & iroh::io::kPollWrite) != 0) {
      FlushWrites();
    }
    if (fd_ == iroh::io::kInvalidSocketFd) return;
    if ((rev & (iroh::io::kPollRead | iroh::io::kPollHup)) != 0) {
      uint8_t buf[4096];
#ifdef _WIN32
      const int n = ::recv(static_cast<SOCKET>(fd_),
                           reinterpret_cast<char*>(buf), sizeof(buf), 0);
#else
      const ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
#endif
      if (n > 0) {
        if (!upgraded_) {
          http_buf_.append(reinterpret_cast<const char*>(buf),
                           static_cast<size_t>(n));
          const size_t hend = http_buf_.find("\r\n\r\n");
          if (hend != std::string::npos) {
            if (http_buf_.find("101 Switching Protocols") ==
                std::string::npos) {
              NotifyClosed(1002);
              return;
            }
            upgraded_ = true;
            const std::string leftover = http_buf_.substr(hend + 4);
            http_buf_.clear();
            if (cb_.on_open) cb_.on_open();
            if (!leftover.empty() && fd_ != iroh::io::kInvalidSocketFd) {
              FeedWsBytes(std::span<const uint8_t>(
                  reinterpret_cast<const uint8_t*>(leftover.data()),
                  leftover.size()));
            }
          }
        } else {
          FeedWsBytes(std::span<const uint8_t>(buf, static_cast<size_t>(n)));
        }
      } else if (n == 0) {
        NotifyClosed(1006);
      }
    }
  }

  void FeedWsBytes(std::span<const uint8_t> data) {
    std::vector<iroh::io::WsDecodedMessage> msgs;
    if (!decoder_.feed(data, &msgs)) {
      NotifyClosed(1002);
      return;
    }
    for (const auto& m : msgs) {
      if (m.opcode == iroh::io::WsOpcode::kText) {
        if (cb_.on_text) {
          cb_.on_text(std::string_view(
              reinterpret_cast<const char*>(m.payload.data()),
              m.payload.size()));
        }
      } else if (m.opcode == iroh::io::WsOpcode::kClose) {
        NotifyClosed(m.close_code);
        return;
      }
    }
  }

  void FlushWrites() {
    if (fd_ == iroh::io::kInvalidSocketFd) return;
    while (!tx_buf_.empty()) {
#ifdef _WIN32
      const int s = ::send(static_cast<SOCKET>(fd_),
                           reinterpret_cast<const char*>(tx_buf_.data()),
                           static_cast<int>(tx_buf_.size()), 0);
#else
      const ssize_t s = ::send(fd_, tx_buf_.data(), tx_buf_.size(), 0);
#endif
      if (s > 0) {
        tx_buf_.erase(tx_buf_.begin(),
                      tx_buf_.begin() + static_cast<std::ptrdiff_t>(s));
      } else {
        break;
      }
    }
    if (fd_ != iroh::io::kInvalidSocketFd) {
      uint32_t ev = iroh::io::kPollRead;
      if (!tx_buf_.empty()) ev |= iroh::io::kPollWrite;
      loop_.update_socket(fd_, ev);
    }
  }

  void NotifyClosed(uint16_t code) {
    CloseRaw();
    if (!closed_notified_) {
      closed_notified_ = true;
      if (cb_.on_close) cb_.on_close(code);
    }
  }

  iroh::io::NativeEventLoop& loop_;
  Callbacks cb_;
  iroh::io::SocketFd fd_ = iroh::io::kInvalidSocketFd;
  bool upgraded_ = false;
  bool closed_notified_ = false;
  std::string http_buf_;
  std::vector<uint8_t> tx_buf_;
  iroh::io::WsFrameDecoder decoder_;
};

// Synchronous blocking loopback TCP helper for low-level RFC 6455 adversarial
// upgrade & framing tests.
std::string SendRawHttpLoopback(uint16_t port, std::string_view payload) {
#ifdef _WIN32
  SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return {};
#else
  int s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s < 0) return {};
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(port);
  if (::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) !=
      0) {
#ifdef _WIN32
    ::closesocket(s);
#else
    ::close(s);
#endif
    return {};
  }
#ifdef _WIN32
  (void)::send(s, payload.data(), static_cast<int>(payload.size()), 0);
#else
  (void)::send(s, payload.data(), payload.size(), 0);
#endif
  std::string out;
  char buf[2048];
  for (int i = 0; i < 20; ++i) {
#ifdef _WIN32
    const int n = ::recv(s, buf, sizeof(buf), 0);
#else
    const ssize_t n = ::recv(s, buf, sizeof(buf), 0);
#endif
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
    if (out.find("\r\n\r\n") != std::string::npos) break;
  }
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
  return out;
}

// ============================================================================
// Test 1: Token Codecs, Relay Validation, Clocks & Sanitization
// ============================================================================
void TestTokenCodecsAndValidators() {
  std::cout << "[TEST] TestTokenCodecsAndValidators...\n";
  std::string err;

  // Constant-time comparison
  CHECK(ConstantTimeEquals("0123456789abcdef0123456789abcdef",
                           "0123456789abcdef0123456789abcdef"));
  CHECK(!ConstantTimeEquals("0123456789abcdef0123456789abcdef",
                            "0123456789abcdef0123456789abcdee"));
  CHECK(!ConstantTimeEquals("", ""));
  CHECK(!ConstantTimeEquals("abcd", "abcdef"));

  // Display name & chat BiDi stripping
  const std::string dirty_name =
      std::string("  Alice\xE2\x80\xAE\r\n  Bot  ");  // U+202E RLO
  CHECK_EQ(SanitizeDisplayName(dirty_name, "Fallback"), "Alice Bot");
  CHECK_EQ(SanitizeDisplayName("\r\n\t", "Fallback"), "Fallback");

  // bplocal1_ round-trip
  LocalBridgeToken ltok;
  ltok.game_id = "chess";
  ltok.port = 45678;
  ltok.token_hex = GenerateRandomHex(16);
  CHECK_EQ(ltok.token_hex.size(), 32U);
  auto enc_local = EncodeLocalBridgeToken(ltok, err);
  CHECK(enc_local.has_value());
  CHECK(enc_local->rfind("bplocal1_", 0) == 0);

  auto dec_local = DecodeLocalBridgeToken(*enc_local, err);
  CHECK(dec_local.has_value());
  CHECK_EQ(dec_local->game_id, "chess");
  CHECK_EQ(dec_local->port, 45678);
  CHECK_EQ(dec_local->token_hex, ltok.token_hex);

  // Reject invalid port (< 1024) & non-32-hex secret
  LocalBridgeToken bad_port = ltok;
  bad_port.port = 80;
  CHECK(!EncodeLocalBridgeToken(bad_port, err).has_value());
  LocalBridgeToken bad_hex = ltok;
  bad_hex.token_hex = "abcd";
  CHECK(!EncodeLocalBridgeToken(bad_hex, err).has_value());

  // ws://127.0.0.1:<port>#token=<hex>
  const std::string ws_url = FormatLocalBridgeWsUrl(49123, ltok.token_hex);
  CHECK_EQ(ws_url, "ws://127.0.0.1:49123#token=" + ltok.token_hex);
  auto parsed_ws = ParseLocalBridgeWsUrl(ws_url, "go9", err);
  CHECK(parsed_ws.has_value());
  CHECK_EQ(parsed_ws->port, 49123);
  CHECK_EQ(parsed_ws->game_id, "go9");
  CHECK_EQ(parsed_ws->token_hex, ltok.token_hex);
  CHECK(!ParseLocalBridgeWsUrl("ws://localhost:49123#token=" + ltok.token_hex,
                               "go9", err)
             .has_value());
  CHECK(!ParseLocalBridgeWsUrl("ws://192.168.1.2:49123#token=" + ltok.token_hex,
                               "go9", err)
             .has_value());
  CHECK(!ParseLocalBridgeWsUrl("ws://127.0.0.1:80#token=" + ltok.token_hex,
                               "go9", err)
             .has_value());

  // Relay URL validation (SSRF & privacy rules)
  ValidatedRelayInfo rinfo;
  CHECK(ValidateRelayUrl("https://use1-1.relay.n0.iroh.link/", rinfo, err));
  CHECK(rinfo.is_official_n0);
  CHECK(!rinfo.is_staging_n0);
  CHECK(ValidateRelayUrl("wss://relay.example.org/iroh", rinfo, err));
  CHECK(!rinfo.is_official_n0);
  CHECK_EQ(rinfo.canonical_https_url, "https://relay.example.org/iroh/");
  CHECK(!ValidateRelayUrl("http://use1-1.relay.n0.iroh.link/", rinfo, err));
  CHECK(!ValidateRelayUrl("https://127.0.0.1/", rinfo, err));
  CHECK(!ValidateRelayUrl("https://192.168.1.1/", rinfo, err));
  CHECK(!ValidateRelayUrl("https://localhost/", rinfo, err));
  CHECK(!ValidateRelayUrl("https://user:pass@relay.example.org/", rinfo, err));
  CHECK(!ValidateRelayUrl("https://relay.example.org/?foo=1", rinfo, err));
  CHECK(!ValidateRelayUrl("https://relay.example.org/%2e%2e/", rinfo, err));

  // bpbot1_ round-trip
  const auto ep_id = iroh::base::SecretKey::generate().public_key().to_string();
  IrohBridgeToken itok;
  itok.game_id = "hex11";
  itok.endpoint_id_hex = ep_id;
  itok.relay_url = "https://euc1-1.relay.n0.iroh.link/";
  itok.enable_pkarr = true;
  itok.token_hex = GenerateRandomHex(16);
  auto enc_iroh = EncodeIrohBridgeToken(itok, err);
  CHECK(enc_iroh.has_value());
  CHECK(enc_iroh->rfind("bpbot1_", 0) == 0);
  auto dec_iroh = DecodeIrohBridgeToken(*enc_iroh, err);
  CHECK(dec_iroh.has_value());
  CHECK_EQ(dec_iroh->game_id, "hex11");
  CHECK_EQ(dec_iroh->endpoint_id_hex, ep_id);
  CHECK(dec_iroh->is_official_n0);
  CHECK(dec_iroh->enable_pkarr);
  CHECK_EQ(dec_iroh->token_hex, itok.token_hex);

  // Non-n0 relay in bpbot1_ forces pk=0
  itok.relay_url = "https://custom-relay.example.com/";
  itok.enable_pkarr = true;
  auto enc_custom_iroh = EncodeIrohBridgeToken(itok, err);
  CHECK(enc_custom_iroh.has_value());
  auto dec_custom_iroh = DecodeIrohBridgeToken(*enc_custom_iroh, err);
  CHECK(dec_custom_iroh.has_value());
  CHECK(!dec_custom_iroh->is_official_n0);
  CHECK(!dec_custom_iroh->enable_pkarr);

  // bp1_ invite ticket round-trip & #join= extraction
  MatchInviteTicket mspec;
  mspec.game_id = "go19";
  mspec.endpoint_id_hex = ep_id;
  mspec.relay_url = "https://aps1-1.relay.n0.iroh.link/";
  mspec.enable_pkarr = true;
  mspec.host_name = "KataGo Host";
  mspec.policy = "fair";
  mspec.allow_spectators = true;
  mspec.max_spectators = 24;
  mspec.allow_ai_seats = false;
  mspec.clock_cfg = ClockConfig{180000, 2000};
  mspec.go_rules = "japanese";

  auto enc_bp1 = EncodeMatchTicket(mspec, err);
  CHECK(enc_bp1.has_value());
  CHECK(enc_bp1->rfind("bp1_", 0) == 0);

  auto dec_bp1 = DecodeMatchTicket(
      "https://example.org/go19.html#join=" + *enc_bp1 + "&extra=1", err);
  CHECK(dec_bp1.has_value());
  CHECK_EQ(dec_bp1->game_id, "go19");
  CHECK_EQ(dec_bp1->rows, 19);
  CHECK_EQ(dec_bp1->cols, 19);
  CHECK_EQ(dec_bp1->endpoint_id_hex, ep_id);
  CHECK(dec_bp1->enable_pkarr);
  CHECK_EQ(dec_bp1->max_spectators, 24);
  CHECK(!dec_bp1->allow_ai_seats);
  CHECK_EQ(dec_bp1->clock_cfg.base_ms, 180000);
  CHECK_EQ(dec_bp1->clock_cfg.inc_ms, 2000);
  CHECK_EQ(dec_bp1->go_rules, "japanese");

  // Reject query-string invite ticket leak
  CHECK(!DecodeMatchTicket("https://example.org/go19.html?join=" + *enc_bp1,
                           err)
             .has_value());

  // Clock spec parser
  auto clk = ParseClockSpecString("3+2", err);
  CHECK(clk.has_value());
  CHECK_EQ(clk->base_ms, 180000);
  CHECK_EQ(clk->inc_ms, 2000);
  auto untimed = ParseClockSpecString("untimed", err);
  CHECK(untimed.has_value());
  CHECK_EQ(untimed->base_ms, 0);
  CHECK(!ParseClockSpecString("0+5", err).has_value());

  // Loopback Host header validation
  CHECK(LoopbackWsServer::IsLoopbackHostHeader("127.0.0.1"));
  CHECK(LoopbackWsServer::IsLoopbackHostHeader("127.0.0.1:45678"));
  CHECK(LoopbackWsServer::IsLoopbackHostHeader("localhost:45678"));
  CHECK(LoopbackWsServer::IsLoopbackHostHeader("LOCALHOST"));
  CHECK(!LoopbackWsServer::IsLoopbackHostHeader("evil.com"));
  CHECK(!LoopbackWsServer::IsLoopbackHostHeader("127.0.0.1.evil.com:45678"));
  CHECK(!LoopbackWsServer::IsLoopbackHostHeader("192.168.1.5:45678"));
  CHECK(!LoopbackWsServer::IsLoopbackHostHeader("127.0.0.1:99999"));
}

// ============================================================================
// Test 2: TurnClockAuthority & FairPlayChatStore Parity
// ============================================================================
void TestTurnClocksAndFairPlayChat() {
  std::cout << "[TEST] TestTurnClocksAndFairPlayChat...\n";
  int64_t fake_now_ms = 100000;
  TurnClockAuthority clk(
      ClockConfig{60000, 2000},
      ClockSource{[&]() { return fake_now_ms; }, [&]() { return fake_now_ms; }});

  // Ply 0 opening move: 0 deduction, 0 increment, starts clock for Seat 2.
  fake_now_ms += 5000;
  auto r0 = clk.ApplyMove(0, 1, 2, {});
  CHECK(!r0.flagged);
  CHECK(clk.running());
  CHECK_EQ(clk.GetLiveRemainingMs(1), 60000);
  CHECK_EQ(clk.GetLiveRemainingMs(2), 60000);

  // Ply 1: Seat 2 thinks 4,000 ms -> 60000 - 4000 + 2000 = 58000 ms.
  fake_now_ms += 4000;
  auto r1 = clk.ApplyMove(1, 2, 1, {});
  CHECK(!r1.flagged);
  CHECK_EQ(clk.GetLiveRemainingMs(2), 58000);

  // Othello autoPass (-1): 0 deduction, 0 Fischer increment!
  fake_now_ms += 380;
  TurnClockAuthority::MoveClockOpts ap_opts;
  ap_opts.is_auto_pass = true;
  auto r2 = clk.ApplyMove(2, 1, 2, ap_opts);
  CHECK(!r2.flagged);
  CHECK_EQ(clk.GetLiveRemainingMs(1), 60000);

  // Anti-increment-farming takeback back to ply 1 removes Seat 2's +2000ms inc!
  clk.RestoreOnTakeback(/*current_ply=*/3, /*target_ply=*/1,
                        /*target_turn_seat=*/2);
  CHECK(clk.GetLiveRemainingMs(2) <= 56000);

  // Flag strictly BEFORE adding Fischer increment!
  fake_now_ms += 56000;
  auto r_flag = clk.ApplyMove(1, 2, 1, {});
  CHECK(r_flag.flagged);
  CHECK(clk.ended());
  CHECK_EQ(clk.GetLiveRemainingMs(2), 0);

  // Fair Play Chat isolation
  FairPlayChatStore chat("fair", [&]() { return fake_now_ms; });
  auto s_res = chat.AcceptIncomingChat(
      {"spec:1", "spectator", 0, "Watcher"}, "match", "Secret engine eval +3.2",
      /*match_id=*/1, /*match_ended=*/false);
  CHECK(s_res.ok);
  CHECK(!s_res.forward_to_players);
  CHECK(s_res.forward_to_spectators);
  CHECK_EQ(JsonGetString(s_res.entry, "channel", ""), "spectator");

  auto p_snap = chat.BuildSnapshotForRole("player", /*match_ended=*/false);
  CHECK(p_snap.spectator_chat.empty());
  auto unlock = chat.BuildUnlockPayload(1);
  CHECK_EQ(unlock.size(), 1U);

  // Rate limit: 5 messages per 10s allowed, 6th rejected
  for (int i = 0; i < 5; ++i) {
    auto ok_msg = chat.AcceptIncomingChat({"p1", "player", 1, "Alice"}, "match",
                                          "hi", 1, false);
    CHECK(ok_msg.ok);
  }
  auto rate_rej = chat.AcceptIncomingChat({"p1", "player", 1, "Alice"}, "match",
                                          "flood", 1, false);
  CHECK(!rate_rej.ok);
  CHECK_EQ(rate_rej.error_code, "CHAT_RATE_LIMIT");

  // Unlock Game 1 spectator chat at MATCH_END, then ResetForRematch():
  // Game 1 match & revealed spectator chat MUST persist into live Game 2, while
  // NEW Game 2 live spectator chat stays hidden until Game 2 ends!
  auto unlocked_g1 = chat.RevealPendingSpectatorChat(1);
  CHECK_EQ(unlocked_g1.size(), 1U);
  CHECK(JsonGetBool(unlocked_g1[0], "revealed", false));

  fake_now_ms += 11000;
  chat.ResetForRematch();
  auto g2_live_snap_before =
      chat.BuildSnapshotForRole("player", /*match_ended=*/false,
                                /*both_seats_are_bots=*/false);
  CHECK_EQ(g2_live_snap_before.match_chat.size(), 5U);
  CHECK_EQ(g2_live_snap_before.spectator_chat.size(), 1U);
  CHECK_EQ(JsonGetString(g2_live_snap_before.spectator_chat[0], "text", ""),
           "Secret engine eval +3.2");

  auto s2_res = chat.AcceptIncomingChat(
      {"spec:1", "spectator", 0, "Watcher"}, "spectator",
      "Game 2 hidden eval -1.8", /*match_id=*/2, /*match_ended=*/false,
      /*both_seats_are_bots=*/false);
  CHECK(s2_res.ok);
  CHECK(!s2_res.forward_to_players);
  CHECK(s2_res.forward_to_spectators);
  CHECK(!JsonGetBool(s2_res.entry, "revealed", true));

  auto g2_live_player_snap =
      chat.BuildSnapshotForRole("player", /*match_ended=*/false,
                                /*both_seats_are_bots=*/false);
  CHECK_EQ(g2_live_player_snap.spectator_chat.size(), 1U);
  CHECK_EQ(JsonGetString(g2_live_player_snap.spectator_chat[0], "text", ""),
           "Secret engine eval +3.2");

  auto g2_live_spec_snap =
      chat.BuildSnapshotForRole("spectator", /*match_ended=*/false,
                                /*both_seats_are_bots=*/false);
  CHECK_EQ(g2_live_spec_snap.spectator_chat.size(), 2U);

  auto unlocked_g2 = chat.RevealPendingSpectatorChat(2);
  CHECK_EQ(unlocked_g2.size(), 1U);
  CHECK_EQ(JsonGetString(unlocked_g2[0], "text", ""),
           "Game 2 hidden eval -1.8");
  CHECK_EQ(chat.BuildSnapshotForRole("player", /*match_ended=*/true).spectator_chat.size(),
           2U);

  // Bot-vs-Bot Fair Play rule: lobby spectator chat unlocks on bot-guest join,
  // and live spectator chat forwards immediately to both bot players!
  FairPlayChatStore bot_chat("fair", [&]() { return fake_now_ms; });
  auto lobby_spec = bot_chat.AcceptIncomingChat(
      {"spec:1", "spectator", 0, "Kibitzer"}, "spectator",
      "Waiting for second bot...", /*match_id=*/1, /*match_ended=*/false,
      /*both_seats_are_bots=*/false);
  CHECK(lobby_spec.ok);
  CHECK(!lobby_spec.forward_to_players);
  CHECK(!JsonGetBool(lobby_spec.entry, "revealed", true));

  auto joined_unlock = bot_chat.RevealPendingSpectatorChat(1);
  CHECK_EQ(joined_unlock.size(), 1U);

  auto live_bot_spec = bot_chat.AcceptIncomingChat(
      {"spec:1", "spectator", 0, "Kibitzer"}, "match",
      "Both bots playing live!", /*match_id=*/1, /*match_ended=*/false,
      /*both_seats_are_bots=*/true);
  CHECK(live_bot_spec.ok);
  CHECK(live_bot_spec.forward_to_players);
  CHECK(live_bot_spec.forward_to_spectators);
  CHECK(JsonGetBool(live_bot_spec.entry, "revealed", false));
  CHECK_EQ(bot_chat
               .BuildSnapshotForRole("player", /*match_ended=*/false,
                                     /*both_seats_are_bots=*/true)
               .spectator_chat.size(),
           2U);
  CHECK(bot_chat.RevealPendingSpectatorChat(1).empty());

  // LoadPersisted restores revealed flags and advances next_msg_id_ past max ID
  FairPlayChatStore restored_chat("fair", [&]() { return fake_now_ms; });
  restored_chat.LoadPersisted(
      nlohmann::json::array({
          {{"id", 42},
           {"matchId", 1},
           {"channel", "match"},
           {"role", "player"},
           {"seat", 1},
           {"name", "Host"},
           {"text", "Persisted hello"},
           {"revealed", true}},
      }),
      nlohmann::json::array({
          {{"id", 10},
           {"matchId", 1},
           {"channel", "spectator"},
           {"role", "spectator"},
           {"seat", 0},
           {"name", "Spec"},
           {"text", "Old revealed"},
           {"revealed", true}},
          {{"id", 55},
           {"matchId", 2},
           {"channel", "spectator"},
           {"role", "spectator"},
           {"seat", 0},
           {"name", "Spec"},
           {"text", "Current unrevealed"},
           {"revealed", false}},
      }));
  auto restored_p_snap = restored_chat.BuildSnapshotForRole(
      "player", /*match_ended=*/false, /*both_seats_are_bots=*/false);
  CHECK_EQ(restored_p_snap.match_chat.size(), 1U);
  CHECK_EQ(restored_p_snap.spectator_chat.size(), 1U);
  CHECK_EQ(JsonGetInt(restored_p_snap.spectator_chat[0], "id", 0), 10);
  auto post_reload_msg = restored_chat.AcceptIncomingChat(
      {"p1", "player", 1, "Host"}, "match", "After reload", 2, false, false);
  CHECK(post_reload_msg.ok);
  CHECK_EQ(JsonGetUint64(post_reload_msg.entry, "id", 0), 56ULL);
}

// ============================================================================
// Test 3: CrossThreadWakeQueue & Non-Blocking EngineWorker Cancellation
// ============================================================================
void TestCrossThreadWakeAndWorkerNonBlocking(
    const std::vector<std::string>& py_prefix) {
  std::cout << "[TEST] TestCrossThreadWakeAndWorkerNonBlocking...\n";
  iroh::io::NativeEventLoop loop;
  CrossThreadWakeQueue wake;
  std::string err;
  CHECK(wake.Attach(loop, &err));

  std::atomic<int> wake_count{0};
  std::thread bg([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    wake.Post([&]() { wake_count.fetch_add(1); });
    wake.Post([&]() { wake_count.fetch_add(1); });
  });
  CHECK(RunLoopUntil(loop, [&]() { return wake_count.load() == 2; }, 3000));
  bg.join();
  wake.Detach();

  // EngineWorker with 400ms delayed bot MUST NOT block NativeEventLoop timers,
  // and CancelActiveThink() must abort cleanly!
  EngineConfig cfg;
  cfg.protocol = EngineProtocol::kNdjson;
  cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py",
                              {"--delay-ms", "400"});
  cfg.game_id = "connect4";
  cfg.rows = 6;
  cfg.cols = 7;
  cfg.side = 1;

  EngineWorker worker;
  CHECK(worker.Start(loop, cfg, err));

  int timer_ticks = 0;
  std::function<void()> arm_tick;
  arm_tick = [&]() {
    loop.schedule_after(20, [&]() {
      ++timer_ticks;
      if (timer_ticks < 20) arm_tick();
    });
  };
  arm_tick();

  auto rules = CreateGameRules("connect4");
  ThinkRequest req;
  req.req_id = 1;
  req.game_id = "connect4";
  req.rows = 6;
  req.cols = 7;
  req.legal_moves = rules->LegalMoves();
  req.state = rules->ExportWorkerState();

  bool got_result = false;
  ThinkResult out_res;
  worker.SubmitThink(req, [&](ThinkResult r) {
    got_result = true;
    out_res = std::move(r);
  });
  CHECK(RunLoopUntil(loop, [&]() { return got_result; }, 5000));
  CHECK(out_res.ok);
  // While Think slept 400ms on the worker thread, the event loop ran >= 5 ticks!
  CHECK(timer_ticks >= 5);

  // Now submit another 400ms think and cancel it after 50ms: callback must be
  // suppressed and a subsequent think must succeed!
  bool cancelled_cb_fired = false;
  req.req_id = 2;
  worker.SubmitThink(req, [&](ThinkResult) { cancelled_cb_fired = true; });
  RunLoopFor(loop, 50);
  worker.CancelActiveThink();
  RunLoopFor(loop, 60);
  CHECK(!cancelled_cb_fired);

  worker.Stop();
}

// ============================================================================
// Test 4: LoopbackWsServer Security & Mode 1A LocalWsPairedRunner End-to-End
// ============================================================================
void TestLocalWebSocketPairingAndStrictFailures(
    const std::vector<std::string>& py_prefix) {
  std::cout << "[TEST] TestLocalWebSocketPairingAndStrictFailures...\n";
  iroh::io::NativeEventLoop loop;
  std::string err;

  // Start Chess UCI engine via LocalWsPairedRunner on an OS ephemeral port.
  EngineConfig uci_cfg;
  uci_cfg.protocol = EngineProtocol::kUci;
  uci_cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_uci_bot.py");
  uci_cfg.game_id = "chess";
  uci_cfg.rows = 8;
  uci_cfg.cols = 8;
  uci_cfg.side = 1;

  EngineWorker uci_worker;
  CHECK(uci_worker.Start(loop, uci_cfg, err));
  CHECK_EQ(uci_worker.engine_name(), "MockUCI");

  LocalWsPairedRunner::Options ws_opts;
  ws_opts.game_id = "chess";
  ws_opts.port = 0;  // OS ephemeral port
  ws_opts.print_pairing_info = false;
  ws_opts.auth_timeout_ms = 600;

  LocalWsPairedRunner runner(loop, uci_worker, ws_opts);
  CHECK(runner.Start(err));
  const uint16_t port = runner.bound_port();
  CHECK(port >= 1024);
  CHECK(!runner.bplocal_token().empty());
  auto decoded_tok = DecodeLocalBridgeToken(runner.bplocal_token(), err);
  CHECK(decoded_tok.has_value());
  CHECK_EQ(decoded_tok->port, port);

  // 4A. DNS-rebinding attack check: non-loopback Host header MUST return 403!
  std::string bad_host_resp;
  std::thread raw_http_thread([&]() {
    bad_host_resp = SendRawHttpLoopback(
        port,
        "GET / HTTP/1.1\r\n"
        "Host: evil.attacker.example\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n");
  });
  for (int i = 0; i < 30 && bad_host_resp.empty(); ++i) {
    loop.poll_once(15);
  }
  raw_http_thread.join();
  CHECK(bad_host_resp.find("403 Forbidden") != std::string::npos);

  // 4B. RFC 6455 §5.1 check: unmasked client frame MUST be rejected with 1002!
  {
    bool unmasked_closed = false;
    uint16_t unmasked_code = 0;
    TestLoopbackWsTextClient unmasked_client(
        loop,
        TestLoopbackWsTextClient::Callbacks{
            [&]() {
              const std::string body = "{\"type\":\"BRIDGE_PING\"}";
              const auto unmasked_frame = LoopbackWsServer::EncodeServerFrame(
                  static_cast<uint8_t>(iroh::io::WsOpcode::kText),
                  std::span<const uint8_t>(
                      reinterpret_cast<const uint8_t*>(body.data()),
                      body.size()));
              unmasked_client.QueueRaw(unmasked_frame);
            },
            nullptr,
            [&](uint16_t code) {
              unmasked_closed = true;
              unmasked_code = code;
            },
        });
    CHECK(unmasked_client.Connect(port));
    CHECK(RunLoopUntil(loop, [&]() { return unmasked_closed; }, 3000));
    CHECK_EQ(unmasked_code, 1002);
  }

  // 4C. Wrong BRIDGE_AUTH token MUST close immediately without BRIDGE_READY!
  bool wrong_closed = false;
  bool wrong_got_ready = false;
  TestLoopbackWsTextClient wrong_conn(
      loop,
      TestLoopbackWsTextClient::Callbacks{
          [&]() {
            nlohmann::json bad_auth = {
                {"type", "BRIDGE_AUTH"},
                {"proto", 1},
                {"token", std::string(32, '0')},
                {"gameId", "chess"},
                {"R", 8},
                {"C", 8},
                {"role", "host"},
                {"side", 1},
            };
            wrong_conn.SendText(bad_auth.dump());
          },
          [&](std::string_view txt) {
            if (txt.find("BRIDGE_READY") != std::string_view::npos) {
              wrong_got_ready = true;
            }
          },
          [&](uint16_t) { wrong_closed = true; },
      });
  CHECK(wrong_conn.Connect(port));
  CHECK(RunLoopUntil(loop, [&]() { return wrong_closed; }, 3000));
  CHECK(!wrong_got_ready);
  CHECK(!runner.has_authenticated_client());

  // 4D. Valid BRIDGE_AUTH -> BRIDGE_READY -> BRIDGE_PING/PONG -> BRIDGE_THINK
  // (Chess UCI e2e4) -> Disconnect & Reconnect with same token -> g1f3!
  std::vector<nlohmann::json> rx_msgs;
  bool c1_closed = false;
  TestLoopbackWsTextClient c1(
      loop,
      TestLoopbackWsTextClient::Callbacks{
          [&]() {
            nlohmann::json auth = {
                {"type", "BRIDGE_AUTH"},
                {"proto", 1},
                {"token", runner.token_hex()},
                {"gameId", "chess"},
                {"R", 8},
                {"C", 8},
                {"role", "host"},
                {"side", 1},
                {"strict", true},
            };
            c1.SendText(auth.dump());
          },
          [&](std::string_view txt) {
            auto j = nlohmann::json::parse(txt, nullptr, false);
            if (!j.is_discarded()) rx_msgs.push_back(std::move(j));
          },
          [&](uint16_t) { c1_closed = true; },
      });
  CHECK(c1.Connect(port));

  CHECK(RunLoopUntil(loop, [&]() { return !rx_msgs.empty(); }, 4000));
  CHECK_EQ(JsonGetString(rx_msgs[0], "type", ""), "BRIDGE_READY");
  CHECK_EQ(JsonGetString(rx_msgs[0], "engineName", ""), "MockUCI");
  CHECK_EQ(JsonGetString(rx_msgs[0], "protocol", ""), "uci");
  CHECK_EQ(JsonGetString(rx_msgs[0], "gameId", ""), "chess");
  rx_msgs.clear();

  // Send BRIDGE_INIT + BRIDGE_PING + BRIDGE_THINK (ply 0)
  auto chess_rules = CreateGameRules("chess");
  c1.SendText(nlohmann::json({
                                 {"type", "BRIDGE_INIT"},
                                 {"proto", 1},
                                 {"gameId", "chess"},
                                 {"side", 1},
                                 {"matchId", 1},
                             })
                  .dump());
  c1.SendText(nlohmann::json({{"type", "BRIDGE_PING"}, {"ts", 12345}}).dump());
  c1.SendText(nlohmann::json({
                                 {"type", "BRIDGE_THINK"},
                                 {"reqId", 101},
                                 {"matchId", 1},
                                 {"stateEpoch", 0},
                                 {"ply", 0},
                                 {"turn", 1},
                                 {"moveHistory", nlohmann::json::array()},
                                 {"legalMoves", chess_rules->LegalMoves()},
                                 {"stateHash",
                                  chess_rules->Status().state_hash_hex},
                                 {"clockMs", 180000},
                                 {"opponentClockMs", 180000},
                                 {"incMs", 2000},
                             })
                  .dump());

  CHECK(RunLoopUntil(loop, [&]() { return rx_msgs.size() >= 2; }, 5000));
  bool saw_pong = false;
  int32_t first_move_id = -1;
  for (const auto& m : rx_msgs) {
    if (JsonGetString(m, "type", "") == "BRIDGE_PONG") {
      saw_pong = true;
      CHECK_EQ(JsonGetInt(m, "ts", 0), 12345);
    } else if (JsonGetString(m, "type", "") == "BRIDGE_MOVE") {
      CHECK_EQ(JsonGetInt(m, "reqId", 0), 101);
      first_move_id = JsonGetInt(m, "moveId", -1);
    }
  }
  CHECK(saw_pong);
  CHECK(chess_rules->IsLegalMove(first_move_id));
  auto uci_str = ChessMoveIdToUci(first_move_id);
  CHECK(uci_str.has_value());
  CHECK_EQ(*uci_str, "e2e4");
  CHECK(chess_rules->ApplyMove(first_move_id));

  // Black plays e7e5
  auto e7e5 = UciToChessMoveId("e7e5", chess_rules->LegalMoves());
  CHECK(e7e5.has_value());
  CHECK(chess_rules->ApplyMove(*e7e5));

  // Disconnect c1 and reconnect c2 with the SAME token!
  c1.Close(1000, "tab_reload");
  RunLoopFor(loop, 40);
  (void)c1_closed;
  rx_msgs.clear();

  TestLoopbackWsTextClient c2(
      loop,
      TestLoopbackWsTextClient::Callbacks{
          [&]() {
            c2.SendText(nlohmann::json({
                                           {"type", "BRIDGE_AUTH"},
                                           {"proto", 1},
                                           {"token", runner.token_hex()},
                                           {"gameId", "chess"},
                                           {"R", 8},
                                           {"C", 8},
                                           {"role", "host"},
                                           {"side", 1},
                                       })
                            .dump());
          },
          [&](std::string_view txt) {
            auto j = nlohmann::json::parse(txt, nullptr, false);
            if (!j.is_discarded()) rx_msgs.push_back(std::move(j));
          },
          nullptr,
      });
  CHECK(c2.Connect(port));
  CHECK(RunLoopUntil(loop, [&]() { return !rx_msgs.empty(); }, 4000));
  CHECK_EQ(JsonGetString(rx_msgs[0], "type", ""), "BRIDGE_READY");
  rx_msgs.clear();

  // Replay BRIDGE_THINK at ply 2 after reconnect -> MockUCI plays g1f3!
  c2.SendText(
      nlohmann::json({
                         {"type", "BRIDGE_THINK"},
                         {"reqId", 102},
                         {"matchId", 1},
                         {"ply", 2},
                         {"turn", 1},
                         {"moveHistory", {first_move_id, *e7e5}},
                         {"legalMoves", chess_rules->LegalMoves()},
                     })
          .dump());
  CHECK(RunLoopUntil(loop, [&]() { return !rx_msgs.empty(); }, 5000));
  CHECK_EQ(JsonGetString(rx_msgs[0], "type", ""), "BRIDGE_MOVE");
  CHECK_EQ(JsonGetInt(rx_msgs[0], "reqId", 0), 102);
  const int32_t second_mv = JsonGetInt(rx_msgs[0], "moveId", -1);
  CHECK(chess_rules->IsLegalMove(second_mv));
  CHECK_EQ(*ChessMoveIdToUci(second_mv), "g1f3");

  c2.Close(1000, "done");
  runner.Stop();
  uci_worker.Stop();

  // 4E. Strict Failure Policy over WS: --illegal, --crash, and --resign
  auto run_single_ws_case = [&](const std::vector<std::string>& bot_flags,
                                nlohmann::json& out_reply) {
    EngineConfig cfg;
    cfg.protocol = EngineProtocol::kNdjson;
    cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py", bot_flags);
    cfg.game_id = "connect4";
    cfg.rows = 6;
    cfg.cols = 7;

    EngineWorker w;
    CHECK(w.Start(loop, cfg, err));
    LocalWsPairedRunner::Options o;
    o.game_id = "connect4";
    o.port = 0;
    o.print_pairing_info = false;
    LocalWsPairedRunner r(loop, w, o);
    CHECK(r.Start(err));

    bool got_reply = false;
    bool ready = false;
    auto c4_rules = CreateGameRules("connect4");
    TestLoopbackWsTextClient conn(
        loop,
        TestLoopbackWsTextClient::Callbacks{
            [&]() {
              conn.SendText(nlohmann::json({
                                               {"type", "BRIDGE_AUTH"},
                                               {"proto", 1},
                                               {"token", r.token_hex()},
                                               {"gameId", "connect4"},
                                               {"R", 6},
                                               {"C", 7},
                                               {"side", 1},
                                           })
                                .dump());
            },
            [&](std::string_view txt) {
              auto j = nlohmann::json::parse(txt, nullptr, false);
              if (j.is_discarded()) return;
              if (!ready && JsonGetString(j, "type", "") == "BRIDGE_READY") {
                ready = true;
                conn.SendText(
                    nlohmann::json({
                                       {"type", "BRIDGE_THINK"},
                                       {"reqId", 77},
                                       {"matchId", 1},
                                       {"ply", 0},
                                       {"turn", 1},
                                       {"moveHistory", nlohmann::json::array()},
                                       {"legalMoves", c4_rules->LegalMoves()},
                                   })
                        .dump());
              } else {
                out_reply = std::move(j);
                got_reply = true;
              }
            },
            nullptr,
        });
    CHECK(conn.Connect(r.bound_port()));
    CHECK(RunLoopUntil(loop, [&]() { return got_reply; }, 5000));
    conn.Close(1000, "done");
    r.Stop();
    w.Stop();
  };

  nlohmann::json illegal_reply;
  run_single_ws_case({"--illegal"}, illegal_reply);
  CHECK_EQ(JsonGetString(illegal_reply, "type", ""), "BRIDGE_ERROR");
  CHECK_EQ(JsonGetInt(illegal_reply, "reqId", 0), 77);
  CHECK_EQ(JsonGetString(illegal_reply, "code", ""), "ILLEGAL_MOVE");

  nlohmann::json crash_reply;
  run_single_ws_case({"--crash"}, crash_reply);
  CHECK_EQ(JsonGetString(crash_reply, "type", ""), "BRIDGE_ERROR");
  CHECK_EQ(JsonGetInt(crash_reply, "reqId", 0), 77);
  CHECK_EQ(JsonGetString(crash_reply, "code", ""), "ENGINE_CRASHED");

  nlohmann::json resign_reply;
  run_single_ws_case({"--resign"}, resign_reply);
  CHECK_EQ(JsonGetString(resign_reply, "type", ""), "BRIDGE_RESIGN");
  CHECK_EQ(JsonGetInt(resign_reply, "matchId", 0), 1);
}

// ============================================================================
// Test 5: Mode 1B Encrypted iroh QUIC Pairing + Auto-Reconnect (Hex Pie Swap)
// ============================================================================
void TestIrohQuicPairingAndReconnect(
    const std::vector<std::string>& py_prefix) {
  std::cout << "[TEST] TestIrohQuicPairingAndReconnect...\n";
  iroh::io::NativeEventLoop loop;
  iroh::io::NativeHttpClient http(&loop);
  iroh::io::NativeWebSocketClient ws(&loop);
  auto test_net = std::make_shared<iroh::net::TestNetwork>();
  std::string err;

  // Bind a mock Browser iroh endpoint accepting `/boardpack/match/1`.
  const auto browser_sk = iroh::base::SecretKey::generate();
  auto browser_tr = test_net->create_transport(browser_sk.public_key());
  CHECK(browser_tr.is_ok());

  std::vector<std::vector<uint8_t>> alpns = {
      std::vector<uint8_t>(kMatchAlpn.begin(), kMatchAlpn.end()),
  };
  auto browser_ep_res =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .secret_key(browser_sk)
          .alpns(std::move(alpns))
          .relay_mode(iroh::endpoint::RelayMode::disabled())
          .net_report_config(iroh::net::net_report::NetReportConfig::minimal())
          .add_custom_transport(browser_tr.value())
          .address_lookup(test_net->address_lookup())
          .bind(loop, http, ws);
  CHECK(browser_ep_res.is_ok());
  auto browser_ep = std::move(browser_ep_res.value());

  const std::string bridge_secret = GenerateRandomHex(16);
  IrohBridgeToken tok_spec;
  tok_spec.game_id = "hex9";
  tok_spec.endpoint_id_hex = browser_ep.id().to_string();
  tok_spec.relay_url = "https://use1-1.relay.n0.iroh.link/";
  tok_spec.token_hex = bridge_secret;
  auto bpbot1_str = EncodeIrohBridgeToken(tok_spec, err);
  CHECK(bpbot1_str.has_value());
  auto decoded_bpbot1 = DecodeIrohBridgeToken(*bpbot1_str, err);
  CHECK(decoded_bpbot1.has_value());

  // Mock Browser accept loop handling initial connect + reconnect!
  int hello_count = 0;
  std::optional<iroh::endpoint::Connection> active_browser_conn;
  std::optional<iroh::endpoint::SendStream> active_browser_send;
  std::vector<nlohmann::json> browser_rx;

  std::function<void(std::shared_ptr<iroh::endpoint::RecvStream>)>
      read_bridge_stream;
  read_bridge_stream =
      [&](std::shared_ptr<iroh::endpoint::RecvStream> rptr) {
        rptr->read_exact(
            4,
            [&, rptr](
                iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError>
                    hres) {
              if (hres.is_err()) return;
              auto len_opt = ValidateQuicFrameLength(hres.value());
              if (!len_opt.has_value()) return;
              rptr->read_exact(
                  *len_opt,
                  [&, rptr](iroh::Result<std::vector<uint8_t>,
                                         iroh::quic::StreamError>
                                bres) {
                    if (bres.is_err()) return;
                    const auto& b = bres.value();
                    auto msg = nlohmann::json::parse(
                        std::string(reinterpret_cast<const char*>(b.data()),
                                    b.size()),
                        nullptr, false);
                    if (msg.is_discarded()) return;

                    if (JsonGetString(msg, "type", "") == "BRIDGE_HELLO") {
                      CHECK_EQ(JsonGetString(msg, "token", ""), bridge_secret);
                      CHECK_EQ(JsonGetString(msg, "gameId", ""), "hex9");
                      CHECK_EQ(JsonGetString(msg, "protocol", ""), "hex-gtp");
                      ++hello_count;
                      std::vector<uint8_t> welcome_frame;
                      CHECK(EncodeQuicFrame(
                          {
                              {"type", "BRIDGE_WELCOME"},
                              {"proto", 1},
                              {"gameId", "hex9"},
                              {"R", 9},
                              {"C", 9},
                              {"role", "guest"},
                              {"side", 2},
                              {"strict", true},
                          },
                          welcome_frame));
                      active_browser_send->write_all(std::move(welcome_frame),
                                                     [](auto) {});
                    } else {
                      browser_rx.push_back(std::move(msg));
                    }
                    read_bridge_stream(rptr);
                  });
            });
      };

  std::function<void()> accept_next_bridge;
  accept_next_bridge = [&]() {
    browser_ep.accept([&](std::optional<iroh::endpoint::Incoming> inc_opt) {
      if (!inc_opt.has_value()) return;
      accept_next_bridge();
      inc_opt->accept([&](auto cres) {
        if (cres.is_err()) return;
        active_browser_conn = std::move(cres.value());
        active_browser_conn->accept_bi([&](auto sres) {
          if (sres.is_err()) return;
          auto [s, r] = std::move(sres.value());
          active_browser_send = std::move(s);
          read_bridge_stream(
              std::make_shared<iroh::endpoint::RecvStream>(std::move(r)));
        });
      });
    });
  };
  accept_next_bridge();

  // Start Hex GTP engine (--swap on ply 1) + IrohPairedRunner
  EngineConfig hcfg;
  hcfg.protocol = EngineProtocol::kHexGtp;
  hcfg.cmd_argv = BuildBotArgv(py_prefix, "mock_hex_gtp_bot.py", {"--swap"});
  hcfg.game_id = "hex9";
  hcfg.rows = 9;
  hcfg.cols = 9;
  hcfg.side = 2;

  EngineWorker hworker;
  CHECK(hworker.Start(loop, hcfg, err));

  IrohPairedRunner::Options popts;
  popts.token = *decoded_bpbot1;
  popts.auto_reconnect = true;
  popts.test_network = test_net;

  auto paired = std::make_shared<IrohPairedRunner>(loop, http, ws, hworker,
                                                   std::move(popts));
  CHECK(paired->Start(err));
  CHECK(RunLoopUntil(loop, [&]() { return paired->is_connected(); }, 5000));
  CHECK_EQ(hello_count, 1);

  // At ply 1 (after P1 plays cell 0 = a1), Hex9 legal moves include -2 (Pie Swap)!
  auto hex_rules = CreateGameRules("hex9");
  CHECK(hex_rules->ApplyMove(0));
  std::vector<uint8_t> think1;
  CHECK(EncodeQuicFrame(
      {
          {"type", "BRIDGE_THINK"},
          {"reqId", 501},
          {"matchId", 1},
          {"ply", 1},
          {"turn", 2},
          {"moveHistory", {0}},
          {"legalMoves", hex_rules->LegalMoves()},
      },
      think1));
  active_browser_send->write_all(std::move(think1), [](auto) {});

  CHECK(RunLoopUntil(loop, [&]() { return !browser_rx.empty(); }, 5000));
  CHECK_EQ(JsonGetString(browser_rx[0], "type", ""), "BRIDGE_MOVE");
  CHECK_EQ(JsonGetInt(browser_rx[0], "reqId", 0), 501);
  CHECK_EQ(JsonGetInt(browser_rx[0], "moveId", 0), -2);  // Pie Swap!
  browser_rx.clear();

  // Simulate mid-match QUIC drop -> verify IrohPairedRunner auto-reconnects!
  active_browser_conn->close(0, "simulated_network_drop");
  CHECK(RunLoopUntil(
      loop, [&]() { return hello_count >= 2 && paired->is_connected(); },
      5000));

  // Verify post-reconnect BRIDGE_THINK works seamlessly (ply 2 -> P1 plays b2=10, ply 3 -> P2 plays)
  CHECK(hex_rules->ApplyMove(-2));
  CHECK(hex_rules->ApplyMove(10));
  std::vector<uint8_t> think2;
  CHECK(EncodeQuicFrame(
      {
          {"type", "BRIDGE_THINK"},
          {"reqId", 502},
          {"matchId", 1},
          {"ply", 3},
          {"turn", 2},
          {"moveHistory", {0, -2, 10}},
          {"legalMoves", hex_rules->LegalMoves()},
      },
      think2));
  active_browser_send->write_all(std::move(think2), [](auto) {});
  CHECK(RunLoopUntil(loop, [&]() { return !browser_rx.empty(); }, 5000));
  CHECK_EQ(JsonGetString(browser_rx[0], "type", ""), "BRIDGE_MOVE");
  CHECK_EQ(JsonGetInt(browser_rx[0], "reqId", 0), 502);
  CHECK(hex_rules->IsLegalMove(JsonGetInt(browser_rx[0], "moveId", -99)));

  paired->Stop();
  browser_ep.close();
  RunLoopFor(loop, 30);
  hworker.Stop();
}

// ============================================================================
// Test 6: HeadlessHost + HeadlessGuest Full QUIC Multiplayer Integration
//         (wait_start / MATCH_START gating, PROBE, Spectators + Fair Play
//          isolation, full game to MATCH_END, 4005 Supersede, Strict Failure)
// ============================================================================
void TestHeadlessHostAndGuestIntegration(
    const std::vector<std::string>& py_prefix) {
  std::cout << "[TEST] TestHeadlessHostAndGuestIntegration...\n";
  iroh::io::NativeEventLoop loop;
  iroh::io::NativeHttpClient http(&loop);
  iroh::io::NativeWebSocketClient ws(&loop);
  auto test_net = std::make_shared<iroh::net::TestNetwork>();
  std::string err;

  // --- 6A: wait_start + MATCH_START gating + PROBE + Spectator Fair Play +
  //         Full Connect4 Match to MATCH_END ---
  EngineConfig host_ecfg;
  host_ecfg.protocol = EngineProtocol::kNdjson;
  host_ecfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py");
  host_ecfg.game_id = "connect4";
  host_ecfg.rows = 6;
  host_ecfg.cols = 7;
  host_ecfg.side = 2;  // Host is Seat 2 so Guest is Seat 1 (moves first!)

  EngineConfig guest_ecfg = host_ecfg;
  guest_ecfg.side = 1;

  EngineWorker host_worker;
  EngineWorker guest_worker;
  CHECK(host_worker.Start(loop, host_ecfg, err));
  CHECK(guest_worker.Start(loop, guest_ecfg, err));

  bool host_ended = false;
  nlohmann::json host_end_payload;
  HeadlessHostRunner::Options hopts;
  hopts.game_id = "connect4";
  hopts.host_seat = 2;
  hopts.host_name = "HostC4Bot";
  hopts.policy = "fair";
  hopts.wait_start = true;  // Hold matchStarted=false until StartMatch()!
  hopts.print_ticket = false;
  hopts.test_network = test_net;
  hopts.on_match_end = [&](const nlohmann::json& end_msg) {
    host_ended = true;
    host_end_payload = end_msg;
  };

  auto host = std::make_shared<HeadlessHostRunner>(loop, http, ws, host_worker,
                                                   std::move(hopts));
  CHECK(host->Start(err));
  CHECK(!host->ticket().empty());

  auto ticket_opt = DecodeMatchTicket(host->ticket(), err);
  CHECK(ticket_opt.has_value());
  CHECK_EQ(ticket_opt->game_id, "connect4");

  // PROBE before Guest joins -> roomFull == false, matchStarted == false
  {
    struct ProbeClientState {
      bool got_status = false;
      nlohmann::json status_msg;
      std::optional<iroh::endpoint::Connection> conn;
      std::optional<iroh::endpoint::SendStream> send;
      std::optional<iroh::endpoint::RecvStream> recv;
    };
    auto pst = std::make_shared<ProbeClientState>();

    const auto probe_sk = iroh::base::SecretKey::generate();
    auto probe_tr = test_net->create_transport(probe_sk.public_key());
    CHECK(probe_tr.is_ok());
    auto probe_ep =
        iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
            .secret_key(probe_sk)
            .relay_mode(iroh::endpoint::RelayMode::disabled())
            .net_report_config(
                iroh::net::net_report::NetReportConfig::minimal())
            .add_custom_transport(probe_tr.value())
            .address_lookup(test_net->address_lookup())
            .bind(loop, http, ws)
            .value();

    const auto target_id =
        iroh::base::EndpointId::from_str(ticket_opt->endpoint_id_hex).value();
    iroh::base::EndpointAddr target(target_id);
    target.with_custom_addr(iroh::net::to_test_custom_addr(target_id));

    probe_ep.connect(target, kMatchAlpn, [pst](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      pst->conn = std::move(cres.value());
      auto [s, r] = std::move(pst->conn->open_bi().value());
      pst->send = std::move(s);
      pst->recv = std::move(r);
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {{"type", "PROBE"}, {"proto", 1}, {"gameId", "connect4"},
           {"R", 6}, {"C", 7}},
          f));
      pst->send->write_all(std::move(f), [](auto) {});
      pst->recv->read_exact(4, [pst](auto hres) {
        if (hres.is_err()) return;
        const uint32_t len = *ValidateQuicFrameLength(hres.value());
        pst->recv->read_exact(len, [pst](auto bres) {
          if (bres.is_err()) return;
          const auto& b = bres.value();
          pst->status_msg = nlohmann::json::parse(
              std::string(reinterpret_cast<const char*>(b.data()), b.size()),
              nullptr, false);
          pst->got_status = true;
        });
      });
    });
    CHECK(RunLoopUntil(loop, [&]() { return pst->got_status; }, 4000));
    CHECK_EQ(JsonGetString(pst->status_msg, "type", ""), "ROOM_STATUS");
    CHECK(!JsonGetBool(pst->status_msg, "roomFull", true));
    CHECK(!JsonGetBool(pst->status_msg, "matchStarted", true));
    probe_ep.close();
    RunLoopFor(loop, 20);
  }

  // Connect HeadlessGuestRunner (Seat 1!) while wait_start == true
  bool guest_ended = false;
  nlohmann::json guest_end_payload;
  HeadlessGuestRunner::Options gopts;
  gopts.ticket = *ticket_opt;
  gopts.bot_name = "GuestC4Bot";
  gopts.auto_rematch = false;
  gopts.test_network = test_net;
  gopts.on_match_end = [&](const nlohmann::json& end_msg) {
    guest_ended = true;
    guest_end_payload = end_msg;
  };

  auto guest = std::make_shared<HeadlessGuestRunner>(
      loop, http, ws, guest_worker, std::move(gopts));
  CHECK(guest->Start(err));

  // Wait until Guest receives ROOM_SNAPSHOT (assignedSeat == 1, matchStarted == false)
  CHECK(RunLoopUntil(
      loop, [&]() { return guest->assigned_seat() == 1; }, 4000));
  CHECK(!guest->match_started());

  // Pump loop for 150ms: Guest MUST NOT play a single move before MATCH_START!
  RunLoopFor(loop, 150);
  CHECK_EQ(guest->moves_sent_count(), 0U);
  CHECK_EQ(host->current_ply(), 0);

  // Connect a Spectator and send a live spectator chat message
  const auto spec_sk = iroh::base::SecretKey::generate();
  auto spec_tr = test_net->create_transport(spec_sk.public_key());
  CHECK(spec_tr.is_ok());
  auto spec_ep =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .secret_key(spec_sk)
          .relay_mode(iroh::endpoint::RelayMode::disabled())
          .net_report_config(iroh::net::net_report::NetReportConfig::minimal())
          .add_custom_transport(spec_tr.value())
          .address_lookup(test_net->address_lookup())
          .bind(loop, http, ws)
          .value();

  struct SpecClientState {
    bool got_snap = false;
    bool got_chat = false;
    bool got_end = false;
    std::optional<iroh::endpoint::Connection> conn;
    std::optional<iroh::endpoint::SendStream> send;
    std::shared_ptr<iroh::endpoint::RecvStream> recv;
    std::function<void()> read_loop;
  };
  auto spec_st = std::make_shared<SpecClientState>();
  std::weak_ptr<SpecClientState> weak_spec = spec_st;
  spec_st->read_loop = [weak_spec]() {
    auto st = weak_spec.lock();
    if (!st || !st->recv) return;
    st->recv->read_exact(4, [weak_spec](auto hres) {
      auto st2 = weak_spec.lock();
      if (!st2 || hres.is_err()) return;
      auto len_opt = ValidateQuicFrameLength(hres.value());
      if (!len_opt.has_value()) return;
      st2->recv->read_exact(*len_opt, [weak_spec](auto bres) {
        auto st3 = weak_spec.lock();
        if (!st3 || bres.is_err()) return;
        const auto& b = bres.value();
        auto m = nlohmann::json::parse(
            std::string(reinterpret_cast<const char*>(b.data()), b.size()),
            nullptr, false);
        if (!m.is_discarded()) {
          const std::string t = JsonGetString(m, "type", "");
          if (t == "ROOM_SNAPSHOT") st3->got_snap = true;
          if (t == "CHAT_EVENT" &&
              JsonGetString(m["entry"], "channel", "") == "spectator") {
            st3->got_chat = true;
          }
          if (t == "MATCH_END") st3->got_end = true;
        }
        st3->read_loop();
      });
    });
  };

  {
    const auto target_id =
        iroh::base::EndpointId::from_str(ticket_opt->endpoint_id_hex).value();
    iroh::base::EndpointAddr target(target_id);
    target.with_custom_addr(iroh::net::to_test_custom_addr(target_id));

    spec_ep.connect(target, kMatchAlpn, [spec_st](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      spec_st->conn = std::move(cres.value());
      auto [s, r] = std::move(spec_st->conn->open_bi().value());
      spec_st->send = std::move(s);
      spec_st->recv =
          std::make_shared<iroh::endpoint::RecvStream>(std::move(r));
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {
              {"type", "HELLO"},
              {"proto", 1},
              {"gameId", "connect4"},
              {"R", 6},
              {"C", 7},
              {"role", "spectator"},
              {"name", "Spec1"},
          },
          f));
      spec_st->send->write_all(std::move(f), [](auto) {});
      spec_st->read_loop();
    });
  }
  CHECK(RunLoopUntil(loop, [&]() { return spec_st->got_snap; }, 4000));
  CHECK_EQ(host->spectator_count(), 1U);

  // Spectator sends chat while live -> isolated to spectator channel!
  {
    std::vector<uint8_t> cf;
    CHECK(EncodeQuicFrame(
        {{"type", "CHAT"}, {"channel", "match"}, {"text", "Live kibitz!"}},
        cf));
    spec_st->send->write_all(std::move(cf), [](auto) {});
  }
  CHECK(RunLoopUntil(loop, [&]() { return spec_st->got_chat; }, 3000));

  // Still zero moves played because matchStarted == false!
  CHECK_EQ(guest->moves_sent_count(), 0U);

  // Now call host->StartMatch() -> broadcasts MATCH_START -> Guest immediately
  // starts playing Seat 1 and both bots play Connect4 to terminal MATCH_END!
  CHECK(host->StartMatch());
  CHECK(RunLoopUntil(
      loop, [&]() { return host_ended && guest_ended && spec_st->got_end; },
      10000));
  CHECK_EQ(JsonGetString(host_end_payload, "reason", ""), "terminal");
  CHECK_EQ(JsonGetInt(host_end_payload, "winner", 0), 1);
  CHECK_EQ(JsonGetInt(guest_end_payload, "winner", 0), 1);
  CHECK(guest->moves_sent_count() >= 4U);

  spec_ep.close();
  guest->Stop();
  host->Stop();
  RunLoopFor(loop, 30);
  guest_worker.Stop();
  host_worker.Stop();

  // --- 6B: Reconnect + 4005 ERR_SESSION_SUPERSEDED + ROOM_FULL +
  //         Strict Zero-Fallback Failure in Headless Guest Mode ---
  EngineConfig host2_cfg;
  host2_cfg.protocol = EngineProtocol::kTei;
  host2_cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_tei_bot.py");
  host2_cfg.game_id = "tak";
  host2_cfg.rows = 5;
  host2_cfg.cols = 5;
  host2_cfg.side = 2;

  EngineWorker host2_worker;
  CHECK(host2_worker.Start(loop, host2_cfg, err));

  HeadlessHostRunner::Options h2opts;
  h2opts.game_id = "tak";
  h2opts.host_seat = 2;
  h2opts.print_ticket = false;
  h2opts.test_network = test_net;

  auto host2 = std::make_shared<HeadlessHostRunner>(
      loop, http, ws, host2_worker, std::move(h2opts));
  CHECK(host2->Start(err));
  auto tak_ticket = DecodeMatchTicket(host2->ticket(), err);
  CHECK(tak_ticket.has_value());

  // Connect HeadlessGuestRunner with --illegal mock NDJSON bot on Seat 1:
  // MUST trigger on_engine_error("ILLEGAL_MOVE") and send ZERO moves!
  EngineConfig illegal_guest_cfg;
  illegal_guest_cfg.protocol = EngineProtocol::kNdjson;
  illegal_guest_cfg.cmd_argv =
      BuildBotArgv(py_prefix, "mock_ndjson_bot.py", {"--illegal"});
  illegal_guest_cfg.game_id = "tak";
  illegal_guest_cfg.rows = 5;
  illegal_guest_cfg.cols = 5;
  illegal_guest_cfg.side = 1;

  EngineWorker illegal_guest_worker;
  CHECK(illegal_guest_worker.Start(loop, illegal_guest_cfg, err));

  std::string caught_err_code;
  HeadlessGuestRunner::Options ig_opts;
  ig_opts.ticket = *tak_ticket;
  ig_opts.test_network = test_net;
  ig_opts.on_engine_error = [&](const std::string& code, const std::string&) {
    caught_err_code = code;
  };
  auto illegal_guest = std::make_shared<HeadlessGuestRunner>(
      loop, http, ws, illegal_guest_worker, std::move(ig_opts));
  CHECK(illegal_guest->Start(err));
  CHECK(RunLoopUntil(loop, [&]() { return !caught_err_code.empty(); }, 5000));
  CHECK_EQ(caught_err_code, "ILLEGAL_MOVE");
  CHECK_EQ(illegal_guest->moves_sent_count(), 0U);
  CHECK_EQ(host2->current_ply(), 0);
  const std::string saved_session_token = illegal_guest->session_token();
  CHECK(!saved_session_token.empty());

  // While Seat 1 is occupied, a second stranger player without resumeToken
  // MUST be rejected with ROOM_FULL!
  {
    struct IntruderState {
      bool got_rej = false;
      std::string rej_code;
      std::optional<iroh::endpoint::Connection> conn;
      std::optional<iroh::endpoint::SendStream> send;
      std::optional<iroh::endpoint::RecvStream> recv;
    };
    auto ist = std::make_shared<IntruderState>();

    const auto intruder_sk = iroh::base::SecretKey::generate();
    auto intruder_tr = test_net->create_transport(intruder_sk.public_key());
    auto intruder_ep =
        iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
            .secret_key(intruder_sk)
            .relay_mode(iroh::endpoint::RelayMode::disabled())
            .net_report_config(
                iroh::net::net_report::NetReportConfig::minimal())
            .add_custom_transport(intruder_tr.value())
            .address_lookup(test_net->address_lookup())
            .bind(loop, http, ws)
            .value();

    const auto target_id =
        iroh::base::EndpointId::from_str(tak_ticket->endpoint_id_hex).value();
    iroh::base::EndpointAddr target(target_id);
    target.with_custom_addr(iroh::net::to_test_custom_addr(target_id));

    intruder_ep.connect(target, kMatchAlpn, [ist](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      ist->conn = std::move(cres.value());
      auto [s, r] = std::move(ist->conn->open_bi().value());
      ist->send = std::move(s);
      ist->recv = std::move(r);
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {
              {"type", "HELLO"},
              {"proto", 1},
              {"gameId", "tak"},
              {"R", 5},
              {"C", 5},
              {"role", "player"},
              {"seatType", "human"},
              {"name", "Intruder"},
          },
          f));
      ist->send->write_all(std::move(f), [](auto) {});
      ist->recv->read_exact(4, [ist](auto hres) {
        if (hres.is_err()) return;
        const uint32_t len = *ValidateQuicFrameLength(hres.value());
        ist->recv->read_exact(len, [ist](auto bres) {
          if (bres.is_err()) return;
          const auto& b = bres.value();
          auto m = nlohmann::json::parse(
              std::string(reinterpret_cast<const char*>(b.data()), b.size()),
              nullptr, false);
          ist->rej_code = JsonGetString(m, "code", "");
          ist->got_rej = true;
        });
      });
    });
    CHECK(RunLoopUntil(loop, [&]() { return ist->got_rej; }, 4000));
    CHECK_EQ(ist->rej_code, "ROOM_FULL");
    intruder_ep.close();
    RunLoopFor(loop, 20);
  }

  // Reconnecting with valid `saved_session_token` MUST supersede `illegal_guest`
  // with 4005 ERR_SESSION_SUPERSEDED (causing `illegal_guest` to stop without
  // auto-reconnect storm!).
  {
    struct ResumeState {
      bool got_resumed_snap = false;
      bool got_draw_declined = false;
      std::optional<iroh::endpoint::Connection> conn;
      std::optional<iroh::endpoint::SendStream> send;
      std::shared_ptr<iroh::endpoint::RecvStream> recv;
      std::function<void()> read_loop;
    };
    auto rst = std::make_shared<ResumeState>();
    std::weak_ptr<ResumeState> weak_rst = rst;
    rst->read_loop = [weak_rst]() {
      auto st = weak_rst.lock();
      if (!st || !st->recv) return;
      st->recv->read_exact(4, [weak_rst](auto hres) {
        auto st2 = weak_rst.lock();
        if (!st2 || hres.is_err()) return;
        auto len_opt = ValidateQuicFrameLength(hres.value());
        if (!len_opt.has_value()) return;
        st2->recv->read_exact(*len_opt, [weak_rst](auto bres) {
          auto st3 = weak_rst.lock();
          if (!st3 || bres.is_err()) return;
          const auto& b = bres.value();
          auto m = nlohmann::json::parse(
              std::string(reinterpret_cast<const char*>(b.data()), b.size()),
              nullptr, false);
          if (!m.is_discarded()) {
            const std::string t = JsonGetString(m, "type", "");
            if (t == "ROOM_SNAPSHOT") st3->got_resumed_snap = true;
            if (t == "DRAW_RESPONSE" && !JsonGetBool(m, "accept", true)) {
              st3->got_draw_declined = true;
            }
          }
          st3->read_loop();
        });
      });
    };

    const auto resume_sk = iroh::base::SecretKey::generate();
    auto resume_tr = test_net->create_transport(resume_sk.public_key());
    auto resume_ep =
        iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
            .secret_key(resume_sk)
            .relay_mode(iroh::endpoint::RelayMode::disabled())
            .net_report_config(
                iroh::net::net_report::NetReportConfig::minimal())
            .add_custom_transport(resume_tr.value())
            .address_lookup(test_net->address_lookup())
            .bind(loop, http, ws)
            .value();

    const auto target_id =
        iroh::base::EndpointId::from_str(tak_ticket->endpoint_id_hex).value();
    iroh::base::EndpointAddr target(target_id);
    target.with_custom_addr(iroh::net::to_test_custom_addr(target_id));

    resume_ep.connect(target, kMatchAlpn, [rst, saved_session_token](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      rst->conn = std::move(cres.value());
      auto [s, r] = std::move(rst->conn->open_bi().value());
      rst->send = std::move(s);
      rst->recv = std::make_shared<iroh::endpoint::RecvStream>(std::move(r));
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {
              {"type", "HELLO"},
              {"proto", 1},
              {"gameId", "tak"},
              {"R", 5},
              {"C", 5},
              {"role", "player"},
              {"seatType", "human"},
              {"name", "ResumedPlayer"},
              {"resumeToken", saved_session_token},
          },
          f));
      rst->send->write_all(std::move(f), [](auto) {});
      rst->read_loop();
    });

    CHECK(RunLoopUntil(
        loop,
        [&]() { return rst->got_resumed_snap && illegal_guest->is_stopped(); },
        4000));

    // Send DRAW_OFFER -> verify HeadlessHostRunner auto-declines!
    std::vector<uint8_t> df;
    CHECK(EncodeQuicFrame({{"type", "DRAW_OFFER"}, {"matchId", 1}}, df));
    rst->send->write_all(std::move(df), [](auto) {});
    CHECK(RunLoopUntil(loop, [&]() { return rst->got_draw_declined; }, 3000));

    resume_ep.close();
    RunLoopFor(loop, 20);
  }

  illegal_guest->Stop();
  host2->Stop();
  RunLoopFor(loop, 30);
  illegal_guest_worker.Stop();
  host2_worker.Stop();
}

// ============================================================================
// Test 7: Bot-vs-Bot Live Spectator Chat, Persistent Rematch Chat Isolation,
//         and Guest Reconnect SeatType / Chat Continuity
// ============================================================================
void TestBotVsBotChatRematchAndReconnect(
    const std::vector<std::string>& py_prefix) {
  std::cout << "[TEST] TestBotVsBotChatRematchAndReconnect...\n";
  iroh::io::NativeEventLoop loop;
  iroh::io::NativeHttpClient http(&loop);
  iroh::io::NativeWebSocketClient ws(&loop);
  auto test_net = std::make_shared<iroh::net::TestNetwork>();
  std::string err;

  // --- 7A: Bot-vs-Bot lobby spectator chat unlock on bot-guest join, live
  //         spectator chat forwarding, and persistent chat across REMATCH_START ---
  {
    EngineConfig host_cfg;
    host_cfg.protocol = EngineProtocol::kNdjson;
    host_cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py");
    host_cfg.game_id = "connect4";
    host_cfg.rows = 6;
    host_cfg.cols = 7;
    host_cfg.side = 2;

    EngineConfig guest_cfg = host_cfg;
    guest_cfg.side = 1;

    EngineWorker host_worker;
    EngineWorker guest_worker;
    CHECK(host_worker.Start(loop, host_cfg, err));
    CHECK(guest_worker.Start(loop, guest_cfg, err));

    uint64_t host_ended_mid = 0;
    uint64_t guest_ended_mid = 0;
    HeadlessHostRunner::Options hopts;
    hopts.game_id = "connect4";
    hopts.host_seat = 2;
    hopts.host_seat_type = "native_bot";
    hopts.host_name = "BotHost";
    hopts.policy = "fair";
    hopts.wait_start = true;
    hopts.auto_rematch = true;
    hopts.print_ticket = false;
    hopts.test_network = test_net;
    hopts.on_match_end = [&](const nlohmann::json& end_msg) {
      host_ended_mid = JsonGetUint64(end_msg, "matchId", 0);
    };

    auto host = std::make_shared<HeadlessHostRunner>(
        loop, http, ws, host_worker, std::move(hopts));
    CHECK(host->Start(err));
    CHECK(!host->both_seats_are_bots());

    auto ticket_opt = DecodeMatchTicket(host->ticket(), err);
    CHECK(ticket_opt.has_value());
    const auto target_id =
        iroh::base::EndpointId::from_str(ticket_opt->endpoint_id_hex).value();
    iroh::base::EndpointAddr target(target_id);
    target.with_custom_addr(iroh::net::to_test_custom_addr(target_id));

    // Spectator joins BEFORE Guest bot joins and sends a lobby spectator message
    struct BotRoomSpecState {
      bool got_snap = false;
      int spec_chat_events = 0;
      std::optional<iroh::endpoint::Connection> conn;
      std::optional<iroh::endpoint::SendStream> send;
      std::shared_ptr<iroh::endpoint::RecvStream> recv;
      std::function<void()> read_loop;
    };
    auto spec_st = std::make_shared<BotRoomSpecState>();
    std::weak_ptr<BotRoomSpecState> weak_spec = spec_st;
    spec_st->read_loop = [weak_spec]() {
      auto st = weak_spec.lock();
      if (!st || !st->recv) return;
      st->recv->read_exact(4, [weak_spec](auto hres) {
        auto st2 = weak_spec.lock();
        if (!st2 || hres.is_err()) return;
        auto len_opt = ValidateQuicFrameLength(hres.value());
        if (!len_opt.has_value()) return;
        st2->recv->read_exact(*len_opt, [weak_spec](auto bres) {
          auto st3 = weak_spec.lock();
          if (!st3 || bres.is_err()) return;
          const auto& b = bres.value();
          auto m = nlohmann::json::parse(
              std::string(reinterpret_cast<const char*>(b.data()), b.size()),
              nullptr, false);
          if (!m.is_discarded()) {
            const std::string t = JsonGetString(m, "type", "");
            if (t == "ROOM_SNAPSHOT") st3->got_snap = true;
            if (t == "CHAT_EVENT" &&
                JsonGetString(m["entry"], "channel", "") == "spectator") {
              ++st3->spec_chat_events;
            }
          }
          st3->read_loop();
        });
      });
    };

    const auto spec_sk = iroh::base::SecretKey::generate();
    auto spec_tr = test_net->create_transport(spec_sk.public_key());
    auto spec_ep =
        iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
            .secret_key(spec_sk)
            .relay_mode(iroh::endpoint::RelayMode::disabled())
            .net_report_config(
                iroh::net::net_report::NetReportConfig::minimal())
            .add_custom_transport(spec_tr.value())
            .address_lookup(test_net->address_lookup())
            .bind(loop, http, ws)
            .value();

    spec_ep.connect(target, kMatchAlpn, [spec_st](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      spec_st->conn = std::move(cres.value());
      auto [s, r] = std::move(spec_st->conn->open_bi().value());
      spec_st->send = std::move(s);
      spec_st->recv =
          std::make_shared<iroh::endpoint::RecvStream>(std::move(r));
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {
              {"type", "HELLO"},
              {"proto", 1},
              {"gameId", "connect4"},
              {"R", 6},
              {"C", 7},
              {"role", "spectator"},
              {"name", "LobbySpec"},
          },
          f));
      spec_st->send->write_all(std::move(f), [](auto) {});
      spec_st->read_loop();
    });
    CHECK(RunLoopUntil(loop, [&]() { return spec_st->got_snap; }, 4000));

    {
      std::vector<uint8_t> cf;
      CHECK(EncodeQuicFrame(
          {{"type", "CHAT"},
           {"channel", "spectator"},
           {"text", "Lobby kibitz before bot guest"}},
          cf));
      spec_st->send->write_all(std::move(cf), [](auto) {});
    }
    CHECK(RunLoopUntil(
        loop, [&]() { return spec_st->spec_chat_events == 1; }, 3000));

    // Now HeadlessGuestRunner (native_bot) joins -> bothSeatsAreBots becomes true,
    // unlocking the lobby spectator chat immediately in ROOM_SNAPSHOT!
    HeadlessGuestRunner::Options gopts;
    gopts.ticket = *ticket_opt;
    gopts.bot_name = "BotGuest";
    gopts.auto_rematch = true;
    gopts.test_network = test_net;
    gopts.on_match_end = [&](const nlohmann::json& end_msg) {
      guest_ended_mid = JsonGetUint64(end_msg, "matchId", 0);
    };

    auto guest = std::make_shared<HeadlessGuestRunner>(
        loop, http, ws, guest_worker, std::move(gopts));
    CHECK(guest->Start(err));
    CHECK(RunLoopUntil(
        loop, [&]() { return guest->assigned_seat() == 1; }, 4000));
    CHECK(host->both_seats_are_bots());
    CHECK_EQ(guest->spectator_chat().size(), 1U);
    CHECK_EQ(JsonGetString(guest->spectator_chat()[0], "text", ""),
             "Lobby kibitz before bot guest");

    // Live spectator chat while both seats are bots forwards immediately to Guest!
    {
      std::vector<uint8_t> cf;
      CHECK(EncodeQuicFrame(
          {{"type", "CHAT"},
           {"channel", "match"},
           {"text", "Live bot-vs-bot kibitz"}},
          cf));
      spec_st->send->write_all(std::move(cf), [](auto) {});
    }
    CHECK(guest->SendChat("match", "GLHF Game 1"));
    CHECK(RunLoopUntil(
        loop,
        [&]() {
          return guest->spectator_chat().size() == 2U &&
                 guest->match_chat().size() == 1U;
        },
        3000));
    CHECK_EQ(JsonGetString(guest->spectator_chat()[1], "text", ""),
             "Live bot-vs-bot kibitz");
    CHECK(JsonGetBool(guest->spectator_chat()[1], "revealed", false));

    // Start Game 1 -> play to terminal MATCH_END
    CHECK(host->StartMatch());
    CHECK(RunLoopUntil(
        loop,
        [&]() { return host_ended_mid == 1ULL && guest_ended_mid == 1ULL; },
        10000));

    // Trigger rematch (Game 2) -> verify chat history is NOT cleared on rematch!
    CHECK(guest->SendRematchOffer(/*swap_sides=*/false));
    CHECK(RunLoopUntil(
        loop,
        [&]() { return host_ended_mid == 2ULL && guest_ended_mid == 2ULL; },
        10000));
    CHECK_EQ(host->match_id(), 2ULL);
    CHECK_EQ(guest->match_id(), 2ULL);
    CHECK_EQ(guest->match_chat().size(), 1U);
    CHECK_EQ(JsonGetString(guest->match_chat()[0], "text", ""), "GLHF Game 1");
    CHECK_EQ(guest->spectator_chat().size(), 2U);

    spec_ep.close();
    guest->Stop();
    host->Stop();
    RunLoopFor(loop, 30);
    guest_worker.Stop();
    host_worker.Stop();
  }

  // --- 7B: Human-vs-Bot Fair Play Rematch Isolation (Game 1 spectator chat stays
  //         revealed during live Game 2 + reconnect, while Game 2 live spectator
  //         chat stays hidden until Game 2 ends) ---
  {
    EngineConfig host_cfg;
    host_cfg.protocol = EngineProtocol::kNdjson;
    host_cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py");
    host_cfg.game_id = "connect4";
    host_cfg.rows = 6;
    host_cfg.cols = 7;
    host_cfg.side = 2;  // Seat 1 is Human Guest (moves first)

    EngineWorker host_worker;
    CHECK(host_worker.Start(loop, host_cfg, err));

    HeadlessHostRunner::Options hopts;
    hopts.game_id = "connect4";
    hopts.host_seat = 2;
    hopts.host_seat_type = "native_bot";
    hopts.policy = "fair";
    hopts.auto_rematch = true;
    hopts.print_ticket = false;
    hopts.test_network = test_net;

    auto host = std::make_shared<HeadlessHostRunner>(
        loop, http, ws, host_worker, std::move(hopts));
    CHECK(host->Start(err));
    auto ticket_opt = DecodeMatchTicket(host->ticket(), err);
    CHECK(ticket_opt.has_value());
    const auto target_id =
        iroh::base::EndpointId::from_str(ticket_opt->endpoint_id_hex).value();
    iroh::base::EndpointAddr target(target_id);
    target.with_custom_addr(iroh::net::to_test_custom_addr(target_id));

    struct RawPeerState {
      bool got_snap = false;
      nlohmann::json last_snap;
      int spec_chat_events = 0;
      int match_chat_events = 0;
      uint64_t last_rematch_mid = 0;
      uint64_t last_ended_mid = 0;
      nlohmann::json last_unlock;
      int unlock_count = 0;
      std::optional<iroh::endpoint::Connection> conn;
      std::optional<iroh::endpoint::SendStream> send;
      std::shared_ptr<iroh::endpoint::RecvStream> recv;
      std::function<void()> read_loop;
    };
    auto attach_reader = [](const std::shared_ptr<RawPeerState>& st) {
      std::weak_ptr<RawPeerState> weak_st = st;
      st->read_loop = [weak_st]() {
        auto s = weak_st.lock();
        if (!s || !s->recv) return;
        s->recv->read_exact(4, [weak_st](auto hres) {
          auto s2 = weak_st.lock();
          if (!s2 || hres.is_err()) return;
          auto len_opt = ValidateQuicFrameLength(hres.value());
          if (!len_opt.has_value()) return;
          s2->recv->read_exact(*len_opt, [weak_st](auto bres) {
            auto s3 = weak_st.lock();
            if (!s3 || bres.is_err()) return;
            const auto& b = bres.value();
            auto m = nlohmann::json::parse(
                std::string(reinterpret_cast<const char*>(b.data()), b.size()),
                nullptr, false);
            if (!m.is_discarded()) {
              const std::string t = JsonGetString(m, "type", "");
              if (t == "ROOM_SNAPSHOT") {
                s3->last_snap = m;
                s3->got_snap = true;
              } else if (t == "CHAT_EVENT") {
                if (JsonGetString(m["entry"], "channel", "") == "spectator") {
                  ++s3->spec_chat_events;
                } else {
                  ++s3->match_chat_events;
                }
              } else if (t == "REMATCH_START") {
                s3->last_rematch_mid = JsonGetUint64(m, "matchId", 0);
              } else if (t == "MATCH_END") {
                s3->last_ended_mid = JsonGetUint64(m, "matchId", 0);
              } else if (t == "SPECTATOR_CHAT_UNLOCK") {
                s3->last_unlock = m["spectatorChat"];
                ++s3->unlock_count;
              }
            }
            s3->read_loop();
          });
        });
      };
    };

    // Connect Spectator
    auto spec_st = std::make_shared<RawPeerState>();
    attach_reader(spec_st);
    const auto spec_sk = iroh::base::SecretKey::generate();
    auto spec_ep =
        iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
            .secret_key(spec_sk)
            .relay_mode(iroh::endpoint::RelayMode::disabled())
            .net_report_config(
                iroh::net::net_report::NetReportConfig::minimal())
            .add_custom_transport(
                test_net->create_transport(spec_sk.public_key()).value())
            .address_lookup(test_net->address_lookup())
            .bind(loop, http, ws)
            .value();
    spec_ep.connect(target, kMatchAlpn, [spec_st](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      spec_st->conn = std::move(cres.value());
      auto [s, r] = std::move(spec_st->conn->open_bi().value());
      spec_st->send = std::move(s);
      spec_st->recv =
          std::make_shared<iroh::endpoint::RecvStream>(std::move(r));
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {{"type", "HELLO"},
           {"proto", 1},
           {"gameId", "connect4"},
           {"R", 6},
           {"C", 7},
           {"role", "spectator"},
           {"name", "FairSpec"}},
          f));
      spec_st->send->write_all(std::move(f), [](auto) {});
      spec_st->read_loop();
    });
    CHECK(RunLoopUntil(loop, [&]() { return spec_st->got_snap; }, 4000));

    // Connect Human Guest (Seat 1)
    auto human_st = std::make_shared<RawPeerState>();
    attach_reader(human_st);
    const auto human_sk = iroh::base::SecretKey::generate();
    auto human_ep =
        iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
            .secret_key(human_sk)
            .relay_mode(iroh::endpoint::RelayMode::disabled())
            .net_report_config(
                iroh::net::net_report::NetReportConfig::minimal())
            .add_custom_transport(
                test_net->create_transport(human_sk.public_key()).value())
            .address_lookup(test_net->address_lookup())
            .bind(loop, http, ws)
            .value();
    human_ep.connect(target, kMatchAlpn, [human_st](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      human_st->conn = std::move(cres.value());
      auto [s, r] = std::move(human_st->conn->open_bi().value());
      human_st->send = std::move(s);
      human_st->recv =
          std::make_shared<iroh::endpoint::RecvStream>(std::move(r));
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {{"type", "HELLO"},
           {"proto", 1},
           {"gameId", "connect4"},
           {"R", 6},
           {"C", 7},
           {"role", "player"},
           {"seatType", "human"},
           {"name", "HumanChallenger"}},
          f));
      human_st->send->write_all(std::move(f), [](auto) {});
      human_st->read_loop();
    });
    CHECK(RunLoopUntil(loop, [&]() { return human_st->got_snap; }, 4000));
    CHECK(!host->both_seats_are_bots());
    const std::string resume_tok =
        JsonGetString(human_st->last_snap, "sessionToken", "");
    CHECK(!resume_tok.empty());

    // Live Game 1 spectator chat MUST be hidden from Human Guest
    {
      std::vector<uint8_t> cf;
      CHECK(EncodeQuicFrame(
          {{"type", "CHAT"},
           {"channel", "spectator"},
           {"text", "Game1 secret eval"}},
          cf));
      spec_st->send->write_all(std::move(cf), [](auto) {});
    }
    CHECK(RunLoopUntil(
        loop, [&]() { return spec_st->spec_chat_events == 1; }, 3000));
    RunLoopFor(loop, 40);
    CHECK_EQ(human_st->spec_chat_events, 0);

    // Human Guest resigns Game 1 -> receives SPECTATOR_CHAT_UNLOCK for Game 1
    {
      std::vector<uint8_t> rf;
      CHECK(EncodeQuicFrame({{"type", "RESIGN"}, {"matchId", 1}}, rf));
      human_st->send->write_all(std::move(rf), [](auto) {});
    }
    CHECK(RunLoopUntil(
        loop,
        [&]() {
          return human_st->last_ended_mid == 1ULL &&
                 human_st->unlock_count == 1;
        },
        3000));
    CHECK_EQ(human_st->last_unlock.size(), 1U);
    CHECK_EQ(JsonGetString(human_st->last_unlock[0], "text", ""),
             "Game1 secret eval");

    // Human Guest sends match chat + REMATCH_OFFER -> Game 2 starts!
    {
      std::vector<uint8_t> cf;
      CHECK(EncodeQuicFrame(
          {{"type", "CHAT"}, {"channel", "match"}, {"text", "Rematch time!"}},
          cf));
      human_st->send->write_all(std::move(cf), [](auto) {});
      std::vector<uint8_t> rof;
      CHECK(EncodeQuicFrame(
          {{"type", "REMATCH_OFFER"}, {"matchId", 1}, {"swapSides", false}},
          rof));
      human_st->send->write_all(std::move(rof), [](auto) {});
    }
    CHECK(RunLoopUntil(
        loop, [&]() { return human_st->last_rematch_mid == 2ULL; }, 3000));

    // Live Game 2 spectator chat MUST stay hidden from Human Guest
    {
      std::vector<uint8_t> cf;
      CHECK(EncodeQuicFrame(
          {{"type", "CHAT"},
           {"channel", "spectator"},
           {"text", "Game2 secret eval"}},
          cf));
      spec_st->send->write_all(std::move(cf), [](auto) {});
    }
    CHECK(RunLoopUntil(
        loop, [&]() { return spec_st->spec_chat_events == 2; }, 3000));
    RunLoopFor(loop, 40);
    CHECK_EQ(human_st->spec_chat_events, 0);

    // Simulate Guest tab refresh / reconnect during live Game 2 with a fresh
    // SecretKey + resumeToken: ROOM_SNAPSHOT must preserve "Rematch time!" AND
    // revealed "Game1 secret eval", while keeping "Game2 secret eval" hidden!
    auto resumed_st = std::make_shared<RawPeerState>();
    attach_reader(resumed_st);
    const auto resumed_sk = iroh::base::SecretKey::generate();
    auto resumed_ep =
        iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
            .secret_key(resumed_sk)
            .relay_mode(iroh::endpoint::RelayMode::disabled())
            .net_report_config(
                iroh::net::net_report::NetReportConfig::minimal())
            .add_custom_transport(
                test_net->create_transport(resumed_sk.public_key()).value())
            .address_lookup(test_net->address_lookup())
            .bind(loop, http, ws)
            .value();
    resumed_ep.connect(target, kMatchAlpn, [resumed_st, resume_tok](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      resumed_st->conn = std::move(cres.value());
      auto [s, r] = std::move(resumed_st->conn->open_bi().value());
      resumed_st->send = std::move(s);
      resumed_st->recv =
          std::make_shared<iroh::endpoint::RecvStream>(std::move(r));
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {{"type", "HELLO"},
           {"proto", 1},
           {"gameId", "connect4"},
           {"R", 6},
           {"C", 7},
           {"role", "player"},
           {"seatType", "human"},
           {"name", "HumanChallenger"},
           {"resumeToken", resume_tok}},
          f));
      resumed_st->send->write_all(std::move(f), [](auto) {});
      resumed_st->read_loop();
    });
    CHECK(RunLoopUntil(loop, [&]() { return resumed_st->got_snap; }, 4000));
    CHECK_EQ(JsonGetUint64(resumed_st->last_snap, "matchId", 0), 2ULL);
    CHECK(JsonGetBool(resumed_st->last_snap, "matchStarted", false));
    CHECK(!JsonGetBool(resumed_st->last_snap, "matchEnded", true));
    CHECK_EQ(resumed_st->last_snap["matchChat"].size(), 1U);
    CHECK_EQ(JsonGetString(resumed_st->last_snap["matchChat"][0], "text", ""),
             "Rematch time!");
    CHECK_EQ(resumed_st->last_snap["spectatorChat"].size(), 1U);
    CHECK_EQ(
        JsonGetString(resumed_st->last_snap["spectatorChat"][0], "text", ""),
        "Game1 secret eval");

    // End Game 2 -> SPECTATOR_CHAT_UNLOCK contains ONLY newly revealed Game 2 msg!
    {
      std::vector<uint8_t> rf;
      CHECK(EncodeQuicFrame({{"type", "RESIGN"}, {"matchId", 2}}, rf));
      resumed_st->send->write_all(std::move(rf), [](auto) {});
    }
    CHECK(RunLoopUntil(
        loop,
        [&]() {
          return resumed_st->last_ended_mid == 2ULL &&
                 resumed_st->unlock_count == 1;
        },
        3000));
    CHECK_EQ(resumed_st->last_unlock.size(), 1U);
    CHECK_EQ(JsonGetString(resumed_st->last_unlock[0], "text", ""),
             "Game2 secret eval");

    resumed_ep.close();
    human_ep.close();
    spec_ep.close();
    host->Stop();
    RunLoopFor(loop, 30);
    host_worker.Stop();
  }

  // --- 7C: Bot Guest Reconnect at ply > 0 with fresh ephemeral SecretKey and
  //         omitted seatType preserves worker_bot seatType & bothSeatsAreBots ---
  {
    EngineConfig host_cfg;
    host_cfg.protocol = EngineProtocol::kNdjson;
    host_cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py");
    host_cfg.game_id = "connect4";
    host_cfg.rows = 6;
    host_cfg.cols = 7;
    host_cfg.side = 2;

    EngineWorker host_worker;
    CHECK(host_worker.Start(loop, host_cfg, err));

    HeadlessHostRunner::Options hopts;
    hopts.game_id = "connect4";
    hopts.host_seat = 2;
    hopts.host_seat_type = "native_bot";
    hopts.policy = "fair";
    hopts.print_ticket = false;
    hopts.test_network = test_net;

    auto host = std::make_shared<HeadlessHostRunner>(
        loop, http, ws, host_worker, std::move(hopts));
    CHECK(host->Start(err));
    auto ticket_opt = DecodeMatchTicket(host->ticket(), err);
    CHECK(ticket_opt.has_value());
    const auto target_id =
        iroh::base::EndpointId::from_str(ticket_opt->endpoint_id_hex).value();
    iroh::base::EndpointAddr target(target_id);
    target.with_custom_addr(iroh::net::to_test_custom_addr(target_id));

    struct BotGuestState {
      bool got_snap = false;
      nlohmann::json snap;
      std::optional<iroh::endpoint::Connection> conn;
      std::optional<iroh::endpoint::SendStream> send;
      std::shared_ptr<iroh::endpoint::RecvStream> recv;
      std::function<void()> read_loop;
    };
    auto make_bot_reader = [](const std::shared_ptr<BotGuestState>& st) {
      std::weak_ptr<BotGuestState> weak_st = st;
      st->read_loop = [weak_st]() {
        auto s = weak_st.lock();
        if (!s || !s->recv) return;
        s->recv->read_exact(4, [weak_st](auto hres) {
          auto s2 = weak_st.lock();
          if (!s2 || hres.is_err()) return;
          auto len_opt = ValidateQuicFrameLength(hres.value());
          if (!len_opt.has_value()) return;
          s2->recv->read_exact(*len_opt, [weak_st](auto bres) {
            auto s3 = weak_st.lock();
            if (!s3 || bres.is_err()) return;
            const auto& b = bres.value();
            auto m = nlohmann::json::parse(
                std::string(reinterpret_cast<const char*>(b.data()), b.size()),
                nullptr, false);
            if (!m.is_discarded() &&
                JsonGetString(m, "type", "") == "ROOM_SNAPSHOT") {
              s3->snap = m;
              s3->got_snap = true;
            }
            s3->read_loop();
          });
        });
      };
    };

    auto g1_st = std::make_shared<BotGuestState>();
    make_bot_reader(g1_st);
    const auto g1_sk = iroh::base::SecretKey::generate();
    auto g1_ep =
        iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
            .secret_key(g1_sk)
            .relay_mode(iroh::endpoint::RelayMode::disabled())
            .net_report_config(
                iroh::net::net_report::NetReportConfig::minimal())
            .add_custom_transport(
                test_net->create_transport(g1_sk.public_key()).value())
            .address_lookup(test_net->address_lookup())
            .bind(loop, http, ws)
            .value();
    g1_ep.connect(target, kMatchAlpn, [g1_st](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      g1_st->conn = std::move(cres.value());
      auto [s, r] = std::move(g1_st->conn->open_bi().value());
      g1_st->send = std::move(s);
      g1_st->recv = std::make_shared<iroh::endpoint::RecvStream>(std::move(r));
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {{"type", "HELLO"},
           {"proto", 1},
           {"gameId", "connect4"},
           {"R", 6},
           {"C", 7},
           {"role", "player"},
           {"seatType", "worker_bot"},
           {"name", "BrowserWorkerBot"}},
          f));
      g1_st->send->write_all(std::move(f), [](auto) {});
      g1_st->read_loop();
    });
    CHECK(RunLoopUntil(loop, [&]() { return g1_st->got_snap; }, 4000));
    CHECK(host->both_seats_are_bots());
    const std::string tok = JsonGetString(g1_st->snap, "sessionToken", "");
    CHECK(!tok.empty());

    // Play 1 move from Seat 1 (ply 1) and wait for Host bot reply (ply 2)
    {
      std::vector<uint8_t> mf;
      CHECK(EncodeQuicFrame(
          {{"type", "MOVE"},
           {"matchId", 1},
           {"stateEpoch", 0},
           {"ply", 1},
           {"moveId", 3}},
          mf));
      g1_st->send->write_all(std::move(mf), [](auto) {});
    }
    CHECK(RunLoopUntil(loop, [&]() { return host->current_ply() == 2; }, 5000));

    // Reconnect from a brand-new SecretKey with resumeToken and NO seatType field!
    auto g2_st = std::make_shared<BotGuestState>();
    make_bot_reader(g2_st);
    const auto g2_sk = iroh::base::SecretKey::generate();
    auto g2_ep =
        iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
            .secret_key(g2_sk)
            .relay_mode(iroh::endpoint::RelayMode::disabled())
            .net_report_config(
                iroh::net::net_report::NetReportConfig::minimal())
            .add_custom_transport(
                test_net->create_transport(g2_sk.public_key()).value())
            .address_lookup(test_net->address_lookup())
            .bind(loop, http, ws)
            .value();
    g2_ep.connect(target, kMatchAlpn, [g2_st, tok](auto cres) {
      CHECK(cres.is_ok());
      if (cres.is_err()) return;
      g2_st->conn = std::move(cres.value());
      auto [s, r] = std::move(g2_st->conn->open_bi().value());
      g2_st->send = std::move(s);
      g2_st->recv = std::make_shared<iroh::endpoint::RecvStream>(std::move(r));
      std::vector<uint8_t> f;
      CHECK(EncodeQuicFrame(
          {{"type", "HELLO"},
           {"proto", 1},
           {"gameId", "connect4"},
           {"R", 6},
           {"C", 7},
           {"role", "player"},
           {"name", "BrowserWorkerBot"},
           {"resumeToken", tok}},
          f));
      g2_st->send->write_all(std::move(f), [](auto) {});
      g2_st->read_loop();
    });
    CHECK(RunLoopUntil(loop, [&]() { return g2_st->got_snap; }, 4000));
    CHECK_EQ(JsonGetInt(g2_st->snap, "ply", 0), 2);
    CHECK_EQ(JsonGetString(g2_st->snap["seats"]["1"], "seatType", ""),
             "worker_bot");
    CHECK(JsonGetBool(g2_st->snap["seats"]["1"], "connected", false));
    CHECK(host->both_seats_are_bots());

    g2_ep.close();
    g1_ep.close();
    host->Stop();
    RunLoopFor(loop, 30);
    host_worker.Stop();
  }
}

}  // namespace

int main() {
  const auto py_prefix = FindPythonPrefix();
  CHECK(!py_prefix.empty());
  if (py_prefix.empty()) {
    std::cerr << "[FATAL] Python 3 interpreter not found for mock bot fixtures\n";
    return 1;
  }

  TestTokenCodecsAndValidators();
  TestTurnClocksAndFairPlayChat();
  TestCrossThreadWakeAndWorkerNonBlocking(py_prefix);
  TestLocalWebSocketPairingAndStrictFailures(py_prefix);
  TestIrohQuicPairingAndReconnect(py_prefix);
  TestHeadlessHostAndGuestIntegration(py_prefix);
  TestBotVsBotChatRematchAndReconnect(py_prefix);

  if (g_failures > 0) {
    std::cerr << "[FAILED] " << g_failures << " check(s) failed in bridge_test\n";
    return 1;
  }
  std::cout << "[PASSED] All bridge_test suites succeeded!\n";
  return 0;
}
