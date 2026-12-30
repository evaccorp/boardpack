#include "iroh/io/native.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include <openssl/rand.h>

#include "iroh/io/codec.hpp"
#include "src/io/native/loop_control.hpp"
#include "src/io/native/non_blocking_stream.hpp"

namespace iroh::io {

namespace {

constexpr size_t kDefaultMaxWsMessageBytes = 1024 * 1024;
constexpr int64_t kCloseFlushTimeoutMs = 1000;

bool HasSecWebSocketPrefix(std::string_view name) {
  static constexpr std::string_view kPrefix = "sec-websocket-";
  return name.size() >= kPrefix.size() &&
         AsciiEqualsIgnoreCase(name.substr(0, kPrefix.size()), kPrefix);
}

class NativeWebSocketState final
    : public std::enable_shared_from_this<NativeWebSocketState> {
 public:
  NativeWebSocketState(
      std::shared_ptr<native_detail::LoopControl> loop_control,
      std::weak_ptr<native_detail::ClientOpTracker> op_tracker,
      WsConnectOptions options, bool effective_block_private_ips,
      WsCallbacks callbacks)
      : loop_control_(std::move(loop_control)),
        op_tracker_(std::move(op_tracker)),
        options_(std::move(options)),
        block_private_ips_(effective_block_private_ips),
        callbacks_(std::move(callbacks)),
        upgrade_parser_(/*is_head_request=*/false),
        decoder_(options_.max_message_size > 0 ? options_.max_message_size
                                               : kDefaultMaxWsMessageBytes) {}

  void start() {
    auto self = shared_from_this();
    NativeEventLoop* lp = live_loop();
    if (!lp) {
      state_ = State::kClosed;
      auto on_error = std::move(callbacks_.on_error);
      callbacks_ = {};
      if (on_error) on_error("NativeEventLoop is destroyed");
      return;
    }

    // Track weak abort hooks on both loop and client so teardown closes
    // sockets/timers cleanly without keeping an open handle alive artificially.
    {
      std::weak_ptr<NativeWebSocketState> weak = self;
      loop_op_id_ = loop_control_->register_active_op([weak]() {
        if (auto s = weak.lock()) s->abort_for_teardown();
      });
      if (auto tracker = op_tracker_.lock()) {
        client_op_id_ = tracker->add([weak]() {
          if (auto s = weak.lock()) s->abort_for_teardown();
        });
      }
    }

    std::string parse_err;
    auto parsed = ParseUrl(options_.url, &parse_err);
    if (!parsed.has_value() ||
        (parsed->scheme != "ws" && parsed->scheme != "wss")) {
      fail_async(parse_err.empty() ? "WebSocket URL must use ws:// or wss://"
                                   : parse_err);
      return;
    }
    url_ = std::move(*parsed);

    // Validate auth_token, subprotocols (including duplicates), and
    // extra_headers (IO-15) to prevent header injection/smuggling.
    if (!options_.auth_token.empty() &&
        !IsValidHttpHeaderValue(options_.auth_token)) {
      fail_async("Invalid characters in WebSocket auth_token");
      return;
    }
    {
      std::unordered_set<std::string> seen_protos;
      for (const auto& proto : options_.subprotocols) {
        if (!IsValidHttpToken(proto)) {
          fail_async("Invalid WebSocket subprotocol token");
          return;
        }
        if (!seen_protos.insert(proto).second) {
          fail_async("Duplicate WebSocket subprotocol token");
          return;
        }
      }
    }

    std::string hdr_err;
    if (!ValidateHttpHeaders(options_.extra_headers, &hdr_err)) {
      fail_async(hdr_err);
      return;
    }
    size_t auth_header_count = 0;
    for (const auto& h : options_.extra_headers) {
      if (AsciiEqualsIgnoreCase(h.name, "Host") ||
          AsciiEqualsIgnoreCase(h.name, "Upgrade") ||
          AsciiEqualsIgnoreCase(h.name, "Connection") ||
          AsciiEqualsIgnoreCase(h.name, "Transfer-Encoding") ||
          AsciiEqualsIgnoreCase(h.name, "Content-Length") ||
          HasSecWebSocketPrefix(h.name)) {
        fail_async("Forbidden WebSocket handshake extra header: " + h.name);
        return;
      }
      if (AsciiEqualsIgnoreCase(h.name, "Authorization")) {
        ++auth_header_count;
        if (!options_.auth_token.empty()) {
          fail_async(
              "Conflicting Authorization extra header when auth_token is set");
          return;
        }
        if (auth_header_count > 1) {
          fail_async("Duplicate Authorization header in WebSocket options");
          return;
        }
      }
    }

    if (options_.timeout_ms > 0) {
      std::weak_ptr<NativeWebSocketState> weak = self;
      connect_timer_ = lp->schedule_after(options_.timeout_ms, [weak]() {
        if (auto s = weak.lock()) {
          s->connect_timer_ = kInvalidTimerId;
          if (s->state_ == State::kConnecting ||
              s->state_ == State::kUpgrading) {
            s->fail_now("WebSocket handshake timed out");
          }
        }
      });
    }

    // Capture weak_ptr in NonBlockingStream callbacks to break strong cycles
    // (IO-22 / CROSS-39).
    std::weak_ptr<NativeWebSocketState> weak = self;
    native_detail::NonBlockingStream::Callbacks cbs;
    cbs.on_connected = [weak]() {
      if (auto s = weak.lock()) s->on_transport_connected();
    };
    cbs.on_data = [weak](std::span<const uint8_t> d) {
      if (auto s = weak.lock()) s->on_data(d);
    };
    cbs.on_eof = [weak]() {
      if (auto s = weak.lock()) s->on_eof();
    };
    cbs.on_error = [weak](IoError err) {
      if (auto s = weak.lock()) s->on_stream_error(std::move(err));
    };
    cbs.on_write_drained = [weak]() {
      if (auto s = weak.lock()) s->on_write_drained();
    };

    state_ = State::kConnecting;
    stream_ = std::make_shared<native_detail::NonBlockingStream>(
        lp, std::move(cbs));
    in_start_ = true;
    stream_->connect(url_, options_.timeout_ms, options_.insecure_skip_verify,
                     block_private_ips_);
    in_start_ = false;
  }

  bool send_binary(std::span<const uint8_t> data) {
    if (state_ != State::kOpen || !stream_) return false;
    return send_frame(WsOpcode::kBinary, data);
  }

  void close(uint16_t code, std::string_view reason) {
    auto self = shared_from_this();
    if (state_ == State::kClosed || state_ == State::kClosing) return;

    // Clear user callbacks immediately on local close.
    WsCallbacks old_cbs = std::move(callbacks_);
    callbacks_ = {};
    (void)old_cbs;

    if (state_ == State::kOpen && stream_ && !close_sent_) {
      close_sent_ = true;
      if (code == 1005) {
        (void)send_frame(WsOpcode::kClose, {});
      } else {
        auto payload = EncodeWsClosePayload(code, reason);
        (void)send_frame(WsOpcode::kClose, payload);
      }
      // If the Close frame is queued behind backpressure, transition to
      // kClosing (is_open() == false) and flush asynchronously up to 1000ms
      // (IO-21).
      if (state_ == State::kOpen && stream_ && stream_->is_open() &&
          stream_->has_pending_writes()) {
        enter_closing_flush();
        return;
      }
    }

    finish_close(code, reason, /*invoke_callback=*/false);
  }

  // Invoked by ~NativeWebSocketHandle() when the caller drops its last handle.
  // No-op if already kClosing (preserves queued Close flush) or kClosed.
  void on_handle_dropped() {
    if (state_ == State::kClosed || state_ == State::kClosing) return;
    close(1000, "");
  }

  bool is_open() const { return state_ == State::kOpen; }

  void abort_for_teardown() {
    auto self = shared_from_this();
    aborted_ = true;
    state_ = State::kClosed;
    WsCallbacks old_cbs = std::move(callbacks_);
    callbacks_ = {};
    cleanup_transport();
    unregister_tracking();
    (void)old_cbs;
  }

 private:
  enum class State {
    kIdle,
    kConnecting,
    kUpgrading,
    kOpen,
    kClosing,
    kClosed,
  };

  NativeEventLoop* live_loop() const {
    return loop_control_ ? loop_control_->live_loop() : nullptr;
  }

  void enter_closing_flush() {
    auto self = shared_from_this();
    state_ = State::kClosing;
    if (connect_timer_ != kInvalidTimerId) {
      if (auto* lp = live_loop()) lp->cancel_timer(connect_timer_);
      connect_timer_ = kInvalidTimerId;
    }

    NativeEventLoop* lp = live_loop();
    if (!lp || !loop_control_ || !loop_control_->alive) {
      abort_for_teardown();
      return;
    }

    // Hold strong ownership in NativeEventLoop's bounded closing-WS queue
    // (max 64, aborting oldest on overflow) until writes drain or 1000ms timer.
    closing_ws_id_ = loop_control_->register_closing_ws(
        [self]() { self->abort_for_teardown(); });
    if (closing_ws_id_ == 0) {
      abort_for_teardown();
      return;
    }

    std::weak_ptr<NativeWebSocketState> weak = self;
    close_flush_timer_ = lp->schedule_after(kCloseFlushTimeoutMs, [weak]() {
      if (auto s = weak.lock()) {
        s->close_flush_timer_ = kInvalidTimerId;
        if (s->state_ == State::kClosing) {
          s->abort_for_teardown();
        }
      }
    });
  }

  bool send_frame(WsOpcode opcode, std::span<const uint8_t> payload) {
    if (!stream_) return false;
    std::array<uint8_t, 4> mask{};
    if (RAND_bytes(mask.data(), static_cast<int>(mask.size())) != 1) {
      fail_now("CSPRNG failure generating WebSocket frame mask");
      return false;
    }
    auto frame = EncodeWsClientFrame(opcode, payload, mask, /*fin=*/true);
    return stream_->write(frame);
  }

  void on_transport_connected() {
    if (state_ != State::kConnecting) return;
    state_ = State::kUpgrading;

    std::array<uint8_t, 16> raw_key{};
    if (RAND_bytes(raw_key.data(), static_cast<int>(raw_key.size())) != 1) {
      fail_now("CSPRNG failure generating Sec-WebSocket-Key");
      return;
    }
    ws_key_ = Base64Encode(raw_key);

    std::string req;
    req.reserve(256);
    req.append("GET ");
    req.append(url_.target);
    req.append(" HTTP/1.1\r\nHost: ");
    req.append(url_.host_header());
    req.append("\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n");
    req.append("Sec-WebSocket-Key: ");
    req.append(ws_key_);
    req.append("\r\nSec-WebSocket-Version: 13\r\n");

    if (!options_.subprotocols.empty()) {
      req.append("Sec-WebSocket-Protocol: ");
      for (size_t i = 0; i < options_.subprotocols.size(); ++i) {
        if (i > 0) req.append(", ");
        req.append(options_.subprotocols[i]);
      }
      req.append("\r\n");
    }
    if (!options_.auth_token.empty()) {
      req.append("Authorization: Bearer ");
      req.append(options_.auth_token);
      req.append("\r\n");
    }
    for (const auto& h : options_.extra_headers) {
      req.append(h.name);
      req.append(": ");
      req.append(h.value);
      req.append("\r\n");
    }
    req.append("\r\n");

    if (stream_) {
      stream_->write(std::span<const uint8_t>(
          reinterpret_cast<const uint8_t*>(req.data()), req.size()));
    }
  }

  void on_data(std::span<const uint8_t> data) {
    auto self = shared_from_this();
    if (state_ == State::kClosed || state_ == State::kClosing) return;

    if (state_ == State::kUpgrading) {
      if (!upgrade_parser_.feed(data)) {
        fail_now("WebSocket upgrade parse error: " +
                 upgrade_parser_.error().message);
        return;
      }
      if (!upgrade_parser_.headers_complete()) return;

      if (upgrade_parser_.status_code() != 101) {
        fail_now("WebSocket upgrade rejected with HTTP " +
                 std::to_string(upgrade_parser_.status_code()));
        return;
      }

      // Inspect ALL 101 response headers (IO-16).
      bool has_upgrade_conn = false;
      bool has_upgrade_ws = false;
      bool invalid_upgrade_hdr = false;
      size_t accept_count = 0;
      std::string accept_value;
      size_t proto_header_count = 0;
      std::string selected_proto;

      for (const auto& h : upgrade_parser_.headers()) {
        if (AsciiEqualsIgnoreCase(h.name, "Sec-WebSocket-Extensions")) {
          fail_now("Server returned unrequested Sec-WebSocket-Extensions");
          return;
        }
        if (AsciiEqualsIgnoreCase(h.name, "Transfer-Encoding")) {
          fail_now("Forbidden Transfer-Encoding in WebSocket 101 response");
          return;
        }
        if (AsciiEqualsIgnoreCase(h.name, "Content-Length")) {
          size_t cl = 0;
          auto [p, ec] = std::from_chars(
              h.value.data(), h.value.data() + h.value.size(), cl);
          if (ec != std::errc{} || p != h.value.data() + h.value.size() ||
              cl != 0) {
            fail_now(
                "Forbidden non-zero Content-Length in WebSocket 101 response");
            return;
          }
        }
        if (AsciiEqualsIgnoreCase(h.name, "Connection")) {
          if (AsciiContainsTokenIgnoreCase(h.value, "upgrade")) {
            has_upgrade_conn = true;
          }
        }
        if (AsciiEqualsIgnoreCase(h.name, "Upgrade")) {
          size_t pos = 0;
          bool saw_any = false;
          while (pos <= h.value.size()) {
            const size_t comma = h.value.find(',', pos);
            std::string_view tok =
                (comma == std::string_view::npos)
                    ? std::string_view(h.value).substr(pos)
                    : std::string_view(h.value).substr(pos, comma - pos);
            while (!tok.empty() &&
                   (tok.front() == ' ' || tok.front() == '\t')) {
              tok.remove_prefix(1);
            }
            while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) {
              tok.remove_suffix(1);
            }
            if (tok.empty() || !AsciiEqualsIgnoreCase(tok, "websocket")) {
              invalid_upgrade_hdr = true;
            } else {
              saw_any = true;
              has_upgrade_ws = true;
            }
            if (comma == std::string_view::npos) break;
            pos = comma + 1;
          }
          if (!saw_any) invalid_upgrade_hdr = true;
        }
        if (AsciiEqualsIgnoreCase(h.name, "Sec-WebSocket-Accept")) {
          ++accept_count;
          accept_value = h.value;
        }
        if (AsciiEqualsIgnoreCase(h.name, "Sec-WebSocket-Protocol")) {
          ++proto_header_count;
          selected_proto = h.value;
        }
      }

      if (!has_upgrade_ws || invalid_upgrade_hdr || !has_upgrade_conn ||
          accept_count != 1 ||
          accept_value != ComputeWebSocketAccept(ws_key_)) {
        fail_now("Invalid RFC 6455 WebSocket upgrade response headers");
        return;
      }

      if (proto_header_count > 1) {
        fail_now("Duplicate Sec-WebSocket-Protocol response headers");
        return;
      }
      if (proto_header_count == 1) {
        if (selected_proto.empty() ||
            std::find(options_.subprotocols.begin(),
                      options_.subprotocols.end(),
                      selected_proto) == options_.subprotocols.end()) {
          fail_now("Server selected unrequested WebSocket subprotocol");
          return;
        }
      }

      if (connect_timer_ != kInvalidTimerId) {
        if (auto* lp = live_loop()) lp->cancel_timer(connect_timer_);
        connect_timer_ = kInvalidTimerId;
      }

      // Copy leftover bytes before invoking on_open (server may have sent
      // ServerChallenge in the same TLS record as HTTP 101).
      std::vector<uint8_t> trailing(upgrade_parser_.leftover().begin(),
                                    upgrade_parser_.leftover().end());

      state_ = State::kOpen;
      auto on_open = callbacks_.on_open;
      if (on_open) {
        on_open(selected_proto);
      }

      if (state_ == State::kOpen && !trailing.empty()) {
        process_ws_bytes(trailing);
      }
      return;
    }

    if (state_ == State::kOpen) {
      process_ws_bytes(data);
    }
  }

