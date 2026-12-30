// Thin Promise-based browser / Node ES module wrapper around //src/wasm:iroh_wasm.

function getPromiseRegistry(mod) {
  if (!mod["__irohWasmPromises"]) {
    mod["__irohWasmPromises"] = { map: new Map(), nextId: 1 };
  }
  return mod["__irohWasmPromises"];
}

function invokeAsync(mod, fn) {
  const reg = getPromiseRegistry(mod);
  let id = 0;
  for (let attempt = 0; attempt < 65536; ++attempt) {
    const cand = reg.nextId++;
    if (reg.nextId > 0x7fffffff) reg.nextId = 1;
    if (cand !== 0 && !reg.map.has(cand)) {
      id = cand;
      break;
    }
  }
  if (!id) {
    return Promise.reject(new Error("WASM promise registry exhausted"));
  }
  let resolve;
  let reject;
  const promise = new Promise((res, rej) => {
    resolve = res;
    reject = rej;
  });
  reg.map.set(id, { resolve, reject });
  try {
    fn(id);
  } catch (err) {
    if (reg.map.has(id)) {
      reg.map.delete(id);
      reject(err);
    }
  }
  return promise;
}

const MAX_WASM_UTF8_BYTES = 16 * 1024 * 1024;
const MAX_WASM_BYTE_TRANSFER = 64 * 1024 * 1024;

function validateAlpn(mod, alpn) {
  if (typeof alpn !== "string") {
    throw new TypeError("ALPN must be a string");
  }
  if (alpn.includes("\0")) {
    throw new RangeError("ALPN must not contain NUL bytes");
  }
  const byteLen = mod.lengthBytesUTF8(alpn);
  if (!Number.isSafeInteger(byteLen) || byteLen <= 0 || byteLen > 255) {
    throw new RangeError(`ALPN UTF-8 byte length must be 1..255 (got ${byteLen})`);
  }
}

function withUtf8(mod, str, fn, sensitive = false) {
  const s = String(str ?? "");
  const byteLen = mod.lengthBytesUTF8(s);
  if (!Number.isSafeInteger(byteLen) || byteLen < 0 || byteLen >= MAX_WASM_UTF8_BYTES) {
    throw new RangeError(`UTF-8 buffer length out of bounds: ${byteLen}`);
  }
  const len = byteLen + 1;
  const ptr = mod._malloc(len) >>> 0;
  if (!ptr) {
    throw new RangeError("WASM out of memory allocating UTF-8 buffer");
  }
  try {
    mod.stringToUTF8(s, ptr, len);
    return fn(ptr);
  } finally {
    if (sensitive) {
      mod.HEAPU8.fill(0, ptr, ptr + len);
    }
    mod._free(ptr);
  }
}

function withBytes(mod, bytes, fn) {
  let u8 =
    bytes instanceof Uint8Array
      ? bytes
      : typeof bytes === "string"
      ? new TextEncoder().encode(bytes)
      : new Uint8Array(bytes);
  if (mod.HEAPU8 && u8.buffer === mod.HEAPU8.buffer) {
    u8 = u8.slice();
  }
  const len = u8.byteLength;
  if (!Number.isSafeInteger(len) || len < 0 || len > MAX_WASM_BYTE_TRANSFER) {
    throw new RangeError(`Byte transfer length out of bounds: ${len}`);
  }
  const ptr = len > 0 ? mod._malloc(len) >>> 0 : 0;
  if (len > 0 && !ptr) {
    throw new RangeError("WASM out of memory allocating byte buffer");
  }
  try {
    if (len > 0) mod.HEAPU8.set(u8, ptr);
    return fn(ptr, len);
  } finally {
    if (ptr) mod._free(ptr);
  }
}

function readCString(mod, ptr) {
  const uptr = ptr >>> 0;
  return uptr ? mod.UTF8ToString(uptr) : "";
}

function lastError(mod) {
  return readCString(mod, mod._iroh_wasm_last_error());
}

export class IrohBiStream {
  constructor(mod, handle) {
    this._mod = mod;
    this._handle = handle;
  }

  write(data) {
    return invokeAsync(this._mod, (id) => {
      withBytes(this._mod, data, (ptr, len) => {
        this._mod._iroh_wasm_bistream_write_all(this._handle, ptr, len, id);
      });
    });
  }

  finish() {
    const ok = this._mod._iroh_wasm_bistream_finish(this._handle);
    if (!ok) {
      throw new Error(lastError(this._mod) || "biStream.finish() failed");
    }
  }

