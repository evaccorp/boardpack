#include "iroh/io/native.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <openssl/rand.h>

#include "iroh/io/codec.hpp"
#include "src/io/native/non_blocking_stream.hpp"

namespace iroh::io {

namespace {

class NativeWebSocketConn final
    : public WebSocketConnection,
      public std::enable_shared_from_this<NativeWebSocketConn> {
 public:
  NativeWebSocketConn(NativeEventLoop* loop, WsConnectOptions options,
                      WsCallbacks callbacks)
      : loop_(loop),
        options_(std::move(options)),
        callbacks_(std::move(callbacks)),
        upgrade_parser_(/*is_head_request=*/false),
        decoder_(options_.max_message_size) {}

  void start() {
    auto self = shared_from_this();
    std::string parse_err;
    auto parsed = ParseUrl(options_.url, &parse_err);
    if (!parsed.has_value() ||
        (parsed->scheme != "ws" && parsed->scheme != "wss")) {
      fail_async(parse_err.empty() ? "WebSocket URL must use ws:// or wss://"
                                   : parse_err);
      return;
    }
    url_ = std::move(*parsed);

    // Validate auth_token, subprotocols, and extra_headers to prevent CRLF /
    // HTTP header injection and request smuggling.
    if (!options_.auth_token.empty() &&
        !IsValidHttpHeaderValue(options_.auth_token)) {
      fail_async("Invalid characters in WebSocket auth_token");
      return;
    }
    for (const auto& proto : options_.subprotocols) {
      if (!IsValidHttpToken(proto)) {
        fail_async("Invalid WebSocket subprotocol token");
        return;
      }
    }
    std::string hdr_err;
    if (!ValidateHttpHeaders(options_.extra_headers, &hdr_err)) {
      fail_async(hdr_err);
      return;
    }

    if (options_.timeout_ms > 0) {
      std::weak_ptr<NativeWebSocketConn> weak = self;
      connect_timer_ = loop_->schedule_after(options_.timeout_ms, [weak]() {
        if (auto s = weak.lock()) {
          s->connect_timer_ = kInvalidTimerId;
          if (s->state_ != State::kOpen && s->state_ != State::kClosed) {
            s->fail_now("WebSocket handshake timed out");
          }
        }
      });
    }

    native_detail::NonBlockingStream::Callbacks cbs;
    cbs.on_connected = [self]() { self->on_transport_connected(); };
    cbs.on_data = [self](std::span<const uint8_t> d) { self->on_data(d); };
    cbs.on_eof = [self]() { self->on_eof(); };
    cbs.on_error = [self](IoError err) { self->fail_now(err.message); };

    state_ = State::kConnecting;
    stream_ = std::make_shared<native_detail::NonBlockingStream>(
        loop_, std::move(cbs));
    in_start_ = true;
    stream_->connect(url_, options_.timeout_ms, options_.insecure_skip_verify);
    in_start_ = false;
  }

  bool send_binary(std::span<const uint8_t> data) override {
    if (state_ != State::kOpen || !stream_) return false;
    return send_frame(WsOpcode::kBinary, data);
  }

  void close(uint16_t code, std::string_view reason) override {
    if (state_ == State::kClosed) return;
    if (state_ == State::kOpen && stream_ && !close_sent_) {
      close_sent_ = true;
      if (code == 1005) {
        send_frame(WsOpcode::kClose, {});
      } else {
        auto payload = EncodeWsClosePayload(code, reason);
        send_frame(WsOpcode::kClose, payload);
      }
    }
    finish_close(code, reason, /*invoke_callback=*/false);
  }

  bool is_open() const override { return state_ == State::kOpen; }

 private:
  enum class State {
    kIdle,
    kConnecting,
    kUpgrading,
    kOpen,
    kClosed,
  };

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

    std::ostringstream oss;
    oss << "GET " << url_.target << " HTTP/1.1\r\n"
        << "Host: " << url_.host_header() << "\r\n"
        << "Upgrade: websocket\r\n"
        << "Connection: Upgrade\r\n"
        << "Sec-WebSocket-Key: " << ws_key_ << "\r\n"
        << "Sec-WebSocket-Version: 13\r\n";

    if (!options_.subprotocols.empty()) {
      oss << "Sec-WebSocket-Protocol: ";
      for (size_t i = 0; i < options_.subprotocols.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << options_.subprotocols[i];
      }
      oss << "\r\n";
    }
    if (!options_.auth_token.empty()) {
      oss << "Authorization: Bearer " << options_.auth_token << "\r\n";
    }
    for (const auto& h : options_.extra_headers) {
      oss << h.name << ": " << h.value << "\r\n";
    }
    oss << "\r\n";

    const std::string req = oss.str();
    stream_->write(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(req.data()), req.size()));
  }