  void process_ws_bytes(std::span<const uint8_t> data) {
    std::vector<WsDecodedMessage> msgs;
    if (!decoder_.feed(data, &msgs)) {
      fail_now(decoder_.error().message);
      return;
    }

    for (const auto& msg : msgs) {
      if (state_ != State::kOpen) break;
      switch (msg.opcode) {
        case WsOpcode::kBinary: {
          auto on_binary = callbacks_.on_binary;
          if (on_binary) {
            on_binary(msg.payload);
          }
          break;
        }
        case WsOpcode::kText: {
          auto on_text = callbacks_.on_text;
          if (on_text) {
            on_text(std::string_view(
                reinterpret_cast<const char*>(msg.payload.data()),
                msg.payload.size()));
          }
          break;
        }
        case WsOpcode::kPing:
          // RFC 6455 §5.5.3: respond to server Ping with Pong echoing payload.
          send_frame(WsOpcode::kPong, msg.payload);
          break;
        case WsOpcode::kPong:
          break;
        case WsOpcode::kClose: {
          if (!close_sent_) {
            close_sent_ = true;
            // RFC 6455 §7.4.1: status code 1005 MUST NOT be set on the wire.
            if (msg.close_code == 1005) {
              (void)send_frame(WsOpcode::kClose, {});
            } else {
              auto payload =
                  EncodeWsClosePayload(msg.close_code, msg.close_reason);
              (void)send_frame(WsOpcode::kClose, payload);
            }
          }
          if (state_ == State::kOpen && stream_ && stream_->is_open() &&
              stream_->has_pending_writes()) {
            auto on_close = std::move(callbacks_.on_close);
            callbacks_ = {};
            enter_closing_flush();
            if (on_close) on_close(msg.close_code, msg.close_reason);
            return;
          }
          finish_close(msg.close_code, msg.close_reason,
                       /*invoke_callback=*/true);
          return;
        }
        case WsOpcode::kContinuation:
          break;
      }
    }
  }

