#ifndef IROH_IO_HTTP_CLIENT_HPP
#define IROH_IO_HTTP_CLIENT_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/io/error.hpp"

namespace iroh::io {

inline constexpr std::size_t kDefaultMaxHttpHeaderBytes = 64 * 1024;
inline constexpr std::size_t kDefaultMaxHttpResponseBytes = 16 * 1024 * 1024;

enum class HttpMethod {
  kGet,
  kPut,
  kPost,
  kHead,
};

struct HttpHeader {
  std::string name;
  std::string value;
};

struct HttpRequest {
  HttpMethod method = HttpMethod::kGet;
  std::string url;
  std::vector<HttpHeader> headers;
  std::vector<uint8_t> body;
  int64_t timeout_ms = 10'000;
  // Maximum HTTP response body size in bytes (0 = default 16 MiB cap).
  std::size_t max_response_bytes = 0;
  // Test-only escape hatch for self-signed loopback servers. Never set in production.
  bool insecure_skip_verify = false;
  // If true, reject loopback/private/link-local/reserved IP literals,
  // localhost/*.localhost hostnames, and DNS resolutions containing disallowed
  // peer IPs (SSRF protection for untrusted peer URLs).
  bool block_private_ips = false;
};

struct HttpResponse {
  int status_code = 0;
  std::vector<HttpHeader> headers;
  std::vector<uint8_t> body;
  IoError error;

  bool ok() const {
    return error.ok() && status_code >= 200 && status_code < 300;
  }

  // Case-insensitive lookup for the first matching header value.
  std::optional<std::string> header(std::string_view name) const;
};

// Cancellable handle returned by HttpClient::send().
// Dropping a RequestHandle does NOT cancel the in-flight request; call cancel()
// explicitly when cancellation is desired.
// Single-thread affinity: RequestHandle::cancel() must be invoked on the same
// EventLoop thread that created the request.
class RequestHandle {
 public:
  struct State {
    std::atomic<bool> cancelled{false};
    std::function<void()> on_cancel;
  };

  RequestHandle() = default;
  explicit RequestHandle(std::shared_ptr<State> state)
      : state_(std::move(state)) {}

  void cancel() {
    if (!state_) return;
    bool expected = false;
    if (state_->cancelled.compare_exchange_strong(expected, true)) {
      if (state_->on_cancel) {
        auto fn = std::move(state_->on_cancel);
        state_->on_cancel = nullptr;
        fn();
      }
    }
  }

  bool is_cancelled() const {
    return state_ && state_->cancelled.load();
  }

 private:
  std::shared_ptr<State> state_;
};

class HttpClient {
 public:
  virtual ~HttpClient() = default;

  virtual RequestHandle send(HttpRequest request,
                             std::function<void(HttpResponse)> callback) = 0;
};

}  // namespace iroh::io

#endif  // IROH_IO_HTTP_CLIENT_HPP
