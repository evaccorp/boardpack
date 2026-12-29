#include "iroh/io/wasm.hpp"

#include <cstdint>
#include <cstring>
#include <emscripten.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "iroh/io/codec.hpp"

namespace iroh::io {

namespace {

struct WasmHttpEntry {
  std::shared_ptr<RequestHandle::State> handle_state;
  std::function<void(HttpResponse)> callback;
};

struct WasmHttpRegistry {
  uint32_t next_id = 1;
  std::unordered_map<uint32_t, WasmHttpEntry> entries;
};

WasmHttpRegistry& GetHttpRegistry() {
  static WasmHttpRegistry reg;
  return reg;
}

std::string SerializeHeaders(const std::vector<HttpHeader>& headers) {
  std::string out;
  for (const auto& h : headers) {
    if (!out.empty()) out.push_back('\x1e');
    out.append(h.name);
    out.push_back('\x1f');
    out.append(h.value);
  }
  return out;
}

std::vector<HttpHeader> DeserializeHeaders(std::string_view encoded) {
  std::vector<HttpHeader> out;
  size_t pos = 0;
  while (pos < encoded.size()) {
    size_t rec_end = encoded.find('\x1e', pos);
    std::string_view rec = (rec_end == std::string_view::npos)
                               ? encoded.substr(pos)
                               : encoded.substr(pos, rec_end - pos);
    const size_t sep = rec.find('\x1f');
    if (sep != std::string_view::npos) {
      out.push_back(HttpHeader{
          std::string(rec.substr(0, sep)),
          std::string(rec.substr(sep + 1)),
      });
    }
    if (rec_end == std::string_view::npos) break;
    pos = rec_end + 1;
  }
  return out;
}

EM_JS(void, iroh_wasm_http_send,
      (uint32_t id, const char* method_ptr, const char* url_ptr,
       const char* headers_ptr, const uint8_t* body_ptr, int body_len,
       double timeout_ms),
      {
        const g = (globalThis.__irohIo ||= { timers: new Map(), fetches: new Map(), sockets: new Map() });
        const method = UTF8ToString(method_ptr);
        const url = UTF8ToString(url_ptr);
        const headersRaw = UTF8ToString(headers_ptr);

        const headers = {};
        if (headersRaw.length > 0) {
          for (const rec of headersRaw.split('\x1e')) {
            const idx = rec.indexOf('\x1f');
            if (idx > 0) {
              headers[rec.slice(0, idx)] = rec.slice(idx + 1);
            }
          }
        }

        const controller = new AbortController();
        let timedOut = false;
        let timer = null;
        if (timeout_ms > 0) {
          timer = setTimeout(() => {
            timedOut = true;
            controller.abort();
          }, timeout_ms);
        }
        g.fetches.set(id, { controller, timer });

        const init = {
          method,
          headers,
          signal: controller.signal,
        };
        if (body_len > 0 && method !== 'GET' && method !== 'HEAD') {
          init.body = HEAPU8.slice(body_ptr, body_ptr + body_len);
        }

        const allocUtf8 = (s) => {
          const n = lengthBytesUTF8(s) + 1;
          const p = _malloc(n);
          stringToUTF8(s, p, n);
          return p;
        };

        fetch(url, init)
            .then(async (resp) => {
              let hdrPtr = 0;
              let bodyPtr = 0;
              try {
                let respBodyLen = 0;
                if (method !== 'HEAD') {
                  const ab = await resp.arrayBuffer();
                  const u8 = new Uint8Array(ab);
                  respBodyLen = u8.byteLength;
                  if (respBodyLen > 0) {
                    bodyPtr = _malloc(respBodyLen);
                    HEAPU8.set(u8, bodyPtr);
                  }
                }

                const hdrParts = [];
                resp.headers.forEach((v, k) => {
                  hdrParts.push(k + '\x1f' + v);
                });
                const hdrStr = hdrParts.join('\x1e');
                hdrPtr = allocUtf8(hdrStr);

                const entry = g.fetches.get(id);
                if (entry && entry.timer !== null) clearTimeout(entry.timer);
                g.fetches.delete(id);

                _iroh_wasm_on_http_complete(id, resp.status, hdrPtr, bodyPtr, respBodyLen);
              } finally {
                if (hdrPtr) _free(hdrPtr);
                if (bodyPtr) _free(bodyPtr);
              }
            })
            .catch((err) => {
              const entry = g.fetches.get(id);
              if (entry && entry.timer !== null) clearTimeout(entry.timer);
              g.fetches.delete(id);

              const isAbort = err && err.name === 'AbortError';
              const errCode = timedOut ? 6 : (isAbort ? 7 : 11);  // kTimeout=6, kCancelled=7, kIoFailure=11
              const msg = timedOut ? 'HTTP fetch timed out' : String(err && err.message ? err.message : err);
              const msgPtr = allocUtf8(msg);
              try {
                _iroh_wasm_on_http_error(id, errCode, msgPtr);
              } finally {
                _free(msgPtr);
              }
            });
      });

EM_JS(void, iroh_wasm_http_cancel, (uint32_t id), {
  const g = globalThis.__irohIo;
  if (!g || !g.fetches) return;
  const entry = g.fetches.get(id);
  if (!entry) return;
  if (entry.timer !== null) clearTimeout(entry.timer);
  g.fetches.delete(id);
  try {
    entry.controller.abort();
  } catch (_) {}
});

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_http_complete(uint32_t id, int status,
                                                     const char* headers_cstr,
                                                     const uint8_t* body_ptr,
                                                     int body_len) {
  auto& reg = GetHttpRegistry();
  auto it = reg.entries.find(id);
  if (it == reg.entries.end()) return;
  auto entry = std::move(it->second);
  reg.entries.erase(it);
  if (entry.handle_state) {
    entry.handle_state->on_cancel = nullptr;
  }

  HttpResponse resp;
  resp.status_code = status;
  if (headers_cstr != nullptr) {
    resp.headers = DeserializeHeaders(headers_cstr);
  }
  if (body_ptr != nullptr && body_len > 0) {
    resp.body.assign(body_ptr, body_ptr + body_len);
  }
  resp.error = IoError::Ok();
  if (entry.callback) entry.callback(std::move(resp));
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_http_error(uint32_t id, int error_code,
                                                  const char* msg_cstr) {
  auto& reg = GetHttpRegistry();
  auto it = reg.entries.find(id);
  if (it == reg.entries.end()) return;
  auto entry = std::move(it->second);
  reg.entries.erase(it);
  if (entry.handle_state) {
    entry.handle_state->on_cancel = nullptr;
  }

  HttpResponse resp;
  resp.error = IoError::Make(
      static_cast<IoErrorCode>(error_code),
      msg_cstr != nullptr ? std::string(msg_cstr) : "HTTP fetch error");
  if (entry.callback) entry.callback(std::move(resp));
}

}  // extern "C"

RequestHandle WasmHttpClient::send(
    HttpRequest request, std::function<void(HttpResponse)> callback) {
  auto state = std::make_shared<RequestHandle::State>();
  auto& reg = GetHttpRegistry();
  uint32_t id = reg.next_id++;
  if (id == 0) id = reg.next_id++;

  reg.entries.emplace(id, WasmHttpEntry{state, std::move(callback)});
  state->on_cancel = [id]() {
    iroh_wasm_http_cancel(id);
    auto& r = GetHttpRegistry();
    auto it = r.entries.find(id);
    if (it != r.entries.end()) {
      auto entry = std::move(it->second);
      r.entries.erase(it);
      if (entry.callback) {
        HttpResponse resp;
        resp.error = IoError::Make(IoErrorCode::kCancelled, "Request cancelled");
        entry.callback(std::move(resp));
      }
    }
  };

  std::string url = request.url;
  if (auto parsed = ParseUrl(url); parsed.has_value() && !parsed->is_ipv6 &&
                                   !parsed->host.empty() &&
                                   parsed->host.back() == '.') {
    url = parsed->scheme + "://" + parsed->sni_host();
    if (parsed->has_explicit_port) {
      url += ":" + std::to_string(parsed->port);
    }
    url += parsed->target;
  }

  const std::string hdrs = SerializeHeaders(request.headers);
  iroh_wasm_http_send(
      id, HttpMethodToString(request.method), url.c_str(), hdrs.c_str(),
      request.body.empty() ? nullptr : request.body.data(),
      static_cast<int>(request.body.size()),
      static_cast<double>(request.timeout_ms));
  return RequestHandle(std::move(state));
}

}  // namespace iroh::io