  void on_write_drained() {
    if (state_ == State::kClosing) {
      abort_for_teardown();
    }
  }

  void on_stream_error(IoError err) {
    if (state_ == State::kClosing) {
      abort_for_teardown();
      return;
    }
    fail_now(err.message);
  }

  void on_eof() {
    if (state_ == State::kClosed) return;
    if (state_ == State::kClosing) {
      abort_for_teardown();
      return;
    }
    if (state_ != State::kOpen) {
      fail_now("Connection closed during WebSocket handshake");
      return;
    }
    finish_close(1006, "abnormal closure", /*invoke_callback=*/true);
  }

  void fail_async(std::string err) {
    auto self = shared_from_this();
    state_ = State::kClosed;
    auto on_error = std::move(callbacks_.on_error);
    callbacks_ = {};
    cleanup_transport();
    if (on_error) {
      if (auto* lp = live_loop()) {
        lp->post([self, on_error = std::move(on_error),
                  err = std::move(err)]() {
          self->unregister_tracking();
          if (!self->aborted_ && on_error) {
            on_error(err);
          }
        });
        return;
      }
    }
    unregister_tracking();
  }

  void fail_now(std::string err) {
    if (in_start_) {
      fail_async(std::move(err));
      return;
    }
    auto self = shared_from_this();
    if (state_ == State::kClosed) return;
    state_ = State::kClosed;
    auto on_error = std::move(callbacks_.on_error);
    callbacks_ = {};
    cleanup_transport();
    unregister_tracking();
    if (!aborted_ && on_error) on_error(err);
  }

