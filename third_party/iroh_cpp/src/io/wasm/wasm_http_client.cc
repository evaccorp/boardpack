#include "iroh/io/wasm.hpp"

#include <cstdint>
#include <cstring>
#include <emscripten.h>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "iroh/io/codec.hpp"

namespace iroh::io {

namespace {

constexpr int64_t kMaxJsTimeoutMs = 2'147'483'647LL;

struct WasmHttpEntry {
  std::weak_ptr<std::unordered_set<uint32_t>> owner_set;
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

// Callers validate headers via ValidateHttpHeaders() prior to serialization,
// guaranteeing '\x1e', '\x1f', '\r', '\n', and '\0' never appear in h.name/value.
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
    if (sep != std::string_view::npos && sep > 0) {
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

EM_JS(void, iroh_wasm_http_fail_async,
      (uint32_t id, int err_code, const char* msg_ptr),
      {
        const root = (typeof Module !== 'undefined' ? Module : globalThis);
        const g = (root.__irohIo ||= { timers: new Map(), fetches: new Map(), sockets: new Map() });
        const uid = id >>> 0;
        const msg = UTF8ToString(msg_ptr >>> 0);
        const failEntry = { controller: null, timer: null, cancelled: false };
        failEntry.timer = setTimeout(() => {
          if (failEntry.cancelled || g.fetches.get(uid) !== failEntry) return;
          g.fetches.delete(uid);
          const n = lengthBytesUTF8(msg) + 1;
          const p = _malloc(n) >>> 0;
          if (p) stringToUTF8(msg, p, n);
          try {
            _iroh_wasm_on_http_error(uid, err_code, p);
          } finally {
            if (p) _free(p);
          }
        }, 0);
        g.fetches.set(uid, failEntry);
      });

EM_JS(void, iroh_wasm_http_send,
      (uint32_t id, const char* method_ptr, const char* url_ptr,
       const char* headers_ptr, const uint8_t* body_ptr, uint32_t body_len,
       double timeout_ms, double max_header_bytes, double max_body_bytes),
      {
        const root = (typeof Module !== 'undefined' ? Module : globalThis);
        const g = (root.__irohIo ||= { timers: new Map(), fetches: new Map(), sockets: new Map() });
        const uid = id >>> 0;
        const method = UTF8ToString(method_ptr >>> 0);
        const url = UTF8ToString(url_ptr >>> 0);
        const headersRaw = UTF8ToString(headers_ptr >>> 0);

        const allocUtf8 = (s) => {
          const n = lengthBytesUTF8(s) + 1;
          const p = _malloc(n) >>> 0;
          if (!p) return 0;
          stringToUTF8(s, p, n);
          return p;
        };

        const headers = new Headers();
        try {
          if (headersRaw.length > 0) {
            for (const rec of headersRaw.split('\x1e')) {
              const idx = rec.indexOf('\x1f');
              if (idx > 0) {
                headers.append(rec.slice(0, idx), rec.slice(idx + 1));
              }
            }
          }
        } catch (hdrErr) {
          const errStr = String(hdrErr && hdrErr.message ? hdrErr.message : hdrErr);
          const failEntry = { controller: null, timer: null, cancelled: false };
          failEntry.timer = setTimeout(() => {
            if (failEntry.cancelled || g.fetches.get(uid) !== failEntry) return;
            g.fetches.delete(uid);
            const msgPtr = allocUtf8(errStr);
            try {
              _iroh_wasm_on_http_error(uid, 9, msgPtr);  // kProtocolError=9
            } finally {
              if (msgPtr) _free(msgPtr);
            }
          }, 0);
          g.fetches.set(uid, failEntry);
          return;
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
        const fetchEntry = { controller, timer, cancelled: false };
        g.fetches.set(uid, fetchEntry);

        const init = {
          method,
          headers,
          signal: controller.signal,
          redirect: 'manual',
          credentials: 'omit',
        };
        const uBodyLen = body_len >>> 0;
        if (uBodyLen > 0 && method !== 'GET' && method !== 'HEAD') {
          const uBodyPtr = body_ptr >>> 0;
          init.body = HEAPU8.slice(uBodyPtr, uBodyPtr + uBodyLen);
        }

        fetch(url, init)
            .then(async (resp) => {
              if (fetchEntry.cancelled || g.fetches.get(uid) !== fetchEntry) {
                if (resp && resp.body && typeof resp.body.cancel === 'function') {
                  try { await resp.body.cancel(); } catch (_) {}
                }
                return;
              }
              let hdrPtr = 0;
              let bodyPtr = 0;
              try {
                if (resp.type === 'opaqueredirect' || resp.type === 'opaque' ||
                    resp.status < 100 || resp.status > 599) {
                  if (resp.body && typeof resp.body.cancel === 'function') {
                    try { await resp.body.cancel(); } catch (_) {}
                  }
                  throw { irohCode: 9, message: 'Unexpected opaque or invalid HTTP response' };
                }

                const sanitizeHdr = (val) => {
                  const str = String(val);
                  let out = "";
                  for (let i = 0; i < str.length; ++i) {
                    const ch = str.charCodeAt(i);
                    if (ch !== 0 && ch !== 10 && ch !== 13 && ch !== 30 && ch !== 31) {
                      out += str[i];
                    }
                  }
                  return out;
                };
                const hdrParts = [];
                let hdrBytes = 0;
                for (const [k, v] of resp.headers.entries()) {
                  const cleanK = sanitizeHdr(k);
                  const cleanV = sanitizeHdr(v);
                  if (cleanK.length > 0) {
                    const entryStr = cleanK + '\x1f' + cleanV;
                    hdrBytes += lengthBytesUTF8(entryStr) + 1;
                    if (hdrBytes > max_header_bytes) {
                      if (resp.body && typeof resp.body.cancel === 'function') {
                        try { await resp.body.cancel(); } catch (_) {}
                      }
                      throw { irohCode: 9, message: 'HTTP response headers too large' };
                    }
                    hdrParts.push(entryStr);
                  }
                }

                const isBodyless = (method === 'HEAD' || resp.status === 204 || resp.status === 304);
                const clHeader = resp.headers.get('content-length');
                if (clHeader !== null && !isBodyless) {
                  const parsedCl = Number(clHeader);
                  if (Number.isFinite(parsedCl) && parsedCl > max_body_bytes) {
                    if (resp.body && typeof resp.body.cancel === 'function') {
                      try { await resp.body.cancel(); } catch (_) {}
                    }
                    throw { irohCode: 10, message: 'HTTP body exceeds max size' };
                  }
                }

                const chunks = [];
                let respBodyLen = 0;
                if (!isBodyless) {
                  if (resp.body && typeof resp.body.getReader === 'function') {
                    const reader = resp.body.getReader();
                    for (;;) {
                      const { done, value } = await reader.read();
                      if (fetchEntry.cancelled || g.fetches.get(uid) !== fetchEntry) {
                        try { await reader.cancel(); } catch (_) {}
                        return;
                      }
                      if (done) break;
                      if (value && value.byteLength > 0) {
                        respBodyLen += value.byteLength;
                        if (respBodyLen > max_body_bytes) {
                          try { await reader.cancel(); } catch (_) {}
                          throw { irohCode: 10, message: 'HTTP body exceeds max size' };
                        }
                        chunks.push(value);
                      }
                    }
                  } else {
                    const ab = await resp.arrayBuffer();
                    if (fetchEntry.cancelled || g.fetches.get(uid) !== fetchEntry) return;
                    const u8 = new Uint8Array(ab);
                    if (u8.byteLength > max_body_bytes) {
                      throw { irohCode: 10, message: 'HTTP body exceeds max size' };
                    }
                    if (u8.byteLength > 0) {
                      respBodyLen = u8.byteLength;
                      chunks.push(u8);
                    }
                  }

                  if (respBodyLen > 0) {
                    bodyPtr = _malloc(respBodyLen) >>> 0;
                    if (!bodyPtr) {
                      throw { irohCode: 11, message: 'WASM OOM allocating HTTP response body' };
                    }
                    let offset = bodyPtr;
                    for (const c of chunks) {
                      HEAPU8.set(c, offset);
                      offset = (offset + c.byteLength) >>> 0;
                    }
                    chunks.length = 0;
                  }
                } else if (resp.body && typeof resp.body.cancel === 'function') {
                  try { await resp.body.cancel(); } catch (_) {}
                }

                if (fetchEntry.cancelled || g.fetches.get(uid) !== fetchEntry) return;

                const hdrStr = hdrParts.join('\x1e');
                hdrPtr = allocUtf8(hdrStr);
                if (!hdrPtr) {
                  throw { irohCode: 11, message: 'WASM OOM allocating HTTP response headers' };
                }

                if (fetchEntry.cancelled || g.fetches.get(uid) !== fetchEntry) return;
                if (fetchEntry.timer !== null) {
                  clearTimeout(fetchEntry.timer);
                  fetchEntry.timer = null;
                }
                g.fetches.delete(uid);

                _iroh_wasm_on_http_complete(uid, resp.status, hdrPtr, bodyPtr, respBodyLen >>> 0);
              } finally {
                if (hdrPtr) _free(hdrPtr);
                if (bodyPtr) _free(bodyPtr);
              }
            })
            .catch((err) => {
              if (fetchEntry.cancelled || g.fetches.get(uid) !== fetchEntry) return;
              if (fetchEntry.timer !== null) {
                clearTimeout(fetchEntry.timer);
                fetchEntry.timer = null;
              }
              g.fetches.delete(uid);

              let errCode = 11;  // kIoFailure=11
              let msg = "";
              if (err && typeof err.irohCode === 'number') {
                errCode = err.irohCode;
                msg = String(err.message || 'HTTP error');
              } else {
                const isAbort = err && err.name === 'AbortError';
                errCode = timedOut ? 6 : (isAbort ? 7 : 11);  // kTimeout=6, kCancelled=7
                msg = timedOut ? 'HTTP fetch timed out' : String(err && err.message ? err.message : err);
              }
              const msgPtr = allocUtf8(msg);
              try {
                _iroh_wasm_on_http_error(uid, errCode, msgPtr);
              } finally {
                if (msgPtr) _free(msgPtr);
              }
            });
      });

EM_JS(void, iroh_wasm_http_cancel, (uint32_t id), {
  const g = (typeof Module !== 'undefined' ? Module : globalThis).__irohIo;
  if (!g || !g.fetches) return;
  const uid = id >>> 0;
  const entry = g.fetches.get(uid);
  if (!entry) return;
  entry.cancelled = true;
  if (entry.timer !== null) {
    clearTimeout(entry.timer);
    entry.timer = null;
  }
  g.fetches.delete(uid);
  if (entry.controller) {
    try {
      entry.controller.abort();
    } catch (_) {}
  }
});

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_http_complete(uint32_t id, int status,
                                                     const char* headers_cstr,
                                                     const uint8_t* body_ptr,
                                                     uint32_t body_len) {
  auto& reg = GetHttpRegistry();
  auto it = reg.entries.find(id);
  if (it == reg.entries.end()) return;
  auto entry = std::move(it->second);
  reg.entries.erase(it);
  if (auto owner = entry.owner_set.lock()) {
    owner->erase(id);
  }
  if (entry.handle_state) {
    entry.handle_state->on_cancel = nullptr;
  }

  HttpResponse resp;
  resp.status_code = status;
  if (headers_cstr != nullptr) {
    resp.headers = DeserializeHeaders(headers_cstr);
  }
  if (body_ptr != nullptr && body_len > 0) {
    resp.body.assign(body_ptr, body_ptr + static_cast<size_t>(body_len));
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
  if (auto owner = entry.owner_set.lock()) {
    owner->erase(id);
  }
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

WasmHttpClient::WasmHttpClient()
    : owned_requests_(std::make_shared<std::unordered_set<uint32_t>>()) {}

WasmHttpClient::~WasmHttpClient() {
  if (!owned_requests_) return;
  const std::vector<uint32_t> ids(owned_requests_->begin(),
                                  owned_requests_->end());
  owned_requests_->clear();
  auto& reg = GetHttpRegistry();
  std::vector<WasmHttpEntry> graveyard;
  graveyard.reserve(ids.size());
  for (uint32_t id : ids) {
    iroh_wasm_http_cancel(id);
    auto it = reg.entries.find(id);
    if (it != reg.entries.end()) {
      if (it->second.handle_state) {
        it->second.handle_state->on_cancel = nullptr;
      }
      graveyard.push_back(std::move(it->second));
      reg.entries.erase(it);
    }
  }
}

RequestHandle WasmHttpClient::send(
    HttpRequest request, std::function<void(HttpResponse)> callback) {
  auto state = std::make_shared<RequestHandle::State>();
  auto& reg = GetHttpRegistry();
  uint32_t id = reg.next_id++;
  while (id == 0 || reg.entries.count(id) > 0) {
    id = reg.next_id++;
  }

  if (owned_requests_) {
    owned_requests_->insert(id);
  }
  reg.entries.emplace(
      id, WasmHttpEntry{owned_requests_, state, std::move(callback)});

  state->on_cancel = [id]() {
    iroh_wasm_http_cancel(id);
    auto& r = GetHttpRegistry();
    if (r.entries.count(id) > 0) {
      iroh_wasm_http_fail_async(
          id, static_cast<int>(IoErrorCode::kCancelled),
          "Request cancelled");
    }
  };

  std::string parse_err;
  auto parsed = ParseUrl(request.url, &parse_err);
  if (!parsed.has_value() ||
      (parsed->scheme != "http" && parsed->scheme != "https")) {
    const std::string msg =
        parse_err.empty() ? "HTTP URL must use http:// or https://" : parse_err;
    iroh_wasm_http_fail_async(id, static_cast<int>(IoErrorCode::kInvalidUrl),
                              msg.c_str());
    return RequestHandle(std::move(state));
  }

  const bool effective_block_private =
      block_private_ips_ || request.block_private_ips;
  if (effective_block_private &&
      IsDisallowedPeerHost(parsed->host, parsed->is_ipv6)) {
    iroh_wasm_http_fail_async(
        id, static_cast<int>(IoErrorCode::kConnectFailed),
        "Blocked private/disallowed peer host");
    return RequestHandle(std::move(state));
  }

  std::string hdr_err;
  if (!ValidateHttpRequestHeaders(request.method, request.headers,
                                  request.body.size(), &hdr_err)) {
    iroh_wasm_http_fail_async(id, static_cast<int>(IoErrorCode::kProtocolError),
                              hdr_err.c_str());
    return RequestHandle(std::move(state));
  }

  if (request.body.size() >
      static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
    iroh_wasm_http_fail_async(
        id, static_cast<int>(IoErrorCode::kFrameTooLarge),
        "HTTP request body exceeds WASM limit");
    return RequestHandle(std::move(state));
  }

  // Always serialize canonical URL from ParsedUrl (stripping trailing FQDN dot
  // for strict browser/Node TLS SAN matching and eliminating raw C-string NULs).
  const std::string canonical_url =
      parsed->canonical_url(/*strip_trailing_dot=*/true);
  const std::string hdrs = SerializeHeaders(request.headers);
  const int64_t clamped_timeout_ms =
      request.timeout_ms < 0
          ? 0
          : (request.timeout_ms > kMaxJsTimeoutMs ? kMaxJsTimeoutMs
                                                  : request.timeout_ms);
  const size_t max_body = request.max_response_bytes > 0
                              ? request.max_response_bytes
                              : kDefaultMaxHttpResponseBytes;

  iroh_wasm_http_send(
      id, HttpMethodToString(request.method), canonical_url.c_str(),
      hdrs.c_str(), request.body.empty() ? nullptr : request.body.data(),
      static_cast<uint32_t>(request.body.size()),
      static_cast<double>(clamped_timeout_ms),
      static_cast<double>(kDefaultMaxHttpHeaderBytes),
      static_cast<double>(max_body));
  return RequestHandle(std::move(state));
}

}  // namespace iroh::io