  readToEnd(maxBytes = 1024 * 1024) {
    if (!Number.isSafeInteger(maxBytes) || maxBytes < 0 || maxBytes > MAX_WASM_BYTE_TRANSFER) {
      return Promise.reject(new RangeError(`Invalid maxBytes for readToEnd: ${maxBytes}`));
    }
    return invokeAsync(this._mod, (id) => {
      this._mod._iroh_wasm_bistream_read_to_end(this._handle, maxBytes >>> 0, id);
    });
  }

  destroy() {
    if (this._handle) {
      this._mod._iroh_wasm_bistream_destroy(this._handle);
      this._handle = 0;
    }
  }
}

export class IrohConnection {
  constructor(mod, handle) {
    this._mod = mod;
    this._handle = handle;
    this._closePromise = null;
  }

  remoteId() {
    return readCString(this._mod, this._mod._iroh_wasm_conn_remote_id(this._handle));
  }

  alpn() {
    return readCString(this._mod, this._mod._iroh_wasm_conn_alpn(this._handle));
  }

  tlsVersion() {
    return readCString(this._mod, this._mod._iroh_wasm_conn_tls_version(this._handle));
  }

  negotiatedGroup() {
    return readCString(
      this._mod,
      this._mod._iroh_wasm_conn_negotiated_group(this._handle)
    );
  }

  cipherName() {
    return readCString(this._mod, this._mod._iroh_wasm_conn_cipher_name(this._handle));
  }

  is0RttAccepted() {
    return this._mod._iroh_wasm_conn_is_0rtt_accepted(this._handle) !== 0;
  }

  async openBi() {
    const sid = this._mod._iroh_wasm_conn_open_bi(this._handle) >>> 0;
    if (!sid) {
      throw new Error(lastError(this._mod) || "conn.openBi() failed");
    }
    return new IrohBiStream(this._mod, sid);
  }

  async acceptBi() {
    const sid = (await invokeAsync(this._mod, (id) => {
      this._mod._iroh_wasm_conn_accept_bi(this._handle, id);
    })) >>> 0;
    return new IrohBiStream(this._mod, sid);
  }

  sendDatagram(data) {
    const ok = withBytes(this._mod, data, (ptr, len) =>
      this._mod._iroh_wasm_conn_send_datagram(this._handle, ptr, len)
    );
    if (!ok) {
      throw new Error(lastError(this._mod) || "conn.sendDatagram() failed");
    }
  }

  readDatagram() {
    return invokeAsync(this._mod, (id) => {
      this._mod._iroh_wasm_conn_read_datagram(this._handle, id);
    });
  }

  close(appCode = 0, reason = "") {
    if (this._closePromise) return this._closePromise;
    let reasonStr;
    try {
      if (!Number.isInteger(appCode) || appCode < 0 || appCode > 0xffffffff) {
        throw new RangeError(`Invalid close appCode: ${appCode}`);
      }
      reasonStr = reason === undefined || reason === null ? "" : String(reason);
      const reasonBytes = this._mod.lengthBytesUTF8(reasonStr);
      if (!Number.isSafeInteger(reasonBytes) || reasonBytes < 0 || reasonBytes >= MAX_WASM_UTF8_BYTES) {
        throw new RangeError(`Close reason UTF-8 length out of bounds: ${reasonBytes}`);
      }
    } catch (err) {
      return Promise.reject(err);
    }
    if (!this._handle) return Promise.resolve();
    const h = this._handle;
    this._handle = 0;
    const code = appCode >>> 0;
    this._closePromise = (async () => {
      try {
        try {
          withUtf8(this._mod, reasonStr, (rptr) => {
            this._mod._iroh_wasm_conn_close(h, code, rptr);
          });
        } catch (_) {
          this._mod._iroh_wasm_conn_close(h, code, 0);
        }
        // Allow close frame to flush on the JS event loop before freeing handle.
        await new Promise((r) => setTimeout(r, 20));
      } finally {
        this._mod._iroh_wasm_conn_destroy(h);
      }
    })();
    return this._closePromise;
  }
}

export class IrohEndpoint {
  constructor(mod, handle) {
    this._mod = mod;
    this._handle = handle;
    this._closePromise = null;
  }

  static async bind(mod, options = {}) {
    if (Array.isArray(options?.alpns)) {
      for (const alpn of options.alpns) {
        validateAlpn(mod, alpn);
      }
    }
    const json = JSON.stringify(options);
    const handle = withUtf8(
      mod,
      json,
      (ptr) => mod._iroh_wasm_endpoint_bind(ptr) >>> 0,
      /*sensitive=*/ true
    );
    if (!handle) {
      throw new Error(lastError(mod) || "IrohEndpoint.bind() failed");
    }
    return new IrohEndpoint(mod, handle);
  }