  void finish_close(uint16_t code, std::string_view reason,
                    bool invoke_callback) {
    auto self = shared_from_this();
    if (state_ == State::kClosed) return;
    state_ = State::kClosed;
    auto on_close = std::move(callbacks_.on_close);
    callbacks_ = {};
    cleanup_transport();
    unregister_tracking();
    if (!aborted_ && invoke_callback && on_close) {
      on_close(code, reason);
    }
  }

  void cleanup_transport() {
    if (connect_timer_ != kInvalidTimerId) {
      if (auto* lp = live_loop()) lp->cancel_timer(connect_timer_);
      connect_timer_ = kInvalidTimerId;
    }
    if (close_flush_timer_ != kInvalidTimerId) {
      if (auto* lp = live_loop()) lp->cancel_timer(close_flush_timer_);
      close_flush_timer_ = kInvalidTimerId;
    }
    if (stream_) {
      stream_->close();
      stream_.reset();
    }
  }

  void unregister_tracking() {
    if (closing_ws_id_ != 0) {
      const uint64_t id = closing_ws_id_;
      closing_ws_id_ = 0;
      if (loop_control_ && loop_control_->alive) {
        loop_control_->unregister_closing_ws(id);
      }
    }
    if (loop_op_id_ != 0) {
      const uint64_t id = loop_op_id_;
      loop_op_id_ = 0;
      if (loop_control_ && loop_control_->alive) {
        loop_control_->unregister_active_op(id);
      }
    }
    if (client_op_id_ != 0) {
      const uint64_t id = client_op_id_;
      client_op_id_ = 0;
      if (auto tracker = op_tracker_.lock()) {
        tracker->remove(id);
      }
    }
  }

