#include "iroh/io/native.hpp"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "iroh/io/codec.hpp"
#include "src/io/native/loop_control.hpp"
#include "src/io/native/non_blocking_stream.hpp"

namespace iroh::io {

namespace {

class NativeHttpSession
    : public std::enable_shared_from_this<NativeHttpSession> {
 public:
  NativeHttpSession(
      std::shared_ptr<native_detail::LoopControl> loop_control,
      std::weak_ptr<native_detail::ClientOpTracker> op_tracker,
      HttpRequest request, bool effective_block_private_ips,
      std::shared_ptr<RequestHandle::State> handle_state,
      std::function<void(HttpResponse)> cb)
      : loop_control_(std::move(loop_control)),
        op_tracker_(std::move(op_tracker)),
        request_(std::move(request)),
        block_private_ips_(effective_block_private_ips),
        handle_state_(std::move(handle_state)),
        callback_(std::move(cb)),
        parser_(request_.method == HttpMethod::kHead,
                kDefaultMaxHttpHeaderBytes,
                request_.max_response_bytes > 0
                    ? request_.max_response_bytes
                    : kDefaultMaxHttpResponseBytes) {}

  void start() {
    auto self = shared_from_this();
    NativeEventLoop* lp = live_loop();
    if (!lp) {
      done_ = true;
      auto cb = std::move(callback_);
      if (handle_state_) handle_state_->on_cancel = nullptr;
      if (cb) {
        HttpResponse resp;
        resp.error = IoError::Make(IoErrorCode::kClosed,
                                   "NativeEventLoop is destroyed");
        cb(std::move(resp));
      }
      return;
    }

    // Register ownership on NativeEventLoop (keeps session alive when caller
    // drops RequestHandle, preserving non-RAII semantics without stream cycle)
    // and on NativeHttpClient tracker (so ~NativeHttpClient aborts its ops).
    loop_op_id_ = loop_control_->register_active_op(
        [self]() { self->abort_for_teardown(); });
    if (auto tracker = op_tracker_.lock()) {
      std::weak_ptr<NativeHttpSession> weak = self;
      client_op_id_ = tracker->add([weak]() {
        if (auto s = weak.lock()) s->abort_for_teardown();
      });
    }

    std::string parse_err;
    auto parsed = ParseUrl(request_.url, &parse_err);
    if (!parsed.has_value() ||
        (parsed->scheme != "http" && parsed->scheme != "https")) {
      finish_error(IoError::Make(
          IoErrorCode::kInvalidUrl,
          parse_err.empty() ? "HTTP URL must use http:// or https://"
                            : parse_err));
      return;
    }
    url_ = std::move(*parsed);

    std::string hdr_err;
    if (!ValidateHttpRequestHeaders(request_.method, request_.headers,
                                    request_.body.size(), &hdr_err)) {
      finish_error(IoError::Make(IoErrorCode::kProtocolError, hdr_err));
      return;
    }

    if (request_.timeout_ms > 0) {
      std::weak_ptr<NativeHttpSession> weak = self;
      total_timer_ = lp->schedule_after(request_.timeout_ms, [weak]() {
        if (auto s = weak.lock()) {
          s->total_timer_ = kInvalidTimerId;
          s->finish_error(
              IoError::Make(IoErrorCode::kTimeout, "HTTP request timed out"));
        }
      });
    }

    // Capture weak_ptr in stream callbacks to break strong reference cycle
    // (IO-22 / CROSS-39).
    std::weak_ptr<NativeHttpSession> weak = self;
    native_detail::NonBlockingStream::Callbacks cbs;
    cbs.on_connected = [weak]() {
      if (auto s = weak.lock()) s->on_connected();
    };
    cbs.on_data = [weak](std::span<const uint8_t> d) {
      if (auto s = weak.lock()) s->on_data(d);
    };
    cbs.on_eof = [weak]() {
      if (auto s = weak.lock()) s->on_eof();
    };
    cbs.on_error = [weak](IoError err) {
      if (auto s = weak.lock()) s->finish_error(std::move(err));
    };

    stream_ = std::make_shared<native_detail::NonBlockingStream>(
        lp, std::move(cbs));
    stream_->connect(url_, request_.timeout_ms, request_.insecure_skip_verify,
                     block_private_ips_);
  }

  void cancel() {
    auto self = shared_from_this();
    if (done_) return;
    done_ = true;
    auto cb = std::move(callback_);
    cleanup_transport();
    // Cancelled requests invoke the completion callback asynchronously with
    // kCancelled so waiters never hang.
    if (cb) {
      if (auto* lp = live_loop()) {
        HttpResponse resp;
        resp.error =
            IoError::Make(IoErrorCode::kCancelled, "Request cancelled");
        lp->post([self, cb = std::move(cb),
                  resp = std::move(resp)]() mutable {
          self->unregister_tracking();
          if (!self->aborted_ && cb) {
            cb(std::move(resp));
          }
        });
        return;
      }
    }
    unregister_tracking();
  }

  void abort_for_teardown() {
    auto self = shared_from_this();
    aborted_ = true;
    done_ = true;
    auto cb = std::move(callback_);
    callback_ = nullptr;
    cleanup_transport();
    unregister_tracking();
    (void)cb;
  }

 private:
  NativeEventLoop* live_loop() const {
    return loop_control_ ? loop_control_->live_loop() : nullptr;
  }

  void on_connected() {
    if (done_) return;
    // Build HTTP/1.1 request without std::ostringstream so global C++ locale
    // can never format Content-Length with thousands separators (D6).
    std::string hdrs;
    hdrs.reserve(256);
    hdrs.append(HttpMethodToString(request_.method));
    hdrs.push_back(' ');
    hdrs.append(url_.target);
    hdrs.append(" HTTP/1.1\r\n");

    bool has_host = false;
    bool has_connection = false;
    bool has_content_length = false;
    bool has_user_agent = false;
    for (const auto& h : request_.headers) {
      if (AsciiEqualsIgnoreCase(h.name, "Host")) has_host = true;
      if (AsciiEqualsIgnoreCase(h.name, "Connection")) has_connection = true;
      if (AsciiEqualsIgnoreCase(h.name, "Content-Length")) {
        has_content_length = true;
      }
      if (AsciiEqualsIgnoreCase(h.name, "User-Agent")) has_user_agent = true;
    }

    if (!has_host) {
      hdrs.append("Host: ");
      hdrs.append(url_.host_header());
      hdrs.append("\r\n");
    }
    if (!has_user_agent) {
      hdrs.append("User-Agent: iroh-cpp/1.7.0\r\n");
    }
    if (!has_connection) {
      hdrs.append("Connection: close\r\n");
    }
    if (!has_content_length &&
        (!request_.body.empty() || request_.method == HttpMethod::kPut ||
         request_.method == HttpMethod::kPost)) {
      hdrs.append("Content-Length: ");
      hdrs.append(std::to_string(request_.body.size()));
      hdrs.append("\r\n");
    }
    for (const auto& h : request_.headers) {
      hdrs.append(h.name);
      hdrs.append(": ");
      hdrs.append(h.value);
      hdrs.append("\r\n");
    }
    hdrs.append("\r\n");

    std::vector<uint8_t> wire;
    wire.reserve(hdrs.size() + request_.body.size());
    wire.insert(wire.end(), hdrs.begin(), hdrs.end());
    wire.insert(wire.end(), request_.body.begin(), request_.body.end());
    if (stream_) stream_->write(wire);
  }

  void on_data(std::span<const uint8_t> data) {
    if (done_) return;
    if (!parser_.feed(data)) {
      finish_error(parser_.error());
      return;
    }
    if (parser_.complete()) {
      // Unsolicited 101 Switching Protocols on a plain HTTP request is a
      // protocol error (IO-10 / CROSS-41).
      if (parser_.status_code() == 101) {
        finish_error(IoError::Make(
            IoErrorCode::kProtocolError,
            "Unexpected HTTP 101 Switching Protocols response"));
        return;
      }
      finish_success();
    }
  }

  void on_eof() {
    if (done_) return;
    if (!parser_.on_eof()) {
      finish_error(parser_.error());
      return;
    }
    if (parser_.complete()) {
      if (parser_.status_code() == 101) {
        finish_error(IoError::Make(
            IoErrorCode::kProtocolError,
            "Unexpected HTTP 101 Switching Protocols response"));
        return;
      }
      finish_success();
    }
  }

  void finish_success() {
    auto self = shared_from_this();
    if (done_) return;
    done_ = true;
    HttpResponse resp;
    resp.status_code = parser_.status_code();
    resp.headers = parser_.headers();
    resp.body = parser_.take_body();
    resp.error = IoError::Ok();
    auto cb = std::move(callback_);
    cleanup_transport();
    unregister_tracking();
    if (!aborted_ && cb) {
      cb(std::move(resp));
    }
  }

  void finish_error(IoError err) {
    auto self = shared_from_this();
    if (done_) return;
    done_ = true;
    auto cb = std::move(callback_);
    cleanup_transport();
    if (cb) {
      if (auto* lp = live_loop()) {
        HttpResponse resp;
        resp.error = std::move(err);
        lp->post([self, cb = std::move(cb),
                  resp = std::move(resp)]() mutable {
          self->unregister_tracking();
          if (!self->aborted_ && cb) {
            cb(std::move(resp));
          }
        });
        return;
      }
    }
    unregister_tracking();
  }

  void cleanup_transport() {
    if (total_timer_ != kInvalidTimerId) {
      if (auto* lp = live_loop()) {
        lp->cancel_timer(total_timer_);
      }
      total_timer_ = kInvalidTimerId;
    }
    if (stream_) {
      stream_->close();
      stream_.reset();
    }
    if (handle_state_) {
      handle_state_->on_cancel = nullptr;
    }
  }

  void unregister_tracking() {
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
  HttpRequest request_;
  bool block_private_ips_ = false;
  ParsedUrl url_;
  std::shared_ptr<RequestHandle::State> handle_state_;
  std::function<void(HttpResponse)> callback_;
  HttpResponseParser parser_;
  std::shared_ptr<native_detail::NonBlockingStream> stream_;
  TimerId total_timer_ = kInvalidTimerId;
  uint64_t loop_op_id_ = 0;
  uint64_t client_op_id_ = 0;
  bool done_ = false;
  bool aborted_ = false;
};

}  // namespace

NativeHttpClient::NativeHttpClient(NativeEventLoop* loop)
    : loop_(loop),
      loop_control_(loop ? loop->loop_control() : nullptr),
      op_tracker_(std::make_shared<native_detail::ClientOpTracker>()) {}

NativeHttpClient::~NativeHttpClient() {
  if (op_tracker_) {
    op_tracker_->abort_all();
  }
}

RequestHandle NativeHttpClient::send(
    HttpRequest request, std::function<void(HttpResponse)> callback) {
  auto state = std::make_shared<RequestHandle::State>();
  const bool effective_block_private =
      block_private_ips_ || request.block_private_ips;
  auto session = std::make_shared<NativeHttpSession>(
      loop_control_, op_tracker_, std::move(request), effective_block_private,
      state, std::move(callback));
  std::weak_ptr<NativeHttpSession> weak = session;
  state->on_cancel = [weak]() {
    if (auto s = weak.lock()) s->cancel();
  };
  session->start();
  return RequestHandle(std::move(state));
}

}  // namespace iroh::io