  void on_data(std::span<const uint8_t> data) {
    auto self = shared_from_this();
    if (state_ == State::kClosed) return;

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
      const auto upgrade_hdr = upgrade_parser_.header("Upgrade");
      const auto conn_hdr = upgrade_parser_.header("Connection");
      const auto accept_hdr = upgrade_parser_.header("Sec-WebSocket-Accept");
      if (!upgrade_hdr.has_value() ||
          !AsciiEqualsIgnoreCase(*upgrade_hdr, "websocket") ||
          !conn_hdr.has_value() ||
          !AsciiContainsTokenIgnoreCase(*conn_hdr, "upgrade") ||
          !accept_hdr.has_value() ||
          *accept_hdr != ComputeWebSocketAccept(ws_key_)) {
        fail_now("Invalid RFC 6455 WebSocket upgrade response headers");
        return;
      }

      std::string selected_proto;
      size_t proto_header_count = 0;
      for (const auto& h : upgrade_parser_.headers()) {
        if (AsciiEqualsIgnoreCase(h.name, "Sec-WebSocket-Protocol")) {
          ++proto_header_count;
          selected_proto = h.value;
        }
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
        loop_->cancel_timer(connect_timer_);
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
        case WsOpcode::kClose:
          if (!close_sent_) {
            close_sent_ = true;
            // RFC 6455 §7.4.1: status code 1005 MUST NOT be set on the wire.
            if (msg.close_code == 1005) {
              send_frame(WsOpcode::kClose, {});
            } else {
              auto payload =
                  EncodeWsClosePayload(msg.close_code, msg.close_reason);
              send_frame(WsOpcode::kClose, payload);
            }
          }
          finish_close(msg.close_code, msg.close_reason,
                       /*invoke_callback=*/true);
          return;
        case WsOpcode::kContinuation:
          break;
      }
    }
  }

  void on_eof() {
    if (state_ == State::kClosed) return;
    if (state_ != State::kOpen) {
      fail_now("Connection closed during WebSocket handshake");
      return;
    }
    finish_close(1006, "abnormal closure", /*invoke_callback=*/true);
  }

  void fail_async(std::string err) {
    auto self = shared_from_this();
    state_ = State::kClosed;
    cleanup();
    loop_->post([self, err = std::move(err)]() {
      if (self->callbacks_.on_error) {
        self->callbacks_.on_error(err);
      }
      self->callbacks_ = {};
    });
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
    cleanup();
    if (on_error) on_error(err);
  }

  void finish_close(uint16_t code, std::string_view reason,
                    bool invoke_callback) {
    auto self = shared_from_this();
    if (state_ == State::kClosed) return;
    state_ = State::kClosed;
    auto on_close = std::move(callbacks_.on_close);
    callbacks_ = {};
    cleanup();
    if (invoke_callback && on_close) {
      on_close(code, reason);
    }
  }

  void cleanup() {
    if (connect_timer_ != kInvalidTimerId) {
      loop_->cancel_timer(connect_timer_);
      connect_timer_ = kInvalidTimerId;
    }
    if (stream_) {
      stream_->close();
      stream_.reset();
    }
  }

  NativeEventLoop* loop_ = nullptr;
  WsConnectOptions options_;
  ParsedUrl url_;
  WsCallbacks callbacks_;
  State state_ = State::kIdle;
  std::string ws_key_;
  HttpResponseParser upgrade_parser_;
  WsFrameDecoder decoder_;
  std::shared_ptr<native_detail::NonBlockingStream> stream_;
  TimerId connect_timer_ = kInvalidTimerId;
  bool close_sent_ = false;
  bool in_start_ = false;
};

}  // namespace

NativeWebSocketClient::NativeWebSocketClient(NativeEventLoop* loop)
    : loop_(loop) {}
NativeWebSocketClient::~NativeWebSocketClient() = default;

std::shared_ptr<WebSocketConnection> NativeWebSocketClient::connect(
    WsConnectOptions options, WsCallbacks callbacks) {
  auto conn = std::make_shared<NativeWebSocketConn>(
      loop_, std::move(options), std::move(callbacks));
  conn->start();
  return conn;
}

}  // namespace iroh::io