  std::shared_ptr<native_detail::LoopControl> loop_control_;
  std::weak_ptr<native_detail::ClientOpTracker> op_tracker_;
  WsConnectOptions options_;
  bool block_private_ips_ = false;
  ParsedUrl url_;
  WsCallbacks callbacks_;
  State state_ = State::kIdle;
  std::string ws_key_;
  HttpResponseParser upgrade_parser_;
  WsFrameDecoder decoder_;
  std::shared_ptr<native_detail::NonBlockingStream> stream_;
  TimerId connect_timer_ = kInvalidTimerId;
  TimerId close_flush_timer_ = kInvalidTimerId;
  uint64_t loop_op_id_ = 0;
  uint64_t client_op_id_ = 0;
  uint64_t closing_ws_id_ = 0;
  bool close_sent_ = false;
  bool in_start_ = false;
  bool aborted_ = false;
};

// External RAII WebSocket handle (mirroring WasmWebSocketHandle). Dropping an
// open handle triggers graceful close(1000, ""); dropping an already-kClosing
// handle is a no-op so an explicit close() finishes its bounded 1000ms flush.
class NativeWebSocketHandle final : public WebSocketConnection {
 public:
  explicit NativeWebSocketHandle(std::shared_ptr<NativeWebSocketState> state)
      : state_(std::move(state)) {}