  id() {
    return readCString(this._mod, this._mod._iroh_wasm_endpoint_id(this._handle));
  }

  addr() {
    const raw = readCString(
      this._mod,
      this._mod._iroh_wasm_endpoint_addr_json(this._handle)
    );
    return JSON.parse(raw || "{}");
  }

  homeRelay() {
    return readCString(
      this._mod,
      this._mod._iroh_wasm_endpoint_home_relay(this._handle)
    );
  }

  isOnline() {
    return this._mod._iroh_wasm_endpoint_is_online(this._handle) !== 0;
  }

  pkarrPublishCount() {
    return this._mod._iroh_wasm_endpoint_pkarr_publish_count(this._handle) >>> 0;
  }

  online() {
    return invokeAsync(this._mod, (id) => {
      this._mod._iroh_wasm_endpoint_online(this._handle, id);
    });
  }

  async waitPublished(timeoutMs = 10_000) {
    if (typeof timeoutMs !== "number" || !Number.isFinite(timeoutMs) || timeoutMs < 0) {
      throw new RangeError(`Invalid waitPublished timeoutMs: ${timeoutMs}`);
    }
    if (this.pkarrPublishCount() > 0) return;
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline) {
      if (this.pkarrPublishCount() > 0) return;
      await new Promise((r) => setTimeout(r, 50));
    }
    throw new Error(`Timed out after ${timeoutMs}ms waiting for Pkarr publish`);
  }

  async connect(peerIdOrAddr, alpn) {
    validateAlpn(this._mod, alpn);
    const peerStr =
      typeof peerIdOrAddr === "string"
        ? peerIdOrAddr
        : JSON.stringify(peerIdOrAddr);
    const cid = (await invokeAsync(this._mod, (id) => {
      withUtf8(this._mod, peerStr, (pptr) =>
        withUtf8(this._mod, alpn, (aptr) => {
          this._mod._iroh_wasm_endpoint_connect(this._handle, pptr, aptr, id);
        })
      );
    })) >>> 0;
    return new IrohConnection(this._mod, cid);
  }

  async accept() {
    const cid = (await invokeAsync(this._mod, (id) => {
      this._mod._iroh_wasm_endpoint_accept(this._handle, id);
    })) >>> 0;
    return new IrohConnection(this._mod, cid);
  }

  close() {
    if (this._closePromise) return this._closePromise;
    if (!this._handle) return Promise.resolve();
    const h = this._handle;
    this._handle = 0;
    this._closePromise = invokeAsync(this._mod, (id) => {
      this._mod._iroh_wasm_endpoint_close(h, id);
    });
    return this._closePromise;
  }
}

/**
 * Loads the Emscripten MODULARIZE'd iroh_wasm.js bundle (works in browsers via
 * <script> loader or preloaded global factory) and returns a high-level SDK.
 */
export async function loadIrohWasm(scriptUrl, moduleOverrides = {}) {
  let factory = globalThis.createIrohWasmModule;
  if (!factory) {
    if (typeof document !== "undefined") {
      await new Promise((resolve, reject) => {
        const s = document.createElement("script");
        s.src = scriptUrl;
        s.onload = resolve;
        s.onerror = () => reject(new Error(`Failed to load ${scriptUrl}`));
        document.head.appendChild(s);
      });
      factory = globalThis.createIrohWasmModule;
    } else {
      const imported = await import(scriptUrl);
      factory = imported.default || imported.createIrohWasmModule;
    }
  }
  if (typeof factory !== "function") {
    throw new Error("createIrohWasmModule factory not found after loading " + scriptUrl);
  }

  const rawScriptUrl = String(scriptUrl);
  const hashIdx = rawScriptUrl.indexOf("#");
  const noHash = hashIdx >= 0 ? rawScriptUrl.slice(0, hashIdx) : rawScriptUrl;
  const queryIdx = noHash.indexOf("?");
  const pathname = queryIdx >= 0 ? noHash.slice(0, queryIdx) : noHash;
  const query = queryIdx >= 0 ? noHash.slice(queryIdx) : "";
  const baseDir = pathname.slice(0, pathname.lastIndexOf("/") + 1);
  const wasmUrl =
    (/\.m?js$/i.test(pathname)
      ? pathname.replace(/\.m?js$/i, ".wasm")
      : baseDir + "iroh_wasm.wasm") + query;
  const mod = await factory({
    locateFile: (file) => (file.endsWith(".wasm") ? wasmUrl : baseDir + file),
    ...moduleOverrides,
  });

  return {
    module: mod,
    IrohEndpoint: {
      bind: (options = {}) => IrohEndpoint.bind(mod, options),
    },
  };
}
