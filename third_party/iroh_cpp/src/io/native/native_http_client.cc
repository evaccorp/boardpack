#include "iroh/io/native.hpp"

#include <charconv>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

#include "iroh/io/codec.hpp"
#include "src/io/native/non_blocking_stream.hpp"

namespace iroh::io {

namespace {

class NativeHttpSession : public std::enable_shared_from_this<NativeHttpSession> {
 public:
  NativeHttpSession(NativeEventLoop* loop, HttpRequest request,
                    std::shared_ptr<RequestHandle::State> handle_state,
                    std::function<void(HttpResponse)> cb)
      : loop_(loop),
        request_(std::move(request)),
        handle_state_(std::move(handle_state)),
        callback_(std::move(cb)),
        parser_(request_.method == HttpMethod::kHead,
                kDefaultMaxHttpHeaderBytes,
                request_.max_response_bytes > 0
                    ? request_.max_response_bytes
                    : kDefaultMaxHttpResponseBytes) {}

  void start() {
    auto self = shared_from_this();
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
    if (!ValidateHttpHeaders(request_.headers, &hdr_err)) {
      finish_error(IoError::Make(IoErrorCode::kProtocolError, hdr_err));
      return;
    }
    for (const auto& h : request_.headers) {
      if (AsciiEqualsIgnoreCase(h.name, "Transfer-Encoding")) {
        finish_error(IoError::Make(
            IoErrorCode::kProtocolError,
            "Custom Transfer-Encoding request header is not supported"));
        return;
      }
      if (AsciiEqualsIgnoreCase(h.name, "Content-Length")) {
        size_t explicit_len = 0;
        auto [ptr, ec] = std::from_chars(
            h.value.data(), h.value.data() + h.value.size(), explicit_len);
        if (ec != std::errc{} || ptr != h.value.data() + h.value.size() ||
            explicit_len != request_.body.size()) {
          finish_error(IoError::Make(
              IoErrorCode::kProtocolError,
              "Explicit Content-Length header does not match body size"));
          return;
        }
      }
    }

    if (request_.timeout_ms > 0) {
      std::weak_ptr<NativeHttpSession> weak = self;
      total_timer_ = loop_->schedule_after(request_.timeout_ms, [weak]() {
        if (auto s = weak.lock()) {
          s->total_timer_ = kInvalidTimerId;
          s->finish_error(
              IoError::Make(IoErrorCode::kTimeout, "HTTP request timed out"));
        }
      });
    }

    native_detail::NonBlockingStream::Callbacks cbs;
    cbs.on_connected = [self]() { self->on_connected(); };
    cbs.on_data = [self](std::span<const uint8_t> d) { self->on_data(d); };
    cbs.on_eof = [self]() { self->on_eof(); };
    cbs.on_error = [self](IoError err) { self->finish_error(std::move(err)); };

    stream_ = std::make_shared<native_detail::NonBlockingStream>(
        loop_, std::move(cbs));
    stream_->connect(url_, request_.timeout_ms, request_.insecure_skip_verify);
  }

  void cancel() {
    auto self = shared_from_this();
    if (done_) return;
    done_ = true;
    auto cb = std::move(callback_);
    cleanup();
    // Cancelled requests invoke the completion callback with kCancelled so
    // waiters never hang.
    if (cb) {
      HttpResponse resp;
      resp.error = IoError::Make(IoErrorCode::kCancelled, "Request cancelled");
      loop_->post([cb = std::move(cb), resp = std::move(resp)]() mutable {
        cb(std::move(resp));
      });
    }
  }

 private:
  void on_connected() {
    if (done_) return;
    std::ostringstream oss;
    oss << HttpMethodToString(request_.method) << " " << url_.target
        << " HTTP/1.1\r\n";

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

    if (!has_host) oss << "Host: " << url_.host_header() << "\r\n";
    if (!has_user_agent) oss << "User-Agent: iroh-cpp/1.7.0\r\n";
    if (!has_connection) oss << "Connection: close\r\n";
    if (!has_content_length &&
        (!request_.body.empty() || request_.method == HttpMethod::kPut ||
         request_.method == HttpMethod::kPost)) {
      oss << "Content-Length: " << request_.body.size() << "\r\n";
    }
    for (const auto& h : request_.headers) {
      oss << h.name << ": " << h.value << "\r\n";
    }
    oss << "\r\n";

    const std::string hdrs = oss.str();
    std::vector<uint8_t> wire;
    wire.reserve(hdrs.size() + request_.body.size());
    wire.insert(wire.end(), hdrs.begin(), hdrs.end());
    wire.insert(wire.end(), request_.body.begin(), request_.body.end());
    stream_->write(wire);
  }

  void on_data(std::span<const uint8_t> data) {
    if (done_) return;
    if (!parser_.feed(data)) {
      finish_error(parser_.error());
      return;
    }
    if (parser_.complete()) {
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
    cleanup();
    if (cb) {
      cb(std::move(resp));
    }
  }

  void finish_error(IoError err) {
    auto self = shared_from_this();
    if (done_) return;
    done_ = true;
    auto cb = std::move(callback_);
    cleanup();
    HttpResponse resp;
    resp.error = std::move(err);
    if (cb) {
      loop_->post([cb = std::move(cb), resp = std::move(resp)]() mutable {
        cb(std::move(resp));
      });
    }
  }

  void cleanup() {
    if (total_timer_ != kInvalidTimerId) {
      loop_->cancel_timer(total_timer_);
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

  NativeEventLoop* loop_ = nullptr;
  HttpRequest request_;
  ParsedUrl url_;
  std::shared_ptr<RequestHandle::State> handle_state_;
  std::function<void(HttpResponse)> callback_;
  HttpResponseParser parser_;
  std::shared_ptr<native_detail::NonBlockingStream> stream_;
  TimerId total_timer_ = kInvalidTimerId;
  bool done_ = false;
};

}  // namespace

NativeHttpClient::NativeHttpClient(NativeEventLoop* loop) : loop_(loop) {}
NativeHttpClient::~NativeHttpClient() = default;

RequestHandle NativeHttpClient::send(
    HttpRequest request, std::function<void(HttpResponse)> callback) {
  auto state = std::make_shared<RequestHandle::State>();
  auto session = std::make_shared<NativeHttpSession>(
      loop_, std::move(request), state, std::move(callback));
  std::weak_ptr<NativeHttpSession> weak = session;
  state->on_cancel = [weak]() {
    if (auto s = weak.lock()) s->cancel();
  };
  session->start();
  return RequestHandle(std::move(state));
}

}  // namespace iroh::io