  ~NativeWebSocketHandle() override {
    if (state_) {
      state_->on_handle_dropped();
    }
  }

  bool send_binary(std::span<const uint8_t> data) override {
    return state_ && state_->send_binary(data);
  }

  void close(uint16_t code, std::string_view reason) override {
    if (state_) {
      state_->close(code, reason);
    }
  }

  bool is_open() const override { return state_ && state_->is_open(); }

 private:
  std::shared_ptr<NativeWebSocketState> state_;
};

}  // namespace

NativeWebSocketClient::NativeWebSocketClient(NativeEventLoop* loop)
    : loop_(loop),
      loop_control_(loop ? loop->loop_control() : nullptr),
      op_tracker_(std::make_shared<native_detail::ClientOpTracker>()) {}

NativeWebSocketClient::~NativeWebSocketClient() {
  if (op_tracker_) {
    op_tracker_->abort_all();
  }
}

std::shared_ptr<WebSocketConnection> NativeWebSocketClient::connect(
    WsConnectOptions options, WsCallbacks callbacks) {
  const bool effective_block_private =
      block_private_ips_ || options.block_private_ips;
  auto state = std::make_shared<NativeWebSocketState>(
      loop_control_, op_tracker_, std::move(options), effective_block_private,
      std::move(callbacks));
  auto handle = std::make_shared<NativeWebSocketHandle>(state);
  state->start();
  return handle;
}

}  // namespace iroh::io
