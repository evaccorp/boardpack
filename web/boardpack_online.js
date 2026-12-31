// =============================================================================
// BoardPack :: Online Multiplayer Companion (iroh-cpp v1.7.0 WASM + Protocol)
// ALPN: /boardpack/match/1
// Zero non-n0 external URLs; lazy-loaded only on Online click, #join=, or resume.
// Works in both browsers (window.BoardPackOnline) and Node.js ESM/CJS tests.
// =============================================================================
(function (root, factory) {
  const api = factory();
  if (typeof module === 'object' && module.exports) {
    module.exports = api;
  }
  if (typeof root === 'object' && root) {
    root.BoardPackOnline = api;
  }
})(typeof globalThis !== 'undefined' ? globalThis : this, function () {
  'use strict';

  const ALPN = '/boardpack/match/1';
  const PROTO_VERSION = 1;
  const MAX_FRAME_BYTES = 65536;
  const MIN_FRAME_BYTES = 2;
  const MAX_TICKET_CHARS = 512;
  const MAX_SPECTATORS = 16;
  const MAX_SPECTATORS_LIMIT = 100;
  const MAX_SPECTATOR_QUEUE_FRAMES = 64;
  const MAX_SPECTATOR_QUEUE_BYTES = 131072;
  const MAX_PLAYER_QUEUE_FRAMES = 128;
  const MAX_PLAYER_QUEUE_BYTES = 512 * 1024;
  const SAFE_FRAME_BUDGET = MAX_FRAME_BYTES - 512;
  const REQ_SNAPSHOT_COOLDOWN_MS = 250;
  const HELLO_TIMEOUT_MS = 5000;
  const CLIENT_HELLO_TIMEOUT_MS = 10000;
  const OFFER_EXPIRE_MS = 30000;
  const PLY0_ABORT_MS = 30000;
  const OTHELLO_AUTOPASS_DELAY_MS = 380;
  const HOST_RELOAD_WINDOW_MS = 120000;
  const MAX_CHAT_LEN = 280;
  const CHAT_RING_CAP = 100;
  const SNAPSHOT_CHAT_CAP = 40;
  const CHAT_RATE_MAX = 5;
  const CHAT_RATE_WINDOW_MS = 10000;
  const MAX_DRIFT_BANK_MS = 2000;
  const WORKER_BOT_MAX_BYTES = 64 * 1024 * 1024;
  const WORKER_BOT_DEFAULT_TIMEOUT_MS = 4000;
  const WORKER_BOT_FIRST_TURN_TIMEOUT_MS = 20000;
  const WORKER_BOT_SPAWN_TIMEOUT_MS = 10000;
  const BRIDGE_PROTO_VERSION = 1;
  const BRIDGE_PORT_MIN = 1024;
  const BRIDGE_PORT_MAX = 65535;
  const BRIDGE_EPHEMERAL_MIN = 42000;
  const BRIDGE_EPHEMERAL_MAX = 59999;
  const BRIDGE_AUTH_TIMEOUT_MS = 5000;
  const BRIDGE_PING_INTERVAL_MS = 15000;

  const STORAGE_ACK_N0_HOST = 'bp_n0_host_ack_v1';
  const STORAGE_ACK_N0_GUEST = 'bp_n0_relay_ack_v1';
  const STORAGE_LAST_N0_RELAY = 'bp_last_n0_relay_v1';
  const STORAGE_PLAYER_NAME = 'bp_display_name_v1';
  const STORAGE_SPECTATOR_NAME = 'bp_spectator_name_v1';
  const SESSION_KEY_PREFIX = 'bp_online_session_v1_';

  const ERR_CODES = Object.freeze({
    FRAME_SIZE: 4001,
    HELLO_TIMEOUT: 4002,
    DUPLICATE_HELLO: 4003,
    SCHEMA_INVALID: 4004,
    SESSION_SUPERSEDED: 4005,
    RATE_LIMIT: 4006,
    SLOW_SPECTATOR: 4007,
    ROOM_CLOSED: 4008,
  });

  // Official n0.computer relay regions (matching iroh/net/discovery/defaults.hpp)
  const OFFICIAL_N0_RELAYS = Object.freeze([
    Object.freeze({
      id: 'use1-1',
      region: 'US East',
      label: 'US East · use1-1',
      host: 'use1-1.relay.n0.iroh.link',
      url: 'https://use1-1.relay.n0.iroh.link/',
    }),
    Object.freeze({
      id: 'usw1-1',
      region: 'US West',
      label: 'US West · usw1-1',
      host: 'usw1-1.relay.n0.iroh.link',
      url: 'https://usw1-1.relay.n0.iroh.link/',
    }),
    Object.freeze({
      id: 'euc1-1',
      region: 'Europe',
      label: 'Europe · euc1-1',
      host: 'euc1-1.relay.n0.iroh.link',
      url: 'https://euc1-1.relay.n0.iroh.link/',
    }),
    Object.freeze({
      id: 'aps1-1',
      region: 'Asia-Pacific',
      label: 'Asia-Pacific · aps1-1',
      host: 'aps1-1.relay.n0.iroh.link',
      url: 'https://aps1-1.relay.n0.iroh.link/',
    }),
  ]);

  const STAGING_N0_REGIONS = Object.freeze({
    'use1-1.staging-relay.n0.iroh.link': Object.freeze({
      id: 'use1-1-staging',
      region: 'US East (Staging)',
      label: 'US East Staging · use1-1',
    }),
    'euc1-1.staging-relay.n0.iroh.link': Object.freeze({
      id: 'euc1-1-staging',
      region: 'Europe (Staging)',
      label: 'Europe Staging · euc1-1',
    }),
  });

  // Published standalone HTML filenames (matching games/BUILD.bazel)
  const GAME_HTML_MAP = Object.freeze({
    othello: Object.freeze({ file: 'marsv4_othello.html', title: 'Othello', R: 8, C: 8 }),
    chess: Object.freeze({ file: 'chess_poincare130k.html', title: 'Chess', R: 8, C: 8 }),
    go9: Object.freeze({ file: 'go9_poincare32k.html', title: 'Go 9×9', R: 9, C: 9 }),
    go13: Object.freeze({ file: 'go13_poincare128k.html', title: 'Go 13×13', R: 13, C: 13 }),
    go19: Object.freeze({ file: 'go19_poincare256k.html', title: 'Go 19×19', R: 19, C: 19 }),
    hex9: Object.freeze({ file: 'hex9_poincare32k.html', title: 'Hex 9×9', R: 9, C: 9 }),
    hex11: Object.freeze({ file: 'hex11.html', title: 'Hex 11×11', R: 11, C: 11 }),
    connect4: Object.freeze({ file: 'connect4_sdk_demo.html', title: 'Connect Four', R: 6, C: 7 }),
    tak: Object.freeze({ file: 'tak_poincare20k.html', title: 'Tak 5×5', R: 5, C: 5 }),
    santorini: Object.freeze({ file: 'santorini_poincare20k.html', title: 'Santorini 5×5', R: 5, C: 5 }),
  });

  const GO_GAME_IDS = Object.freeze(new Set(['go9', 'go13', 'go19']));

  function isGoGame(gameId) {
    return typeof gameId === 'string' && GO_GAME_IDS.has(gameId.toLowerCase());
  }

  function validateGoRulesSpec(raw, gameId) {
    if (!isGoGame(gameId)) {
      if (raw !== undefined && raw !== null) {
        return { ok: false, error: 'Go scoring rules are only valid for Go games.' };
      }
      return { ok: true, goRules: null };
    }
    if (raw === undefined || raw === null || raw === '' || raw === 'cn' || raw === 'chinese' || raw === 0) {
      return { ok: true, goRules: 'chinese' };
    }
    if (raw === 'jp' || raw === 'japanese' || raw === 1) {
      return { ok: true, goRules: 'japanese' };
    }
    return { ok: false, error: 'Invalid Go scoring rules in ticket (expected chinese or japanese).' };
  }

  function normalizeGoRules(raw, gameId) {
    if (!isGoGame(gameId)) return null;
    return (raw === 'japanese' || raw === 'jp' || raw === 1) ? 'japanese' : 'chinese';
  }

  function formatGoRulesLabel(goRules, compact = false) {
    if (goRules === 'japanese') return compact ? 'Japanese 6.5' : 'Japanese (Territory · 6.5 Komi)';
    return compact ? 'Chinese 7.5' : 'Chinese (Area · 7.5 Komi)';
  }

  const CLOCK_PRESETS = Object.freeze([
    Object.freeze({ id: 'untimed', label: 'Untimed', baseMs: 0, incMs: 0 }),
    Object.freeze({ id: '3+2', label: '3 + 2 · Blitz', baseMs: 180000, incMs: 2000 }),
    Object.freeze({ id: '5+3', label: '5 + 3 · Blitz', baseMs: 300000, incMs: 3000 }),
    Object.freeze({ id: '10+5', label: '10 + 5 · Rapid', baseMs: 600000, incMs: 5000 }),
    Object.freeze({ id: '15+10', label: '15 + 10 · Rapid', baseMs: 900000, incMs: 10000 }),
  ]);

  // ---------------------------------------------------------------------------
  // Cryptographic, Encoding & String Sanitization Primitives
  // ---------------------------------------------------------------------------
  const BIDI_AND_CTRL_RE = /[\u0000-\u001F\u007F-\u009F\u061C\u200B-\u200F\u202A-\u202E\u2066-\u2069\uFEFF]/g;

  function stripUnsafeChars(s) {
    if (typeof s !== 'string') return '';
    return s.replace(BIDI_AND_CTRL_RE, '');
  }

  function sanitizeDisplayName(raw, fallback = 'Player') {
    const cleaned = stripUnsafeChars(raw).replace(/\s+/g, ' ').trim();
    if (!cleaned) return fallback;
    return Array.from(cleaned).slice(0, 24).join('');
  }

  function sanitizeChatText(raw) {
    const cleaned = stripUnsafeChars(raw).replace(/\r\n?/g, ' ').replace(/\n/g, ' ').trim();
    if (!cleaned) return '';
    return Array.from(cleaned).slice(0, MAX_CHAT_LEN).join('');
  }

  function randomHex(byteLen = 16) {
    const buf = new Uint8Array(byteLen);
    if (typeof globalThis !== 'undefined' && globalThis.crypto && typeof globalThis.crypto.getRandomValues === 'function') {
      globalThis.crypto.getRandomValues(buf);
    } else if (typeof require === 'function') {
      const nodeCrypto = require('node:crypto');
      if (!nodeCrypto || typeof nodeCrypto.randomFillSync !== 'function') {
        throw new Error('CSPRNG unavailable: cannot generate cryptographic random bytes');
      }
      nodeCrypto.randomFillSync(buf);
    } else {
      throw new Error('CSPRNG unavailable: cannot generate cryptographic random bytes');
    }
    let out = '';
    for (let i = 0; i < buf.length; i++) out += buf[i].toString(16).padStart(2, '0');
    return out;
  }

  const _utf8Encoder = new TextEncoder();
  function utf8ByteLength(str) {
    return _utf8Encoder.encode(str).byteLength;
  }

  function timingSafeEqualStr(a, b) {
    if (typeof a !== 'string' || typeof b !== 'string') return false;
    if (a.length !== b.length || a.length === 0) return false;
    let diff = 0;
    for (let i = 0; i < a.length; i++) diff |= (a.charCodeAt(i) ^ b.charCodeAt(i));
    return diff === 0;
  }

  function isPlainObject(v) {
    return typeof v === 'object' && v !== null && !Array.isArray(v) &&
      Object.prototype.toString.call(v) === '[object Object]';
  }

  function isValidHex64(s) {
    return typeof s === 'string' && /^[0-9a-f]{64}$/.test(s);
  }

  function isValidHex32(s) {
    return typeof s === 'string' && /^[0-9a-f]{32}$/.test(s);
  }

  function randomEphemeralBridgePort() {
    const span = BRIDGE_EPHEMERAL_MAX - BRIDGE_EPHEMERAL_MIN + 1;
    const raw = parseInt(randomHex(4), 16) >>> 0;
    return BRIDGE_EPHEMERAL_MIN + (raw % span);
  }

  function suggestBridgeProtocol(gameId) {
    const g = String(gameId || '').toLowerCase();
    if (g === 'chess') return 'uci';
    if (g === 'go9' || g === 'go13' || g === 'go19') return 'gtp';
    if (g === 'hex9' || g === 'hex11') return 'hex-gtp';
    if (g === 'tak') return 'tei';
    if (g === 'othello') return 'othello-gtp';
    return 'ndjson';
  }

  function shouldAutoDeclineOffer(localController) {
    return localController === 'builtin_ai' || localController === 'worker_bot';
  }

  function getBridgeEngineHint(gameId) {
    const g = String(gameId || '').toLowerCase();
    if (g === 'chess') return 'stockfish or lc0';
    if (g === 'go9' || g === 'go13' || g === 'go19') return 'katago gtp or gnugo --mode gtp';
    if (g === 'othello') return 'edax or python my_bot.py';
    if (g === 'hex9' || g === 'hex11') return 'mohex or python my_hex_bot.py';
    if (g === 'tak') return 'topaz or python my_tak_bot.py';
    return 'python my_bot.py';
  }

  function decideBridgeReadyModalAction({ modalOpen, autoAdvanceOnReady, isHost, hasGuest } = {}) {
    if (!modalOpen || !autoAdvanceOnReady) return 'keep_open';
    if (isHost && !hasGuest) return 'open_invite';
    return 'close';
  }

  function shouldHideBuiltinEngineUi({ active, role, localController } = {}) {
    if (!active) return false;
    if (role === 'spectator') return true;
    if (role === 'player' && localController === 'bridge_bot') return true;
    return false;
  }

  function shouldHideDifficultyCardUi({ active, role, localController } = {}) {
    if (!active) return false;
    if (shouldHideBuiltinEngineUi({ active, role, localController })) return true;
    if (role === 'player' && localController === 'human') return true;
    return false;
  }

  function isBotSeatType(seatType) {
    return seatType === 'builtin_ai' || seatType === 'worker_bot' || seatType === 'native_bot' || seatType === 'bridge_bot';
  }

  function areBothSeatsBots(seats) {
    if (!seats || !seats[1] || !seats[2]) return false;
    return isBotSeatType(seats[1].seatType) && isBotSeatType(seats[2].seatType);
  }

  function normalizeSavedBridgeConfig(raw) {
    if (!isPlainObject(raw)) return null;
    const mode = raw.mode === 'iroh' ? 'iroh' : 'local_ws';
    const port = (Number.isInteger(raw.port) && raw.port >= BRIDGE_PORT_MIN && raw.port <= BRIDGE_PORT_MAX)
      ? raw.port
      : null;
    const secret = (typeof raw.secret === 'string' && /^[0-9a-f]{1,128}$/i.test(raw.secret.trim()))
      ? raw.secret.trim().toLowerCase()
      : null;
    const engineName = typeof raw.engineName === 'string' ? sanitizeDisplayName(raw.engineName, '') : '';
    if (!port && !secret && mode !== 'iroh') return null;
    return { mode, port, secret, engineName };
  }

  function resolveRestoredSessionController(saved, hasWorkerScript = false) {
    if (!isPlainObject(saved)) {
      return {
        localController: 'human',
        wireSeatType: 'human',
        localAiEngineId: null,
        bridgeConfig: null,
        shouldReuseGuestSecretKey: false,
        workerScriptMissing: false,
      };
    }
    const validCtrls = ['human', 'builtin_ai', 'worker_bot', 'bridge_bot'];
    let ctrl = validCtrls.includes(saved.localController) ? saved.localController : null;
    if (!ctrl) {
      const rawWire = saved.role === 'host' ? saved.hostSeatType : saved.seatType;
      if (rawWire === 'native_bot') ctrl = 'bridge_bot';
      else if (rawWire === 'builtin_ai' || rawWire === 'worker_bot' || rawWire === 'bridge_bot') ctrl = rawWire;
      else ctrl = 'human';
    }
    let workerScriptMissing = false;
    if (ctrl === 'worker_bot' && !hasWorkerScript) {
      ctrl = 'human';
      workerScriptMissing = true;
    }
    const bridgeConfig = ctrl === 'bridge_bot' ? normalizeSavedBridgeConfig(saved.bridgeConfig) : null;
    const wireSeatType = ctrl === 'bridge_bot' ? 'native_bot' : ctrl;
    const localAiEngineId = (ctrl === 'builtin_ai' && typeof saved.localAiEngineId === 'string' && saved.localAiEngineId)
      ? saved.localAiEngineId
      : null;
    const shouldReuseGuestSecretKey = Boolean(
      saved.role === 'player' &&
      ctrl === 'bridge_bot' &&
      bridgeConfig &&
      bridgeConfig.mode === 'iroh' &&
      isValidHex64(saved.secretKeyHex)
    );
    return {
      localController: ctrl,
      wireSeatType,
      localAiEngineId,
      bridgeConfig,
      shouldReuseGuestSecretKey,
      workerScriptMissing,
    };
  }

  function upsertChatEntry(buf, entry, cap = CHAT_RING_CAP) {
    if (!Array.isArray(buf) || !entry) return false;
    if (Number.isInteger(entry.id)) {
      const idx = buf.findIndex((x) => x && x.id === entry.id);
      if (idx >= 0) {
        buf[idx] = { ...buf[idx], ...entry };
        return false;
      }
    }
    buf.push(entry);
    if (buf.length > cap) {
      buf.splice(0, buf.length - cap);
    }
    return true;
  }

  function isValidStateHashHex(s) {
    return typeof s === 'string' && /^[0-9a-f]{16}$/.test(s);
  }

  function base64UrlEncodeBytes(u8) {
    let b64 = '';
    if (typeof Buffer !== 'undefined') {
      b64 = Buffer.from(u8.buffer, u8.byteOffset, u8.byteLength).toString('base64');
    } else {
      let bin = '';
      for (let i = 0; i < u8.length; i++) bin += String.fromCharCode(u8[i]);
      b64 = btoa(bin);
    }
    return b64.replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
  }

  function base64UrlDecodeBytes(b64url) {
    if (typeof b64url !== 'string' || !/^[A-Za-z0-9_-]+$/.test(b64url)) {
      throw new Error('Invalid base64url characters');
    }
    if (b64url.length % 4 === 1) {
      throw new Error('Invalid base64url length');
    }
    const pad = b64url.length % 4 === 0 ? '' : '='.repeat(4 - (b64url.length % 4));
    const b64 = b64url.replace(/-/g, '+').replace(/_/g, '/') + pad;
    if (typeof Buffer !== 'undefined') {
      return new Uint8Array(Buffer.from(b64, 'base64'));
    }
    const bin = atob(b64);
    const out = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
    return out;
  }

  // ---------------------------------------------------------------------------
  // Relay URL Validation & Official n0 Allowlist (Matches C++ RelayUrl::parse)
  // ---------------------------------------------------------------------------
  const N0_RELAY_HOST_RE = /^([a-z0-9]{2,16}-[0-9]{1,4})\.(staging-)?relay\.n0\.iroh\.link$/;
  const IPV4_DOTTED_RE = /^\d+\.\d+\.\d+\.\d+$/;

  function classifyRelayRegion(hostname) {
    const h = String(hostname || '').toLowerCase().replace(/\.$/, '');
    for (const r of OFFICIAL_N0_RELAYS) {
      if (r.host === h) return r;
    }
    if (Object.prototype.hasOwnProperty.call(STAGING_N0_REGIONS, h)) {
      return STAGING_N0_REGIONS[h];
    }
    const m = h.match(N0_RELAY_HOST_RE);
    if (m) {
      const code = m[1];
      const prefix = code.slice(0, 3);
      const area = prefix === 'use' ? 'US East'
        : prefix === 'usw' ? 'US West'
        : prefix === 'euc' || prefix === 'euw' ? 'Europe'
        : prefix === 'aps' || prefix === 'apn' ? 'Asia-Pacific'
        : 'Global';
      const stg = m[2] ? ' (Staging)' : '';
      return { id: code, region: area + stg, label: `${area}${stg} · ${code}`, host: h };
    }
    return null;
  }

  function validateRelayUrl(rawUrl) {
    if (typeof rawUrl !== 'string') {
      return { ok: false, error: 'Relay URL must be a string.' };
    }
    const trimmed = rawUrl.trim();
    if (!trimmed || trimmed.length > 256) {
      return { ok: false, error: 'Relay URL is empty or exceeds 256 chars.' };
    }
    // Block backslashes and control/whitespace chars before WHATWG URL parsing
    // so authority splitting matches RFC 3986 / C++ RelayUrl::parse identically.
    for (let i = 0; i < trimmed.length; i++) {
      const c = trimmed.charCodeAt(i);
      if (c <= 0x20 || c === 0x7F || trimmed[i] === '\\') {
        return { ok: false, error: 'Relay URL contains forbidden characters.' };
      }
    }
    // Reject percent-encoded dot-segments before WHATWG URL normalization
    if (/%2e/i.test(trimmed)) {
      return { ok: false, error: 'Percent-encoded dot-segments in relay URL are not permitted.' };
    }
    let u;
    try {
      u = new URL(trimmed);
    } catch (_) {
      return { ok: false, error: 'Malformed relay URL.' };
    }
    if (u.protocol !== 'https:' && u.protocol !== 'wss:') {
      return { ok: false, error: 'Relay URL must use encrypted https or wss.' };
    }
    if (u.username !== '' || u.password !== '') {
      return { ok: false, error: 'Relay URL must not include user credentials.' };
    }
    if (u.search !== '' || u.hash !== '') {
      return { ok: false, error: 'Relay URL must not include query or fragment parameters.' };
    }
    const rawHost = u.hostname.toLowerCase();
    if (!rawHost || rawHost.startsWith('[') || rawHost.includes(':')) {
      return { ok: false, error: 'IP literal relay URLs are not permitted.' };
    }
    // Normalize at most ONE trailing dot (matching codec.cc ParsedUrl::sni_host)
    const hostNorm = rawHost.endsWith('.') ? rawHost.slice(0, -1) : rawHost;
    if (!hostNorm || hostNorm.startsWith('.') || hostNorm.endsWith('.') || hostNorm.includes('..')) {
      return { ok: false, error: 'Invalid domain dots in relay hostname.' };
    }
    if (IPV4_DOTTED_RE.test(hostNorm)) {
      return { ok: false, error: 'IPv4 literal relay URLs are not permitted.' };
    }
    if (!hostNorm.includes('.') || hostNorm === 'localhost' || hostNorm.endsWith('.localhost')) {
      return { ok: false, error: 'Localhost or unqualified relay hostnames are not permitted.' };
    }
    if (!/^[a-z0-9.-]+$/.test(hostNorm)) {
      return { ok: false, error: 'Invalid characters in normalized relay domain.' };
    }
    if (u.pathname.includes('..') || rawUrl.includes('/..')) {
      return { ok: false, error: 'Dot-segment path traversal in relay URL is not permitted.' };
    }
    const portStr = u.port;
    if (portStr !== '') {
      const pNum = Number(portStr);
      if (!Number.isInteger(pNum) || pNum < 1 || pNum > 65535) {
        return { ok: false, error: 'Invalid port in relay URL.' };
      }
    }
    const canonPath = u.pathname.endsWith('/') ? u.pathname : (u.pathname + '/');
    const schemeSep = 'https:' + '//';
    const canonicalUrl = schemeSep + hostNorm + (portStr ? ':' + portStr : '') + canonPath;

    const n0Match = hostNorm.match(N0_RELAY_HOST_RE);
    const isOfficialN0 = Boolean(n0Match && portStr === '' && u.pathname === '/');
    const isStagingN0 = Boolean(isOfficialN0 && n0Match[2]);
    const regionInfo = isOfficialN0 ? classifyRelayRegion(hostNorm) : null;

    return {
      ok: true,
      canonicalUrl,
      hostname: hostNorm,
      port: portStr,
      pathname: canonPath,
      isOfficialN0,
      isStagingN0,
      regionInfo,
    };
  }

  // ---------------------------------------------------------------------------
  // Self-Contained Invite Ticket Codec (bp1_<base64url(JSON)>)
  // ---------------------------------------------------------------------------
  function validateClockSpec(clk) {
    if (clk === null || clk === undefined) {
      return { ok: true, clockCfg: { baseMs: 0, incMs: 0 } };
    }
    if (!isPlainObject(clk)) {
      return { ok: false, error: 'Invalid clock configuration object.' };
    }
    const baseMs = clk.baseMs === undefined ? 0 : clk.baseMs;
    const incMs = clk.incMs === undefined ? 0 : clk.incMs;
    if (!Number.isSafeInteger(baseMs) || !Number.isSafeInteger(incMs)) {
      return { ok: false, error: 'Clock values must be safe integers.' };
    }
    if (baseMs !== 0 && (baseMs < 10000 || baseMs > 10800000)) {
      return { ok: false, error: 'Clock base time must be 0 or between 10s and 3h.' };
    }
    if (incMs < 0 || incMs > 180000 || (baseMs === 0 && incMs > 0)) {
      return { ok: false, error: 'Clock increment must be between 0s and 180s.' };
    }
    return { ok: true, clockCfg: { baseMs, incMs } };
  }

  function formatClockSpecLabel(clockCfg) {
    if (!clockCfg || !clockCfg.baseMs) return 'Untimed';
    const mins = clockCfg.baseMs / 60000;
    const minStr = Number.isInteger(mins) ? String(mins) : mins.toFixed(1);
    const incSec = Math.round((clockCfg.incMs || 0) / 1000);
    return `${minStr} + ${incSec}`;
  }

  function normalizeMaxSpectators(raw, allowSpectators = true) {
    if (!allowSpectators) return 0;
    if (raw === undefined || raw === null || raw === '') return MAX_SPECTATORS;
    const n = typeof raw === 'number' ? raw : Number(raw);
    if (!Number.isFinite(n)) return MAX_SPECTATORS;
    const i = Math.trunc(n);
    if (i < 1) return 1;
    return Math.min(MAX_SPECTATORS_LIMIT, i);
  }

  function validateSpectatorCapSpec(raw, allowSpectators = true) {
    if (!allowSpectators) {
      if (raw !== undefined && raw !== null && raw !== 0) {
        return { ok: false, error: 'Spectator cap cannot be set when spectators are disabled.' };
      }
      return { ok: true, maxSpectators: 0 };
    }
    if (raw === undefined || raw === null) {
      return { ok: true, maxSpectators: MAX_SPECTATORS };
    }
    if (!Number.isInteger(raw) || raw < 1 || raw > MAX_SPECTATORS_LIMIT) {
      return { ok: false, error: `Invalid spectator cap in ticket (expected 1–${MAX_SPECTATORS_LIMIT}).` };
    }
    return { ok: true, maxSpectators: raw };
  }

  function encodeTicket(spec) {
    if (!isPlainObject(spec)) throw new Error('Ticket spec must be an object');
    const g = String(spec.g || '').toLowerCase();
    if (!Object.prototype.hasOwnProperty.call(GAME_HTML_MAP, g)) {
      throw new Error('Unknown gameId in ticket: ' + g);
    }
    const id = String(spec.id || '').toLowerCase();
    if (!isValidHex64(id)) throw new Error('Ticket EndpointId must be 64 hex chars');
    const rv = validateRelayUrl(spec.r);
    if (!rv.ok) throw new Error('Invalid ticket relay URL: ' + rv.error);
    const cv = validateClockSpec(spec.clk);
    if (!cv.ok) throw new Error(cv.error);
    const gv = validateGoRulesSpec(spec.gr !== undefined ? spec.gr : spec.goRules, g);
    if (!gv.ok) throw new Error(gv.error);

    const pol = spec.pol === 'open' ? 'open' : 'fair';
    const payload = {
      v: 1,
      g,
      id,
      r: rv.canonicalUrl,
    };
    if (rv.isOfficialN0 && spec.pk !== 0) payload.pk = 1;
    if (spec.host) payload.host = sanitizeDisplayName(spec.host, 'Host');
    const allowSpec = !(spec.spec === 0 || spec.allowSpectators === false);
    const rawCap = spec.sc !== undefined ? spec.sc : spec.maxSpectators;
    const maxSpec = normalizeMaxSpectators(rawCap, allowSpec);
    payload.pol = pol;
    payload.spec = allowSpec ? 1 : 0;
    if (allowSpec && maxSpec !== MAX_SPECTATORS) {
      payload.sc = maxSpec;
    }
    if (spec.ai === 0 || spec.allowAiSeats === false) payload.ai = 0;
    if (cv.clockCfg.baseMs > 0) {
      payload.clk = { baseMs: cv.clockCfg.baseMs, incMs: cv.clockCfg.incMs };
    }
    if (gv.goRules === 'japanese') {
      payload.gr = 'jp';
    }
    const utf8 = new TextEncoder().encode(JSON.stringify(payload));
    const token = 'bp1_' + base64UrlEncodeBytes(utf8);
    if (token.length > MAX_TICKET_CHARS) {
      throw new Error('Encoded ticket exceeds MAX_TICKET_CHARS');
    }
    return token;
  }

  function extractTicketToken(rawInput) {
    if (typeof rawInput !== 'string') return { ok: false, error: 'Ticket must be a string.' };
    const s = rawInput.trim();
    if (!s) return { ok: false, error: 'Empty invite ticket.' };
    // Explicitly reject query-string tickets (?room= / ?join=) to prevent URL log leaks
    if (/[?&](?:room|join|ticket)=/i.test(s) && !/#join=/.test(s)) {
      return { ok: false, error: 'Query-string invite links are rejected for privacy; use #join= fragments.' };
    }
    let candidate = s;
    const hashIdx = s.indexOf('#join=');
    if (hashIdx >= 0) {
      candidate = s.slice(hashIdx + 6);
      const ampIdx = candidate.indexOf('&');
      if (ampIdx >= 0) candidate = candidate.slice(0, ampIdx);
      try { candidate = decodeURIComponent(candidate); } catch (_) {}
    } else if (s.startsWith('#')) {
      return { ok: false, error: 'Unrecognized URL fragment (expected #join=bp1_...).' };
    }
    if (candidate.length > MAX_TICKET_CHARS) {
      return { ok: false, error: `Ticket exceeds maximum length (${MAX_TICKET_CHARS} chars).` };
    }
    const m = candidate.match(/^bp1_([A-Za-z0-9_-]{20,508})$/);
    if (!m) {
      return { ok: false, error: 'Malformed ticket token (expected bp1_...).' };
    }
    return { ok: true, token: candidate, b64: m[1] };
  }

  function decodeTicket(rawInput) {
    const ext = extractTicketToken(rawInput);
    if (!ext.ok) return ext;
    let rawJson;
    try {
      const bytes = base64UrlDecodeBytes(ext.b64);
      rawJson = new TextDecoder('utf-8', { fatal: true }).decode(bytes);
    } catch (_) {
      return { ok: false, error: 'Invalid base64url or UTF-8 in invite ticket.' };
    }
    let parsed;
    try {
      parsed = JSON.parse(rawJson);
    } catch (_) {
      return { ok: false, error: 'Malformed JSON inside invite ticket.' };
    }
    if (!isPlainObject(parsed)) {
      return { ok: false, error: 'Ticket payload must be a JSON object.' };
    }
    if (parsed.v !== 1) {
      const vStr = (typeof parsed.v === 'number' || typeof parsed.v === 'string') ? String(parsed.v) : typeof parsed.v;
      return { ok: false, error: `Unsupported ticket protocol version: ${vStr}` };
    }
    const g = typeof parsed.g === 'string' ? parsed.g.toLowerCase() : '';
    if (!Object.prototype.hasOwnProperty.call(GAME_HTML_MAP, g)) {
      return { ok: false, error: 'Unknown game identifier in ticket.' };
    }
    const id = typeof parsed.id === 'string' ? parsed.id.toLowerCase() : '';
    if (!isValidHex64(id)) {
      return { ok: false, error: 'Invalid 64-char hex EndpointId in ticket.' };
    }
    const relayCheck = validateRelayUrl(parsed.r);
    if (!relayCheck.ok) {
      return { ok: false, error: `Invalid relay URL in ticket: ${relayCheck.error}` };
    }
    if (parsed.pol !== undefined && parsed.pol !== 'fair' && parsed.pol !== 'open') {
      return { ok: false, error: 'Invalid Fair Play policy in ticket.' };
    }
    const clkCheck = validateClockSpec(parsed.clk);
    if (!clkCheck.ok) {
      return { ok: false, error: clkCheck.error };
    }
    const goRulesCheck = validateGoRulesSpec(parsed.gr, g);
    if (!goRulesCheck.ok) {
      return { ok: false, error: goRulesCheck.error };
    }
    const allowSpectators = parsed.spec === 0 ? false : true;
    const specCapCheck = validateSpectatorCapSpec(parsed.sc, allowSpectators);
    if (!specCapCheck.ok) {
      return { ok: false, error: specCapCheck.error };
    }

    // Construct a fresh prototype-clean object with strictly allowlisted keys
    const ticket = {
      token: ext.token,
      v: 1,
      gameId: g,
      gameInfo: GAME_HTML_MAP[g],
      endpointId: id,
      relayUrl: relayCheck.canonicalUrl,
      relayHost: relayCheck.hostname,
      isOfficialN0: relayCheck.isOfficialN0,
      isStagingN0: relayCheck.isStagingN0,
      regionInfo: relayCheck.regionInfo,
      enablePkarr: Boolean(relayCheck.isOfficialN0 && parsed.pk === 1),
      hostName: sanitizeDisplayName(parsed.host, 'Host'),
      policy: parsed.pol === 'open' ? 'open' : 'fair',
      allowSpectators,
      maxSpectators: specCapCheck.maxSpectators,
      allowAiSeats: parsed.ai === 0 ? false : true,
      clockCfg: clkCheck.clockCfg,
      goRules: goRulesCheck.goRules,
    };
    return { ok: true, ticket };
  }

  // ---------------------------------------------------------------------------
  // External Bridge Bot Pairing Codecs (bplocal1_... & bpbot1_...) + WS URL Check
  // ---------------------------------------------------------------------------
  function validateLocalBridgeWsUrl(rawUrl) {
    if (typeof rawUrl !== 'string') {
      return { ok: false, error: 'Bridge WebSocket URL must be a string.' };
    }
    const trimmed = rawUrl.trim();
    if (!trimmed || trimmed.length > 256) {
      return { ok: false, error: 'Bridge WebSocket URL is empty or exceeds 256 chars.' };
    }
    for (let i = 0; i < trimmed.length; i++) {
      const c = trimmed.charCodeAt(i);
      if (c <= 0x20 || c === 0x7F || trimmed[i] === '\\') {
        return { ok: false, error: 'Bridge WebSocket URL contains forbidden characters.' };
      }
    }
    // Enforce literal loopback 127.0.0.1 authority BEFORE WHATWG URL normalization
    // so integer/hex/octal IPv4 encodings (e.g. 2130706433, 0x7f000001) are rejected.
    if (!/^ws:\/\/127\.0\.0\.1:(\d{1,5})(?:\/)?#token=([0-9a-f]{1,128})$/i.test(trimmed)) {
      return {
        ok: false,
        error: 'Bridge URL must match ws://127.0.0.1:<port>#token=<hex> (loopback ws: only).',
      };
    }
    let u;
    try {
      u = new URL(trimmed);
    } catch (_) {
      return { ok: false, error: 'Malformed local bridge WebSocket URL.' };
    }
    if (u.protocol !== 'ws:' || u.username !== '' || u.password !== '' || u.hostname !== '127.0.0.1') {
      return { ok: false, error: 'Only ws://127.0.0.1 loopback URLs without credentials are allowed.' };
    }
    if (u.search !== '' || (u.pathname !== '' && u.pathname !== '/')) {
      return { ok: false, error: 'Bridge WebSocket URL must not include path segments or query parameters.' };
    }
    const port = Number(u.port);
    if (!Number.isInteger(port) || port < BRIDGE_PORT_MIN || port > BRIDGE_PORT_MAX) {
      return { ok: false, error: `Bridge WebSocket port must be between ${BRIDGE_PORT_MIN} and ${BRIDGE_PORT_MAX}.` };
    }
    const hm = u.hash.match(/^#token=([0-9a-f]{1,128})$/i);
    if (!hm) {
      return { ok: false, error: 'Bridge WebSocket URL must include a non-empty hex #token=<hex>.' };
    }
    const token = hm[1].toLowerCase();
    return {
      ok: true,
      port,
      token,
      secret: token,
      wsUrl: 'ws://127.0.0.1:' + String(port),
    };
  }

  function encodeLocalBridgeToken(spec) {
    if (!isPlainObject(spec)) throw new Error('Local bridge token spec must be an object');
    const g = String(spec.g !== undefined ? spec.g : (spec.gameId || '')).toLowerCase();
    if (!Object.prototype.hasOwnProperty.call(GAME_HTML_MAP, g)) {
      throw new Error('Unknown gameId in local bridge token: ' + g);
    }
    const rawPort = spec.p !== undefined ? spec.p : spec.port;
    const p = Number(rawPort);
    if (!Number.isInteger(p) || p < BRIDGE_PORT_MIN || p > BRIDGE_PORT_MAX) {
      throw new Error(`Invalid local bridge port (expected ${BRIDGE_PORT_MIN}..${BRIDGE_PORT_MAX})`);
    }
    const rawTok = spec.t !== undefined ? spec.t : (spec.token !== undefined ? spec.token : spec.secret);
    const t = typeof rawTok === 'string' ? rawTok.toLowerCase() : '';
    if (!isValidHex32(t)) {
      throw new Error('Local bridge token secret must be 32 lowercase hex chars');
    }
    const payload = { v: 1, g, p, t };
    const utf8 = new TextEncoder().encode(JSON.stringify(payload));
    const token = 'bplocal1_' + base64UrlEncodeBytes(utf8);
    if (token.length > MAX_TICKET_CHARS) {
      throw new Error('Encoded local bridge token exceeds MAX_TICKET_CHARS');
    }
    return token;
  }

  function decodeLocalBridgeToken(rawInput) {
    if (typeof rawInput !== 'string') return { ok: false, error: 'Local bridge token must be a string.' };
    const candidate = rawInput.trim();
    if (!candidate) return { ok: false, error: 'Empty local bridge token.' };
    if (candidate.length > MAX_TICKET_CHARS) {
      return { ok: false, error: `Local bridge token exceeds maximum length (${MAX_TICKET_CHARS} chars).` };
    }
    const m = candidate.match(/^bplocal1_([A-Za-z0-9_-]{12,500})$/);
    if (!m) {
      return { ok: false, error: 'Malformed local bridge token (expected bplocal1_...).' };
    }
    let rawJson;
    try {
      const bytes = base64UrlDecodeBytes(m[1]);
      rawJson = new TextDecoder('utf-8', { fatal: true }).decode(bytes);
    } catch (_) {
      return { ok: false, error: 'Invalid base64url or UTF-8 in local bridge token.' };
    }
    let parsed;
    try {
      parsed = JSON.parse(rawJson);
    } catch (_) {
      return { ok: false, error: 'Malformed JSON inside local bridge token.' };
    }
    if (!isPlainObject(parsed)) {
      return { ok: false, error: 'Local bridge token payload must be a JSON object.' };
    }
    if (parsed.v !== 1) {
      const vStr = (typeof parsed.v === 'number' || typeof parsed.v === 'string') ? String(parsed.v) : typeof parsed.v;
      return { ok: false, error: `Unsupported local bridge token version: ${vStr}` };
    }
    const g = typeof parsed.g === 'string' ? parsed.g.toLowerCase() : '';
    if (!Object.prototype.hasOwnProperty.call(GAME_HTML_MAP, g)) {
      return { ok: false, error: 'Unknown game identifier in local bridge token.' };
    }
    if (!Number.isInteger(parsed.p) || parsed.p < BRIDGE_PORT_MIN || parsed.p > BRIDGE_PORT_MAX) {
      return { ok: false, error: `Invalid port in local bridge token (expected ${BRIDGE_PORT_MIN}..${BRIDGE_PORT_MAX}).` };
    }
    const t = typeof parsed.t === 'string' ? parsed.t.toLowerCase() : '';
    if (!isValidHex32(t)) {
      return { ok: false, error: 'Invalid 32-char hex secret in local bridge token.' };
    }
    return {
      ok: true,
      token: candidate,
      v: 1,
      gameId: g,
      gameInfo: GAME_HTML_MAP[g],
      port: parsed.p,
      secret: t,
      wsUrl: 'ws://127.0.0.1:' + String(parsed.p),
    };
  }

  function parseLocalBridgeInput(rawInput, expectedGameId = null) {
    if (typeof rawInput !== 'string') {
      return { ok: false, error: 'Paste a bplocal1_... token or ws://127.0.0.1:<port>#token=<hex> URL.' };
    }
    const s = rawInput.trim();
    if (!s) {
      return { ok: false, error: 'Paste a bplocal1_... token or ws://127.0.0.1:<port>#token=<hex> URL.' };
    }
    if (s.startsWith('bplocal1_')) {
      const dec = decodeLocalBridgeToken(s);
      if (!dec.ok) return dec;
      if (expectedGameId && dec.gameId !== String(expectedGameId).toLowerCase()) {
        return {
          ok: false,
          error: `Bridge token is for ${dec.gameInfo?.title || dec.gameId}, not ${GAME_HTML_MAP[String(expectedGameId).toLowerCase()]?.title || expectedGameId}.`,
        };
      }
      return {
        ok: true,
        source: 'token',
        gameId: dec.gameId,
        port: dec.port,
        secret: dec.secret,
        wsUrl: dec.wsUrl,
      };
    }
    const wsRes = validateLocalBridgeWsUrl(s);
    if (!wsRes.ok) return wsRes;
    return {
      ok: true,
      source: 'ws_url',
      gameId: expectedGameId ? String(expectedGameId).toLowerCase() : null,
      port: wsRes.port,
      secret: wsRes.token,
      wsUrl: wsRes.wsUrl,
    };
  }

  function encodeIrohBridgeToken(spec) {
    if (!isPlainObject(spec)) throw new Error('iroh bridge token spec must be an object');
    const g = String(spec.g !== undefined ? spec.g : (spec.gameId || '')).toLowerCase();
    if (!Object.prototype.hasOwnProperty.call(GAME_HTML_MAP, g)) {
      throw new Error('Unknown gameId in iroh bridge token: ' + g);
    }
    const id = String(spec.id !== undefined ? spec.id : (spec.endpointId || '')).toLowerCase();
    if (!isValidHex64(id)) {
      throw new Error('iroh bridge token EndpointId must be 64 hex chars');
    }
    const rRaw = spec.r !== undefined ? spec.r : spec.relayUrl;
    const rv = validateRelayUrl(rRaw);
    if (!rv.ok) throw new Error('Invalid iroh bridge relay URL: ' + rv.error);
    const rawTok = spec.t !== undefined ? spec.t : (spec.token !== undefined ? spec.token : spec.secret);
    const t = typeof rawTok === 'string' ? rawTok.toLowerCase() : '';
    if (!isValidHex32(t)) {
      throw new Error('iroh bridge token secret must be 32 lowercase hex chars');
    }
    const pkWant = spec.pk !== undefined ? Boolean(spec.pk) : Boolean(spec.enablePkarr);
    const pk = (rv.isOfficialN0 && pkWant) ? 1 : 0;
    const payload = { v: 1, g, id, r: rv.canonicalUrl, t, pk };
    const utf8 = new TextEncoder().encode(JSON.stringify(payload));
    const token = 'bpbot1_' + base64UrlEncodeBytes(utf8);
    if (token.length > MAX_TICKET_CHARS) {
      throw new Error('Encoded iroh bridge token exceeds MAX_TICKET_CHARS');
    }
    return token;
  }

  function decodeIrohBridgeToken(rawInput) {
    if (typeof rawInput !== 'string') return { ok: false, error: 'iroh bridge token must be a string.' };
    const candidate = rawInput.trim();
    if (!candidate) return { ok: false, error: 'Empty iroh bridge token.' };
    if (candidate.length > MAX_TICKET_CHARS) {
      return { ok: false, error: `iroh bridge token exceeds maximum length (${MAX_TICKET_CHARS} chars).` };
    }
    const m = candidate.match(/^bpbot1_([A-Za-z0-9_-]{20,500})$/);
    if (!m) {
      return { ok: false, error: 'Malformed iroh bridge token (expected bpbot1_...).' };
    }
    let rawJson;
    try {
      const bytes = base64UrlDecodeBytes(m[1]);
      rawJson = new TextDecoder('utf-8', { fatal: true }).decode(bytes);
    } catch (_) {
      return { ok: false, error: 'Invalid base64url or UTF-8 in iroh bridge token.' };
    }
    let parsed;
    try {
      parsed = JSON.parse(rawJson);
    } catch (_) {
      return { ok: false, error: 'Malformed JSON inside iroh bridge token.' };
    }
    if (!isPlainObject(parsed)) {
      return { ok: false, error: 'iroh bridge token payload must be a JSON object.' };
    }
    if (parsed.v !== 1) {
      const vStr = (typeof parsed.v === 'number' || typeof parsed.v === 'string') ? String(parsed.v) : typeof parsed.v;
      return { ok: false, error: `Unsupported iroh bridge token version: ${vStr}` };
    }
    const g = typeof parsed.g === 'string' ? parsed.g.toLowerCase() : '';
    if (!Object.prototype.hasOwnProperty.call(GAME_HTML_MAP, g)) {
      return { ok: false, error: 'Unknown game identifier in iroh bridge token.' };
    }
    const id = typeof parsed.id === 'string' ? parsed.id.toLowerCase() : '';
    if (!isValidHex64(id)) {
      return { ok: false, error: 'Invalid 64-char hex EndpointId in iroh bridge token.' };
    }
    const rv = validateRelayUrl(parsed.r);
    if (!rv.ok) {
      return { ok: false, error: `Invalid relay URL in iroh bridge token: ${rv.error}` };
    }
    const t = typeof parsed.t === 'string' ? parsed.t.toLowerCase() : '';
    if (!isValidHex32(t)) {
      return { ok: false, error: 'Invalid 32-char hex secret in iroh bridge token.' };
    }
    if (parsed.pk !== undefined && parsed.pk !== 0 && parsed.pk !== 1) {
      return { ok: false, error: 'Invalid pk flag in iroh bridge token (expected 0 or 1).' };
    }
    return {
      ok: true,
      token: candidate,
      v: 1,
      gameId: g,
      gameInfo: GAME_HTML_MAP[g],
      endpointId: id,
      relayUrl: rv.canonicalUrl,
      relayHost: rv.hostname,
      isOfficialN0: rv.isOfficialN0,
      enablePkarr: Boolean(rv.isOfficialN0 && parsed.pk === 1),
      pk: (rv.isOfficialN0 && parsed.pk === 1) ? 1 : 0,
      secret: t,
    };
  }

  // ---------------------------------------------------------------------------
  // Length-Prefixed Binary Framing (uint32be + UTF-8 JSON, 2 <= len <= 65536)
  // ---------------------------------------------------------------------------
  class ProtocolFrameError extends Error {
    constructor(code, appCode, message) {
      super(message);
      this.name = 'ProtocolFrameError';
      this.code = code;
      this.appCode = appCode;
    }
  }

  function encodeFrame(msgObj) {
    if (!isPlainObject(msgObj) || typeof msgObj.type !== 'string') {
      throw new ProtocolFrameError('SCHEMA_INVALID', ERR_CODES.SCHEMA_INVALID, 'Frame must be a JSON object with string type');
    }
    const payload = new TextEncoder().encode(JSON.stringify(msgObj));
    if (payload.byteLength < MIN_FRAME_BYTES || payload.byteLength > MAX_FRAME_BYTES) {
      throw new ProtocolFrameError(
        'FRAME_SIZE',
        ERR_CODES.FRAME_SIZE,
        `Encoded frame size ${payload.byteLength} out of bounds [${MIN_FRAME_BYTES}, ${MAX_FRAME_BYTES}]`
      );
    }
    // Single contiguous buffer so writeAll transmits [4B uint32be || payload] atomically
    const frame = new Uint8Array(4 + payload.byteLength);
    new DataView(frame.buffer).setUint32(0, payload.byteLength >>> 0, false);
    frame.set(payload, 4);
    return frame;
  }

  function validateFrameLength(header4Bytes) {
    if (!(header4Bytes instanceof Uint8Array) || header4Bytes.byteLength !== 4) {
      throw new ProtocolFrameError('FRAME_SIZE', ERR_CODES.FRAME_SIZE, 'Expected 4-byte uint32be frame header');
    }
    const dv = new DataView(header4Bytes.buffer, header4Bytes.byteOffset, 4);
    const len = dv.getUint32(0, false) >>> 0;
    if (len < MIN_FRAME_BYTES || len > MAX_FRAME_BYTES) {
      throw new ProtocolFrameError(
        'FRAME_SIZE',
        ERR_CODES.FRAME_SIZE,
        `Inbound uint32be frame length ${len} violates bounds [${MIN_FRAME_BYTES}, ${MAX_FRAME_BYTES}]`
      );
    }
    return len;
  }

  async function readNextFrame(stream) {
    const hdr = await stream.readExact(4);
    // Validate BEFORE calling stream.readExact(len) to prevent OOM reserve()
    const len = validateFrameLength(hdr);
    const body = await stream.readExact(len);
    if (!(body instanceof Uint8Array) || body.byteLength !== len) {
      throw new ProtocolFrameError('FRAME_SIZE', ERR_CODES.FRAME_SIZE, 'Truncated frame payload');
    }
    let jsonText;
    try {
      jsonText = new TextDecoder('utf-8', { fatal: true }).decode(body);
    } catch (_) {
      throw new ProtocolFrameError('SCHEMA_INVALID', ERR_CODES.SCHEMA_INVALID, 'Invalid UTF-8 in frame');
    }
    let obj;
    try {
      obj = JSON.parse(jsonText);
    } catch (_) {
      throw new ProtocolFrameError('SCHEMA_INVALID', ERR_CODES.SCHEMA_INVALID, 'Malformed JSON in frame');
    }
    if (!isPlainObject(obj) || typeof obj.type !== 'string' || obj.type.length > 48) {
      throw new ProtocolFrameError('SCHEMA_INVALID', ERR_CODES.SCHEMA_INVALID, 'Frame JSON missing valid type');
    }
    return obj;
  }

  // ---------------------------------------------------------------------------
  // Drift-Bank Self-Reported Turn Clocks (TurnClockAuthority)
  // ---------------------------------------------------------------------------
  class TurnClockAuthority {
    constructor(clockCfg = { baseMs: 0, incMs: 0 }, clockSource = null) {
      const baseMs = Number.isSafeInteger(clockCfg?.baseMs) && clockCfg.baseMs > 0 ? clockCfg.baseMs : 0;
      const incMs = baseMs > 0 && Number.isSafeInteger(clockCfg?.incMs) && clockCfg.incMs >= 0 ? clockCfg.incMs : 0;
      this.baseMs = baseMs;
      this.incMs = incMs;
      this._nowMono = clockSource?.nowMono || (() => (typeof performance !== 'undefined' ? performance.now() : Date.now()));
      this._nowWall = clockSource?.nowWall || (() => Date.now());

      this.remainingMs = { 1: baseMs, 2: baseMs };
      this.driftBankMs = { 1: MAX_DRIFT_BANK_MS, 2: MAX_DRIFT_BANK_MS };
      this.activeSeat = 1;
      this.running = false; // Starts at ply === 1 after P1 makes opening move
      this.ended = false;
      this.autoPassSuspended = false;
      this.turnStartMono = this._nowMono();
      this.turnStartWallMs = this._nowWall();
      this.plySnapshots = new Map();
      this.plySnapshots.set(0, { rem1: baseMs, rem2: baseMs, incSeat: 0, incMs: 0 });
    }

    isTimed() {
      return this.baseMs > 0;
    }

    reset() {
      this.remainingMs = { 1: this.baseMs, 2: this.baseMs };
      this.driftBankMs = { 1: MAX_DRIFT_BANK_MS, 2: MAX_DRIFT_BANK_MS };
      this.activeSeat = 1;
      this.running = false;
      this.ended = false;
      this.autoPassSuspended = false;
      this.turnStartMono = this._nowMono();
      this.turnStartWallMs = this._nowWall();
      this.plySnapshots.clear();
      this.plySnapshots.set(0, { rem1: this.baseMs, rem2: this.baseMs, incSeat: 0, incMs: 0 });
    }

    // OS-sleep safe elapsed time: catches mobile/laptop sleep where performance.now() pauses
    getCurrentTurnElapsedMs() {
      if (!this.isTimed() || !this.running || this.ended || this.autoPassSuspended) return 0;
      const dMono = this._nowMono() - this.turnStartMono;
      const dWall = this._nowWall() - this.turnStartWallMs;
      return Math.max(0, Math.round(Math.max(dMono, dWall)));
    }

    getLiveRemainingMs(seat) {
      if (!this.isTimed()) return 0;
      const base = this.remainingMs[seat] ?? 0;
      if (!this.running || this.ended || this.activeSeat !== seat) return base;
      return Math.max(0, base - this.getCurrentTurnElapsedMs());
    }

    snapshot() {
      return {
        timed: this.isTimed(),
        baseMs: this.baseMs,
        incMs: this.incMs,
        p1Ms: this.getLiveRemainingMs(1),
        p2Ms: this.getLiveRemainingMs(2),
        activeSeat: this.activeSeat,
        running: this.running && !this.ended,
      };
    }

    loadFromWireSnapshot(wireSnap) {
      this.ended = false;
      this.autoPassSuspended = false;
      if (!wireSnap || !wireSnap.timed) {
        this.baseMs = 0;
        this.incMs = 0;
        this.running = false;
        return;
      }
      this.baseMs = Math.max(0, Math.round(wireSnap.baseMs || 0));
      this.incMs = Math.max(0, Math.round(wireSnap.incMs || 0));
      this.remainingMs[1] = Math.max(0, Math.round(wireSnap.p1Ms ?? this.baseMs));
      this.remainingMs[2] = Math.max(0, Math.round(wireSnap.p2Ms ?? this.baseMs));
      this.activeSeat = wireSnap.activeSeat === 2 ? 2 : 1;
      this.running = Boolean(wireSnap.running);
      this.turnStartMono = this._nowMono();
      this.turnStartWallMs = this._nowWall();
    }

    exportAuthorityState() {
      const plySnapshots = [];
      for (const [ply, entry] of this.plySnapshots.entries()) {
        if (Number.isInteger(ply) && ply >= 0 && entry) {
          plySnapshots.push([
            ply,
            {
              rem1: Math.max(0, Math.round(entry.rem1 || 0)),
              rem2: Math.max(0, Math.round(entry.rem2 || 0)),
              incSeat: entry.incSeat === 1 || entry.incSeat === 2 ? entry.incSeat : 0,
              incMs: Math.max(0, Math.round(entry.incMs || 0)),
            },
          ]);
        }
      }
      return {
        driftBankMs: {
          1: Math.min(MAX_DRIFT_BANK_MS, Math.max(0, Math.round(this.driftBankMs[1] ?? MAX_DRIFT_BANK_MS))),
          2: Math.min(MAX_DRIFT_BANK_MS, Math.max(0, Math.round(this.driftBankMs[2] ?? MAX_DRIFT_BANK_MS))),
        },
        plySnapshots,
      };
    }

    restoreAuthorityState(st) {
      if (!isPlainObject(st)) return;
      if (isPlainObject(st.driftBankMs)) {
        for (const seat of [1, 2]) {
          const v = st.driftBankMs[seat];
          if (typeof v === 'number' && Number.isFinite(v)) {
            this.driftBankMs[seat] = Math.min(MAX_DRIFT_BANK_MS, Math.max(0, Math.round(v)));
          }
        }
      }
      if (Array.isArray(st.plySnapshots)) {
        this.plySnapshots.clear();
        const maxRem = this.baseMs > 0 ? this.baseMs + 10800000 : 0;
        const clampRem = (x) => (this.baseMs > 0 ? Math.min(maxRem, Math.max(0, Math.round(x))) : 0);
        for (const item of st.plySnapshots) {
          if (this.plySnapshots.size >= 4096) break;
          if (!Array.isArray(item) || item.length !== 2) continue;
          const [ply, entry] = item;
          if (!Number.isInteger(ply) || ply < 0 || !isPlainObject(entry)) continue;
          if (typeof entry.rem1 !== 'number' || !Number.isFinite(entry.rem1)) continue;
          if (typeof entry.rem2 !== 'number' || !Number.isFinite(entry.rem2)) continue;
          const incSeat = entry.incSeat === 1 || entry.incSeat === 2 ? entry.incSeat : 0;
          const incMs = (typeof entry.incMs === 'number' && Number.isFinite(entry.incMs))
            ? Math.min(180000, Math.max(0, Math.round(entry.incMs)))
            : 0;
          this.plySnapshots.set(ply, {
            rem1: clampRem(entry.rem1),
            rem2: clampRem(entry.rem2),
            incSeat,
            incMs,
          });
        }
        if (!this.plySnapshots.has(0)) {
          this.plySnapshots.set(0, { rem1: this.baseMs, rem2: this.baseMs, incSeat: 0, incMs: 0 });
        }
      }
    }

    pauseBetweenAutoPass() {
      this.autoPassSuspended = true;
      this.turnStartMono = this._nowMono();
      this.turnStartWallMs = this._nowWall();
    }

    startTurnFor(nextSeat) {
      this.autoPassSuspended = false;
      this.activeSeat = nextSeat === 2 ? 2 : 1;
      this.turnStartMono = this._nowMono();
      this.turnStartWallMs = this._nowWall();
    }

    compensateHostReloadDowntime(downtimeMs) {
      const dt = Math.max(0, Math.round(downtimeMs || 0));
      if (dt > 0) {
        this.turnStartMono = Math.min(this._nowMono(), this.turnStartMono + dt);
        this.turnStartWallMs = Math.min(this._nowWall(), this.turnStartWallMs + dt);
      }
    }

    getRemoteFlagGraceMs(rttUs = 100000) {
      const rttComp = Math.min(1000, Math.max(0, Math.round((rttUs || 0) / 1000)));
      return Math.min(1000, Math.max(250, Math.round(rttComp * 1.5)));
    }

    getAuthoritativeFlagDelayMs(seat, isRemoteSeat, rttUs = 100000) {
      if (!this.isTimed() || !this.running || this.ended) return null;
      const rem = this.getLiveRemainingMs(seat);
      if (!isRemoteSeat) return Math.max(1, rem);
      const graceMs = this.getRemoteFlagGraceMs(rttUs);
      return Math.max(1, rem + graceMs);
    }

    applyMove(plyIndex, seat, nextSeat, opts = {}) {
      const isAutoPass = Boolean(opts.isAutoPass);
      const isRemote = Boolean(opts.isRemote);
      const rttUs = opts.rttUs >>> 0;

      if (!this.isTimed()) {
        this.activeSeat = nextSeat;
        return { flagged: false, effectiveElapsedMs: 0, snapshot: this.snapshot() };
      }

      // Record pre-move snapshot at plyIndex before mutating
      this.plySnapshots.set(plyIndex, {
        rem1: this.remainingMs[1],
        rem2: this.remainingMs[2],
        incSeat: 0,
        incMs: 0,
      });

      // Ply 0 opening move: 0 deduction, 0 increment, starts the running match clock!
      if (plyIndex === 0 || !this.running) {
        this.running = true;
        this.startTurnFor(nextSeat);
        this.plySnapshots.set(plyIndex + 1, {
          rem1: this.remainingMs[1],
          rem2: this.remainingMs[2],
          incSeat: 0,
          incMs: 0,
        });
        return { flagged: false, effectiveElapsedMs: 0, snapshot: this.snapshot() };
      }

      // Othello forced autoPass (-1): 0 ms deducted and 0 ms Fischer increment added!
      if (isAutoPass) {
        this.startTurnFor(nextSeat);
        this.plySnapshots.set(plyIndex + 1, {
          rem1: this.remainingMs[1],
          rem2: this.remainingMs[2],
          incSeat: 0,
          incMs: 0,
        });
        return { flagged: false, effectiveElapsedMs: 0, snapshot: this.snapshot() };
      }

      const hostElapsedMs = opts.hostElapsedMs !== undefined
        ? Math.max(0, Math.round(opts.hostElapsedMs))
        : this.getCurrentTurnElapsedMs();

      let effectiveElapsedMs = hostElapsedMs;
      if (isRemote) {
        const rttMs = Math.min(1000, Math.max(0, Math.round(rttUs / 1000)));
        const expectedMs = Math.max(0, hostElapsedMs - rttMs);
        const reportedValid = Number.isSafeInteger(opts.reportedElapsedMs) && opts.reportedElapsedMs >= 0;
        const reported = reportedValid ? opts.reportedElapsedMs : hostElapsedMs;

        if (reported >= expectedMs) {
          effectiveElapsedMs = Math.min(reported, hostElapsedMs + 1000);
        } else {
          const shortfall = expectedMs - reported;
          const perMoveJitterCap = Math.min(600, Math.max(150, Math.round(rttMs * 0.5 + 120)));
          const jitterCandidate = Math.min(shortfall, perMoveJitterCap);
          const coveredByBank = Math.min(jitterCandidate, this.driftBankMs[seat]);
          this.driftBankMs[seat] -= coveredByBank;
          effectiveElapsedMs = expectedMs - coveredByBank;
        }
      }

      // Check flag BEFORE adding Fischer increment!
      const afterDeduct = this.remainingMs[seat] - effectiveElapsedMs;
      if (afterDeduct <= 0) {
        this.remainingMs[seat] = 0;
        this.running = false;
        this.ended = true;
        return { flagged: true, effectiveElapsedMs, snapshot: this.snapshot() };
      }

      this.remainingMs[seat] = afterDeduct + this.incMs;
      const preEntry = this.plySnapshots.get(plyIndex);
      if (preEntry) {
        preEntry.incSeat = seat;
        preEntry.incMs = this.incMs;
      }

      if (opts.holdNextTurnStart) {
        this.activeSeat = nextSeat;
        this.pauseBetweenAutoPass();
      } else {
        this.startTurnFor(nextSeat);
      }

      this.plySnapshots.set(plyIndex + 1, {
        rem1: this.remainingMs[1],
        rem2: this.remainingMs[2],
        incSeat: 0,
        incMs: 0,
      });

      return { flagged: false, effectiveElapsedMs, snapshot: this.snapshot() };
    }

    // Anti-increment-farming takeback clock restoration
    restoreOnTakeback(currentPly, targetPly, targetTurnSeat) {
      if (!this.isTimed()) {
        this.activeSeat = targetTurnSeat;
        return this.snapshot();
      }
      const cur1 = this.getLiveRemainingMs(1);
      const cur2 = this.getLiveRemainingMs(2);
      let undoneInc1 = 0;
      let undoneInc2 = 0;
      for (let p = targetPly; p < currentPly; p++) {
        const entry = this.plySnapshots.get(p);
        if (entry) {
          if (entry.incSeat === 1) undoneInc1 += entry.incMs;
          else if (entry.incSeat === 2) undoneInc2 += entry.incMs;
        }
        if (p > targetPly) this.plySnapshots.delete(p);
      }
      const snapTarget = this.plySnapshots.get(targetPly) || { rem1: this.baseMs, rem2: this.baseMs };
      this.remainingMs[1] = Math.min(Math.max(0, cur1 - undoneInc1), snapTarget.rem1);
      this.remainingMs[2] = Math.min(Math.max(0, cur2 - undoneInc2), snapTarget.rem2);
      const cleanEntry = this.plySnapshots.get(targetPly);
      if (cleanEntry) {
        cleanEntry.incSeat = 0;
        cleanEntry.incMs = 0;
      }
      if (targetPly === 0) {
        this.running = false;
        this.activeSeat = 1;
        this.turnStartMono = this._nowMono();
        this.turnStartWallMs = this._nowWall();
      } else {
        this.running = true;
        this.startTurnFor(targetTurnSeat);
      }
      return this.snapshot();
    }

    stop() {
      if (this.isTimed() && this.running && !this.ended) {
        this.remainingMs[this.activeSeat] = this.getLiveRemainingMs(this.activeSeat);
      }
      this.running = false;
      this.ended = true;
      this.autoPassSuspended = false;
    }
  }

  function formatClockMs(ms) {
    const clamped = Math.max(0, Math.round(ms || 0));
    if (clamped < 10000) {
      const tenths = Math.floor(clamped / 100);
      return `0:${String(Math.floor(tenths / 10)).padStart(2, '0')}.${tenths % 10}`;
    }
    const totalSec = Math.ceil(clamped / 1000);
    const mins = Math.floor(totalSec / 60);
    const secs = totalSec % 60;
    return `${mins}:${String(secs).padStart(2, '0')}`;
  }

  // ---------------------------------------------------------------------------
  // Two-Channel Fair Play Chat Store (FairPlayChatStore)
  // ---------------------------------------------------------------------------
  class FairPlayChatStore {
    constructor(policy = 'fair', nowFn = () => Date.now()) {
      this.policy = policy === 'open' ? 'open' : 'fair';
      this._now = nowFn;
      this.matchChat = [];
      this.spectatorChat = [];
      this._rateBuckets = new Map(); // peerKey -> number[] timestamps
      this._nextMsgId = 1;
    }

    resetForRematch() {
      // Preserve both matchChat and previously revealed spectatorChat across rematches;
      // new Fair Play spectator messages during the next live game stay unrevealed until it ends.
    }

    loadPersisted(matchChat, spectatorChat, defaultRevealed = false) {
      this.matchChat = Array.isArray(matchChat)
        ? matchChat.slice(-CHAT_RING_CAP).map((e) => (e ? { ...e } : e)).filter(Boolean)
        : [];
      this.spectatorChat = Array.isArray(spectatorChat)
        ? spectatorChat.slice(-CHAT_RING_CAP).map((e) => (e ? {
            ...e,
            revealed: typeof e.revealed === 'boolean' ? e.revealed : Boolean(defaultRevealed),
          } : e)).filter(Boolean)
        : [];
      let maxId = 0;
      for (const arr of [this.matchChat, this.spectatorChat]) {
        for (const item of arr) {
          if (item && Number.isInteger(item.id) && item.id > maxId) {
            maxId = item.id;
          }
        }
      }
      if (maxId >= this._nextMsgId) {
        this._nextMsgId = maxId + 1;
      }
    }

    checkRateLimit(peerKey) {
      const now = this._now();
      let arr = this._rateBuckets.get(peerKey);
      if (!arr) {
        arr = [];
        this._rateBuckets.set(peerKey, arr);
      }
      while (arr.length > 0 && now - arr[0] > CHAT_RATE_WINDOW_MS) {
        arr.shift();
      }
      if (arr.length >= CHAT_RATE_MAX) {
        return false;
      }
      arr.push(now);
      return true;
    }

    acceptIncomingChat(peerMeta, rawChannel, rawText, matchId, matchEnded, bothSeatsAreBots = false) {
      if (!this.checkRateLimit(peerMeta.rateKey)) {
        return { ok: false, code: 'CHAT_RATE_LIMIT', error: 'Sending messages too quickly (max 5 per 10s).' };
      }
      const text = sanitizeChatText(rawText);
      if (!text) {
        return { ok: false, code: 'CHAT_EMPTY', error: 'Empty chat message.' };
      }

      const liveSpectatorUnlocked = (this.policy === 'open') || Boolean(matchEnded) || Boolean(bothSeatsAreBots);
      let channel = 'match';
      if (this.policy === 'fair') {
        if (peerMeta.role === 'spectator') {
          // Unified chat with strict Fair Play isolation: live spectator messages are
          // routed to the spectator buffer (hidden from human players until match end,
          // or revealed live immediately when both players are bots); post-game messages join match chat.
          channel = matchEnded ? 'match' : 'spectator';
        } else {
          channel = 'match';
        }
      } else {
        channel = 'match';
      }

      const entry = {
        id: this._nextMsgId++,
        matchId,
        channel,
        from: sanitizeDisplayName(peerMeta.name, peerMeta.role === 'spectator' ? 'Anonymous' : 'Player'),
        role: peerMeta.role === 'spectator' ? 'spectator' : 'player',
        seat: peerMeta.seat || 0,
        text,
        ts: this._now(),
        ...(channel === 'spectator' ? { revealed: liveSpectatorUnlocked } : {}),
      };

      const targetBuf = channel === 'spectator' ? this.spectatorChat : this.matchChat;
      targetBuf.push(entry);
      if (targetBuf.length > CHAT_RING_CAP) {
        targetBuf.splice(0, targetBuf.length - CHAT_RING_CAP);
      }

      const forwardToPlayers = (channel !== 'spectator') || Boolean(entry.revealed);
      return { ok: true, entry, forwardToPlayers, forwardToSpectators: true };
    }

    revealAllSpectatorChat() {
      const newlyRevealed = [];
      for (const entry of this.spectatorChat) {
        if (entry && entry.revealed !== true) {
          entry.revealed = true;
          newlyRevealed.push(entry);
        }
      }
      return newlyRevealed;
    }

    buildSnapshotForRole(role, matchEnded, bothSeatsAreBots = false) {
      const mChat = this.matchChat.slice(-SNAPSHOT_CHAT_CAP);
      const canSeeAllSpec = (this.policy === 'open') || Boolean(matchEnded) || (role === 'spectator') || Boolean(bothSeatsAreBots);
      let sChat;
      if (canSeeAllSpec) {
        sChat = role === 'player'
          ? this.spectatorChat.slice(-SNAPSHOT_CHAT_CAP).map((e) => (e ? { ...e, revealed: true } : e)).filter(Boolean)
          : this.spectatorChat.slice(-SNAPSHOT_CHAT_CAP);
      } else {
        // Live Fair Play with at least one human player: keep previously revealed spectator
        // messages from prior games visible while hiding unrevealed messages from the current game!
        sChat = this.spectatorChat
          .filter((e) => e && e.revealed === true)
          .slice(-SNAPSHOT_CHAT_CAP);
      }
      return { matchChat: mChat, spectatorChat: sChat };
    }

    buildUnlockPayload(matchId = 0, entriesOverride = null) {
      const source = Array.isArray(entriesOverride) ? entriesOverride : this.spectatorChat;
      const entries = source.slice(-SNAPSHOT_CHAT_CAP).map((e) => (e ? { ...e, revealed: true } : e)).filter(Boolean);
      while (entries.length > 0) {
        const frame = {
          type: 'SPECTATOR_CHAT_UNLOCK',
          matchId,
          spectatorChat: entries,
        };
        if (utf8ByteLength(JSON.stringify(frame)) <= SAFE_FRAME_BUDGET) break;
        entries.shift();
      }
      return entries;
    }
  }

  // ---------------------------------------------------------------------------
  // Othello-Safe Takeback Target Ply Helper
  // ---------------------------------------------------------------------------
  function computeTakebackTargetPly(moveHistory, requesterSeat) {
    if (!Array.isArray(moveHistory) || moveHistory.length === 0) return -1;
    for (let i = moveHistory.length - 1; i >= 0; i--) {
      const h = moveHistory[i];
      if (h && h.side === requesterSeat && h.moveId !== -1) {
        return i;
      }
    }
    return -1;
  }

  function mapSeatKind(seatType) {
    if (seatType === 'builtin_ai') return 'builtin_ai';
    if (seatType === 'worker_bot') return 'worker_bot';
    if (seatType === 'bridge_bot') return 'bridge_bot';
    if (seatType === 'native_bot') return 'remote';
    return 'human';
  }

  function badgeForSeatType(seatType) {
    if (seatType === 'builtin_ai') return '🤖 BoardPack AI';
    if (seatType === 'worker_bot') return '⚙ Worker Bot';
    if (seatType === 'bridge_bot') return '⚡ Bridge Bot';
    if (seatType === 'native_bot') return '🤖 Native Bot';
    return '';
  }

  function normalizeWinner(gameWinner) {
    // Normalizes Tak C internal winner === 3 (draw) to canonical 0
    return (gameWinner === 1 || gameWinner === 2) ? gameWinner : 0;
  }

  // ---------------------------------------------------------------------------
  // Transport 1: MockBroadcastTransport (?net=mock & Deterministic Node Tests)
  // ---------------------------------------------------------------------------
  const mockProcessHub = {
    endpoints: new Map(), // endpointIdHex -> MockEndpoint
    listeners: new Set(),
  };

  function deriveMockEndpointIdFromSecret(secretKeyHex) {
    // Deterministic 64-hex public ID derived from 64-hex secret key so Host/Guest
    // sessionStorage reload re-binds the exact same EndpointId!
    let h0 = 0x6a09e667 >>> 0, h1 = 0xbb67ae85 >>> 0, h2 = 0x3c6ef372 >>> 0, h3 = 0xa54ff53a >>> 0;
    let h4 = 0x510e527f >>> 0, h5 = 0x9b05688c >>> 0, h6 = 0x1f83d9ab >>> 0, h7 = 0x5be0cd19 >>> 0;
    for (let i = 0; i < secretKeyHex.length; i++) {
      const c = secretKeyHex.charCodeAt(i);
      h0 = Math.imul(h0 ^ c, 0x85ebca6b) >>> 0;
      h1 = Math.imul(h1 ^ (h0 >>> 13), 0xc2b2ae35) >>> 0;
      h2 = Math.imul(h2 ^ (c * 17), 0x27d4eb2f) >>> 0;
      h3 = Math.imul(h3 ^ (h2 >>> 15), 0x165667b1) >>> 0;
      h4 = Math.imul(h4 ^ (c + i), 0x85ebca6b) >>> 0;
      h5 = Math.imul(h5 ^ (h4 >>> 11), 0xc2b2ae35) >>> 0;
      h6 = Math.imul(h6 ^ (c * 31 + i), 0x27d4eb2f) >>> 0;
      h7 = Math.imul(h7 ^ (h6 >>> 16), 0x165667b1) >>> 0;
    }
    return [h0, h1, h2, h3, h4, h5, h6, h7].map((x) => (x >>> 0).toString(16).padStart(8, '0')).join('');
  }

  class MockByteQueue {
    constructor() {
      this._chunks = [];
      this._total = 0;
      this._eof = false;
      this._closedErr = null;
      this._waiter = null;
    }

    push(u8) {
      if (this._eof || this._closedErr) return;
      if (u8 && u8.byteLength > 0) {
        this._chunks.push(new Uint8Array(u8));
        this._total += u8.byteLength;
      }
      this._pump();
    }

    finish() {
      this._eof = true;
      this._pump();
    }

    abort(err) {
      if (this._closedErr) return;
      this._closedErr = err || new Error('Stream closed');
      this._pump();
    }

    readExact(n) {
      if (!Number.isInteger(n) || n <= 0 || n > MAX_FRAME_BYTES) {
        return Promise.reject(new ProtocolFrameError('FRAME_SIZE', ERR_CODES.FRAME_SIZE, `Invalid readExact(${n})`));
      }
      return new Promise((resolve, reject) => {
        this._waiter = { n, resolve, reject };
        this._pump();
      });
    }

    _pump() {
      if (!this._waiter) return;
      const w = this._waiter;
      if (this._total >= w.n) {
        this._waiter = null;
        const out = new Uint8Array(w.n);
        let copied = 0;
        while (copied < w.n) {
          const head = this._chunks[0];
          const take = Math.min(head.byteLength, w.n - copied);
          out.set(head.subarray(0, take), copied);
          copied += take;
          if (take === head.byteLength) this._chunks.shift();
          else this._chunks[0] = head.subarray(take);
        }
        this._total -= w.n;
        w.resolve(out);
        return;
      }
      if (this._closedErr) {
        this._waiter = null;
        w.reject(this._closedErr);
        return;
      }
      if (this._eof) {
        this._waiter = null;
        w.reject(new Error('Unexpected EOF before readExact completed'));
      }
    }
  }

  class MockBroadcastTransport {
    constructor(opts = {}) {
      this.channelName = opts.channelName || 'bp_mock_iroh_v1';
      this.simulatedRttUs = opts.simulatedRttUs ?? 24000;
      this.useBroadcastChannel = opts.useBroadcastChannel !== false && typeof BroadcastChannel !== 'undefined';
    }

    async bind(opts = {}) {
      const secretKeyHex = isValidHex64(opts.secretKeyHex) ? opts.secretKeyHex : randomHex(32);
      const endpointId = deriveMockEndpointIdFromSecret(secretKeyHex);
      const homeRelayUrl = opts.customRelayUrl || OFFICIAL_N0_RELAYS[0].url;
      const alpn = opts.alpn || ALPN;
      const rttUs = this.simulatedRttUs;

      let bc = null;
      const ep = {
        _closed: false,
        _incomingQueue: [],
        _incomingWaiters: [],
        _conns: new Map(), // connKey -> localConn
        _pendingDials: new Map(),

        id: () => endpointId,
        secretKeyHex: () => secretKeyHex,
        homeRelay: () => homeRelayUrl,
        online: async () => {},

        _deliverPacket: (pkt) => {
          if (ep._closed || !pkt || pkt.to !== endpointId) return;
          if (pkt.kind === 'dial') {
            if (pkt.alpn !== alpn) {
              sendPacket({ kind: 'dial_rej', to: pkt.from, from: endpointId, connKey: pkt.connKey, reason: 'ALPN mismatch' });
              return;
            }
            const inc = {
              accept: async () => {
                if (ep._closed) throw new Error('Endpoint closed');
                const conn = createConn(pkt.connKey, pkt.from, true);
                ep._conns.set(pkt.connKey, conn);
                sendPacket({ kind: 'dial_ack', to: pkt.from, from: endpointId, connKey: pkt.connKey });
                return conn;
              },
              refuse: (reason = 'refused') => {
                sendPacket({ kind: 'dial_rej', to: pkt.from, from: endpointId, connKey: pkt.connKey, reason });
              },
            };
            if (ep._incomingWaiters.length > 0) {
              const w = ep._incomingWaiters.shift();
              w(inc);
            } else {
              ep._incomingQueue.push(inc);
            }
          } else if (pkt.kind === 'dial_ack') {
            const pend = ep._pendingDials.get(pkt.connKey);
            if (pend) {
              ep._pendingDials.delete(pkt.connKey);
              const conn = createConn(pkt.connKey, pkt.from, false);
              ep._conns.set(pkt.connKey, conn);
              pend.resolve(conn);
            }
          } else if (pkt.kind === 'dial_rej') {
            const pend = ep._pendingDials.get(pkt.connKey);
            if (pend) {
              ep._pendingDials.delete(pkt.connKey);
              pend.reject(new Error(pkt.reason || 'Connection refused'));
            }
          } else {
            const conn = ep._conns.get(pkt.connKey);
            if (conn) conn._onPacket(pkt);
          }
        },

        acceptIncoming: () => {
          if (ep._closed) return Promise.resolve(null);
          if (ep._incomingQueue.length > 0) return Promise.resolve(ep._incomingQueue.shift());
          return new Promise((resolve) => ep._incomingWaiters.push(resolve));
        },

        connect: (peerIdHex, _relayUrl, dialAlpn) => {
          if (ep._closed) return Promise.reject(new Error('Endpoint closed'));
          const connKey = randomHex(12);
          return new Promise((resolve, reject) => {
            const timer = setTimeout(() => {
              if (ep._pendingDials.delete(connKey)) {
                reject(new Error('Mock connect timed out (host unreachable)'));
              }
            }, 4000);
            ep._pendingDials.set(connKey, {
              resolve: (c) => { clearTimeout(timer); resolve(c); },
              reject: (e) => { clearTimeout(timer); reject(e); },
            });
            sendPacket({ kind: 'dial', to: peerIdHex.toLowerCase(), from: endpointId, connKey, alpn: dialAlpn || alpn });
          });
        },

        close: async () => {
          if (ep._closed) return;
          ep._closed = true;
          mockProcessHub.endpoints.delete(endpointId);
          for (const [, c] of ep._conns) c.close(0, 'endpoint_closed');
          ep._conns.clear();
          while (ep._incomingWaiters.length > 0) {
            const w = ep._incomingWaiters.shift();
            w(null);
          }
          for (const [, p] of ep._pendingDials) p.reject(new Error('Endpoint closed'));
          ep._pendingDials.clear();
          if (bc) {
            try { bc.close(); } catch (_) {}
            bc = null;
          }
        },
      };

      const sendPacket = (pkt) => {
        const target = mockProcessHub.endpoints.get(pkt.to);
        if (target) {
          queueMicrotask(() => target._deliverPacket(pkt));
          return;
        }
        if (bc) {
          try { bc.postMessage(pkt); } catch (_) {}
        }
      };

      const createConn = (connKey, remotePeerId, _isServer) => {
        let closed = false;
        let closeReasonStr = '';
        const closeWaiters = [];
        const biQueue = [];
        const biWaiters = [];
        const streams = new Map();
        let nextSid = _isServer ? 2 : 1;

        const makeBiStream = (sid) => {
          const rx = new MockByteQueue();
          const st = {
            _rx: rx,
            writeAll: async (u8) => {
              if (closed) throw new Error('Connection closed');
              const copy = u8 instanceof Uint8Array ? Array.from(u8) : Array.from(new Uint8Array(u8));
              sendPacket({ kind: 'stream_data', to: remotePeerId, from: endpointId, connKey, sid, bytes: copy });
            },
            readExact: (n) => rx.readExact(n),
            finish: () => {
              sendPacket({ kind: 'stream_fin', to: remotePeerId, from: endpointId, connKey, sid });
            },
            destroy: () => {
              rx.abort(new Error('Stream destroyed'));
              streams.delete(sid);
            },
          };
          streams.set(sid, st);
          return st;
        };

        const fireClose = (appCode, reason) => {
          if (closed) return;
          closed = true;
          closeReasonStr = appCode ? `${appCode}:${reason || ''}` : String(reason || 'closed');
          const err = new Error(`Connection closed (${closeReasonStr})`);
          err.appCode = appCode || 0;
          err.closeReason = closeReasonStr;
          for (const [, st] of streams) st._rx.abort(err);
          streams.clear();
          while (biWaiters.length > 0) biWaiters.shift().reject(err);
          while (closeWaiters.length > 0) closeWaiters.shift()(closeReasonStr);
          ep._conns.delete(connKey);
        };

        return {
          remoteId: () => remotePeerId,
          rttUs: () => rttUs,
          tlsInfo: () => 'TLSv1.3 / X25519MLKEM768 (Mock)',
          openBi: async () => {
            if (closed) throw new Error('Connection closed');
            const sid = nextSid;
            nextSid += 2;
            const st = makeBiStream(sid);
            sendPacket({ kind: 'stream_open', to: remotePeerId, from: endpointId, connKey, sid });
            return st;
          },
          acceptBi: () => {
            if (closed) return Promise.reject(new Error(`Connection closed (${closeReasonStr})`));
            if (biQueue.length > 0) return Promise.resolve(biQueue.shift());
            return new Promise((resolve, reject) => biWaiters.push({ resolve, reject }));
          },
          onClosed: () => {
            if (closed) return Promise.resolve(closeReasonStr);
            return new Promise((resolve) => closeWaiters.push(resolve));
          },
          close: (appCode = 0, reason = '') => {
            if (closed) return;
            sendPacket({ kind: 'conn_close', to: remotePeerId, from: endpointId, connKey, appCode, reason });
            fireClose(appCode, reason);
          },
          destroy: () => {
            fireClose(0, 'destroyed');
          },
          _onPacket: (pkt) => {
            if (closed) return;
            if (pkt.kind === 'stream_open') {
              const st = streams.get(pkt.sid) || makeBiStream(pkt.sid);
              if (biWaiters.length > 0) biWaiters.shift().resolve(st);
              else biQueue.push(st);
            } else if (pkt.kind === 'stream_data') {
              let st = streams.get(pkt.sid);
              if (!st) {
                st = makeBiStream(pkt.sid);
                if (biWaiters.length > 0) biWaiters.shift().resolve(st);
                else biQueue.push(st);
              }
              st._rx.push(new Uint8Array(pkt.bytes));
            } else if (pkt.kind === 'stream_fin') {
              const st = streams.get(pkt.sid);
              if (st) st._rx.finish();
            } else if (pkt.kind === 'conn_close') {
              fireClose(pkt.appCode || 0, pkt.reason || '');
            }
          },
        };
      };

      mockProcessHub.endpoints.set(endpointId, ep);
      if (this.useBroadcastChannel) {
        bc = new BroadcastChannel(this.channelName);
        bc.onmessage = (ev) => ep._deliverPacket(ev.data);
      }
      return ep;
    }
  }

  // ---------------------------------------------------------------------------
  // Transport 2: IrohWasmTransport (//engine/net:bp_iroh_wasm Shared C ABI)
  // ---------------------------------------------------------------------------
  let cachedWasmModPromise = null;

  function detectCompanionBaseDir() {
    if (typeof document !== 'undefined') {
      const scripts = document.querySelectorAll('script[src]');
      for (let i = scripts.length - 1; i >= 0; i--) {
        const src = scripts[i].getAttribute('src') || '';
        if (src.includes('boardpack_online.js')) {
          const clean = src.split('#', 1)[0].split('?', 1)[0];
          const slash = clean.lastIndexOf('/');
          return slash >= 0 ? clean.slice(0, slash + 1) : './';
        }
      }
    }
    return './';
  }

  function getBpIrohRegistry(mod) {
    let reg = mod.__bpIrohPromises;
    if (!reg || !(reg.map instanceof Map)) {
      reg = { map: new Map(), nextId: 1 };
      mod.__bpIrohPromises = reg;
    }
    return reg;
  }

  function invokeBpAsync(mod, fn) {
    const reg = getBpIrohRegistry(mod);
    let id = 0;
    for (let attempt = 0; attempt < 65536; attempt++) {
      const cand = reg.nextId++;
      if (reg.nextId > 0x7fffffff) reg.nextId = 1;
      if (cand !== 0 && !reg.map.has(cand)) {
        id = cand;
        break;
      }
    }
    if (!id) {
      return Promise.reject(new Error('WASM promise registry exhausted'));
    }
    return new Promise((resolve, reject) => {
      reg.map.set(id, { resolve, reject });
      try {
        fn(id);
      } catch (err) {
        if (reg.map.has(id)) {
          reg.map.delete(id);
          reject(err);
        }
      }
    });
  }

  const MAX_WASM_UTF8_BYTES = 16 * 1024 * 1024;
  const MAX_WASM_WRITE_BYTES = 1024 * 1024;

  function withWasmUtf8(mod, str, fn, sensitive = false) {
    const s = String(str ?? '');
    const byteLen = mod.lengthBytesUTF8(s);
    if (!Number.isSafeInteger(byteLen) || byteLen < 0 || byteLen >= MAX_WASM_UTF8_BYTES) {
      throw new RangeError(`WASM UTF-8 buffer length out of bounds: ${byteLen}`);
    }
    const len = byteLen + 1;
    const ptr = mod._malloc(len) >>> 0;
    if (!ptr) {
      throw new RangeError('WASM out of memory allocating UTF-8 buffer');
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

  function withWasmBytes(mod, u8, fn) {
    let bytes = u8 instanceof Uint8Array ? u8 : new Uint8Array(u8);
    const len = bytes.byteLength;
    if (!Number.isSafeInteger(len) || len < 0 || len > MAX_WASM_WRITE_BYTES) {
      throw new RangeError(`WASM byte buffer length out of bounds: ${len}`);
    }
    if (len > 0 && mod.HEAPU8 && bytes.buffer === mod.HEAPU8.buffer) {
      bytes = bytes.slice();
    }
    const ptr = len > 0 ? (mod._malloc(len) >>> 0) : 0;
    if (len > 0 && !ptr) {
      throw new RangeError('WASM out of memory allocating byte buffer');
    }
    try {
      if (len > 0) mod.HEAPU8.set(bytes, ptr);
      return fn(ptr, len);
    } finally {
      if (ptr) mod._free(ptr);
    }
  }

  function readWasmCString(mod, ptr) {
    const uptr = ptr >>> 0;
    return uptr ? mod.UTF8ToString(uptr) : '';
  }

  function loadBpIrohWasmModule(baseDirOverride) {
    if (cachedWasmModPromise) return cachedWasmModPromise;
    cachedWasmModPromise = (async () => {
      const baseDir = baseDirOverride || detectCompanionBaseDir();
      const jsUrl = baseDir + 'bp_iroh_wasm.js';
      const wasmUrl = baseDir + 'bp_iroh_wasm.wasm';
      let factory = globalThis.createBoardPackIrohModule;
      if (typeof factory !== 'function') {
        if (typeof document === 'undefined') {
          throw new Error('createBoardPackIrohModule unavailable without DOM script loader');
        }
        await new Promise((resolve, reject) => {
          const s = document.createElement('script');
          s.src = jsUrl;
          s.async = true;
          s.onload = () => resolve();
          s.onerror = () => reject(new Error('Failed to load companion ' + jsUrl));
          document.head.appendChild(s);
        });
        factory = globalThis.createBoardPackIrohModule;
      }
      if (typeof factory !== 'function') {
        throw new Error('createBoardPackIrohModule factory not found after loading bp_iroh_wasm.js');
      }
      // Explicit locateFile overrides Emscripten's internal "bp_iroh_wasm_cc.wasm" default
      const mod = await factory({
        locateFile: (file) => (file.endsWith('.wasm') ? wasmUrl : baseDir + file),
      });
      return mod;
    })().catch((err) => {
      cachedWasmModPromise = null;
      throw err;
    });
    return cachedWasmModPromise;
  }

  class IrohWasmTransport {
    constructor(opts = {}) {
      this.baseDir = opts.baseDir || null;
      this.moduleOverride = opts.wasmModule || null;
    }

    async bind(opts = {}) {
      const mod = this.moduleOverride || await loadBpIrohWasmModule(this.baseDir);
      const relayMode = opts.relayMode || 'default';
      const customRelayUrl = opts.customRelayUrl || '';
      const alpn = opts.alpn || ALPN;
      const secretKeyHex = opts.secretKeyHex || '';
      let pkarrFlags;
      if (opts.pkarrFlags !== undefined) {
        pkarrFlags = (opts.pkarrFlags | 0) & 3;
      } else if (opts.enablePkarrPublish !== undefined || opts.enablePkarrResolve !== undefined) {
        pkarrFlags = (opts.enablePkarrPublish ? 1 : 0) | (opts.enablePkarrResolve ? 2 : 0);
      } else {
        pkarrFlags = opts.enablePkarr ? 3 : 0;
      }
      const minimalNetReport = opts.minimalNetReport ? 1 : 0;
      const enforceV3 = opts.enforceV3 ? 1 : 0;

      const epHandle = withWasmUtf8(mod, relayMode, (rmPtr) =>
        withWasmUtf8(mod, customRelayUrl, (cuPtr) =>
          withWasmUtf8(mod, alpn, (alPtr) =>
            withWasmUtf8(mod, secretKeyHex, (skPtr) =>
              mod._bp_iroh_bind(rmPtr, cuPtr, alPtr, skPtr, pkarrFlags, minimalNetReport, enforceV3) >>> 0
            , /*sensitive=*/ true)
          )
        )
      );
      if (!epHandle) {
        const err = readWasmCString(mod, mod._bp_iroh_last_error());
        throw new Error(err || 'bp_iroh_bind failed');
      }

      const wrapBiStream = (sid) => {
        let handle = sid >>> 0;
        return {
          writeAll: (u8) => {
            if (!handle) return Promise.reject(new Error('Stream destroyed'));
            try {
              return withWasmBytes(mod, u8, (ptr, len) =>
                invokeBpAsync(mod, (id) => {
                  mod._bp_iroh_stream_write_all(handle, ptr, len, id);
                })
              );
            } catch (err) {
              return Promise.reject(err);
            }
          },
          readExact: (numBytes) => {
            if (!handle) return Promise.reject(new Error('Stream destroyed'));
            if (!Number.isInteger(numBytes) || numBytes <= 0 || numBytes > MAX_FRAME_BYTES) {
              return Promise.reject(new ProtocolFrameError('FRAME_SIZE', ERR_CODES.FRAME_SIZE, `Invalid readExact(${numBytes})`));
            }
            return invokeBpAsync(mod, (id) => {
              mod._bp_iroh_stream_read_exact(handle, numBytes >>> 0, id);
            });
          },
          finish: () => {
            if (!handle) return;
            mod._bp_iroh_stream_finish(handle);
          },
          destroy: () => {
            if (!handle) return;
            const h = handle;
            handle = 0;
            mod._bp_iroh_stream_destroy(h);
          },
        };
      };

      const wrapConn = (cid) => {
        let handle = cid >>> 0;
        let closed = false;
        let onClosedPromise = null;

        const destroyHandle = () => {
          if (!handle) return;
          const h = handle;
          handle = 0;
          mod._bp_iroh_conn_destroy(h);
        };

        const connObj = {
          remoteId: () => (handle ? readWasmCString(mod, mod._bp_iroh_conn_remote_id(handle)).toLowerCase() : ''),
          rttUs: () => (handle ? (mod._bp_iroh_conn_rtt_us(handle) >>> 0) : 0),
          tlsInfo: () => (handle ? readWasmCString(mod, mod._bp_iroh_conn_tls_info(handle)) : ''),
          openBi: async () => {
            if (!handle) throw new Error('Connection closed');
            const sid = mod._bp_iroh_conn_open_bi(handle) >>> 0;
            if (!sid) {
              throw new Error(readWasmCString(mod, mod._bp_iroh_last_error()) || 'open_bi failed');
            }
            return wrapBiStream(sid);
          },
          acceptBi: async () => {
            if (!handle) throw new Error('Connection closed');
            const sid = await invokeBpAsync(mod, (id) => {
              mod._bp_iroh_conn_accept_bi(handle, id);
            });
            return wrapBiStream(sid >>> 0);
          },
          onClosed: () => {
            if (!onClosedPromise) {
              if (!handle) {
                onClosedPromise = Promise.resolve('closed');
              } else {
                const promise = invokeBpAsync(mod, (id) => {
                  mod._bp_iroh_conn_on_closed(handle, id);
                });
                onClosedPromise = promise.then(
                  (reason) => String(reason || 'closed'),
                  (err) => String(err?.message || err || 'closed')
                );
              }
            }
            return onClosedPromise;
          },
          close: (appCode = 0, reason = '') => {
            if (closed || !handle) return;
            closed = true;
            const h = handle;
            const code = appCode >>> 0;
            try {
              withWasmUtf8(mod, reason, (rPtr) => {
                mod._bp_iroh_conn_close(h, code, rPtr);
              });
            } catch (_) {
              try { mod._bp_iroh_conn_close(h, code, 0); } catch (__) {}
            } finally {
              setTimeout(() => destroyHandle(), 25);
            }
          },
          destroy: () => {
            closed = true;
            destroyHandle();
          },
        };
        return connObj;
      };

      let epId = epHandle;
      let closePromise = null;
      return {
        id: () => (epId ? readWasmCString(mod, mod._bp_iroh_id(epId)).toLowerCase() : ''),
        secretKeyHex: () => {
          if (!epId) return '';
          const ptr = mod._bp_iroh_secret_key_hex(epId) >>> 0;
          try {
            return readWasmCString(mod, ptr).toLowerCase();
          } finally {
            mod._bp_iroh_secret_key_hex(0);
          }
        },
        homeRelay: () => (epId ? readWasmCString(mod, mod._bp_iroh_home_relay(epId)) : ''),
        online: () => {
          if (!epId) return Promise.reject(new Error('Endpoint closed'));
          return invokeBpAsync(mod, (id) => {
            mod._bp_iroh_online(epId, id);
          });
        },
        acceptIncoming: async () => {
          if (!epId) return null;
          let incHandle;
          try {
            incHandle = (await invokeBpAsync(mod, (id) => {
              mod._bp_iroh_accept_incoming(epId, id);
            })) >>> 0;
          } catch (_) {
            return null;
          }
          if (!incHandle) return null;
          return {
            accept: async () => {
              const cid = await invokeBpAsync(mod, (id) => {
                mod._bp_iroh_incoming_accept(incHandle, id);
              });
              return wrapConn(cid >>> 0);
            },
            refuse: (reason = 'refused') => {
              withWasmUtf8(mod, reason, (rPtr) => {
                mod._bp_iroh_incoming_refuse(incHandle, rPtr);
              });
            },
          };
        },
        connect: async (peerIdHex, relayUrl, connectAlpn = ALPN) => {
          if (!epId) throw new Error('Endpoint closed');
          const cid = await withWasmUtf8(mod, peerIdHex, (pPtr) =>
            withWasmUtf8(mod, relayUrl || '', (rPtr) =>
              withWasmUtf8(mod, connectAlpn, (aPtr) =>
                invokeBpAsync(mod, (id) => {
                  mod._bp_iroh_connect(epId, pPtr, rPtr, aPtr, id);
                })
              )
            )
          );
          return wrapConn(cid >>> 0);
        },
        close: () => {
          if (!closePromise) {
            if (!epId) {
              closePromise = Promise.resolve();
            } else {
              const h = epId;
              epId = 0;
              closePromise = invokeBpAsync(mod, (id) => {
                mod._bp_iroh_close(h, id);
              });
            }
          }
          return closePromise;
        },
      };
    }
  }

  // ---------------------------------------------------------------------------
  // Per-Peer Ordered Outbound FIFO Queue (With Spectator Backpressure Drop)
  // ---------------------------------------------------------------------------
  class OutboundStreamQueue {
    constructor(stream, opts = {}) {
      this._stream = stream;
      this._maxFrames = opts.maxFrames || 0;
      this._maxBytes = opts.maxBytes || 0;
      this._onOverflow = opts.onOverflow || null;
      this._queue = [];
      this._tagCounts = new Map();
      this._queuedBytes = 0;
      this._pumping = false;
      this._closed = false;
      this._flushWaiters = [];
    }

    _resolveFlushWaiters() {
      if (this._flushWaiters.length === 0) return;
      const waiters = this._flushWaiters.splice(0, this._flushWaiters.length);
      for (const fn of waiters) {
        try { fn(); } catch (_) {}
      }
    }

    flush(timeoutMs = 80) {
      if (this._closed || (!this._pumping && this._queue.length === 0)) {
        return Promise.resolve();
      }
      return new Promise((resolve) => {
        let done = false;
        const finish = () => {
          if (done) return;
          done = true;
          clearTimeout(timer);
          resolve();
        };
        const timer = setTimeout(() => {
          const idx = this._flushWaiters.indexOf(finish);
          if (idx >= 0) this._flushWaiters.splice(idx, 1);
          finish();
        }, Math.max(10, timeoutMs | 0));
        this._flushWaiters.push(finish);
      });
    }

    hasTag(tag) {
      return (this._tagCounts.get(tag) || 0) > 0;
    }

    enqueueEncoded(frame, tag = null) {
      if (this._closed) return false;
      if (!(frame instanceof Uint8Array)) {
        throw new TypeError('enqueueEncoded expects a Uint8Array frame');
      }
      if (
        (this._maxFrames > 0 && this._queue.length >= this._maxFrames) ||
        (this._maxBytes > 0 && this._queuedBytes + frame.byteLength > this._maxBytes)
      ) {
        this._closed = true;
        this._queue.length = 0;
        this._tagCounts.clear();
        this._queuedBytes = 0;
        if (this._onOverflow) this._onOverflow();
        return false;
      }
      this._queue.push({ frame, tag });
      if (tag) this._tagCounts.set(tag, (this._tagCounts.get(tag) || 0) + 1);
      this._queuedBytes += frame.byteLength;
      this._pump();
      return true;
    }

    enqueue(msgObj, tag = null) {
      if (this._closed) return false;
      const frame = encodeFrame(msgObj);
      return this.enqueueEncoded(frame, tag);
    }

    close() {
      this._closed = true;
      this._queue.length = 0;
      this._tagCounts.clear();
      this._queuedBytes = 0;
      this._resolveFlushWaiters();
    }

    async _pump() {
      if (this._pumping || this._closed) return;
      this._pumping = true;
      try {
        while (!this._closed && this._queue.length > 0) {
          const item = this._queue.shift();
          this._queuedBytes -= item.frame.byteLength;
          if (item.tag) {
            const c = (this._tagCounts.get(item.tag) || 1) - 1;
            if (c <= 0) this._tagCounts.delete(item.tag);
            else this._tagCounts.set(item.tag, c);
          }
          await this._stream.writeAll(item.frame);
        }
      } catch (_) {
        this._closed = true;
        this._queue.length = 0;
        this._tagCounts.clear();
        this._queuedBytes = 0;
      } finally {
        this._pumping = false;
        if (this._closed || this._queue.length === 0) {
          this._resolveFlushWaiters();
        }
      }
    }
  }

  // ---------------------------------------------------------------------------
  // Canonical Match Room Host Engine (/boardpack/match/1 Authority)
  // ---------------------------------------------------------------------------
  class MatchRoomHost {
    constructor(cfg) {
      this.transport = cfg.transport;
      this.gameId = cfg.gameId;
      this.R = cfg.R;
      this.C = cfg.C;
      this.boardDriver = cfg.boardDriver; // { getState, getStateHash, getMoveHistory, applyMove, applyTakeback, resetForRematch, formatMove }
      this.onEvent = cfg.onEvent || (() => {});
      this.clockSource = cfg.clockSource || null;

      this.roomId = cfg.roomId || randomHex(8);
      this.hostName = sanitizeDisplayName(cfg.hostName, 'Host');
      this.hostSeat = cfg.hostSeat === 2 ? 2 : 1;
      this.guestSeat = 3 - this.hostSeat;
      this.hostSeatType = cfg.hostSeatType || 'human';
      this.policy = cfg.policy === 'open' ? 'open' : 'fair';
      this.allowSpectators = cfg.allowSpectators !== false; // ON by default across all modes
      this.maxSpectators = normalizeMaxSpectators(cfg.maxSpectators, this.allowSpectators);
      this.allowAiSeats = cfg.allowAiSeats !== false;
      this.clockCfg = validateClockSpec(cfg.clockCfg).clockCfg;
      this.goRules = normalizeGoRules(cfg.goRules, this.gameId);
      if (this.goRules && typeof this.boardDriver?.applyGoRules === 'function') {
        this.boardDriver.applyGoRules(this.goRules);
      }

      this.matchId = cfg.matchId || 1;
      this.stateEpoch = cfg.stateEpoch || 0;
      this.matchStarted = cfg.matchStarted !== undefined ? Boolean(cfg.matchStarted) : (this.hostSeatType === 'human');
      this.matchEnded = Boolean(cfg.matchEnded);
      this.endInfo = cfg.endInfo || null;

      this.clocks = new TurnClockAuthority(this.clockCfg, this.clockSource);
      this.chat = new FairPlayChatStore(this.policy, this.clockSource?.nowWall);

      this.endpoint = null;
      this.ticket = '';
      this.relayInfo = null;
      this.enablePkarr = Boolean(cfg.enablePkarr);
      this.closed = false;
      this._startGen = 0;

      this.guestSessionToken = cfg.guestSessionToken || null;
      this.guestEndpointId = cfg.guestEndpointId || null;
      this.guestProfile = cfg.guestProfile || null; // { name, seatType }
      this.guestPeer = null; // { conn, stream, out, connSeq }
      this.guestLeftPermanently = false;
      this._connSeq = 0;

      this.spectators = new Map(); // specId -> { id, name, conn, stream, out }
      this._nextSpecId = 1;

      this.pendingTakeback = null; // { reqId, bySeat, fromPly, targetPly, timer }
      this.pendingDraw = null;     // { offerId, bySeat, atPly, timer }
      this._drawOfferedAtPlyBySeat = { 1: -1, 2: -1 };
      this.pendingRematch = { 1: null, 2: null }; // seat -> { swapSides }

      this._flagTimer = null;
      this._ply0AbortTimer = null;
      this._autoPassTimer = null;
      this._autoPassTargetPly = -1;
      this._bridgeIncomingHandler = typeof cfg.onBridgeIncoming === 'function' ? cfg.onBridgeIncoming : null;
    }

    setBridgeIncomingHandler(fn) {
      this._bridgeIncomingHandler = typeof fn === 'function' ? fn : null;
    }

    async start(bindOpts = {}) {
      const gen = ++this._startGen;
      const ep = await this.transport.bind({
        relayMode: bindOpts.relayMode || 'default',
        customRelayUrl: bindOpts.customRelayUrl || '',
        alpn: ALPN,
        secretKeyHex: bindOpts.secretKeyHex || '',
        enablePkarrPublish: Boolean(bindOpts.enablePkarr),
        enablePkarrResolve: false,
        minimalNetReport: false,
        enforceV3: Boolean(bindOpts.enforceV3),
      });
      if (this.closed || this._startGen !== gen) {
        try { await ep.close(); } catch (_) {}
        throw new Error('Room start superseded or closed');
      }
      this.endpoint = ep;
      await ep.online();
      if (this.closed || this._startGen !== gen || this.endpoint !== ep) {
        if (this.endpoint === ep) this.endpoint = null;
        try { await ep.close(); } catch (_) {}
        throw new Error('Room start superseded or closed');
      }
      const relayRaw = this.endpoint.homeRelay() || bindOpts.customRelayUrl || OFFICIAL_N0_RELAYS[0].url;
      const rv = validateRelayUrl(relayRaw);
      const effectiveRelay = rv.ok ? rv.canonicalUrl : OFFICIAL_N0_RELAYS[0].url;
      this.relayInfo = rv.ok ? rv : validateRelayUrl(OFFICIAL_N0_RELAYS[0].url);
      this.enablePkarr = Boolean(this.relayInfo.isOfficialN0 && bindOpts.enablePkarr);

      this.ticket = encodeTicket({
        g: this.gameId,
        id: this.endpoint.id(),
        r: effectiveRelay,
        pk: this.enablePkarr ? 1 : 0,
        host: this.hostName,
        pol: this.policy,
        spec: this.allowSpectators ? 1 : 0,
        sc: this.maxSpectators,
        ai: this.allowAiSeats ? 1 : 0,
        clk: this.clockCfg,
        gr: this.goRules,
      });

      this._runAcceptLoop();
      this._rescheduleTimers();
      this._emitPersist();
      return {
        endpointId: this.endpoint.id(),
        secretKeyHex: this.endpoint.secretKeyHex(),
        relayUrl: effectiveRelay,
        relayInfo: this.relayInfo,
        ticket: this.ticket,
      };
    }

    restorePersistedState(saved) {
      if (!saved) return;
      this.roomId = saved.roomId || this.roomId;
      this.matchId = saved.matchId || 1;
      this.stateEpoch = saved.stateEpoch || 0;
      this.matchEnded = Boolean(saved.matchEnded);
      this.endInfo = saved.endInfo || null;
      if (typeof saved.enablePkarr === 'boolean') {
        this.enablePkarr = saved.enablePkarr;
      }
      if (typeof saved.maxSpectators === 'number') {
        this.maxSpectators = normalizeMaxSpectators(saved.maxSpectators, this.allowSpectators);
      }
      this.guestSessionToken = saved.guestSessionToken || null;
      this.guestEndpointId = saved.guestEndpointId || null;
      this.guestProfile = saved.guestProfile || null;
      const restoredPly = this.boardDriver.getMoveHistory().length;
      if (typeof saved.matchStarted === 'boolean') {
        this.matchStarted = restoredPly > 0 ? true : saved.matchStarted;
      } else {
        this.matchStarted = Boolean(restoredPly > 0 || (this.guestProfile && this.hostSeatType === 'human' && this.guestProfile.seatType === 'human'));
      }
      if (saved.clocksSnap) {
        this.clocks.loadFromWireSnapshot(saved.clocksSnap);
        if (saved.clockAuthority) {
          this.clocks.restoreAuthorityState(saved.clockAuthority);
        }
        if (this.matchEnded) {
          this.clocks.stop();
        }
      }
      if (isGoGame(this.gameId) && saved.goRules) {
        this.goRules = normalizeGoRules(saved.goRules, this.gameId);
        if (typeof this.boardDriver?.applyGoRules === 'function') {
          this.boardDriver.applyGoRules(this.goRules);
        }
      }
      this.chat.loadPersisted(
        saved.matchChat,
        saved.spectatorChat,
        Boolean(this.matchEnded || this.policy === 'open' || this.bothSeatsAreBots())
      );
    }

    bothSeatsAreBots(guestProfileOverride = undefined) {
      const gp = guestProfileOverride !== undefined ? guestProfileOverride : this.guestProfile;
      return Boolean(gp && isBotSeatType(this.hostSeatType) && isBotSeatType(gp.seatType));
    }

    exportPersistedState() {
      if (!this.endpoint) return null;
      return {
        role: 'host',
        gameId: this.gameId,
        roomId: this.roomId,
        ticket: this.ticket,
        secretKeyHex: this.endpoint.secretKeyHex(),
        relayUrl: this.relayInfo?.canonicalUrl || '',
        isOfficialN0: Boolean(this.relayInfo?.isOfficialN0),
        enablePkarr: Boolean(this.enablePkarr),
        hostName: this.hostName,
        hostSeat: this.hostSeat,
        hostSeatType: this.hostSeatType,
        policy: this.policy,
        allowSpectators: this.allowSpectators,
        maxSpectators: this.maxSpectators,
        allowAiSeats: this.allowAiSeats,
        clockCfg: this.clockCfg,
        goRules: this.goRules,
        matchId: this.matchId,
        stateEpoch: this.stateEpoch,
        matchStarted: Boolean(this.matchStarted),
        matchEnded: this.matchEnded,
        endInfo: this.endInfo,
        guestSessionToken: this.guestSessionToken,
        guestEndpointId: this.guestEndpointId,
        guestProfile: this.guestProfile,
        moveHistory: this.boardDriver.getMoveHistory().slice(),
        stateHash: this.boardDriver.getStateHash(),
        clocksSnap: this.clocks.snapshot(),
        clockAuthority: this.clocks.exportAuthorityState(),
        lastCheckpointWallMs: Date.now(),
        matchChat: this.chat.matchChat.slice(-SNAPSHOT_CHAT_CAP),
        spectatorChat: this.chat.spectatorChat.slice(-SNAPSHOT_CHAT_CAP),
      };
    }

    _emitPersist() {
      this.onEvent({ type: 'PERSIST_STATE' });
    }

    buildSeatsDescriptor(overrides = null) {
      const hostDesc = {
        seat: this.hostSeat,
        name: this.hostName,
        seatType: this.hostSeatType,
        badge: badgeForSeatType(this.hostSeatType),
        connected: true,
      };
      const effGuestProfile = overrides && overrides.guestProfile !== undefined ? overrides.guestProfile : this.guestProfile;
      const effGuestConnected = overrides && overrides.guestConnected !== undefined ? Boolean(overrides.guestConnected) : Boolean(this.guestPeer);
      const guestDesc = effGuestProfile
        ? {
            seat: this.guestSeat,
            name: effGuestProfile.name,
            seatType: effGuestProfile.seatType,
            badge: badgeForSeatType(effGuestProfile.seatType),
            connected: effGuestConnected,
            left: Boolean(this.guestLeftPermanently && !effGuestConnected),
          }
        : {
            seat: this.guestSeat,
            name: 'Waiting for opponent…',
            seatType: 'human',
            badge: '',
            connected: false,
            left: false,
          };
      return this.hostSeat === 1 ? { 1: hostDesc, 2: guestDesc } : { 1: guestDesc, 2: hostDesc };
    }

    buildRoomSnapshot(forRole, assignedSeat, includeSessionToken = false, overrides = null) {
      const st = this.boardDriver.getState();
      const hist = this.boardDriver.getMoveHistory();
      const effBothBots = overrides && overrides.bothSeatsAreBots !== undefined
        ? Boolean(overrides.bothSeatsAreBots)
        : this.bothSeatsAreBots(overrides && overrides.guestProfile !== undefined ? overrides.guestProfile : undefined);
      const chatSnap = this.chat.buildSnapshotForRole(forRole, this.matchEnded, effBothBots);
      const specCount = overrides && Number.isInteger(overrides.spectatorCount)
        ? overrides.spectatorCount
        : this.spectators.size;
      const sessToken = overrides && overrides.sessionToken !== undefined
        ? overrides.sessionToken
        : this.guestSessionToken;
      const effMatchStarted = overrides && overrides.matchStarted !== undefined
        ? Boolean(overrides.matchStarted)
        : Boolean(this.matchStarted);
      const snap = {
        type: 'ROOM_SNAPSHOT',
        proto: PROTO_VERSION,
        roomId: this.roomId,
        gameId: this.gameId,
        R: this.R,
        C: this.C,
        matchId: this.matchId,
        stateEpoch: this.stateEpoch,
        assignedSeat,
        policy: this.policy,
        allowSpectators: this.allowSpectators,
        maxSpectators: this.maxSpectators,
        allowAiSeats: this.allowAiSeats,
        spectatorCount: specCount,
        clockCfg: this.clockCfg,
        ...(this.goRules ? { goRules: this.goRules } : {}),
        seats: this.buildSeatsDescriptor(overrides),
        ply: hist.length,
        turn: st.turn,
        moveHistory: hist.map((h) => ({ moveId: h.moveId, side: h.side, notation: h.notation })),
        stateHash: this.boardDriver.getStateHash(),
        clocks: this.clocks.snapshot(),
        matchStarted: effMatchStarted,
        matchEnded: this.matchEnded,
        endInfo: this.endInfo,
        matchChat: chatSnap.matchChat,
        spectatorChat: chatSnap.spectatorChat,
      };
      if (includeSessionToken && forRole === 'player' && sessToken) {
        snap.sessionToken = sessToken;
      }
      while (
        utf8ByteLength(JSON.stringify(snap)) > SAFE_FRAME_BUDGET &&
        (snap.spectatorChat.length > 0 || snap.matchChat.length > 0)
      ) {
        if (snap.spectatorChat.length > 0) {
          snap.spectatorChat.shift();
        } else {
          snap.matchChat.shift();
        }
      }
      return snap;
    }

    async _runAcceptLoop() {
      while (!this.closed && this.endpoint) {
        const inc = await this.endpoint.acceptIncoming();
        if (!inc || this.closed) break;
        // Detached handshake task so one stalled peer never HoL-blocks others
        this._handleIncoming(inc).catch(() => {});
      }
    }

    async _handleIncoming(inc) {
      let conn = null;
      let stream = null;
      try {
        conn = await inc.accept();
        if (this.closed) {
          conn.close(ERR_CODES.ROOM_CLOSED, 'Room closed');
          return;
        }
        const helloTimer = setTimeout(() => {
          try { conn.close(ERR_CODES.HELLO_TIMEOUT, 'HELLO timeout'); } catch (_) {}
        }, HELLO_TIMEOUT_MS);

        let hello;
        try {
          stream = await conn.acceptBi();
          hello = await readNextFrame(stream);
        } finally {
          clearTimeout(helloTimer);
        }

        if (hello.type === 'PROBE' && hello.proto === PROTO_VERSION) {
          if (hello.gameId !== this.gameId || hello.R !== this.R || hello.C !== this.C) {
            await this._sendFatalAndClose(conn, stream, 'GAME_MISMATCH', `Room is running ${this.gameId} (${this.R}x${this.C}).`, ERR_CODES.SCHEMA_INVALID);
            return;
          }
          await this._handleProbe(conn, stream);
          return;
        }

        if (hello.type === 'BRIDGE_HELLO' && hello.proto === PROTO_VERSION) {
          if (!this._bridgeIncomingHandler) {
            await this._sendFatalAndClose(conn, stream, 'BRIDGE_NOT_ENABLED', 'External Bridge pairing is not enabled on this host.', ERR_CODES.SCHEMA_INVALID);
            return;
          }
          await this._bridgeIncomingHandler(conn, stream, hello);
          return;
        }

        if (hello.type !== 'HELLO' || hello.proto !== PROTO_VERSION) {
          await this._sendFatalAndClose(conn, stream, 'BAD_HELLO', 'Expected HELLO v1 frame.', ERR_CODES.SCHEMA_INVALID);
          return;
        }
        if (hello.gameId !== this.gameId || hello.R !== this.R || hello.C !== this.C) {
          await this._sendFatalAndClose(conn, stream, 'GAME_MISMATCH', `Room is running ${this.gameId} (${this.R}x${this.C}).`, ERR_CODES.SCHEMA_INVALID);
          return;
        }

        const role = hello.role === 'spectator' ? 'spectator' : (hello.role === 'player' ? 'player' : '');
        if (!role) {
          await this._sendFatalAndClose(conn, stream, 'INVALID_ROLE', 'Invalid role in HELLO.', ERR_CODES.SCHEMA_INVALID);
          return;
        }

        if (role === 'spectator') {
          await this._attachSpectator(conn, stream, hello);
        } else {
          await this._attachPlayer(conn, stream, hello);
        }
      } catch (err) {
        const appCode = err instanceof ProtocolFrameError ? err.appCode : ERR_CODES.SCHEMA_INVALID;
        try { if (stream) stream.destroy(); } catch (_) {}
        try { if (conn) conn.close(appCode, err?.code || 'handshake_error'); } catch (_) {}
      }
    }

    async _handleProbe(conn, stream) {
      try {
        const statusFrame = encodeFrame({
          type: 'ROOM_STATUS',
          proto: PROTO_VERSION,
          roomId: this.roomId,
          gameId: this.gameId,
          roomFull: Boolean(this.guestSessionToken),
          allowSpectators: this.allowSpectators,
          spectatorCount: this.spectators.size,
          maxSpectators: this.maxSpectators,
          matchStarted: Boolean(this.matchStarted),
          matchEnded: Boolean(this.matchEnded),
          seats: this.buildSeatsDescriptor(),
        });
        await stream.writeAll(statusFrame);
        try { stream.finish(); } catch (_) {}
        if (!(this.transport instanceof MockBroadcastTransport)) {
          await new Promise((r) => setTimeout(r, 150));
        }
      } catch (_) {}
      try { stream.destroy(); } catch (_) {}
      try { conn.close(0, 'probe_done'); } catch (_) {}
    }

    async _sendFatalAndClose(conn, stream, code, message, closeCode) {
      try {
        const frame = encodeFrame({ type: 'ERROR', code, message, fatal: true });
        await stream.writeAll(frame);
        stream.finish();
        if (!(this.transport instanceof MockBroadcastTransport)) {
          await new Promise((r) => setTimeout(r, 150));
        }
      } catch (_) {}
      try { stream.destroy(); } catch (_) {}
      try { conn.close(closeCode, code); } catch (_) {}
    }

    async _attachSpectator(conn, stream, hello) {
      if (!this.allowSpectators) {
        await this._sendFatalAndClose(conn, stream, 'SPECTATORS_DISABLED', 'Host disabled spectators for this room.', ERR_CODES.ROOM_CLOSED);
        return;
      }
      if (this.spectators.size >= this.maxSpectators) {
        await this._sendFatalAndClose(conn, stream, 'SPECTATOR_CAP', `Spectator lounge full (${this.maxSpectators}/${this.maxSpectators}).`, ERR_CODES.ROOM_CLOSED);
        return;
      }

      const name = sanitizeDisplayName(hello.name, 'Anonymous');
      const snap = this.buildRoomSnapshot('spectator', 0, false, {
        spectatorCount: this.spectators.size + 1,
      });
      const snapFrame = encodeFrame(snap);

      const specId = this._nextSpecId++;
      // Synchronous snapshot + FIFO queue registration in the SAME JS turn (zero await gap!)
      const out = new OutboundStreamQueue(stream, {
        maxFrames: MAX_SPECTATOR_QUEUE_FRAMES,
        maxBytes: MAX_SPECTATOR_QUEUE_BYTES,
        onOverflow: () => {
          this._removeSpectator(specId, ERR_CODES.SLOW_SPECTATOR, 'ERR_SLOW_SPECTATOR');
        },
      });
      const specPeer = { id: specId, name, conn, stream, out, _lastSnapReqMs: 0 };
      this.spectators.set(specId, specPeer);
      out.enqueueEncoded(snapFrame, 'snapshot');

      this._broadcastRoomMeta();
      this.onEvent({ type: 'SPECTATOR_JOINED', spectatorCount: this.spectators.size, name });

      conn.onClosed().then(() => this._removeSpectator(specId, 0, 'closed'));
      this._readPeerLoop('spectator', specPeer).then(
        () => this._removeSpectator(specId, 0, 'stream_closed'),
        () => this._removeSpectator(specId, 0, 'read_err')
      );
    }

    _removeSpectator(specId, appCode, reason) {
      const sp = this.spectators.get(specId);
      if (!sp) return;
      this.spectators.delete(specId);
      sp.out.close();
      try { sp.stream.destroy(); } catch (_) {}
      if (appCode) {
        try { sp.conn.close(appCode, reason); } catch (_) {}
      } else {
        try { sp.conn.destroy(); } catch (_) {}
      }
      if (!this.closed) {
        this._broadcastRoomMeta();
        this.onEvent({ type: 'SPECTATOR_LEFT', spectatorCount: this.spectators.size, name: sp.name });
      }
    }

    _disconnectGuestPeer(seq, appCode, reason, opts = null) {
      if (!this.guestPeer || this.guestPeer.connSeq !== seq) return;
      const gp = this.guestPeer;
      this.guestPeer = null;
      if (this.matchEnded || opts?.clearRematch) {
        this.pendingRematch = { 1: null, 2: null };
      }
      gp.out.close();
      try { gp.stream.destroy(); } catch (_) {}
      try {
        gp.conn.close(appCode ? (appCode >>> 0) : 0, reason || 'stream_closed');
      } catch (_) {}
      if (!this.closed) {
        this._broadcastRoomMeta();
        if (!opts?.silent) {
          this.onEvent({
            type: 'GUEST_DISCONNECTED',
            seats: this.buildSeatsDescriptor(),
            permanent: Boolean(this.guestLeftPermanently),
          });
        }
      }
    }

    _enqueueSnapshotForPeer(role, peer) {
      const now = Date.now();
      if (peer.out.hasTag('snapshot') || (now - (peer._lastSnapReqMs || 0) < REQ_SNAPSHOT_COOLDOWN_MS)) {
        return;
      }
      peer._lastSnapReqMs = now;
      const snap = this.buildRoomSnapshot(role, role === 'player' ? this.guestSeat : 0, false);
      peer.out.enqueue(snap, 'snapshot');
    }

    async _attachPlayer(conn, stream, hello) {
      const validSeatTypes = ['human', 'builtin_ai', 'worker_bot', 'native_bot'];
      const hasExplicitSeatType = validSeatTypes.includes(hello.seatType);
      const reqSeatType = hasExplicitSeatType ? hello.seatType : 'human';
      if (!this.allowAiSeats && reqSeatType !== 'human') {
        await this._sendFatalAndClose(conn, stream, 'AI_SEATS_DISABLED', 'Host disabled AI and Bot seats for this room.', ERR_CODES.SCHEMA_INVALID);
        return;
      }

      const isReconnecting = Boolean(
        this.guestSessionToken &&
        typeof hello.resumeToken === 'string' &&
        timingSafeEqualStr(hello.resumeToken, this.guestSessionToken)
      );

      if (this.guestSessionToken && !isReconnecting) {
        await this._sendFatalAndClose(conn, stream, 'ROOM_FULL', 'Opponent seat is already claimed. Join as Spectator instead.', ERR_CODES.ROOM_CLOSED);
        return;
      }

      const nextToken = isReconnecting ? this.guestSessionToken : randomHex(16);
      const nextEndpointId = conn.remoteId() || this.guestEndpointId;
      const plyNow = this.boardDriver.getMoveHistory().length;
      let nextProfile;
      if (!isReconnecting) {
        nextProfile = {
          name: sanitizeDisplayName(hello.name, 'Challenger'),
          seatType: reqSeatType,
        };
      } else {
        // Always preserve existing bot/human seatType on reconnect unless explicitly changed before match starts at ply 0
        const curSeatType = this.guestProfile?.seatType || 'human';
        const curName = this.guestProfile?.name || 'Challenger';
        const allowUpdateSeatType = hasExplicitSeatType && plyNow === 0 && !this.matchEnded && !this.matchStarted;
        nextProfile = {
          name: (typeof hello.name === 'string' && hello.name) ? sanitizeDisplayName(hello.name, curName) : curName,
          seatType: allowUpdateSeatType ? reqSeatType : curSeatType,
        };
      }

      const nextMatchStarted = !isReconnecting
        ? (this.hostSeatType === 'human' && nextProfile.seatType === 'human')
        : (plyNow > 0 ? true : Boolean(this.matchStarted));
      const nextBothBots = this.bothSeatsAreBots(nextProfile);

      // Build and pre-encode initial snapshot BEFORE mutating host seat state or evicting oldPeer
      const snap = this.buildRoomSnapshot('player', this.guestSeat, true, {
        sessionToken: nextToken,
        guestProfile: nextProfile,
        guestConnected: true,
        matchStarted: nextMatchStarted,
        bothSeatsAreBots: nextBothBots,
      });
      const snapFrame = encodeFrame(snap);

      if (isReconnecting && this.guestPeer) {
        // Evict older dangling/duplicated-tab connection with ERR_SESSION_SUPERSEDED (4005)
        const oldPeer = this.guestPeer;
        this.guestPeer = null;
        oldPeer.out.close();
        try { oldPeer.stream.destroy(); } catch (_) {}
        try { oldPeer.conn.close(ERR_CODES.SESSION_SUPERSEDED, 'ERR_SESSION_SUPERSEDED'); } catch (_) {}
      }

      this.guestSessionToken = nextToken;
      this.guestEndpointId = nextEndpointId;
      this.guestProfile = nextProfile;
      this.guestLeftPermanently = false;
      this.matchStarted = nextMatchStarted;

      // If both players are now bots, unlock any pre-join Fair Play spectator messages live!
      let botUnlockFrame = null;
      if (this.policy === 'fair' && nextBothBots) {
        const newlyRevealed = this.chat.revealAllSpectatorChat();
        if (newlyRevealed.length > 0) {
          botUnlockFrame = {
            type: 'SPECTATOR_CHAT_UNLOCK',
            matchId: this.matchId,
            spectatorChat: this.chat.buildUnlockPayload(this.matchId, newlyRevealed),
          };
        }
      }

      const mySeq = ++this._connSeq;
      const out = new OutboundStreamQueue(stream, {
        maxFrames: MAX_PLAYER_QUEUE_FRAMES,
        maxBytes: MAX_PLAYER_QUEUE_BYTES,
        onOverflow: () => {
          this._disconnectGuestPeer(mySeq, ERR_CODES.RATE_LIMIT, 'ERR_WRITE_QUEUE_OVERFLOW');
        },
      });
      const peer = { conn, stream, out, connSeq: mySeq, _lastSnapReqMs: 0 };
      this.guestPeer = peer;
      out.enqueueEncoded(snapFrame, 'snapshot');
      if (botUnlockFrame) {
        this.onEvent(botUnlockFrame);
      }

      this._broadcastRoomMeta();
      this._rescheduleTimers();
      this._emitPersist();
      this.onEvent({
        type: isReconnecting ? 'GUEST_RECONNECTED' : 'GUEST_JOINED',
        seats: this.buildSeatsDescriptor(),
        matchStarted: this.matchStarted,
      });

      conn.onClosed().then((reasonStr) => {
        if (String(reasonStr || '').includes('ERR_PEER_LEFT') && !this.guestLeftPermanently) {
          this._handleGuestPeerLeft(mySeq);
        } else {
          this._disconnectGuestPeer(mySeq, 0, 'closed');
        }
      });

      this._readPeerLoop('player', peer).then(
        () => {
          this._disconnectGuestPeer(mySeq, 0, 'stream_closed');
        },
        (err) => {
          const code = err instanceof ProtocolFrameError ? err.appCode : 0;
          const reason = code ? (err.code || 'protocol_error') : 'stream_closed';
          this._disconnectGuestPeer(mySeq, code, reason);
        }
      );
    }

    async _readPeerLoop(role, peer) {
      let msgWindowStart = Date.now();
      let msgCount = 0;

      while (!this.closed) {
        if (role === 'player' && (!this.guestPeer || this.guestPeer.connSeq !== peer.connSeq)) break;
        if (role === 'spectator' && !this.spectators.has(peer.id)) break;

        const msg = await readNextFrame(peer.stream);
        const now = Date.now();
        if (now - msgWindowStart > 5000) {
          msgWindowStart = now;
          msgCount = 0;
        }
        if (++msgCount > 45) {
          throw new ProtocolFrameError('RATE_LIMIT', ERR_CODES.RATE_LIMIT, 'Inbound control frame flood');
        }

        if (msg.type === 'HELLO') {
          throw new ProtocolFrameError('DUPLICATE_HELLO', ERR_CODES.DUPLICATE_HELLO, 'Duplicate HELLO on active stream');
        }

        if (role === 'spectator') {
          this._handleSpectatorFrame(peer, msg);
        } else {
          this._handleGuestFrame(peer, msg);
        }
      }
    }

    _handleSpectatorFrame(specPeer, msg) {
      if (msg.type === 'CHAT') {
        const res = this.chat.acceptIncomingChat(
          { rateKey: 'spec:' + specPeer.id, role: 'spectator', seat: 0, name: specPeer.name },
          msg.channel,
          msg.text,
          this.matchId,
          this.matchEnded,
          this.bothSeatsAreBots()
        );
        if (!res.ok) {
          specPeer.out.enqueue({ type: 'ERROR', code: res.code, message: res.error, fatal: false });
          return;
        }
        this._fanOutChat(res);
        this._emitPersist();
      } else if (msg.type === 'REQ_SNAPSHOT') {
        this._enqueueSnapshotForPeer('spectator', specPeer);
      } else {
        specPeer.out.enqueue({ type: 'ERROR', code: 'SPECTATOR_READONLY', message: 'Spectators cannot send match control frames.', fatal: false });
      }
    }

    _handleGuestFrame(peer, msg) {
      if (!this.guestPeer || this.guestPeer.connSeq !== peer.connSeq) return;
      switch (msg.type) {
        case 'MOVE':
          this._processMoveFromSeat(this.guestSeat, msg, true, peer);
          break;
        case 'RESIGN':
          this._processResign(this.guestSeat, msg.matchId);
          break;
        case 'DRAW_OFFER':
          this._processDrawOffer(this.guestSeat, msg.matchId);
          break;
        case 'DRAW_RESPONSE':
          this._processDrawResponse(this.guestSeat, msg);
          break;
        case 'TAKEBACK_REQUEST':
          this._processTakebackRequest(this.guestSeat, msg);
          break;
        case 'TAKEBACK_RESPONSE':
          this._processTakebackResponse(this.guestSeat, msg);
          break;
        case 'REMATCH_OFFER':
          if (msg.matchId === this.matchId && typeof msg.swapSides === 'boolean') {
            this._processRematchOffer(this.guestSeat, msg.swapSides);
          }
          break;
        case 'REMATCH_RESPONSE':
          if (msg.matchId === this.matchId && typeof msg.accept === 'boolean') {
            this._processRematchResponse(this.guestSeat, msg.accept, Boolean(msg.counter));
          }
          break;
        case 'REMATCH_CANCEL':
          if (msg.matchId === this.matchId) {
            this._processRematchCancel(this.guestSeat);
          }
          break;
        case 'PEER_LEAVE':
          this._handleGuestPeerLeft(peer.connSeq);
          break;
        case 'CHAT':
          this.sendChatFromSeat(
            { rateKey: 'guest', role: 'player', seat: this.guestSeat, name: this.guestProfile?.name || 'Guest' },
            msg.channel,
            msg.text,
            peer
          );
          break;
        case 'REQ_SNAPSHOT':
          this._enqueueSnapshotForPeer('player', peer);
          break;
        default:
          peer.out.enqueue({ type: 'ERROR', code: 'UNKNOWN_FRAME', message: 'Unrecognized frame type.', fatal: false });
          break;
      }
    }

    _handleGuestPeerLeft(connSeq) {
      if (!this.guestPeer || this.guestPeer.connSeq !== connSeq) return;
      this.guestLeftPermanently = true;
      this.pendingRematch = { 1: null, 2: null };
      if (this.pendingTakeback) { clearTimeout(this.pendingTakeback.timer); this.pendingTakeback = null; }
      if (this.pendingDraw) { clearTimeout(this.pendingDraw.timer); this.pendingDraw = null; }
      const leftFrame = {
        type: 'PEER_LEFT',
        matchId: this.matchId,
        seat: this.guestSeat,
        name: this.guestProfile?.name || 'Opponent',
        reason: 'left',
      };
      for (const [, sp] of this.spectators) sp.out.enqueue(leftFrame);
      this._disconnectGuestPeer(connSeq, 0, 'peer_leave', { silent: true, clearRematch: true });
      this.onEvent(leftFrame);
    }

    // Host local actions
    startMatchFromHost() {
      if (this.closed || this.matchEnded || !this.guestProfile || this.guestLeftPermanently || this.matchStarted) {
        return { ok: false, reason: this.matchStarted ? 'ALREADY_STARTED' : 'CANNOT_START' };
      }
      this.matchStarted = true;
      const startFrame = {
        type: 'MATCH_START',
        matchId: this.matchId,
        stateEpoch: this.stateEpoch,
        seats: this.buildSeatsDescriptor(),
        clocks: this.clocks.snapshot(),
      };
      if (this.guestPeer) this.guestPeer.out.enqueue(startFrame);
      for (const [, sp] of this.spectators) sp.out.enqueue(startFrame);
      this.onEvent(startFrame);
      this._rescheduleTimers();
      this._emitPersist();
      return { ok: true };
    }

    submitHostMove(moveId) {
      return this._processMoveFromSeat(
        this.hostSeat,
        {
          matchId: this.matchId,
          stateEpoch: this.stateEpoch,
          ply: this.boardDriver.getMoveHistory().length + 1,
          moveId,
        },
        false,
        null
      );
    }

    resignHost() {
      this._processResign(this.hostSeat, this.matchId);
    }

    offerDrawFromHost() {
      return this._processDrawOffer(this.hostSeat, this.matchId);
    }

    respondDrawFromHost(accept, offerId) {
      this._processDrawResponse(this.hostSeat, { matchId: this.matchId, offerId, accept });
    }

    requestTakebackFromHost() {
      return this._processTakebackRequest(this.hostSeat, { matchId: this.matchId });
    }

    respondTakebackFromHost(accept, reqId) {
      this._processTakebackResponse(this.hostSeat, { matchId: this.matchId, reqId, accept });
    }

    offerRematchFromHost(swapSides = false) {
      return this._processRematchOffer(this.hostSeat, Boolean(swapSides));
    }

    respondRematchFromHost(accept, isCounter = false) {
      return this._processRematchResponse(this.hostSeat, Boolean(accept), Boolean(isCounter));
    }

    cancelRematchFromHost() {
      return this._processRematchCancel(this.hostSeat);
    }

    sendChatFromHost(channel, text) {
      return this.sendChatFromSeat(
        { rateKey: 'host', role: 'player', seat: this.hostSeat, name: this.hostName },
        channel,
        text,
        null
      );
    }

    sendChatFromSeat(peerMeta, channel, text, errTargetPeer) {
      const res = this.chat.acceptIncomingChat(
        peerMeta,
        channel,
        text,
        this.matchId,
        this.matchEnded,
        this.bothSeatsAreBots()
      );
      if (!res.ok) {
        if (errTargetPeer) {
          errTargetPeer.out.enqueue({ type: 'ERROR', code: res.code, message: res.error, fatal: false });
        }
        return res;
      }
      this._fanOutChat(res);
      this._emitPersist();
      return res;
    }

    _fanOutChat(res) {
      const ev = { type: 'CHAT_EVENT', entry: res.entry };
      if (res.forwardToPlayers) {
        if (this.guestPeer) this.guestPeer.out.enqueue(ev);
        this.onEvent(ev);
      }
      if (res.forwardToSpectators) {
        for (const [, sp] of this.spectators) sp.out.enqueue(ev);
      }
    }

    _processMoveFromSeat(seat, msg, isRemote, remotePeer) {
      if (this.matchEnded) {
        if (remotePeer) {
          remotePeer.out.enqueue({
            type: 'MOVE_NACK',
            reason: 'MATCH_ENDED',
            matchId: this.matchId,
            stateEpoch: this.stateEpoch,
            expectedPly: this.boardDriver.getMoveHistory().length,
            stateHash: this.boardDriver.getStateHash(),
            clocks: this.clocks.snapshot(),
          });
        }
        return { ok: false, reason: 'MATCH_ENDED' };
      }

      if (!this.guestProfile) {
        return { ok: false, reason: 'WAITING_FOR_OPPONENT' };
      }

      const curHist = this.boardDriver.getMoveHistory();
      const curPly = curHist.length;
      if (!this.matchStarted && curPly === 0) {
        if (seat === this.hostSeat && this.hostSeatType === 'human') {
          this.matchStarted = true;
        } else {
          if (remotePeer) {
            remotePeer.out.enqueue({
              type: 'MOVE_NACK',
              reason: 'MATCH_NOT_STARTED',
              matchId: this.matchId,
              stateEpoch: this.stateEpoch,
              expectedPly: curPly,
              stateHash: this.boardDriver.getStateHash(),
              clocks: this.clocks.snapshot(),
            });
          }
          return { ok: false, reason: 'MATCH_NOT_STARTED' };
        }
      }
      const nextPly = curPly + 1;
      const stBefore = this.boardDriver.getState();

      // Handle early Othello autoPass (-1) sent by a native bot while Host's 380ms timer is pending
      const isOthelloAutoPass = Boolean(stBefore.autoPass && msg.moveId === -1);

      if (
        msg.matchId !== this.matchId ||
        msg.stateEpoch !== this.stateEpoch ||
        msg.ply !== nextPly ||
        stBefore.turn !== seat
      ) {
        if (remotePeer) {
          remotePeer.out.enqueue({
            type: 'MOVE_NACK',
            reason: 'STALE_EPOCH_OR_TURN',
            matchId: this.matchId,
            stateEpoch: this.stateEpoch,
            expectedPly: curPly,
            expectedNextPly: nextPly,
            turn: stBefore.turn,
            stateHash: this.boardDriver.getStateHash(),
            clocks: this.clocks.snapshot(),
          });
        }
        return { ok: false, reason: 'STALE_EPOCH_OR_TURN' };
      }

      if (!Number.isInteger(msg.moveId)) {
        if (remotePeer) {
          remotePeer.out.enqueue({ type: 'ERROR', code: 'INVALID_MOVE_TYPE', message: 'moveId must be an integer.', fatal: false });
        }
        return { ok: false, reason: 'INVALID_MOVE_TYPE' };
      }

      // Check WASM legality BEFORE mutating clocks or board
      const isSpecialLegal = Boolean(stBefore.specialBtn && msg.moveId === stBefore.specialBtn.moveId);
      const isStandardLegal = Array.isArray(stBefore.legalMoves) && stBefore.legalMoves.includes(msg.moveId);
      if (!isSpecialLegal && !isStandardLegal) {
        if (remotePeer) {
          remotePeer.out.enqueue({
            type: 'MOVE_NACK',
            reason: 'ILLEGAL_MOVE',
            matchId: this.matchId,
            stateEpoch: this.stateEpoch,
            expectedPly: curPly,
            turn: stBefore.turn,
            stateHash: this.boardDriver.getStateHash(),
            clocks: this.clocks.snapshot(),
          });
        }
        return { ok: false, reason: 'ILLEGAL_MOVE' };
      }

      // Check drift-bank clock bounds BEFORE applying the move so flagged moves never mutate state
      const rttUs = isRemote && remotePeer ? remotePeer.conn.rttUs() : 0;
      const hostElapsedNow = this.clocks.getCurrentTurnElapsedMs();
      if (this.clocks.isTimed() && this.clocks.running && curPly > 0 && !isOthelloAutoPass) {
        // Peek flag check via dry-run calculation or direct applyMove after verifying move
      }

      // Apply move to Host authoritative WASM board
      const applied = this.boardDriver.applyMove(msg.moveId, {
        side: seat,
        isRemote,
        autoPass: isOthelloAutoPass,
      });
      const appliedOk = applied === true || Boolean(applied && applied.ok);
      if (!appliedOk) {
        if (remotePeer) {
          remotePeer.out.enqueue({
            type: 'MOVE_NACK',
            reason: 'APPLY_FAILED',
            matchId: this.matchId,
            stateEpoch: this.stateEpoch,
            expectedPly: curPly,
            expectedNextPly: nextPly,
            stateHash: this.boardDriver.getStateHash(),
            clocks: this.clocks.snapshot(),
          });
        }
        return { ok: false, reason: 'APPLY_FAILED' };
      }

      if (isOthelloAutoPass && this._autoPassTimer) {
        clearTimeout(this._autoPassTimer);
        this._autoPassTimer = null;
        this._autoPassTargetPly = -1;
      }

      const stAfter = this.boardDriver.getState();
      const newHash = this.boardDriver.getStateHash();

      // Now commit clock deduction (rolling back board if Guest flagged in transit!)
      const clkRes = this.clocks.applyMove(curPly, seat, stAfter.turn, {
        isAutoPass: isOthelloAutoPass,
        isRemote,
        rttUs,
        hostElapsedMs: hostElapsedNow,
        reportedElapsedMs: msg.turnElapsedMs,
        holdNextTurnStart: Boolean(!stAfter.terminal && stAfter.autoPass),
      });

      if (clkRes.flagged) {
        this.boardDriver.applyTakeback(curPly);
        this._commitMatchEnd({
          reason: 'clock_flag',
          winner: 3 - seat,
          title: `${seat === 1 ? 'Player 2' : 'Player 1'} Wins on Time`,
          scoreText: 'Time Forfeit',
          subText: 'Clock expired before move arrived.',
        });
        return { ok: false, reason: 'CLOCK_FLAG' };
      }

      // Validate 64-bit stateHash lockstep (optional only when seatType === 'native_bot')
      if (isRemote) {
        const seatType = this.guestProfile?.seatType || 'human';
        const hashOmittedAllowed = seatType === 'native_bot' && (msg.stateHash === null || msg.stateHash === undefined);
        if (!hashOmittedAllowed) {
          const clientHash = typeof msg.stateHash === 'string' ? msg.stateHash.toLowerCase() : '';
          if (!isValidStateHashHex(clientHash) || clientHash !== newHash) {
            // Force immediate authoritative resync snapshot to Guest
            this.stateEpoch++;
            if (remotePeer) {
              const resyncSnap = this.buildRoomSnapshot('player', this.guestSeat, false);
              remotePeer.out.enqueue({
                ...resyncSnap,
                type: 'DESYNC_RESYNC',
                reason: 'STATE_HASH_MISMATCH',
              });
            }
          }
        }
      }

      this.stateEpoch++;

      // Cancel any crossing TAKEBACK_REQUEST and expire any pending DRAW_OFFER
      this._cancelPendingTakeback('superseded_by_move');
      this._clearPendingDraw('expired_by_move');

      const notation = (applied && typeof applied === 'object' && applied.notation) || this.boardDriver.formatMove(msg.moveId);
      const clocksSnap = this.clocks.snapshot();

      if (isRemote && remotePeer) {
        remotePeer.out.enqueue({
          type: 'MOVE_ACK',
          matchId: this.matchId,
          stateEpoch: this.stateEpoch,
          ply: nextPly,
          side: seat,
          moveId: msg.moveId,
          notation,
          turn: stAfter.turn,
          stateHash: newHash,
          clocks: clocksSnap,
        });
      }

      const evFrame = {
        type: 'MOVE_EVENT',
        matchId: this.matchId,
        stateEpoch: this.stateEpoch,
        ply: nextPly,
        side: seat,
        moveId: msg.moveId,
        notation,
        autoPass: isOthelloAutoPass,
        turn: stAfter.turn,
        stateHash: newHash,
        clocks: clocksSnap,
      };

      if (!isRemote && this.guestPeer) {
        this.guestPeer.out.enqueue(evFrame);
      }
      for (const [, sp] of this.spectators) {
        sp.out.enqueue(evFrame);
      }

      this.onEvent({ type: 'MOVE_COMMITTED', frame: evFrame });

      if (stAfter.terminal) {
        this._commitMatchEnd({
          reason: 'terminal',
          winner: normalizeWinner(stAfter.winner),
          title: stAfter.goTitle || 'Match Complete',
          scoreText: stAfter.goScore || '',
          subText: stAfter.goSub || '',
        });
      } else if (stAfter.autoPass) {
        this._scheduleAuthoritativeAutoPass(nextPly, stAfter.turn);
      } else {
        this._rescheduleTimers();
        this._emitPersist();
      }

      return { ok: true, stateEpoch: this.stateEpoch, stateHash: newHash };
    }

    _scheduleAuthoritativeAutoPass(expectedPrePly, passSeat) {
      this._clearTurnTimers();
      this._autoPassTargetPly = expectedPrePly;
      this._autoPassTimer = setTimeout(() => {
        this._autoPassTimer = null;
        this._autoPassTargetPly = -1;
        if (this.closed || this.matchEnded) return;
        const hist = this.boardDriver.getMoveHistory();
        const st = this.boardDriver.getState();
        if (hist.length !== expectedPrePly || !st.autoPass || st.turn !== passSeat) return;

        const applied = this.boardDriver.applyMove(-1, { side: passSeat, isRemote: false, autoPass: true });
        const appliedOk = applied === true || Boolean(applied && applied.ok);
        if (!appliedOk) return;
        const stAfter = this.boardDriver.getState();
        const newHash = this.boardDriver.getStateHash();
        this.clocks.applyMove(expectedPrePly, passSeat, stAfter.turn, { isAutoPass: true, isRemote: false });
        this.stateEpoch++;

        const evFrame = {
          type: 'MOVE_EVENT',
          matchId: this.matchId,
          stateEpoch: this.stateEpoch,
          ply: expectedPrePly + 1,
          side: passSeat,
          moveId: -1,
          notation: 'PASS',
          autoPass: true,
          turn: stAfter.turn,
          stateHash: newHash,
          clocks: this.clocks.snapshot(),
        };
        if (this.guestPeer) this.guestPeer.out.enqueue(evFrame);
        for (const [, sp] of this.spectators) sp.out.enqueue(evFrame);
        this.onEvent({ type: 'MOVE_COMMITTED', frame: evFrame });

        if (stAfter.terminal) {
          this._commitMatchEnd({
            reason: 'terminal',
            winner: normalizeWinner(stAfter.winner),
            title: stAfter.goTitle || 'Match Complete',
            scoreText: stAfter.goScore || '',
            subText: stAfter.goSub || '',
          });
        } else {
          this._rescheduleTimers();
          this._emitPersist();
        }
      }, OTHELLO_AUTOPASS_DELAY_MS);
    }

    _processResign(resigningSeat, matchId) {
      if (this.matchEnded || matchId !== this.matchId) return;
      if (!this.guestProfile) return;
      const winner = 3 - resigningSeat;
      const resignName = resigningSeat === this.hostSeat ? this.hostName : (this.guestProfile?.name || 'Opponent');
      this._commitMatchEnd({
        reason: 'resign',
        winner,
        title: `${resignName} Resigned`,
        scoreText: winner === 1 ? '1 — 0' : '0 — 1',
        subText: `Victory awarded to Seat ${winner} by resignation.`,
      });
    }

    _processDrawOffer(bySeat, matchId) {
      if (this.matchEnded || !this.guestProfile) return { ok: false, reason: 'NOT_LIVE' };
      if (matchId !== this.matchId) return { ok: false, reason: 'STALE_MATCH' };
      const curPly = this.boardDriver.getMoveHistory().length;

      // If opponent already has an open draw offer at this ply, crossing draw offers auto-agree!
      if (this.pendingDraw && this.pendingDraw.bySeat !== bySeat && this.pendingDraw.atPly === curPly) {
        this._clearPendingDraw();
        this._commitMatchEnd({
          reason: 'draw_agreed',
          winner: 0,
          title: 'Draw by Agreement',
          scoreText: '½ — ½',
          subText: 'Both players agreed to a draw.',
        });
        return { ok: true, agreed: true };
      }

      if (this.pendingDraw) return { ok: false, reason: 'OFFER_ALREADY_OPEN' };
      if (this._drawOfferedAtPlyBySeat[bySeat] === curPly) {
        return { ok: false, reason: 'ALREADY_OFFERED_THIS_PLY' };
      }
      this._drawOfferedAtPlyBySeat[bySeat] = curPly;

      const offerId = randomHex(6);
      const timer = setTimeout(() => {
        if (this.pendingDraw && this.pendingDraw.offerId === offerId) {
          this._clearPendingDraw('timeout');
        }
      }, OFFER_EXPIRE_MS);

      this.pendingDraw = { offerId, bySeat, atPly: curPly, timer };
      const frame = { type: 'DRAW_OFFER', matchId: this.matchId, offerId, bySeat, atPly: curPly };
      if (bySeat === this.hostSeat) {
        if (this.guestPeer) this.guestPeer.out.enqueue(frame);
      } else {
        this.onEvent(frame);
      }
      return { ok: true, offerId };
    }

    _processDrawResponse(bySeat, msg) {
      if (this.matchEnded || !this.pendingDraw) return;
      if (this.pendingDraw.bySeat === bySeat) return;
      if (!msg || msg.matchId !== this.matchId) return;
      if (typeof msg.offerId !== 'string' || !msg.offerId || msg.offerId !== this.pendingDraw.offerId) return;
      if (typeof msg.accept !== 'boolean') return;
      const curPly = this.boardDriver.getMoveHistory().length;
      if (this.pendingDraw.atPly !== curPly) {
        this._clearPendingDraw('expired_by_move');
        return;
      }
      const offer = this.pendingDraw;
      this._clearPendingDraw();
      if (msg.accept) {
        this._commitMatchEnd({
          reason: 'draw_agreed',
          winner: 0,
          title: 'Draw by Agreement',
          scoreText: '½ — ½',
          subText: 'Both players agreed to a draw.',
        });
      } else {
        const respFrame = { type: 'DRAW_RESPONSE', matchId: this.matchId, offerId: offer.offerId, bySeat, accept: false };
        if (offer.bySeat === this.hostSeat) this.onEvent(respFrame);
        else if (this.guestPeer) this.guestPeer.out.enqueue(respFrame);
      }
    }

    _clearPendingDraw(reason = '') {
      if (!this.pendingDraw) return;
      const prev = this.pendingDraw;
      clearTimeout(prev.timer);
      this.pendingDraw = null;
      if (reason) {
        const ev = { type: 'DRAW_CANCELLED', matchId: this.matchId, offerId: prev.offerId, reason };
        if (this.guestPeer) this.guestPeer.out.enqueue(ev);
        this.onEvent(ev);
      }
    }

    _processTakebackRequest(bySeat, msg) {
      if (this.matchEnded || !this.guestProfile) return { ok: false, reason: 'NOT_LIVE' };
      if (!msg || msg.matchId !== this.matchId) return { ok: false, reason: 'STALE_MATCH' };
      if (this.pendingTakeback) return { ok: false, reason: 'TAKEBACK_ALREADY_PENDING' };

      const hist = this.boardDriver.getMoveHistory();
      const targetPly = computeTakebackTargetPly(hist, bySeat);
      if (targetPly < 0 || targetPly >= hist.length) {
        return { ok: false, reason: 'NO_MOVE_TO_UNDO' };
      }

      const reqId = randomHex(6);
      const timer = setTimeout(() => {
        if (this.pendingTakeback && this.pendingTakeback.reqId === reqId) {
          this._cancelPendingTakeback('timeout');
        }
      }, OFFER_EXPIRE_MS);

      this.pendingTakeback = { reqId, bySeat, fromPly: hist.length, targetPly, timer };
      const frame = {
        type: 'TAKEBACK_REQUEST',
        matchId: this.matchId,
        reqId,
        bySeat,
        fromPly: hist.length,
        targetPly,
      };
      if (bySeat === this.hostSeat) {
        if (this.guestPeer) this.guestPeer.out.enqueue(frame);
      } else {
        this.onEvent(frame);
      }
      return { ok: true, reqId, targetPly };
    }

    _processTakebackResponse(bySeat, msg) {
      if (this.matchEnded || !this.pendingTakeback) return;
      if (this.pendingTakeback.bySeat === bySeat) return;
      if (!msg || msg.matchId !== this.matchId) return;
      if (typeof msg.reqId !== 'string' || !msg.reqId || msg.reqId !== this.pendingTakeback.reqId) return;
      if (typeof msg.accept !== 'boolean') return;

      const hist = this.boardDriver.getMoveHistory();
      const req = this.pendingTakeback;
      if (hist.length !== req.fromPly) {
        this._cancelPendingTakeback('superseded_by_move');
        return;
      }

      clearTimeout(req.timer);
      this.pendingTakeback = null;

      if (!msg.accept) {
        const decFrame = { type: 'TAKEBACK_RESPONSE', matchId: this.matchId, reqId: req.reqId, bySeat, accept: false };
        if (req.bySeat === this.hostSeat) this.onEvent(decFrame);
        else if (this.guestPeer) this.guestPeer.out.enqueue(decFrame);
        return;
      }

      if (this._autoPassTimer) {
        clearTimeout(this._autoPassTimer);
        this._autoPassTimer = null;
      }
      this._clearPendingDraw('superseded_by_takeback');

      this.boardDriver.applyTakeback(req.targetPly);
      const stNow = this.boardDriver.getState();
      const clocksSnap = this.clocks.restoreOnTakeback(req.fromPly, req.targetPly, stNow.turn);
      this.stateEpoch++;

      const appliedFrame = {
        type: 'TAKEBACK_APPLIED',
        matchId: this.matchId,
        stateEpoch: this.stateEpoch,
        bySeat: req.bySeat,
        targetPly: req.targetPly,
        turn: stNow.turn,
        stateHash: this.boardDriver.getStateHash(),
        clocks: clocksSnap,
      };
      if (this.guestPeer) this.guestPeer.out.enqueue(appliedFrame);
      for (const [, sp] of this.spectators) sp.out.enqueue(appliedFrame);
      this.onEvent(appliedFrame);
      this._rescheduleTimers();
      this._emitPersist();
    }

    _cancelPendingTakeback(reason) {
      if (!this.pendingTakeback) return;
      const prev = this.pendingTakeback;
      clearTimeout(prev.timer);
      this.pendingTakeback = null;
      const frame = { type: 'TAKEBACK_CANCELLED', matchId: this.matchId, reqId: prev.reqId, reason };
      if (this.guestPeer) this.guestPeer.out.enqueue(frame);
      this.onEvent(frame);
    }

    // Write-once terminal linearizer for a matchId
    _commitMatchEnd(info) {
      if (this.matchEnded) return;
      this.matchEnded = true;
      this._clearTurnTimers();
      this._cancelPendingTakeback('match_ended');
      this._clearPendingDraw('match_ended');
      this.clocks.stop();
      this.stateEpoch++;

      const finalPly = this.boardDriver.getMoveHistory().length;
      const subStr = info.subText || info.sub || '';
      const endPayload = {
        type: 'MATCH_END',
        matchId: this.matchId,
        stateEpoch: this.stateEpoch,
        reason: info.reason,
        winner: normalizeWinner(info.winner),
        title: info.title || 'Match Complete',
        scoreText: info.scoreText || '',
        subText: subStr,
        sub: subStr,
        finalPly,
        stateHash: this.boardDriver.getStateHash(),
        clocks: this.clocks.snapshot(),
      };
      this.endInfo = endPayload;

      if (this.guestPeer) this.guestPeer.out.enqueue(endPayload);
      for (const [, sp] of this.spectators) sp.out.enqueue(endPayload);

      // Unlock unrevealed Spectator Lounge backlog for Players in Fair Play mode once game ends!
      if (this.policy === 'fair') {
        const newlyRevealed = this.chat.revealAllSpectatorChat();
        const unlockFrame = {
          type: 'SPECTATOR_CHAT_UNLOCK',
          matchId: this.matchId,
          spectatorChat: this.chat.buildUnlockPayload(this.matchId, newlyRevealed),
        };
        if (this.guestPeer) this.guestPeer.out.enqueue(unlockFrame);
        this.onEvent(unlockFrame);
      }

      this.onEvent(endPayload);
      this._emitPersist();
    }

    _processRematchOffer(bySeat, swapSides) {
      if (!this.matchEnded || !this.guestProfile) return { outcome: 'noop' };
      if (!this.guestPeer || this.guestLeftPermanently) {
        return { outcome: 'opponent_unavailable', permanent: Boolean(this.guestLeftPermanently) };
      }
      const sw = Boolean(swapSides);
      const oppSeat = 3 - bySeat;
      const ownOffer = this.pendingRematch[bySeat];
      const oppOffer = this.pendingRematch[oppSeat];

      if (oppOffer) {
        if (oppOffer.swapSides === sw) {
          // Crossing identical rematch offers -> start immediately!
          this._startRematch(sw);
          return { outcome: 'started', swapSides: sw };
        }
        // Crossing conflicting swapSides -> Host's offer takes deterministic precedence!
        if (bySeat === this.hostSeat) {
          this.pendingRematch[oppSeat] = null;
          this.pendingRematch[this.hostSeat] = { swapSides: sw };
          const frame = { type: 'REMATCH_OFFER', matchId: this.matchId, bySeat: this.hostSeat, swapSides: sw, superseded: true };
          if (this.guestPeer) this.guestPeer.out.enqueue(frame);
          this.onEvent({ type: 'REMATCH_OFFER_SENT', matchId: this.matchId, bySeat: this.hostSeat, swapSides: sw, superseded: true });
          return { outcome: 'superseded_opponent', swapSides: sw };
        } else {
          // Host already offered a different swapSides; re-remind Guest of Host's offer
          if (this.guestPeer) {
            this.guestPeer.out.enqueue({
              type: 'REMATCH_OFFER',
              matchId: this.matchId,
              bySeat: this.hostSeat,
              swapSides: oppOffer.swapSides,
              superseded: true,
            });
          }
          return { outcome: 'superseded_by_host', swapSides: oppOffer.swapSides };
        }
      }

      if (ownOffer && ownOffer.swapSides === sw) {
        return { outcome: 'duplicate', swapSides: sw };
      }

      const updated = Boolean(ownOffer);
      this.pendingRematch[bySeat] = { swapSides: sw };
      const frame = { type: 'REMATCH_OFFER', matchId: this.matchId, bySeat, swapSides: sw, ...(updated ? { updated: true } : {}) };
      if (bySeat === this.hostSeat) {
        if (this.guestPeer) this.guestPeer.out.enqueue(frame);
        this.onEvent({ type: 'REMATCH_OFFER_SENT', matchId: this.matchId, bySeat, swapSides: sw, ...(updated ? { updated: true } : {}) });
      } else {
        this.onEvent(frame);
      }
      return { outcome: updated ? 'updated' : 'offered', swapSides: sw };
    }

    _processRematchResponse(bySeat, accept, isCounter = false) {
      if (!this.matchEnded) return false;
      const oppSeat = 3 - bySeat;
      const offer = this.pendingRematch[oppSeat];
      if (!offer) return false;
      this.pendingRematch[1] = null;
      this.pendingRematch[2] = null;

      if (!accept) {
        const dec = { type: 'REMATCH_RESPONSE', matchId: this.matchId, bySeat, accept: false, ...(isCounter ? { counter: true } : {}) };
        if (oppSeat === this.hostSeat) this.onEvent(dec);
        else if (this.guestPeer) this.guestPeer.out.enqueue(dec);
        return true;
      }
      this._startRematch(offer.swapSides);
      return true;
    }

    _processRematchCancel(bySeat) {
      if (!this.matchEnded || !this.pendingRematch[bySeat]) return false;
      this.pendingRematch[bySeat] = null;
      const frame = { type: 'REMATCH_CANCELLED', matchId: this.matchId, bySeat };
      if (this.guestPeer) this.guestPeer.out.enqueue(frame);
      this.onEvent(frame);
      return true;
    }

    _startRematch(swapSides) {
      this.pendingRematch = { 1: null, 2: null };
      this._drawOfferedAtPlyBySeat = { 1: -1, 2: -1 };
      if (swapSides) {
        this.hostSeat = 3 - this.hostSeat;
        this.guestSeat = 3 - this.hostSeat;
      }
      this.matchId += 1;
      this.stateEpoch = 0;
      this.matchStarted = true;
      this.matchEnded = false;
      this.endInfo = null;
      this.clocks.reset();
      this.chat.resetForRematch();
      if (this.goRules && typeof this.boardDriver?.applyGoRules === 'function') {
        this.boardDriver.applyGoRules(this.goRules);
      }
      this.boardDriver.resetForRematch();

      const baseStart = {
        type: 'REMATCH_START',
        matchId: this.matchId,
        stateEpoch: 0,
        swapSides,
        ...(this.goRules ? { goRules: this.goRules } : {}),
        seats: this.buildSeatsDescriptor(),
        ply: 0,
        moveHistory: [],
        turn: this.boardDriver.getState().turn,
        stateHash: this.boardDriver.getStateHash(),
        clocks: this.clocks.snapshot(),
      };
      if (this.guestPeer) {
        this.guestPeer.out.enqueue({ ...baseStart, assignedSeat: this.guestSeat });
      }
      for (const [, sp] of this.spectators) {
        sp.out.enqueue({ ...baseStart, assignedSeat: 0 });
      }
      this.onEvent({ ...baseStart, assignedSeat: this.hostSeat });
      this._rescheduleTimers();
      this._emitPersist();
    }

    _broadcastRoomMeta() {
      const meta = {
        type: 'ROOM_META',
        matchId: this.matchId,
        spectatorCount: this.spectators.size,
        maxSpectators: this.maxSpectators,
        matchStarted: Boolean(this.matchStarted),
        seats: this.buildSeatsDescriptor(),
      };
      if (this.guestPeer) this.guestPeer.out.enqueue(meta);
      for (const [, sp] of this.spectators) sp.out.enqueue(meta);
      this.onEvent(meta);
    }

    _clearTurnTimers() {
      if (this._flagTimer) { clearTimeout(this._flagTimer); this._flagTimer = null; }
      if (this._ply0AbortTimer) { clearTimeout(this._ply0AbortTimer); this._ply0AbortTimer = null; }
      if (this._autoPassTimer) { clearTimeout(this._autoPassTimer); this._autoPassTimer = null; }
    }

    checkAuthoritativeClockNow() {
      if (this.closed || this.matchEnded || !this.clocks.isTimed() || !this.clocks.running || this.clocks.autoPassSuspended) return;
      const active = this.clocks.activeSeat;
      const isRemote = active === this.guestSeat;
      const rttUs = isRemote && this.guestPeer ? this.guestPeer.conn.rttUs() : 0;
      const delay = this.clocks.getAuthoritativeFlagDelayMs(active, isRemote, rttUs);
      const rttGrace = isRemote ? this.clocks.getRemoteFlagGraceMs(rttUs) : 0;
      const elapsed = this.clocks.getCurrentTurnElapsedMs();
      if (elapsed >= (this.clocks.remainingMs[active] + rttGrace)) {
        this.clocks.remainingMs[active] = 0;
        this._commitMatchEnd({
          reason: 'clock_flag',
          winner: 3 - active,
          title: `${active === 1 ? 'Player 2' : 'Player 1'} Wins on Time`,
          scoreText: 'Time Forfeit',
          subText: 'Clock expired.',
        });
      } else if (delay !== null && !this._flagTimer) {
        this._rescheduleTimers();
      }
    }

    _rescheduleTimers() {
      if (this._flagTimer) { clearTimeout(this._flagTimer); this._flagTimer = null; }
      if (this._ply0AbortTimer) { clearTimeout(this._ply0AbortTimer); this._ply0AbortTimer = null; }
      if (this.closed || this.matchEnded || !this.guestProfile || !this.matchStarted || !this.clocks.isTimed()) return;

      const curPly = this.boardDriver.getMoveHistory().length;
      if (curPly === 0 && !this.clocks.running) {
        this._ply0AbortTimer = setTimeout(() => {
          this._ply0AbortTimer = null;
          if (!this.closed && !this.matchEnded && this.boardDriver.getMoveHistory().length === 0) {
            this._commitMatchEnd({
              reason: 'abandoned',
              winner: 0,
              title: 'Match Aborted',
              scoreText: 'Aborted',
              subText: 'No opening move played within 30 seconds.',
            });
          }
        }, PLY0_ABORT_MS);
        return;
      }

      if (this.clocks.running) {
        const active = this.clocks.activeSeat;
        const isRemote = active === this.guestSeat;
        const rttUs = isRemote && this.guestPeer ? this.guestPeer.conn.rttUs() : 100000;
        const delayMs = this.clocks.getAuthoritativeFlagDelayMs(active, isRemote, rttUs);
        if (delayMs !== null) {
          this._flagTimer = setTimeout(() => {
            this._flagTimer = null;
            this.checkAuthoritativeClockNow();
          }, delayMs + 5);
        }
      }
    }

    async closeGracefully() {
      return this.close({ notifyClosed: true });
    }

    async close(opts = null) {
      if (this.closed) return;
      this.closed = true;
      this._startGen++;
      this._clearTurnTimers();
      if (this.pendingTakeback) { clearTimeout(this.pendingTakeback.timer); this.pendingTakeback = null; }
      if (this.pendingDraw) { clearTimeout(this.pendingDraw.timer); this.pendingDraw = null; }
      const notifyClosed = Boolean(opts && opts.notifyClosed);
      const isLiveTransport = !(this.transport instanceof MockBroadcastTransport);
      let hadPeersToNotify = false;
      if (notifyClosed) {
        const closeFrame = {
          type: 'ROOM_CLOSED',
          matchId: this.matchId,
          bySeat: this.hostSeat,
          hostName: this.hostName,
          reason: 'host_left',
        };
        const flushes = [];
        if (this.guestPeer) {
          this.guestPeer.out.enqueue(closeFrame);
          flushes.push(this.guestPeer.out.flush(80));
        }
        for (const [, sp] of this.spectators) {
          sp.out.enqueue(closeFrame);
          flushes.push(sp.out.flush(80));
        }
        if (flushes.length > 0) {
          hadPeersToNotify = true;
          await Promise.allSettled(flushes);
          // Give QUIC STREAM packets time to transmit over WebSocket before CONNECTION_CLOSE
          if (isLiveTransport) {
            await new Promise((r) => setTimeout(r, 220));
          }
        }
      }
      const closeReason = notifyClosed ? 'ERR_HOST_LEFT_ROOM' : 'Host closed room';
      if (this.guestPeer) {
        this.guestPeer.out.close();
        try { this.guestPeer.stream.destroy(); } catch (_) {}
        try { this.guestPeer.conn.close(ERR_CODES.ROOM_CLOSED, closeReason); } catch (_) {}
        this.guestPeer = null;
      }
      for (const id of Array.from(this.spectators.keys())) {
        this._removeSpectator(id, ERR_CODES.ROOM_CLOSED, closeReason);
      }
      if (hadPeersToNotify && isLiveTransport) {
        await new Promise((r) => setTimeout(r, 60));
      }
      if (this.endpoint) {
        const ep = this.endpoint;
        this.endpoint = null;
        await ep.close();
      }
    }
  }

  // ---------------------------------------------------------------------------
  // Match Peer Client Engine (Guest Player or Spectator)
  // ---------------------------------------------------------------------------
  class MatchPeerClient {
    constructor(cfg) {
      this.transport = cfg.transport;
      this.ticket = cfg.ticket; // decoded ticket object
      this.role = cfg.role === 'spectator' ? 'spectator' : 'player';
      this.seatType = cfg.seatType || 'human';
      this.displayName = sanitizeDisplayName(cfg.displayName, this.role === 'spectator' ? 'Anonymous' : 'Challenger');
      this.resumeToken = cfg.resumeToken || null;
      this.secretKeyHex = cfg.secretKeyHex || '';
      this.boardDriver = cfg.boardDriver;
      this.onEvent = cfg.onEvent || (() => {});
      this.clockSource = cfg.clockSource || null;
      this.autoReconnect = cfg.autoReconnect !== false;

      this.endpoint = null;
      this.conn = null;
      this.stream = null;
      this.out = null;

      this.closed = false;
      this.superseded = false;
      this.roomClosedByHost = false;
      this.assignedSeat = 0;
      this.roomId = '';
      this.matchId = 1;
      this.stateEpoch = 0;
      this.matchStarted = true;
      this.matchEnded = false;
      this.endInfo = null;
      this.policy = this.ticket.policy;
      this.allowSpectators = this.ticket.allowSpectators;
      this.maxSpectators = this.ticket.maxSpectators ?? (this.allowSpectators ? MAX_SPECTATORS : 0);
      this.allowAiSeats = this.ticket.allowAiSeats;
      this.goRules = normalizeGoRules(this.ticket.goRules, this.ticket.gameId);
      this.spectatorCount = 0;
      this.seats = null;

      this.clocks = new TurnClockAuthority(this.ticket.clockCfg, this.clockSource);
      this.matchChat = [];
      this.spectatorChat = [];

      this.pendingUnackedMove = null; // { matchId, stateEpoch, ply, moveId, stateHash, turnElapsedMs, clockRemainingMs }
      this.helloTimeoutMs = cfg.helloTimeoutMs || CLIENT_HELLO_TIMEOUT_MS;
      this._connectGen = 0;
      this._hasInitialSnapshot = false;
      this._snapshotReqInFlight = false;
      this._reconnectTimer = null;
      this._reconnectAttempts = 0;
      this._bridgeIncomingHandler = typeof cfg.onBridgeIncoming === 'function' ? cfg.onBridgeIncoming : null;
      this._bridgeAcceptLoopEp = null;
    }

    bothSeatsAreBots() {
      return areBothSeatsBots(this.seats);
    }

    setBridgeIncomingHandler(fn) {
      this._bridgeIncomingHandler = typeof fn === 'function' ? fn : null;
      if (this._bridgeIncomingHandler && this.endpoint && !this.closed) {
        this._ensureBridgeAcceptLoop(this.endpoint);
      }
    }

    _ensureBridgeAcceptLoop(ep) {
      if (!ep || this.closed || !this._bridgeIncomingHandler) return;
      if (this._bridgeAcceptLoopEp === ep) return;
      this._bridgeAcceptLoopEp = ep;
      this._runBridgeAcceptLoop(ep);
    }

    async _runBridgeAcceptLoop(ep) {
      while (!this.closed && this.endpoint === ep && this._bridgeIncomingHandler) {
        let inc = null;
        try {
          inc = await ep.acceptIncoming();
        } catch (_) {
          break;
        }
        if (!inc || this.closed || this.endpoint !== ep) break;
        this._handleBridgeIncoming(inc).catch(() => {});
      }
      if (this._bridgeAcceptLoopEp === ep) {
        this._bridgeAcceptLoopEp = null;
      }
    }

    async _handleBridgeIncoming(inc) {
      let conn = null;
      let stream = null;
      try {
        conn = await inc.accept();
        if (this.closed || !this._bridgeIncomingHandler) {
          conn.close(ERR_CODES.ROOM_CLOSED, 'Bridge disabled');
          return;
        }
        const helloTimer = setTimeout(() => {
          try { conn.close(ERR_CODES.HELLO_TIMEOUT, 'BRIDGE_HELLO timeout'); } catch (_) {}
        }, HELLO_TIMEOUT_MS);
        let hello;
        try {
          stream = await conn.acceptBi();
          hello = await readNextFrame(stream);
        } finally {
          clearTimeout(helloTimer);
        }
        if (hello.type !== 'BRIDGE_HELLO' || hello.proto !== PROTO_VERSION) {
          try {
            await stream.writeAll(encodeFrame({
              type: 'BRIDGE_ERROR',
              code: 'UNEXPECTED_FRAME',
              message: 'Guest endpoint only accepts authenticated BRIDGE_HELLO v1.',
            }));
            stream.finish();
          } catch (_) {}
          try { stream.destroy(); } catch (_) {}
          try { conn.close(ERR_CODES.SCHEMA_INVALID, 'BRIDGE_HELLO_REQUIRED'); } catch (_) {}
          return;
        }
        if (!this._bridgeIncomingHandler) {
          try { stream.destroy(); } catch (_) {}
          try { conn.close(ERR_CODES.ROOM_CLOSED, 'Bridge disabled'); } catch (_) {}
          return;
        }
        await this._bridgeIncomingHandler(conn, stream, hello);
      } catch (err) {
        const appCode = err instanceof ProtocolFrameError ? err.appCode : ERR_CODES.SCHEMA_INVALID;
        try { if (stream) stream.destroy(); } catch (_) {}
        try { if (conn) conn.close(appCode, err?.code || 'bridge_handshake_error'); } catch (_) {}
      }
    }

    _clearReconnectTimer() {
      if (this._reconnectTimer) {
        clearTimeout(this._reconnectTimer);
        this._reconnectTimer = null;
      }
    }

    _requestSnapshot() {
      if (this.closed || !this.out || this._snapshotReqInFlight) return false;
      const ok = this.out.enqueue({ type: 'REQ_SNAPSHOT' });
      if (ok) this._snapshotReqInFlight = true;
      return ok;
    }

    async connect() {
      const gen = ++this._connectGen;
      this._clearReconnectTimer();
      this.superseded = false;
      // Privacy invariant: for non-n0 custom relays, force Preset::Empty + enablePkarr=false + minimalNetReport=true
      // so zero Pkarr or fetch('/ping') redirect requests ever fire!
      const ep = await this.transport.bind({
        relayMode: 'custom',
        customRelayUrl: this.ticket.relayUrl,
        alpn: ALPN,
        secretKeyHex: this.secretKeyHex,
        enablePkarrPublish: false,
        enablePkarrResolve: false,
        minimalNetReport: true,
        enforceV3: Boolean(this.ticket.isOfficialN0),
      });
      if (this.closed || this.superseded || this._connectGen !== gen) {
        try { await ep.close(); } catch (_) {}
        const e = new Error('Connection closed or superseded');
        e.stale = true;
        throw e;
      }
      this.endpoint = ep;
      this.secretKeyHex = this.endpoint.secretKeyHex();
      if (this._bridgeIncomingHandler) {
        this._ensureBridgeAcceptLoop(this.endpoint);
      }

      await this._dialHost(this.ticket.relayUrl, gen);
    }

    async _dialHost(relayUrl, genOverride) {
      const gen = genOverride !== undefined ? genOverride : ++this._connectGen;
      this._clearReconnectTimer();
      const isStale = () => this.closed || this.superseded || this._connectGen !== gen;
      const makeStaleError = () => {
        const e = new Error('Connection closed or superseded');
        e.stale = true;
        return e;
      };
      if (isStale() || !this.endpoint) throw makeStaleError();

      let conn;
      try {
        conn = await this.endpoint.connect(this.ticket.endpointId, relayUrl, ALPN);
        if (isStale()) {
          try { conn.close(0, 'stale_connect'); } catch (_) {}
          throw makeStaleError();
        }
      } catch (err) {
        if (err?.stale || isStale()) throw (err?.stale ? err : makeStaleError());
        // Optional Pkarr fallback ONLY if ticket is official n0 with pk=1 (resolve-only, minimal net report)
        if (this.ticket.isOfficialN0 && this.ticket.enablePkarr && relayUrl) {
          const oldEp = this.endpoint;
          this.endpoint = null;
          if (oldEp) {
            try { await oldEp.close(); } catch (_) {}
          }
          if (isStale()) throw makeStaleError();
          const nextEp = await this.transport.bind({
            relayMode: 'custom',
            customRelayUrl: this.ticket.relayUrl,
            alpn: ALPN,
            secretKeyHex: this.secretKeyHex,
            enablePkarrPublish: false,
            enablePkarrResolve: true,
            minimalNetReport: true,
            enforceV3: true,
          });
          if (isStale()) {
            try { await nextEp.close(); } catch (_) {}
            throw makeStaleError();
          }
          this.endpoint = nextEp;
          if (this._bridgeIncomingHandler) {
            this._ensureBridgeAcceptLoop(this.endpoint);
          }
          conn = await this.endpoint.connect(this.ticket.endpointId, '', ALPN);
          if (isStale()) {
            try { conn.close(0, 'stale_connect'); } catch (_) {}
            throw makeStaleError();
          }
        } else {
          throw err;
        }
      }

      if (conn.remoteId() && conn.remoteId() !== this.ticket.endpointId) {
        conn.close(ERR_CODES.SCHEMA_INVALID, 'Remote EndpointId mismatch');
        throw new Error('Remote EndpointId did not match ticket');
      }

      let stream = null;
      let out = null;
      let firstMsg = null;
      let helloTimedOut = false;
      const timeoutListeners = [];
      const helloTimer = setTimeout(() => {
        helloTimedOut = true;
        try { if (stream) stream.destroy(); } catch (_) {}
        try { conn.close(ERR_CODES.HELLO_TIMEOUT, 'HELLO timeout'); } catch (_) {}
        while (timeoutListeners.length > 0) timeoutListeners.shift()();
      }, this.helloTimeoutMs);
      const raceHello = (p) => new Promise((resolve, reject) => {
        const timeoutErr = () => new Error('Host handshake timed out waiting for ROOM_SNAPSHOT');
        if (helloTimedOut) { reject(timeoutErr()); return; }
        const onTimeout = () => reject(timeoutErr());
        timeoutListeners.push(onTimeout);
        Promise.resolve(p).then(
          (val) => {
            const idx = timeoutListeners.indexOf(onTimeout);
            if (idx >= 0) timeoutListeners.splice(idx, 1);
            if (helloTimedOut) reject(timeoutErr());
            else resolve(val);
          },
          (err) => {
            const idx = timeoutListeners.indexOf(onTimeout);
            if (idx >= 0) timeoutListeners.splice(idx, 1);
            if (helloTimedOut) reject(timeoutErr());
            else reject(err);
          }
        );
      });

      try {
        stream = await raceHello(conn.openBi());
        if (isStale()) {
          try { stream.destroy(); } catch (_) {}
          try { conn.close(0, 'stale_connect'); } catch (_) {}
          throw makeStaleError();
        }
        out = new OutboundStreamQueue(stream, {
          maxFrames: MAX_PLAYER_QUEUE_FRAMES,
          maxBytes: MAX_PLAYER_QUEUE_BYTES,
          onOverflow: () => {
            this._handleDisconnect('ERR_WRITE_QUEUE_OVERFLOW', conn);
          },
        });
        const helloFrame = {
          type: 'HELLO',
          proto: PROTO_VERSION,
          gameId: this.ticket.gameId,
          R: this.ticket.gameInfo.R,
          C: this.ticket.gameInfo.C,
          role: this.role,
          seatType: this.seatType,
          name: this.displayName,
        };
        if (this.role === 'player' && this.resumeToken) {
          helloFrame.resumeToken = this.resumeToken;
        }
        out.enqueue(helloFrame);

        firstMsg = await raceHello(readNextFrame(stream));
      } catch (err) {
        try { if (out) out.close(); } catch (_) {}
        try { if (stream) stream.destroy(); } catch (_) {}
        try { conn.close(helloTimedOut ? ERR_CODES.HELLO_TIMEOUT : 0, helloTimedOut ? 'HELLO timeout' : 'handshake_error'); } catch (_) {}
        throw err;
      } finally {
        clearTimeout(helloTimer);
      }

      if (isStale()) {
        try { out.close(); } catch (_) {}
        try { stream.destroy(); } catch (_) {}
        try { conn.close(0, 'stale_connect'); } catch (_) {}
        throw makeStaleError();
      }

      if (firstMsg.type === 'ERROR') {
        try { out.close(); } catch (_) {}
        try { stream.destroy(); } catch (_) {}
        try { conn.close(0, 'rejected'); } catch (_) {}
        const e = new Error(firstMsg.message || firstMsg.code || 'Join rejected');
        e.protocolCode = firstMsg.code;
        e.fatal = Boolean(firstMsg.fatal);
        throw e;
      }
      if (firstMsg.type !== 'ROOM_SNAPSHOT') {
        try { out.close(); } catch (_) {}
        try { stream.destroy(); } catch (_) {}
        try { conn.close(ERR_CODES.SCHEMA_INVALID, 'Expected ROOM_SNAPSHOT'); } catch (_) {}
        throw new Error('Expected ROOM_SNAPSHOT from Host');
      }

      this.conn = conn;
      this.stream = stream;
      this.out = out;
      this._snapshotReqInFlight = false;
      this._reconnectAttempts = 0;

      try {
        this._applySnapshot(firstMsg, true);
      } catch (err) {
        this.conn = null;
        this.stream = null;
        this.out = null;
        try { out.close(); } catch (_) {}
        try { stream.destroy(); } catch (_) {}
        try { conn.close(ERR_CODES.SCHEMA_INVALID, err.protocolCode || 'Invalid ROOM_SNAPSHOT'); } catch (_) {}
        throw err;
      }

      conn.onClosed().then((reason) => this._handleDisconnect(String(reason || ''), conn));
      this._readLoop(stream, conn).catch((err) => {
        if (!this.closed) this._handleDisconnect(String(err?.closeReason || err?.message || ''), conn);
      });
    }

    async _readLoop(stream, conn) {
      while (!this.closed && this.stream === stream && this.conn === conn) {
        const msg = await readNextFrame(stream);
        if (this.closed || this.stream !== stream || this.conn !== conn) break;
        this._handleHostFrame(msg);
      }
    }

    _applySnapshot(snap, isInitialOrReconnect = false) {
      const expectedGoRules = normalizeGoRules(this.ticket.goRules, this.ticket.gameId);
      if (isGoGame(this.ticket.gameId)) {
        if (snap.goRules !== undefined) {
          const validWire = typeof snap.goRules === 'string' && snap.goRules !== '';
          const gv = validWire ? validateGoRulesSpec(snap.goRules, this.ticket.gameId) : { ok: false, goRules: null };
          if (!gv.ok || gv.goRules !== expectedGoRules) {
            if (isInitialOrReconnect) {
              const err = new Error('Host Go scoring rules do not match the invite ticket.');
              err.protocolCode = 'GO_RULES_MISMATCH';
              err.fatal = true;
              throw err;
            }
            return;
          }
        }
        this.goRules = expectedGoRules;
      } else {
        this.goRules = null;
      }

      this._hasInitialSnapshot = true;
      this._snapshotReqInFlight = false;
      this.roomClosedByHost = false;
      this.superseded = false;
      if (!isInitialOrReconnect) {
        this.pendingUnackedMove = null;
      }
      this.roomId = snap.roomId || this.roomId;
      this.matchId = snap.matchId || 1;
      this.stateEpoch = snap.stateEpoch || 0;
      this.assignedSeat = snap.assignedSeat || 0;
      this.policy = snap.policy === 'open' ? 'open' : 'fair';
      this.allowSpectators = snap.allowSpectators !== false;
      if (Number.isInteger(snap.maxSpectators) && snap.maxSpectators >= 0) {
        this.maxSpectators = Math.min(MAX_SPECTATORS_LIMIT, snap.maxSpectators);
      }
      this.allowAiSeats = snap.allowAiSeats !== false;
      if (this.goRules && typeof this.boardDriver?.applyGoRules === 'function') {
        this.boardDriver.applyGoRules(this.goRules);
      }
      this.spectatorCount = snap.spectatorCount || 0;
      this.seats = snap.seats || this.seats;
      this.matchStarted = snap.matchStarted !== undefined ? Boolean(snap.matchStarted) : true;
      this.matchEnded = Boolean(snap.matchEnded);
      this.endInfo = snap.endInfo || null;
      if (snap.sessionToken && this.role === 'player') {
        this.resumeToken = snap.sessionToken;
      }
      if (Array.isArray(snap.matchChat)) {
        this.matchChat = snap.matchChat.slice(-CHAT_RING_CAP).map((e) => (e ? { ...e } : e)).filter(Boolean);
      }
      if (Array.isArray(snap.spectatorChat)) {
        this.spectatorChat = snap.spectatorChat
          .slice(-CHAT_RING_CAP)
          .map((e) => (e ? {
            ...e,
            revealed: this.role === 'player' ? (e.revealed !== false) : Boolean(e.revealed),
          } : e))
          .filter(Boolean);
      }
      this.clocks.loadFromWireSnapshot(snap.clocks);
      if (this.matchEnded) this.clocks.stop();

      // Replay authoritative moveHistory & verify 64-bit stateHash!
      // Always pin goRules to this.goRules (null for non-Go) so raw wire goRules never leaks to the shell.
      const effectiveSnap = Object.assign({}, snap, { goRules: this.goRules });
      this.boardDriver.applySnapshot(effectiveSnap);
      const localHash = this.boardDriver.getStateHash();
      if (isValidStateHashHex(snap.stateHash) && isValidStateHashHex(localHash) && localHash !== snap.stateHash) {
        this.onEvent({ type: 'HASH_DESYNC_ERROR', expected: snap.stateHash, actual: localHash });
      }

      this.onEvent({ type: 'SNAPSHOT_APPLIED', snapshot: effectiveSnap, isReconnect: isInitialOrReconnect });
      this.onEvent({ type: 'PERSIST_STATE' });

      // If Host reloaded right before ACKing our in-flight move at snap.ply, resend it once!
      const snapPly = Array.isArray(snap.moveHistory) ? snap.moveHistory.length : 0;
      if (
        isInitialOrReconnect &&
        this.pendingUnackedMove &&
        !this.matchEnded &&
        this.pendingUnackedMove.matchId === this.matchId &&
        this.pendingUnackedMove.prePly === snapPly &&
        this.boardDriver.getState().turn === this.assignedSeat
      ) {
        const retryMv = this.pendingUnackedMove.moveId;
        this.pendingUnackedMove = null;
        this.submitLocalMove(retryMv);
      } else {
        this.pendingUnackedMove = null;
      }
    }

    _handleHostFrame(msg) {
      switch (msg.type) {
        case 'ROOM_SNAPSHOT':
          if (this._hasInitialSnapshot) {
            if (
              !Number.isInteger(msg.matchId) ||
              msg.matchId < this.matchId ||
              !Number.isInteger(msg.stateEpoch) ||
              (msg.matchId === this.matchId && msg.stateEpoch < this.stateEpoch)
            ) {
              return;
            }
          }
          this._applySnapshot(msg, false);
          break;
        case 'DESYNC_RESYNC': {
          const snap = msg.snapshot || msg;
          if (this._hasInitialSnapshot) {
            if (
              !Number.isInteger(snap.matchId) ||
              snap.matchId < this.matchId ||
              !Number.isInteger(snap.stateEpoch) ||
              (snap.matchId === this.matchId && snap.stateEpoch < this.stateEpoch)
            ) {
              return;
            }
          }
          this._applySnapshot(snap, false);
          break;
        }
        case 'ROOM_META':
          if (msg.matchId !== this.matchId) return;
          this.spectatorCount = msg.spectatorCount ?? this.spectatorCount;
          if (Number.isInteger(msg.maxSpectators) && msg.maxSpectators >= 0) {
            this.maxSpectators = Math.min(MAX_SPECTATORS_LIMIT, msg.maxSpectators);
          }
          if (typeof msg.matchStarted === 'boolean') this.matchStarted = msg.matchStarted;
          if (msg.seats) this.seats = msg.seats;
          this.onEvent(msg);
          break;
        case 'MATCH_START':
          if (msg.matchId !== this.matchId) return;
          this.matchStarted = true;
          if (msg.seats) this.seats = msg.seats;
          if (msg.clocks) this.clocks.loadFromWireSnapshot(msg.clocks);
          this.onEvent(msg);
          break;
        case 'MOVE_ACK': {
          if (msg.matchId !== this.matchId || !Number.isInteger(msg.stateEpoch) || msg.stateEpoch < this.stateEpoch) {
            return;
          }
          this.stateEpoch = msg.stateEpoch;
          this.pendingUnackedMove = null;
          this.clocks.loadFromWireSnapshot(msg.clocks);
          const localHash = this.boardDriver.getStateHash();
          if (isValidStateHashHex(msg.stateHash) && isValidStateHashHex(localHash) && localHash !== msg.stateHash) {
            this._requestSnapshot();
          }
          this.onEvent(msg);
          break;
        }
        case 'MOVE_NACK': {
          if (msg.matchId !== this.matchId || !Number.isInteger(msg.stateEpoch) || msg.stateEpoch < this.stateEpoch) {
            return;
          }
          if (this.pendingUnackedMove) {
            const targetPly = Number.isInteger(msg.expectedPly) ? msg.expectedPly : this.pendingUnackedMove.prePly;
            this.pendingUnackedMove = null;
            this.boardDriver.applyTakeback(targetPly);
          }
          this.stateEpoch = msg.stateEpoch;
          if (msg.clocks) this.clocks.loadFromWireSnapshot(msg.clocks);
          this.onEvent(msg);
          break;
        }
        case 'MOVE_EVENT': {
          if (msg.matchId !== this.matchId || !Number.isInteger(msg.stateEpoch) || msg.stateEpoch <= this.stateEpoch) {
            return;
          }
          const basePly = this.pendingUnackedMove
            ? this.pendingUnackedMove.prePly
            : this.boardDriver.getMoveHistory().length;
          if (!Number.isInteger(msg.ply) || msg.ply <= basePly) {
            return; // Duplicate event at or before basePly — do not roll back pendingUnackedMove
          }
          if (msg.ply > basePly + 1) {
            this._requestSnapshot();
            return;
          }
          if (this.pendingUnackedMove) {
            this.boardDriver.applyTakeback(this.pendingUnackedMove.prePly);
            this.pendingUnackedMove = null;
          }
          const res = this.boardDriver.applyMove(msg.moveId, {
            side: msg.side,
            isRemote: true,
            autoPass: Boolean(msg.autoPass),
            notation: msg.notation,
            clocks: msg.clocks,
            stateEpoch: msg.stateEpoch,
          });
          const resOk = res === true || Boolean(res && res.ok);
          this.stateEpoch = msg.stateEpoch;
          this.matchStarted = true;
          this.clocks.loadFromWireSnapshot(msg.clocks);
          const localHash = this.boardDriver.getStateHash();
          if (!resOk || (isValidStateHashHex(msg.stateHash) && isValidStateHashHex(localHash) && localHash !== msg.stateHash)) {
            this._requestSnapshot();
            return;
          }
          this.onEvent({ type: 'MOVE_COMMITTED', frame: msg });
          break;
        }
        case 'TAKEBACK_APPLIED': {
          if (
            msg.matchId !== this.matchId ||
            !Number.isInteger(msg.stateEpoch) ||
            msg.stateEpoch <= this.stateEpoch ||
            !Number.isInteger(msg.targetPly) ||
            msg.targetPly < 0 ||
            msg.targetPly > this.boardDriver.getMoveHistory().length
          ) {
            return;
          }
          this.pendingUnackedMove = null;
          this.stateEpoch = msg.stateEpoch;
          this.boardDriver.applyTakeback(msg.targetPly);
          this.clocks.loadFromWireSnapshot(msg.clocks);
          const localHash = this.boardDriver.getStateHash();
          if (isValidStateHashHex(msg.stateHash) && isValidStateHashHex(localHash) && localHash !== msg.stateHash) {
            this._requestSnapshot();
          }
          this.onEvent(msg);
          break;
        }
        case 'MATCH_END': {
          if (
            msg.matchId !== this.matchId ||
            this.matchEnded ||
            !Number.isInteger(msg.stateEpoch) ||
            msg.stateEpoch < this.stateEpoch
          ) {
            return;
          }
          if (this.pendingUnackedMove && Number.isInteger(msg.finalPly) && msg.finalPly < this.boardDriver.getMoveHistory().length) {
            this.boardDriver.applyTakeback(msg.finalPly);
          }
          this.pendingUnackedMove = null;
          this.matchEnded = true;
          this.endInfo = msg;
          this.stateEpoch = msg.stateEpoch;
          this.matchStarted = true;
          this.clocks.loadFromWireSnapshot(msg.clocks);
          this.clocks.stop();
          this.onEvent(msg);
          this.onEvent({ type: 'PERSIST_STATE' });
          break;
        }
        case 'SPECTATOR_CHAT_UNLOCK': {
          if (msg.matchId !== this.matchId) return;
          if (Array.isArray(msg.spectatorChat)) {
            for (const item of msg.spectatorChat) {
              if (!item) continue;
              upsertChatEntry(this.spectatorChat, { ...item, revealed: true }, CHAT_RING_CAP);
            }
            this.spectatorChat.sort((a, b) => {
              const da = Number.isInteger(a.id) ? a.id : 0;
              const db = Number.isInteger(b.id) ? b.id : 0;
              if (da !== db) return da - db;
              return (a.ts || 0) - (b.ts || 0);
            });
          }
          this.onEvent(msg);
          break;
        }
        case 'REMATCH_START': {
          if (!Number.isInteger(msg.matchId) || msg.matchId <= this.matchId) return;
          const expectedGoRules = normalizeGoRules(this.ticket.goRules, this.ticket.gameId);
          if (isGoGame(this.ticket.gameId)) {
            if (msg.goRules !== undefined) {
              const validWire = typeof msg.goRules === 'string' && msg.goRules !== '';
              const gv = validWire ? validateGoRulesSpec(msg.goRules, this.ticket.gameId) : { ok: false, goRules: null };
              if (!gv.ok || gv.goRules !== expectedGoRules) {
                return;
              }
            }
          } else if (msg.goRules !== undefined && msg.goRules !== null) {
            return;
          }
          this.pendingUnackedMove = null;
          this._snapshotReqInFlight = false;
          this.matchId = msg.matchId;
          this.stateEpoch = 0;
          this.matchStarted = true;
          this.matchEnded = false;
          this.endInfo = null;
          if (msg.assignedSeat !== undefined) this.assignedSeat = msg.assignedSeat;
          if (msg.seats) this.seats = msg.seats;
          if (isGoGame(this.ticket.gameId)) {
            this.goRules = expectedGoRules;
            if (typeof this.boardDriver?.applyGoRules === 'function') {
              this.boardDriver.applyGoRules(this.goRules);
            }
          } else {
            this.goRules = null;
          }
          // Keep both matchChat and previously revealed spectatorChat intact across rematches!
          this.clocks.loadFromWireSnapshot(msg.clocks);
          this.boardDriver.resetForRematch();
          this.onEvent(msg);
          this.onEvent({ type: 'PERSIST_STATE' });
          break;
        }
        case 'CHAT_EVENT': {
          if (msg.entry) {
            const isSpec = msg.entry.channel === 'spectator';
            const buf = isSpec ? this.spectatorChat : this.matchChat;
            const entry = isSpec
              ? { ...msg.entry, revealed: this.role === 'player' ? (msg.entry.revealed !== false) : Boolean(msg.entry.revealed) }
              : { ...msg.entry };
            upsertChatEntry(buf, entry, CHAT_RING_CAP);
            this.onEvent({ ...msg, entry });
          }
          break;
        }
        case 'ROOM_CLOSED': {
          this.roomClosedByHost = true;
          this.autoReconnect = false;
          this._clearReconnectTimer();
          this._snapshotReqInFlight = false;
          if (this.seats) {
            const hostSeat = (msg.bySeat === 1 || msg.bySeat === 2)
              ? msg.bySeat
              : (this.assignedSeat ? (3 - this.assignedSeat) : 1);
            if (this.seats[hostSeat]) {
              this.seats[hostSeat] = { ...this.seats[hostSeat], connected: false, left: true };
            }
          }
          if (this.out) { this.out.close(); this.out = null; }
          if (this.stream) { try { this.stream.destroy(); } catch (_) {} this.stream = null; }
          if (this.conn) { try { this.conn.destroy(); } catch (_) {} this.conn = null; }
          this.onEvent(msg);
          break;
        }
        case 'PEER_LEFT': {
          if (this.seats && (msg.seat === 1 || msg.seat === 2) && this.seats[msg.seat]) {
            this.seats[msg.seat] = { ...this.seats[msg.seat], connected: false, left: true };
          }
          this.onEvent(msg);
          break;
        }
        case 'TAKEBACK_REQUEST':
        case 'TAKEBACK_RESPONSE':
        case 'TAKEBACK_CANCELLED':
        case 'DRAW_OFFER':
        case 'DRAW_RESPONSE':
        case 'DRAW_CANCELLED':
        case 'REMATCH_OFFER':
        case 'REMATCH_RESPONSE':
        case 'REMATCH_CANCELLED':
        case 'ERROR':
          this.onEvent(msg);
          break;
      }
    }

    submitLocalMove(moveId) {
      if (this.closed || this.matchEnded || this.role !== 'player') {
        return { ok: false, reason: 'NOT_PLAYER_OR_ENDED' };
      }
      if (!this.matchStarted) {
        return { ok: false, reason: 'MATCH_NOT_STARTED' };
      }
      if (this.pendingUnackedMove) {
        return { ok: false, reason: 'MOVE_IN_FLIGHT' };
      }
      const st = this.boardDriver.getState();
      if (st.turn !== this.assignedSeat) {
        return { ok: false, reason: 'NOT_YOUR_TURN' };
      }
      const prePly = this.boardDriver.getMoveHistory().length;
      const postPly = prePly + 1;
      const turnElapsedMs = this.clocks.getCurrentTurnElapsedMs();
      const preRem = this.clocks.getLiveRemainingMs(this.assignedSeat);
      const clockRemainingMs = this.clocks.isTimed() && prePly > 0
        ? Math.max(0, preRem + this.clocks.incMs)
        : this.clocks.baseMs;

      const applied = this.boardDriver.applyMove(moveId, { side: this.assignedSeat, isRemote: false });
      const appliedOk = applied === true || Boolean(applied && applied.ok);
      if (!appliedOk) {
        return { ok: false, reason: 'ILLEGAL_LOCAL_MOVE' };
      }
      const stateHash = this.seatType === 'native_bot' && this.boardDriver.omitStateHash
        ? null
        : this.boardDriver.getStateHash();

      const frame = {
        type: 'MOVE',
        matchId: this.matchId,
        stateEpoch: this.stateEpoch,
        ply: postPly,
        moveId,
        stateHash,
        clockRemainingMs,
        turnElapsedMs,
      };
      this.pendingUnackedMove = { ...frame, prePly };
      this.out?.enqueue(frame);
      return { ok: true };
    }

    sendResign() {
      this.out?.enqueue({ type: 'RESIGN', matchId: this.matchId });
    }

    sendDrawOffer() {
      this.out?.enqueue({ type: 'DRAW_OFFER', matchId: this.matchId });
    }

    sendDrawResponse(accept, offerId) {
      this.out?.enqueue({ type: 'DRAW_RESPONSE', matchId: this.matchId, offerId, accept: Boolean(accept) });
    }

    sendTakebackRequest() {
      this.out?.enqueue({ type: 'TAKEBACK_REQUEST', matchId: this.matchId });
    }

    sendTakebackResponse(accept, reqId) {
      this.out?.enqueue({ type: 'TAKEBACK_RESPONSE', matchId: this.matchId, reqId, accept: Boolean(accept) });
    }

    sendRematchOffer(swapSides = false) {
      this.out?.enqueue({ type: 'REMATCH_OFFER', matchId: this.matchId, swapSides: Boolean(swapSides) });
    }

    sendRematchResponse(accept, opts = null) {
      const frame = { type: 'REMATCH_RESPONSE', matchId: this.matchId, accept: Boolean(accept) };
      if (opts && opts.counter) frame.counter = true;
      this.out?.enqueue(frame);
    }

    sendRematchCancel() {
      this.out?.enqueue({ type: 'REMATCH_CANCEL', matchId: this.matchId });
    }

    sendChat(channel, text) {
      const cleaned = sanitizeChatText(text);
      if (!cleaned) return false;
      return Boolean(this.out?.enqueue({ type: 'CHAT', channel, text: cleaned }));
    }

    exportPersistedState() {
      const out = {
        role: this.role,
        gameId: this.ticket.gameId,
        roomId: this.roomId,
        ticket: this.ticket.token,
        seat: this.assignedSeat,
        seatType: this.seatType,
        displayName: this.displayName,
      };
      if (this.role !== 'spectator') {
        out.sessionToken = this.resumeToken;
        out.secretKeyHex = this.secretKeyHex;
      }
      return out;
    }

    _handleDisconnect(reasonStr, expectedConn = null) {
      if (this.closed || this.roomClosedByHost) return;
      if (expectedConn && this.conn !== expectedConn) return;
      this._snapshotReqInFlight = false;
      if (this.out) { this.out.close(); this.out = null; }
      if (this.stream) { try { this.stream.destroy(); } catch (_) {} this.stream = null; }
      if (this.conn) { try { this.conn.destroy(); } catch (_) {} this.conn = null; }

      // Duplicate-tab storm halt: ERR_SESSION_SUPERSEDED (4005) MUST stop auto-reconnecting!
      if (reasonStr.includes('4005') || reasonStr.includes('ERR_SESSION_SUPERSEDED')) {
        this.superseded = true;
        this._clearReconnectTimer();
        this.onEvent({ type: 'SESSION_SUPERSEDED' });
        return;
      }

      // Graceful Host leave via QUIC CONNECTION_CLOSE fallback (belt-and-suspenders with ROOM_CLOSED frame)
      if (reasonStr.includes('ERR_HOST_LEFT_ROOM')) {
        this.roomClosedByHost = true;
        this.autoReconnect = false;
        this._clearReconnectTimer();
        if (this.seats) {
          const hostSeat = this.assignedSeat ? (3 - this.assignedSeat) : 1;
          if (this.seats[hostSeat]) {
            this.seats[hostSeat] = { ...this.seats[hostSeat], connected: false, left: true };
          }
        }
        this.onEvent({
          type: 'ROOM_CLOSED',
          matchId: this.matchId,
          hostName: this.ticket?.hostName || 'Host',
          reason: 'host_left',
        });
        return;
      }

      this.onEvent({ type: 'DISCONNECTED', reason: reasonStr });
      if (!this.autoReconnect) return;
      this._scheduleReconnect();
    }

    _scheduleReconnect() {
      if (this.closed || this.superseded || this.roomClosedByHost || this._reconnectTimer) return;
      if (this._reconnectAttempts >= 18) {
        this.onEvent({ type: 'RECONNECT_EXHAUSTED' });
        return;
      }
      const delay = Math.min(10000, 600 * Math.pow(1.45, this._reconnectAttempts++));
      this._reconnectTimer = setTimeout(async () => {
        this._reconnectTimer = null;
        if (this.closed || this.superseded || this.roomClosedByHost) return;
        this.onEvent({ type: 'RECONNECTING', attempt: this._reconnectAttempts });
        try {
          await this._dialHost(this.ticket.relayUrl);
        } catch (err) {
          if (this.closed || this.superseded || this.roomClosedByHost || err?.stale) return;
          if (err?.fatal) {
            this.onEvent({ type: 'RECONNECT_REJECTED', error: err.message, code: err.protocolCode });
            return;
          }
          this._scheduleReconnect();
        }
      }, delay);
    }

    async reclaimSupersededSeat() {
      if (this.closed) return;
      this._clearReconnectTimer();
      this.superseded = false;
      this._reconnectAttempts = 0;
      await this._dialHost(this.ticket.relayUrl);
    }

    async leaveGracefully() {
      const isLiveTransport = !(this.transport instanceof MockBroadcastTransport);
      let sentLeave = false;
      if (!this.closed && !this.roomClosedByHost && this.role === 'player' && this.out) {
        this.out.enqueue({ type: 'PEER_LEAVE', matchId: this.matchId });
        sentLeave = true;
        try { await this.out.flush(80); } catch (_) {}
        if (isLiveTransport) {
          await new Promise((r) => setTimeout(r, 220));
        }
      }
      return this.close({
        closeReason: sentLeave ? 'ERR_PEER_LEFT' : 'client_leave',
        epDelayMs: sentLeave && isLiveTransport ? 60 : 0,
      });
    }

    async close(opts = null) {
      if (this.closed) return;
      this.closed = true;
      this._connectGen++;
      this._clearReconnectTimer();
      this._snapshotReqInFlight = false;
      this._bridgeIncomingHandler = null;
      this._bridgeAcceptLoopEp = null;
      if (this.out) { this.out.close(); this.out = null; }
      if (this.stream) { try { this.stream.destroy(); } catch (_) {} this.stream = null; }
      if (this.conn) {
        const closeReason = (opts && opts.closeReason) || 'client_leave';
        try { this.conn.close(0, closeReason); } catch (_) {}
        this.conn = null;
      }
      if (opts && opts.epDelayMs > 0) {
        await new Promise((r) => setTimeout(r, opts.epDelayMs));
      }
      if (this.endpoint) {
        const ep = this.endpoint;
        this.endpoint = null;
        await ep.close();
      }
    }
  }

  async function probeRoomStatus(transport, ticket, opts = {}) {
    const signal = opts.signal || null;
    const timeoutMs = Number.isInteger(opts.timeoutMs) && opts.timeoutMs > 0 ? opts.timeoutMs : 8000;
    if (!transport || !ticket || (signal && signal.aborted)) return null;
    let ep = null;
    let conn = null;
    let stream = null;
    let aborted = false;
    let timer = null;
    const abortWaiters = [];

    const cleanup = async () => {
      if (timer) { clearTimeout(timer); timer = null; }
      if (stream) { try { stream.destroy(); } catch (_) {} stream = null; }
      if (conn) { try { conn.close(0, 'probe_done'); } catch (_) {} conn = null; }
      if (ep) {
        const e = ep;
        ep = null;
        try { await e.close(); } catch (_) {}
      }
    };

    const triggerAbort = () => {
      if (aborted) return;
      aborted = true;
      while (abortWaiters.length > 0) {
        try { abortWaiters.shift()(); } catch (_) {}
      }
      cleanup().catch(() => {});
    };

    const raceAbort = (p) => new Promise((resolve, reject) => {
      if (aborted) { reject(new Error('probe_aborted')); return; }
      const onAb = () => reject(new Error('probe_aborted'));
      abortWaiters.push(onAb);
      Promise.resolve(p).then(
        (v) => {
          const idx = abortWaiters.indexOf(onAb);
          if (idx >= 0) abortWaiters.splice(idx, 1);
          if (aborted) reject(new Error('probe_aborted'));
          else resolve(v);
        },
        (e) => {
          const idx = abortWaiters.indexOf(onAb);
          if (idx >= 0) abortWaiters.splice(idx, 1);
          reject(e);
        }
      );
    });

    if (signal) signal.addEventListener('abort', triggerAbort, { once: true });
    timer = setTimeout(triggerAbort, timeoutMs);

    try {
      // Match MatchPeerClient.connect(): minimalNetReport: true skips net_report and dials ep.connect() directly!
      ep = await raceAbort(transport.bind({
        relayMode: 'custom',
        customRelayUrl: ticket.relayUrl,
        alpn: ALPN,
        enablePkarrPublish: false,
        enablePkarrResolve: false,
        minimalNetReport: true,
        enforceV3: Boolean(ticket.isOfficialN0),
      }));
      conn = await raceAbort(ep.connect(ticket.endpointId, ticket.relayUrl, ALPN));
      if (conn.remoteId() && conn.remoteId() !== ticket.endpointId) return null;
      stream = await raceAbort(conn.openBi());
      await raceAbort(stream.writeAll(encodeFrame({
        type: 'PROBE',
        proto: PROTO_VERSION,
        gameId: ticket.gameId,
        R: ticket.gameInfo.R,
        C: ticket.gameInfo.C,
      })));
      const reply = await raceAbort(readNextFrame(stream));
      if (!reply || reply.type !== 'ROOM_STATUS') return null;
      return reply;
    } catch (_) {
      return null;
    } finally {
      if (signal) signal.removeEventListener('abort', triggerAbort);
      await cleanup();
    }
  }

  // ---------------------------------------------------------------------------
  // Opaque-Origin <iframe sandbox="allow-scripts"> + Strict CSP3 Worker Bot Host
  // (BoardPack Bot Protocol v1)
  // ---------------------------------------------------------------------------
  function buildOpaqueIframeBotSrcdoc(channelSecret) {
    // Zero external URLs; opaque null origin blocks indexedDB/caches/OPFS/BroadcastChannel;
    // strict CSP3 inherited by nested blob: Worker blocks all network/subresource requests!
    const csp = "default-src 'none'; script-src 'unsafe-inline' 'wasm-unsafe-eval' blob:; worker-src blob:; connect-src 'none'; img-src 'none'; font-src 'none'; media-src 'none';";
    const preamble = [
      "'use strict';",
      "(() => {",
      "  const lock = (k) => { try { Object.defineProperty(self, k, { value: undefined, writable: false, configurable: false }); } catch (_) { try { self[k] = undefined; } catch (__) {} } };",
      "  ['fetch','XMLHttpRequest','WebSocket','EventSource','WebTransport','Worker','SharedWorker','importScripts','BroadcastChannel','indexedDB','caches'].forEach(lock);",
      "})();",
    ].join('\n');

    return `<!DOCTYPE html><html><head><meta charset="utf-8"><meta http-equiv="Content-Security-Policy" content="${csp}"></head><body><script>
(() => {
  'use strict';
  const SECRET = ${JSON.stringify(channelSecret)};
  const PREAMBLE = ${JSON.stringify(preamble)};
  let worker = null;
  let activeReqId = null;
  const reply = (payload) => parent.postMessage({ __bpBotBridge: 1, secret: SECRET, ...payload }, '*');
  const kill = () => { activeReqId = null; if (worker) { try { worker.terminate(); } catch (_) {} worker = null; } };
  window.addEventListener('message', (ev) => {
    if (ev.source !== parent || !ev.data || ev.data.secret !== SECRET) return;
    const msg = ev.data;
    if (msg.cmd === 'terminate') { kill(); return; }
    if (msg.cmd === 'spawn') {
      kill();
      try {
        const blobParts = msg.botBytes instanceof ArrayBuffer
          ? [PREAMBLE, '\\n', new Uint8Array(msg.botBytes)]
          : (ArrayBuffer.isView(msg.botBytes)
            ? [PREAMBLE, '\\n', msg.botBytes]
            : [PREAMBLE, '\\n', String(msg.botCode || '')]);
        const blob = new Blob(blobParts, { type: 'text/javascript' });
        const url = URL.createObjectURL(blob);
        worker = new Worker(url);
        URL.revokeObjectURL(url);
        worker.onmessage = (wev) => {
          const d = wev.data;
          if (
            !d ||
            typeof d !== 'object' ||
            d.type !== 'move' ||
            activeReqId === null ||
            !Number.isSafeInteger(d.reqId) ||
            d.reqId !== activeReqId ||
            !Number.isSafeInteger(d.moveId)
          ) {
            kill();
            reply({ kind: 'bot_err', message: 'Unsolicited or invalid bot message' });
            return;
          }
          const reqId = activeReqId;
          activeReqId = null;
          reply({ kind: 'bot_msg', data: { type: 'move', reqId, moveId: d.moveId, info: typeof d.info === 'string' ? d.info.slice(0, 120) : undefined } });
        };
        worker.onerror = (err) => {
          reply({ kind: 'bot_err', message: String(err && err.message ? err.message : 'Worker runtime error') });
        };
        worker.postMessage({ type: 'init', protocolVersion: 1, ...msg.initPayload });
        reply({ kind: 'spawn_ok' });
      } catch (e) {
        reply({ kind: 'bot_err', message: String(e && e.message ? e.message : e) });
      }
      return;
    }
    if (msg.cmd === 'think' && worker) {
      if (msg.payload && Number.isSafeInteger(msg.payload.reqId)) {
        activeReqId = msg.payload.reqId;
      } else {
        activeReqId = null;
      }
      try { worker.postMessage(msg.payload); } catch (e) { activeReqId = null; reply({ kind: 'bot_err', message: String(e) }); }
    }
  });
  reply({ kind: 'bridge_ready' });
})();
<\/script></body></html>`;
  }

  class SandboxedWorkerBotRunner {
    constructor(opts = {}) {
      if (opts.botBytes instanceof ArrayBuffer) {
        this.botBytes = new Uint8Array(opts.botBytes);
      } else if (ArrayBuffer.isView(opts.botBytes)) {
        this.botBytes = new Uint8Array(opts.botBytes.buffer, opts.botBytes.byteOffset, opts.botBytes.byteLength);
      } else {
        this.botBytes = null;
      }
      this.botCode = this.botBytes ? '' : String(opts.botCode || '');
      this.botName = sanitizeDisplayName(opts.botName || 'Worker Bot', 'Worker Bot');
      this.defaultTimeoutMs = Math.max(200, Math.min(30000, opts.defaultTimeoutMs || WORKER_BOT_DEFAULT_TIMEOUT_MS));
      this.firstTurnTimeoutMs = opts.firstTurnTimeoutMs !== undefined
        ? Math.max(200, Math.min(60000, opts.firstTurnTimeoutMs))
        : Math.max(this.defaultTimeoutMs, WORKER_BOT_FIRST_TURN_TIMEOUT_MS);
      this.spawnTimeoutMs = Math.max(1000, Math.min(60000, opts.spawnTimeoutMs || WORKER_BOT_SPAWN_TIMEOUT_MS));
      this.mountParent = opts.mountParent || null;
      this.customExecutor = opts.customExecutor || null; // Used by Node.js unit tests
      this.onError = opts.onError || (() => {});

      this._initPayload = null;
      this._iframe = null;
      this._secret = randomHex(16);
      this._ready = false;
      this._firstTurnPending = true;
      this._readyWaiters = [];
      this._pendingThink = null;
      this._reqSeq = 1;
      this._destroyed = false;
      this._boundOnMsg = (ev) => this._handleBridgeMessage(ev);
    }

    async init(initPayload) {
      this._initPayload = { ...initPayload };
      this._firstTurnPending = true;
      if (this.customExecutor) {
        await this.customExecutor({ type: 'init', protocolVersion: 1, ...this._initPayload }, this.botCode || this.botBytes);
        this._ready = true;
        return;
      }
      await this._ensureIframeSpawned();
    }

    async _ensureIframeSpawned() {
      if (this._destroyed) throw new Error('Bot runner destroyed');
      if (this._iframe && this._ready) return;
      this._teardownIframe();

      this._secret = randomHex(16);
      if (typeof window !== 'undefined') {
        window.addEventListener('message', this._boundOnMsg);
      }
      const iframe = document.createElement('iframe');
      iframe.setAttribute('sandbox', 'allow-scripts');
      iframe.setAttribute('aria-hidden', 'true');
      iframe.tabIndex = -1;
      iframe.style.cssText = 'display:none!important;width:0;height:0;border:0;position:absolute;pointer-events:none;';
      iframe.srcdoc = buildOpaqueIframeBotSrcdoc(this._secret);

      const bridgeReady = new Promise((resolve, reject) => {
        const t = setTimeout(() => reject(new Error('Bot sandbox iframe boot timed out')), Math.min(this.spawnTimeoutMs, 5000));
        this._readyWaiters.push({
          resolve: () => { clearTimeout(t); resolve(); },
          reject: (e) => { clearTimeout(t); reject(e); },
        });
      });

      const parentEl = this.mountParent || document.body;
      parentEl.appendChild(iframe);
      this._iframe = iframe;
      await bridgeReady;

      const spawnReady = new Promise((resolve, reject) => {
        const t = setTimeout(() => reject(new Error('Bot Worker spawn timed out')), this.spawnTimeoutMs);
        this._readyWaiters.push({
          resolve: () => { clearTimeout(t); resolve(); },
          reject: (e) => { clearTimeout(t); reject(e); },
        });
      });
      if (this.botBytes) {
        const transferCopy = this.botBytes.slice();
        this._iframe.contentWindow.postMessage({
          secret: this._secret,
          cmd: 'spawn',
          botBytes: transferCopy.buffer,
          initPayload: this._initPayload,
        }, '*', [transferCopy.buffer]);
      } else {
        this._iframe.contentWindow.postMessage({
          secret: this._secret,
          cmd: 'spawn',
          botCode: this.botCode,
          initPayload: this._initPayload,
        }, '*');
      }
      await spawnReady;
      this._ready = true;
    }

    _handleBridgeMessage(ev) {
      if (!this._iframe || ev.source !== this._iframe.contentWindow) return;
      const d = ev.data;
      if (!d || d.__bpBotBridge !== 1 || d.secret !== this._secret) return;

      if (d.kind === 'bridge_ready' || d.kind === 'spawn_ok') {
        const w = this._readyWaiters.shift();
        if (w) w.resolve();
        return;
      }
      if (d.kind === 'bot_err') {
        while (this._readyWaiters.length > 0) this._readyWaiters.shift().reject(new Error(d.message));
        if (this._pendingThink) {
          const p = this._pendingThink;
          this._pendingThink = null;
          p.reject(new Error(d.message || 'Worker error'));
        }
        return;
      }
      if (d.kind === 'bot_msg' && d.data && d.data.type === 'move' && this._pendingThink) {
        if (d.data.reqId === this._pendingThink.reqId) {
          const p = this._pendingThink;
          this._pendingThink = null;
          p.resolve(d.data.moveId);
        }
      }
    }

    async think(thinkInput) {
      if (this._destroyed) return { moveId: null, fallback: false, destroyed: true };
      const legalMoves = Array.isArray(thinkInput.legalMoves) ? thinkInput.legalMoves : [];
      if (legalMoves.length === 0) return { moveId: null, fallback: false };

      const isFirstTurn = this._firstTurnPending;
      this._firstTurnPending = false;
      const turnBudgetMs = isFirstTurn ? this.firstTurnTimeoutMs : this.defaultTimeoutMs;
      const clockMs = Number.isFinite(thinkInput.clockMs) && thinkInput.clockMs > 0 ? thinkInput.clockMs : 0;
      const maxAllowedMs = clockMs > 0
        ? Math.max(80, Math.min(turnBudgetMs, clockMs - 300))
        : turnBudgetMs;

      const reqId = this._reqSeq++;
      const payload = {
        type: 'think',
        reqId,
        ply: thinkInput.ply,
        turn: thinkInput.turn,
        moveHistory: thinkInput.moveHistory,
        legalMoves: legalMoves.slice(),
        stateHash: thinkInput.stateHash,
        clockMs,
        opponentClockMs: thinkInput.opponentClockMs || 0,
        state: thinkInput.state,
      };

      try {
        let chosenMoveId;
        if (this.customExecutor) {
          chosenMoveId = await new Promise((resolve, reject) => {
            const timer = setTimeout(() => {
              if (this._pendingThink && this._pendingThink.reqId === reqId) {
                this._pendingThink = null;
              }
              reject(new Error('Bot timed out'));
            }, maxAllowedMs);
            this._pendingThink = {
              reqId,
              timer,
              resolve: (mv) => { clearTimeout(timer); resolve(mv); },
              reject: (err) => { clearTimeout(timer); reject(err); },
            };
            Promise.resolve(this.customExecutor(payload, this.botCode || this.botBytes)).then(
              (res) => {
                if (this._pendingThink && this._pendingThink.reqId === reqId) {
                  const p = this._pendingThink;
                  this._pendingThink = null;
                  p.resolve(res?.moveId ?? res);
                } else {
                  clearTimeout(timer);
                }
              },
              (err) => {
                if (this._pendingThink && this._pendingThink.reqId === reqId) {
                  const p = this._pendingThink;
                  this._pendingThink = null;
                  p.reject(err);
                } else {
                  clearTimeout(timer);
                }
              }
            );
          });
        } else {
          await this._ensureIframeSpawned();
          chosenMoveId = await new Promise((resolve, reject) => {
            const timer = setTimeout(() => {
              if (this._pendingThink && this._pendingThink.reqId === reqId) {
                this._pendingThink = null;
              }
              reject(new Error(`Bot exceeded ${maxAllowedMs}ms turn time limit`));
            }, maxAllowedMs);
            this._pendingThink = {
              reqId,
              timer,
              resolve: (mv) => { clearTimeout(timer); resolve(mv); },
              reject: (err) => { clearTimeout(timer); reject(err); },
            };
            this._iframe.contentWindow.postMessage({
              secret: this._secret,
              cmd: 'think',
              payload,
            }, '*');
          });
        }

        if (this._destroyed) return { moveId: null, fallback: false, destroyed: true };
        if (!Number.isInteger(chosenMoveId) || !legalMoves.includes(chosenMoveId)) {
          throw new Error(`Bot returned illegal moveId: ${String(chosenMoveId)}`);
        }
        return { moveId: chosenMoveId, fallback: false };
      } catch (err) {
        // Terminate hung/crashed Worker immediately, respawn clean next turn, play legalMoves[0] fallback!
        this._teardownIframe();
        if (this._destroyed) return { moveId: null, fallback: false, destroyed: true };
        const reason = String(err && err.message ? err.message : err);
        this.onError(reason);
        return { moveId: legalMoves[0], fallback: true, error: reason };
      }
    }

    _teardownIframe() {
      this._ready = false;
      if (this._pendingThink) {
        const p = this._pendingThink;
        this._pendingThink = null;
        if (p.timer) clearTimeout(p.timer);
        p.reject(new Error('Sandbox reset'));
      }
      while (this._readyWaiters.length > 0) {
        this._readyWaiters.shift().reject(new Error('Sandbox reset'));
      }
      if (this._iframe) {
        try {
          this._iframe.contentWindow?.postMessage({ secret: this._secret, cmd: 'terminate' }, '*');
        } catch (_) {}
        try { this._iframe.remove(); } catch (_) {}
        this._iframe = null;
      }
      if (typeof window !== 'undefined') {
        window.removeEventListener('message', this._boundOnMsg);
      }
    }

    destroy() {
      this._destroyed = true;
      this._teardownIframe();
    }
  }

  // ---------------------------------------------------------------------------
  // External Bridge Bot Runner (Local WebSocket + Encrypted iroh QUIC)
  // Strict Failure Policy ONLY: NEVER auto-plays legalMoves[0] fallback!
  // ---------------------------------------------------------------------------
  class ExternalBridgeBotRunner {
    constructor(opts = {}) {
      this.gameId = String(opts.gameId || '').toLowerCase();
      this.R = opts.R || GAME_HTML_MAP[this.gameId]?.R || 8;
      this.C = opts.C || GAME_HTML_MAP[this.gameId]?.C || 8;
      this.role = opts.role === 'guest' ? 'guest' : 'host';
      this.side = opts.side === 2 ? 2 : 1;
      this.goRules = normalizeGoRules(opts.goRules, this.gameId);

      this.mode = opts.mode === 'iroh' ? 'iroh' : 'local_ws';
      this.port = (Number.isInteger(opts.port) && opts.port >= BRIDGE_PORT_MIN && opts.port <= BRIDGE_PORT_MAX)
        ? opts.port
        : randomEphemeralBridgePort();
      this.secret = (typeof opts.secret === 'string' && /^[0-9a-f]{1,128}$/i.test(opts.secret))
        ? opts.secret.toLowerCase()
        : randomHex(16);

      this.irohEndpointId = isValidHex64(String(opts.irohEndpointId || '').toLowerCase())
        ? String(opts.irohEndpointId).toLowerCase()
        : '';
      this.irohRelayUrl = typeof opts.irohRelayUrl === 'string' ? opts.irohRelayUrl : '';
      this.irohEnablePkarr = Boolean(opts.irohEnablePkarr);

      this.webSocketFactory = typeof opts.webSocketFactory === 'function'
        ? opts.webSocketFactory
        : ((url) => new WebSocket(url));
      this.reconnectBaseMs = Math.max(20, opts.reconnectBaseMs ?? 450);
      this.reconnectMaxMs = Math.max(this.reconnectBaseMs, opts.reconnectMaxMs ?? 5000);
      this.authTimeoutMs = Math.max(100, opts.authTimeoutMs ?? BRIDGE_AUTH_TIMEOUT_MS);
      this.pingIntervalMs = opts.pingIntervalMs !== undefined ? Math.max(0, opts.pingIntervalMs) : BRIDGE_PING_INTERVAL_MS;
      this.getClockSnapshot = typeof opts.getClockSnapshot === 'function' ? opts.getClockSnapshot : null;

      this.onStateChange = opts.onStateChange || (() => {});
      this.onReady = opts.onReady || (() => {});
      this.onError = opts.onError || (() => {});
      this.onResign = opts.onResign || (() => {});
      this.onInfo = opts.onInfo || (() => {});

      this.status = 'idle'; // 'idle' | 'waiting' | 'connecting' | 'ready' | 'disconnected' | 'error' | 'destroyed'
      this.connected = false;
      this.engineName = '';
      this.protocol = '';
      this.lastError = '';
      this.lastInfo = '';
      this.lastPongAt = 0;

      this._destroyed = false;
      this._ws = null;
      this._wsAuthed = false;
      this._wsRetryTimer = null;
      this._wsAuthTimer = null;
      this._wsRetryAttempt = 0;

      this._irohConn = null;
      this._irohStream = null;
      this._irohOut = null;
      this._irohConnSeq = 0;

      this._pingTimer = null;
      this._initPayload = null;
      this._pendingThink = null; // { reqId, matchId, stateEpoch, ply, legalMovesSet, thinkInput, resolve }
      this._reqSeq = 1;
    }

    getSuggestedProtocol() {
      return suggestBridgeProtocol(this.gameId);
    }

    getLocalWsUrl() {
      return 'ws://127.0.0.1:' + String(this.port);
    }

    getLocalPairingToken() {
      if (!isValidHex32(this.secret)) return '';
      return encodeLocalBridgeToken({ g: this.gameId, p: this.port, t: this.secret });
    }

    getIrohPairingToken() {
      if (!isValidHex64(this.irohEndpointId) || !this.irohRelayUrl || !isValidHex32(this.secret)) return '';
      return encodeIrohBridgeToken({
        g: this.gameId,
        id: this.irohEndpointId,
        r: this.irohRelayUrl,
        t: this.secret,
        pk: this.irohEnablePkarr ? 1 : 0,
      });
    }

    getCliCommand(modeOverride = null) {
      const m = modeOverride || this.mode;
      const proto = this.getSuggestedProtocol();
      const tok = m === 'iroh' ? this.getIrohPairingToken() : this.getLocalPairingToken();
      if (!tok) {
        return `bp_bot_bridge --listen --port ${this.port} --game ${this.gameId} --protocol ${proto} --cmd "<your-engine>"`;
      }
      return `bp_bot_bridge --pair ${tok} --protocol ${proto} --cmd "<your-engine>"`;
    }

    setIrohEndpointInfo({ endpointId, relayUrl, enablePkarr } = {}) {
      if (isValidHex64(String(endpointId || '').toLowerCase())) {
        this.irohEndpointId = String(endpointId).toLowerCase();
      }
      if (typeof relayUrl === 'string' && relayUrl) {
        this.irohRelayUrl = relayUrl;
      }
      if (typeof enablePkarr === 'boolean') {
        this.irohEnablePkarr = enablePkarr;
      }
      this._emitState();
    }

    updateSide(side) {
      this.side = side === 2 ? 2 : 1;
      if (this._initPayload) {
        this._initPayload = { ...this._initPayload, side: this.side };
      }
    }

    setMode(nextMode) {
      if (this._destroyed) return;
      const m = nextMode === 'iroh' ? 'iroh' : 'local_ws';
      if (this.mode === m && (this.status === 'waiting' || this.status === 'connecting' || this.status === 'ready')) {
        return;
      }
      this._teardownActiveChannels(false);
      this.mode = m;
      this.lastError = '';
      if (m === 'local_ws') {
        this.startLocalWs();
      } else {
        this.status = 'waiting';
        this._emitState();
      }
    }

    configureLocalWs({ port, secret, regenerateSecret = false } = {}) {
      if (this._destroyed) return { ok: false, error: 'Bridge runner destroyed.' };
      let nextPort = this.port;
      if (port !== undefined && port !== null && port !== '') {
        const p = Number(port);
        if (!Number.isInteger(p) || p < BRIDGE_PORT_MIN || p > BRIDGE_PORT_MAX) {
          return { ok: false, error: `Port must be a whole number between ${BRIDGE_PORT_MIN} and ${BRIDGE_PORT_MAX}.` };
        }
        nextPort = p;
      }
      let nextSecret = this.secret;
      if (regenerateSecret) {
        nextSecret = randomHex(16);
      } else if (secret !== undefined && secret !== null) {
        const s = String(secret).trim().toLowerCase();
        if (!/^[0-9a-f]{1,128}$/.test(s)) {
          return { ok: false, error: 'Bridge secret token must be non-empty hexadecimal.' };
        }
        nextSecret = s;
      }
      this._teardownActiveChannels(false);
      this.mode = 'local_ws';
      this.port = nextPort;
      this.secret = nextSecret;
      this.lastError = '';
      this.startLocalWs();
      return { ok: true, port: this.port, secret: this.secret, wsUrl: this.getLocalWsUrl() };
    }

    applyPastedLocalBridge(rawInput) {
      const parsed = parseLocalBridgeInput(rawInput, this.gameId);
      if (!parsed.ok) return parsed;
      return this.configureLocalWs({ port: parsed.port, secret: parsed.secret });
    }

    regenerateSecret() {
      if (this._destroyed) return;
      this._teardownActiveChannels(false);
      this.secret = randomHex(16);
      this.lastError = '';
      if (this.mode === 'local_ws') {
        this.startLocalWs();
      } else {
        this.status = 'waiting';
        this._emitState();
      }
    }

    start() {
      if (this._destroyed) return;
      if (this.mode === 'local_ws') {
        this.startLocalWs();
      } else {
        this.status = 'waiting';
        this._emitState();
      }
    }

    startLocalWs() {
      if (this._destroyed) return;
      this.mode = 'local_ws';
      this._closeIrohChannel(false);
      this._clearWsTimers();
      this._wsRetryAttempt = 0;
      this.status = 'waiting';
      this._emitState();
      this._dialLocalWs();
    }

    _clearWsTimers() {
      if (this._wsRetryTimer) {
        clearTimeout(this._wsRetryTimer);
        this._wsRetryTimer = null;
      }
      if (this._wsAuthTimer) {
        clearTimeout(this._wsAuthTimer);
        this._wsAuthTimer = null;
      }
    }

    _clearPingTimer() {
      if (this._pingTimer) {
        clearInterval(this._pingTimer);
        this._pingTimer = null;
      }
    }

    _startPingTimer() {
      this._clearPingTimer();
      if (this.pingIntervalMs <= 0) return;
      this._pingTimer = setInterval(() => {
        if (!this._destroyed && this.connected) {
          this._sendRaw({ type: 'BRIDGE_PING', ts: Date.now() });
        }
      }, this.pingIntervalMs);
    }

    _dialLocalWs() {
      if (this._destroyed || this.mode !== 'local_ws') return;
      this._clearWsTimers();
      this._closeWsSocket();

      const wsUrl = this.getLocalWsUrl();
      let ws;
      try {
        ws = this.webSocketFactory(wsUrl);
      } catch (err) {
        this.lastError = String(err?.message || err);
        this._scheduleLocalWsRetry();
        return;
      }

      this._ws = ws;
      this._wsAuthed = false;
      this.status = this.status === 'disconnected' ? 'disconnected' : 'connecting';
      this._emitState();

      const onOpen = () => {
        if (this._destroyed || this._ws !== ws) return;
        this._wsAuthTimer = setTimeout(() => {
          this._wsAuthTimer = null;
          if (this._ws === ws && !this._wsAuthed) {
            this.lastError = 'Local bridge authentication timed out waiting for BRIDGE_READY.';
            try { ws.close(); } catch (_) {}
          }
        }, this.authTimeoutMs);
        try {
          ws.send(JSON.stringify({
            type: 'BRIDGE_AUTH',
            proto: BRIDGE_PROTO_VERSION,
            token: this.secret,
            gameId: this.gameId,
            R: this.R,
            C: this.C,
            role: this.role,
            side: this.side,
            goRules: this.goRules,
            strict: true,
          }));
        } catch (err) {
          this.lastError = String(err?.message || err);
          try { ws.close(); } catch (_) {}
        }
      };

      const onMessage = (ev) => {
        if (this._destroyed || this._ws !== ws) return;
        const raw = ev && ev.data !== undefined ? ev.data : ev;
        if (typeof raw !== 'string') {
          try { ws.close(); } catch (_) {}
          return;
        }
        let msg;
        try {
          msg = JSON.parse(raw);
        } catch (_) {
          try { ws.close(); } catch (_) {}
          return;
        }
        if (!isPlainObject(msg) || typeof msg.type !== 'string') {
          try { ws.close(); } catch (_) {}
          return;
        }
        if (!this._wsAuthed) {
          if (this._wsAuthTimer) {
            clearTimeout(this._wsAuthTimer);
            this._wsAuthTimer = null;
          }
          if (msg.type === 'BRIDGE_READY' && msg.proto === BRIDGE_PROTO_VERSION) {
            if (msg.gameId && String(msg.gameId).toLowerCase() !== this.gameId) {
              this.lastError = `Bridge game mismatch: expected ${this.gameId}, got ${String(msg.gameId)}`;
              this.onError({ code: 'GAME_MISMATCH', message: this.lastError });
              try { ws.close(); } catch (_) {}
              return;
            }
            this._wsAuthed = true;
            this._wsRetryAttempt = 0;
            this._markChannelReady(msg.engineName, msg.protocol);
            return;
          }
          if (msg.type === 'BRIDGE_ERROR') {
            const errCode = String(msg.code || 'AUTH_FAILED');
            const errMsg = String(msg.message || 'Bridge rejected authentication.');
            this.lastError = errMsg;
            this.onError({ code: errCode, message: errMsg, reqId: msg.reqId });
            try { ws.close(); } catch (_) {}
            return;
          }
          this.lastError = `Unexpected handshake frame from local bridge: ${msg.type}`;
          try { ws.close(); } catch (_) {}
          return;
        }
        this._handleBridgeMessage(msg);
      };

      const onCloseOrErr = () => {
        if (this._ws !== ws) return;
        const wasConnected = this.connected;
        this._ws = null;
        this._wsAuthed = false;
        this._clearWsTimers();
        this._clearPingTimer();
        if (this._destroyed) return;
        this.connected = false;
        this.status = wasConnected ? 'disconnected' : 'waiting';
        this._emitState();
        if (this.mode === 'local_ws') {
          this._scheduleLocalWsRetry();
        }
      };

      if (typeof ws.addEventListener === 'function') {
        ws.addEventListener('open', onOpen);
        ws.addEventListener('message', onMessage);
        ws.addEventListener('close', onCloseOrErr);
        ws.addEventListener('error', onCloseOrErr);
      } else {
        ws.onopen = onOpen;
        ws.onmessage = onMessage;
        ws.onclose = onCloseOrErr;
        ws.onerror = onCloseOrErr;
      }
    }

    _scheduleLocalWsRetry() {
      if (this._destroyed || this.mode !== 'local_ws' || this._wsRetryTimer) return;
      const delay = Math.min(this.reconnectMaxMs, Math.round(this.reconnectBaseMs * Math.pow(1.4, this._wsRetryAttempt++)));
      this._wsRetryTimer = setTimeout(() => {
        this._wsRetryTimer = null;
        this._dialLocalWs();
      }, delay);
    }

    async handleIrohIncoming(conn, stream, hello) {
      const rejectAndClose = async (code, message) => {
        try {
          await stream.writeAll(encodeFrame({ type: 'BRIDGE_ERROR', code, message }));
          stream.finish();
        } catch (_) {}
        try { stream.destroy(); } catch (_) {}
        try { conn.close(ERR_CODES.SCHEMA_INVALID, code); } catch (_) {}
      };

      if (this._destroyed || this.mode !== 'iroh') {
        await rejectAndClose('BRIDGE_MODE_INACTIVE', 'Encrypted iroh bridge mode is not active.');
        return false;
      }
      if (!isPlainObject(hello) || hello.type !== 'BRIDGE_HELLO' || hello.proto !== BRIDGE_PROTO_VERSION) {
        await rejectAndClose('BAD_BRIDGE_HELLO', 'Expected BRIDGE_HELLO v1.');
        return false;
      }
      const incomingTok = typeof hello.token === 'string' ? hello.token.toLowerCase() : '';
      if (!timingSafeEqualStr(incomingTok, this.secret)) {
        await rejectAndClose('AUTH_FAILED', 'Invalid bridge pairing secret.');
        return false;
      }
      const incomingGame = typeof hello.gameId === 'string' ? hello.gameId.toLowerCase() : '';
      if (incomingGame !== this.gameId) {
        await rejectAndClose('GAME_MISMATCH', `Bridge gameId mismatch (expected ${this.gameId}).`);
        return false;
      }

      this._closeWsSocket();
      this._closeIrohChannel(false);

      const seq = ++this._irohConnSeq;
      const out = new OutboundStreamQueue(stream, {
        maxFrames: MAX_PLAYER_QUEUE_FRAMES,
        maxBytes: MAX_PLAYER_QUEUE_BYTES,
        onOverflow: () => this._onIrohDisconnect(seq),
      });
      this._irohConn = conn;
      this._irohStream = stream;
      this._irohOut = out;

      out.enqueue({
        type: 'BRIDGE_WELCOME',
        proto: BRIDGE_PROTO_VERSION,
        gameId: this.gameId,
        R: this.R,
        C: this.C,
        role: this.role,
        side: this.side,
        goRules: this.goRules,
        strict: true,
      });

      this._markChannelReady(hello.engineName, hello.protocol);

      conn.onClosed().then(() => this._onIrohDisconnect(seq));
      this._readIrohLoop(seq, stream).catch(() => this._onIrohDisconnect(seq));
      return true;
    }

    async _readIrohLoop(seq, stream) {
      while (!this._destroyed && this._irohConnSeq === seq && this._irohStream === stream) {
        const msg = await readNextFrame(stream);
        if (this._destroyed || this._irohConnSeq !== seq || this._irohStream !== stream) break;
        this._handleBridgeMessage(msg);
      }
    }

    _onIrohDisconnect(seq) {
      if (this._irohConnSeq !== seq) return;
      const wasConnected = this.connected;
      this._clearPingTimer();
      this._closeIrohChannel(true);
      if (this._destroyed) return;
      this.connected = false;
      this.status = wasConnected ? 'disconnected' : 'waiting';
      this._emitState();
    }

    _markChannelReady(engineNameRaw, protocolRaw) {
      this.connected = true;
      this.status = 'ready';
      this.engineName = sanitizeDisplayName(engineNameRaw, 'External Bot');
      this.protocol = typeof protocolRaw === 'string' ? stripUnsafeChars(protocolRaw).trim().slice(0, 32) : '';
      this.lastError = '';
      this._startPingTimer();

      if (this._initPayload) {
        this._sendRaw({
          type: 'BRIDGE_INIT',
          proto: BRIDGE_PROTO_VERSION,
          ...this._initPayload,
          side: this.side,
          strict: true,
        });
      }
      if (this._pendingThink) {
        this._dispatchPendingThink();
      }
      this._emitState();
      this.onReady({
        engineName: this.engineName,
        protocol: this.protocol,
        mode: this.mode,
      });
    }

    _sendRaw(msgObj) {
      if (this._destroyed || !this.connected) return false;
      if (this.mode === 'local_ws') {
        if (!this._ws || !this._wsAuthed) return false;
        try {
          this._ws.send(JSON.stringify(msgObj));
          return true;
        } catch (_) {
          return false;
        }
      }
      if (this.mode === 'iroh') {
        if (!this._irohOut) return false;
        return this._irohOut.enqueue(msgObj);
      }
      return false;
    }

    sendInit(initPayload = {}) {
      if (this._destroyed) return false;
      if (initPayload.side === 1 || initPayload.side === 2) {
        this.side = initPayload.side;
      }
      this._initPayload = {
        matchId: initPayload.matchId ?? 1,
        gameId: this.gameId,
        R: this.R,
        C: this.C,
        role: this.role,
        side: this.side,
        goRules: initPayload.goRules !== undefined ? normalizeGoRules(initPayload.goRules, this.gameId) : this.goRules,
        moveHistory: Array.isArray(initPayload.moveHistory) ? initPayload.moveHistory.slice() : [],
        stateHash: typeof initPayload.stateHash === 'string' ? initPayload.stateHash : '',
        strict: true,
      };
      if (!this.connected) return false;
      return this._sendRaw({
        type: 'BRIDGE_INIT',
        proto: BRIDGE_PROTO_VERSION,
        ...this._initPayload,
      });
    }

    sendSync(syncPayload = {}) {
      if (this._destroyed) return false;
      if (this._initPayload) {
        this._initPayload = {
          ...this._initPayload,
          matchId: syncPayload.matchId ?? this._initPayload.matchId,
          moveHistory: Array.isArray(syncPayload.moveHistory) ? syncPayload.moveHistory.slice() : this._initPayload.moveHistory,
          stateHash: typeof syncPayload.stateHash === 'string' ? syncPayload.stateHash : this._initPayload.stateHash,
        };
      }
      if (!this.connected) return false;
      return this._sendRaw({
        type: 'BRIDGE_SYNC',
        matchId: syncPayload.matchId ?? 1,
        stateEpoch: syncPayload.stateEpoch ?? 0,
        ply: syncPayload.ply ?? 0,
        turn: syncPayload.turn ?? 1,
        moveHistory: Array.isArray(syncPayload.moveHistory) ? syncPayload.moveHistory : [],
        stateHash: typeof syncPayload.stateHash === 'string' ? syncPayload.stateHash : '',
        reason: typeof syncPayload.reason === 'string' ? syncPayload.reason : 'sync',
      });
    }

    sendGameOver(endInfo = {}) {
      if (this._destroyed) return false;
      this.cancelThink('game_over');
      if (!this.connected) return false;
      return this._sendRaw({
        type: 'BRIDGE_GAME_OVER',
        matchId: endInfo.matchId ?? (this._initPayload?.matchId || 1),
        reason: typeof endInfo.reason === 'string' ? endInfo.reason : 'terminal',
        winner: normalizeWinner(endInfo.winner),
        finalPly: Number.isInteger(endInfo.finalPly) ? endInfo.finalPly : 0,
        stateHash: typeof endInfo.stateHash === 'string' ? endInfo.stateHash : '',
      });
    }

    cancelThink(reason = 'cancelled') {
      if (!this._pendingThink) return false;
      const pend = this._pendingThink;
      this._pendingThink = null;
      if (this.connected) {
        this._sendRaw({
          type: 'BRIDGE_CANCEL',
          reqId: pend.reqId,
          reason: String(reason || 'cancelled'),
        });
      }
      pend.resolve({ ok: false, cancelled: true, reason: String(reason || 'cancelled') });
      return true;
    }

    think(thinkInput) {
      if (this._destroyed) {
        return Promise.resolve({ ok: false, destroyed: true });
      }
      const legalMoves = Array.isArray(thinkInput?.legalMoves) ? thinkInput.legalMoves.slice() : [];
      if (legalMoves.length === 0) {
        return Promise.resolve({ ok: false, errorCode: 'NO_LEGAL_MOVES', error: 'No legal moves available.' });
      }
      // Supersede any stale pending think cleanly
      if (this._pendingThink) {
        this.cancelThink('superseded');
      }
      return new Promise((resolve) => {
        this._pendingThink = {
          reqId: 0,
          matchId: thinkInput.matchId ?? 1,
          stateEpoch: thinkInput.stateEpoch ?? 0,
          ply: thinkInput.ply ?? 0,
          legalMovesSet: new Set(legalMoves),
          thinkInput: {
            matchId: thinkInput.matchId ?? 1,
            stateEpoch: thinkInput.stateEpoch ?? 0,
            ply: thinkInput.ply ?? 0,
            turn: thinkInput.turn ?? this.side,
            moveHistory: Array.isArray(thinkInput.moveHistory) ? thinkInput.moveHistory.slice() : [],
            legalMoves,
            stateHash: typeof thinkInput.stateHash === 'string' ? thinkInput.stateHash : '',
            clockMs: Number.isFinite(thinkInput.clockMs) ? Math.max(0, Math.round(thinkInput.clockMs)) : 0,
            opponentClockMs: Number.isFinite(thinkInput.opponentClockMs) ? Math.max(0, Math.round(thinkInput.opponentClockMs)) : 0,
            incMs: Number.isFinite(thinkInput.incMs) ? Math.max(0, Math.round(thinkInput.incMs)) : 0,
            goRules: thinkInput.goRules !== undefined ? normalizeGoRules(thinkInput.goRules, this.gameId) : this.goRules,
            state: thinkInput.state || {},
          },
          resolve,
        };
        if (this.connected) {
          this._dispatchPendingThink();
        }
      });
    }

    _dispatchPendingThink() {
      if (!this._pendingThink || !this.connected) return false;
      const pend = this._pendingThink;
      const reqId = this._reqSeq++;
      pend.reqId = reqId;
      let clockMs = pend.thinkInput.clockMs;
      let opponentClockMs = pend.thinkInput.opponentClockMs;
      let incMs = pend.thinkInput.incMs;
      if (this.getClockSnapshot) {
        try {
          const snap = this.getClockSnapshot();
          if (snap && snap.timed) {
            clockMs = this.side === 1 ? snap.p1Ms : snap.p2Ms;
            opponentClockMs = this.side === 1 ? snap.p2Ms : snap.p1Ms;
            incMs = snap.incMs || 0;
          }
        } catch (_) {}
      }
      return this._sendRaw({
        type: 'BRIDGE_THINK',
        reqId,
        matchId: pend.thinkInput.matchId,
        stateEpoch: pend.thinkInput.stateEpoch,
        ply: pend.thinkInput.ply,
        turn: pend.thinkInput.turn,
        moveHistory: pend.thinkInput.moveHistory,
        legalMoves: pend.thinkInput.legalMoves,
        stateHash: pend.thinkInput.stateHash,
        clockMs,
        opponentClockMs,
        incMs,
        goRules: pend.thinkInput.goRules,
        state: pend.thinkInput.state,
      });
    }

    _handleBridgeMessage(msg) {
      if (!isPlainObject(msg) || typeof msg.type !== 'string') return;
      switch (msg.type) {
        case 'BRIDGE_MOVE': {
          if (!this._pendingThink) return;
          if (!Number.isSafeInteger(msg.reqId) || msg.reqId !== this._pendingThink.reqId) {
            return; // Ignore stale reqId
          }
          const pend = this._pendingThink;
          this._pendingThink = null;
          if (!Number.isInteger(msg.moveId) || !pend.legalMovesSet.has(msg.moveId)) {
            const errMsg = `Bridge returned illegal moveId: ${String(msg.moveId)}`;
            this.lastError = errMsg;
            this._sendRaw({
              type: 'BRIDGE_ERROR',
              reqId: msg.reqId,
              code: 'ILLEGAL_MOVE',
              message: errMsg,
            });
            this.onError({ code: 'ILLEGAL_MOVE', message: errMsg, reqId: msg.reqId });
            this._emitState();
            pend.resolve({ ok: false, errorCode: 'ILLEGAL_MOVE', error: errMsg });
            return;
          }
          const info = typeof msg.info === 'string' ? stripUnsafeChars(msg.info).trim().slice(0, 200) : '';
          if (info) {
            this.lastInfo = info;
            this.onInfo(info);
          }
          this.lastError = '';
          pend.resolve({ ok: true, moveId: msg.moveId, info });
          break;
        }
        case 'BRIDGE_RESIGN': {
          if (this._pendingThink) {
            const pend = this._pendingThink;
            this._pendingThink = null;
            pend.resolve({ ok: false, resigned: true });
          }
          const reason = typeof msg.reason === 'string' ? stripUnsafeChars(msg.reason).trim().slice(0, 120) : '';
          this.onResign({ matchId: msg.matchId, reason });
          break;
        }
        case 'BRIDGE_ERROR': {
          const code = typeof msg.code === 'string' && msg.code ? stripUnsafeChars(msg.code).slice(0, 48) : 'BRIDGE_ERROR';
          const message = typeof msg.message === 'string' && msg.message
            ? stripUnsafeChars(msg.message).slice(0, 240)
            : 'External bridge reported an engine error.';
          this.lastError = message;
          if (
            this._pendingThink &&
            (msg.reqId === undefined || msg.reqId === null || msg.reqId === this._pendingThink.reqId)
          ) {
            const pend = this._pendingThink;
            this._pendingThink = null;
            pend.resolve({ ok: false, errorCode: code, error: message });
          }
          this.onError({ code, message, reqId: msg.reqId });
          this._emitState();
          break;
        }
        case 'BRIDGE_PONG':
          this.lastPongAt = Date.now();
          break;
      }
    }

    _closeWsSocket() {
      this._clearWsTimers();
      if (this._ws) {
        const ws = this._ws;
        this._ws = null;
        this._wsAuthed = false;
        try { ws.close(); } catch (_) {}
      }
    }

    _closeIrohChannel(resetSeq = false) {
      if (resetSeq) this._irohConnSeq++;
      if (this._irohOut) {
        this._irohOut.close();
        this._irohOut = null;
      }
      if (this._irohStream) {
        try { this._irohStream.destroy(); } catch (_) {}
        this._irohStream = null;
      }
      if (this._irohConn) {
        try { this._irohConn.close(0, 'bridge_closed'); } catch (_) {}
        this._irohConn = null;
      }
    }

    _teardownActiveChannels(markDestroyed) {
      this._clearPingTimer();
      this._closeWsSocket();
      this._closeIrohChannel(true);
      this.connected = false;
      this.engineName = '';
      this.protocol = '';
      if (markDestroyed) {
        this.status = 'destroyed';
      }
    }

    _emitState() {
      this.onStateChange({
        status: this.status,
        connected: this.connected,
        mode: this.mode,
        port: this.port,
        engineName: this.engineName,
        protocol: this.protocol,
        lastError: this.lastError,
        lastInfo: this.lastInfo,
      });
    }

    destroy() {
      if (this._destroyed) return;
      this._destroyed = true;
      if (this._pendingThink) {
        const pend = this._pendingThink;
        this._pendingThink = null;
        pend.resolve({ ok: false, destroyed: true });
      }
      this._teardownActiveChannels(true);
    }
  }

  // ---------------------------------------------------------------------------
  // Browser Shell UI Controller (window.BoardPackOnline.attach(hostApi))
  // ---------------------------------------------------------------------------
  const COMPANION_CSS = `
.bp-onl-dialog{background:linear-gradient(165deg,#201812,#15100c);color:#f4ece0;border:1.5px solid rgba(223,182,107,.5);border-radius:16px;padding:0;max-width:520px;width:calc(100vw - 28px);box-shadow:0 24px 64px rgba(0,0,0,.78);font-family:inherit}
.bp-onl-dialog::backdrop{background:rgba(8,6,5,.74);backdrop-filter:blur(4px)}
.bp-onl-head{display:flex;justify-content:space-between;align-items:flex-start;padding:16px 20px 12px;border-bottom:1px solid rgba(223,182,107,.18)}
.bp-onl-eye{font-size:.68rem;text-transform:uppercase;letter-spacing:.1em;color:#dfb66b;font-weight:700}
.bp-onl-title{font-size:1.12rem;font-weight:700;margin:2px 0 0;color:#fff5e0}
.bp-onl-body{padding:16px 20px;display:flex;flex-direction:column;gap:12px;max-height:74vh;overflow-y:auto}
.bp-onl-foot{display:flex;justify-content:flex-end;gap:8px;padding:12px 20px 16px;border-top:1px solid rgba(223,182,107,.16)}
.bp-onl-tabs{display:grid;grid-template-columns:1fr 1fr 1fr;gap:6px;background:rgba(0,0,0,.28);padding:4px;border-radius:10px}
.bp-onl-tabs2{display:grid;grid-template-columns:1fr 1fr;gap:6px;background:rgba(0,0,0,.28);padding:4px;border-radius:10px}
.bp-onl-inline{display:flex;gap:8px;align-items:center}
.bp-onl-inline .bp-onl-inp{flex:1;min-width:0}
.bp-onl-tab{background:transparent;border:1px solid transparent;color:#b9aa96;padding:7px 8px;border-radius:8px;font-size:.78rem;font-weight:600;cursor:pointer}
.bp-onl-tab.active{background:rgba(223,182,107,.18);border-color:rgba(223,182,107,.5);color:#f7dc9c}
.bp-onl-row{display:flex;flex-direction:column;gap:5px}
.bp-onl-grid2{display:grid;grid-template-columns:1fr 1fr;gap:10px}
.bp-onl-lbl{font-size:.74rem;color:#cdbda6;font-weight:600}
.bp-onl-inp,.bp-onl-sel{background:#120d0a;border:1px solid rgba(223,182,107,.32);color:#f4ece0;padding:8px 10px;border-radius:8px;font-size:.83rem;font-family:inherit;width:100%}
.bp-onl-inp:focus,.bp-onl-sel:focus{outline:1.5px solid #dfb66b;border-color:#dfb66b}
.bp-onl-checks{display:flex;flex-wrap:wrap;gap:14px;font-size:.79rem;color:#e4d7c3}
.bp-onl-checks label{display:inline-flex;align-items:center;gap:6px;cursor:pointer}
.bp-onl-notice{padding:11px 13px;border-radius:10px;font-size:.8rem;line-height:1.45;background:rgba(223,182,107,.1);border:1px solid rgba(223,182,107,.35);color:#efe3cf}
.bp-onl-warn{padding:12px 14px;border-radius:10px;font-size:.82rem;line-height:1.48;background:rgba(210,58,52,.16);border:1.5px solid rgba(235,95,85,.72);color:#ffe4e0}
.bp-onl-mono{font-family:ui-monospace,SFMono-Regular,Consolas,monospace;font-size:.78rem;background:rgba(0,0,0,.38);padding:2px 6px;border-radius:5px;color:#f7dc9c;word-break:break-all}
.bp-onl-kv{display:grid;grid-template-columns:auto 1fr;gap:5px 12px;font-size:.81rem;padding:10px 12px;background:rgba(0,0,0,.25);border-radius:9px;border:1px solid rgba(223,182,107,.2)}
.bp-onl-kv span:nth-child(odd){color:#a99985}
.bp-onl-kv span:nth-child(even){color:#fff5e0;font-weight:600}
.bp-onl-err{color:#ff8e88;font-size:.78rem;min-height:1em}
.bp-onl-badge-ok{display:inline-flex;align-items:center;gap:4px;padding:2px 8px;border-radius:999px;background:rgba(70,200,132,.18);border:1px solid rgba(70,200,132,.55);color:#8df0b8;font-size:.73rem;font-weight:700}
.bp-onl-badge-warn{display:inline-flex;align-items:center;gap:4px;padding:2px 8px;border-radius:999px;background:rgba(235,155,60,.2);border:1px solid rgba(235,155,60,.65);color:#ffd28a;font-size:.73rem;font-weight:700}
.bp-onl-codebox{font-family:ui-monospace,SFMono-Regular,Consolas,monospace;font-size:.77rem;line-height:1.46;background:rgba(0,0,0,.44);border:1px solid rgba(223,182,107,.32);border-radius:9px;padding:10px 12px;color:#f7dc9c;white-space:pre-wrap;word-break:break-all;user-select:all;margin:0;max-height:124px;overflow-y:auto}
.bp-onl-actions-row{display:flex;flex-wrap:wrap;gap:8px;align-items:center}
.bp-onl-hint{font-size:.75rem;color:#b9aa96;line-height:1.42}
.bp-onl-details{border:1px solid rgba(223,182,107,.22);border-radius:10px;background:rgba(0,0,0,.22);overflow:hidden}
.bp-onl-details summary{list-style:none;cursor:pointer;padding:8px 12px;font-size:.77rem;font-weight:600;color:#d8c8b0;display:flex;align-items:center;gap:6px;user-select:none}
.bp-onl-details summary::-webkit-details-marker{display:none}
.bp-onl-details summary::before{content:'▸';color:#dfb66b;font-size:.78rem;transition:transform .15s ease;display:inline-block}
.bp-onl-details[open] summary::before{transform:rotate(90deg)}
.bp-onl-details summary:hover{color:#fff5e0;background:rgba(223,182,107,.08)}
.bp-onl-details-body{padding:9px 12px 11px;display:flex;flex-direction:column;gap:8px;border-top:1px solid rgba(223,182,107,.14)}
`;

  function injectCompanionStyles() {
    if (typeof document === 'undefined' || document.getElementById('bpOnlineCompanionStyles')) return;
    const st = document.createElement('style');
    st.id = 'bpOnlineCompanionStyles';
    st.textContent = COMPANION_CSS;
    document.head.appendChild(st);
  }

  function estimateNearestN0Relay(opts = null) {
    let tz = '';
    if (opts && typeof opts.timeZone === 'string') {
      tz = opts.timeZone;
    } else {
      try {
        if (typeof Intl !== 'undefined' && Intl.DateTimeFormat) {
          tz = Intl.DateTimeFormat().resolvedOptions().timeZone || '';
        }
      } catch (_) {}
    }
    const offMin = (opts && typeof opts.offsetMinutes === 'number' && Number.isFinite(opts.offsetMinutes))
      ? opts.offsetMinutes
      : new Date().getTimezoneOffset(); // JS returns +300 for UTC-5, -60 for UTC+1, -540 for UTC+9

    let id = 'use1-1';
    if (tz) {
      const tzLow = tz.toLowerCase();
      if (
        tzLow.startsWith('asia/') ||
        tzLow.startsWith('australia/') ||
        tzLow.startsWith('indian/') ||
        (tzLow.startsWith('pacific/') && !/honolulu|midway|pago_pago|samoa|easter|galapagos/.test(tzLow))
      ) {
        id = 'aps1-1';
      } else if (
        tzLow.startsWith('europe/') ||
        tzLow.startsWith('africa/') ||
        /^atlantic\/(reykjavik|canary|azores|madeira|faroe|cape_verde)/.test(tzLow) ||
        tzLow === 'utc' || tzLow === 'etc/utc' || tzLow === 'gmt' || tzLow === 'etc/gmt'
      ) {
        id = 'euc1-1';
      } else if (
        tzLow.startsWith('america/') ||
        tzLow.startsWith('us/') ||
        tzLow.startsWith('canada/') ||
        tzLow.startsWith('mexico/') ||
        tzLow === 'pacific/honolulu'
      ) {
        const isWest = /(los_angeles|vancouver|tijuana|phoenix|denver|edmonton|anchorage|honolulu|boise|juneau|dawson|whitehorse|mazatlan|hermosillo|chihuahua|pacific|mountain|alaska|yukon|sitka|nome|yakutat|metlakatla|adak|ensanada|creston|fort_nelson|inuvik|yellowknife|cambridge_bay|swift_current|regina)/.test(tzLow);
        id = (isWest || offMin >= 420) ? 'usw1-1' : 'use1-1';
      } else {
        if (offMin <= -240) id = 'aps1-1';
        else if (offMin <= 120) id = 'euc1-1';
        else if (offMin >= 420) id = 'usw1-1';
        else id = 'use1-1';
      }
    } else {
      if (offMin <= -240) id = 'aps1-1';
      else if (offMin <= 120) id = 'euc1-1';
      else if (offMin >= 420) id = 'usw1-1';
      else id = 'use1-1';
    }
    return OFFICIAL_N0_RELAYS.find((r) => r.id === id) || OFFICIAL_N0_RELAYS[0];
  }

  function safeLocalGet(key) {
    try { return typeof localStorage !== 'undefined' ? localStorage.getItem(key) : null; } catch (_) { return null; }
  }
  function safeLocalSet(key, val) {
    try { if (typeof localStorage !== 'undefined') localStorage.setItem(key, val); } catch (_) {}
  }
  function safeSessionGet(key) {
    try { return typeof sessionStorage !== 'undefined' ? sessionStorage.getItem(key) : null; } catch (_) { return null; }
  }
  function safeSessionSet(key, val) {
    try {
      if (typeof sessionStorage !== 'undefined') {
        sessionStorage.setItem(key, val);
        return true;
      }
    } catch (_) {}
    return false;
  }
  function safeSessionRemove(key) {
    try { if (typeof sessionStorage !== 'undefined') sessionStorage.removeItem(key); } catch (_) {}
  }

  function attach(hostApi) {
    if (!hostApi) throw new Error('BoardPackOnline.attach requires hostApi');
    injectCompanionStyles();

    const GAME_ID = hostApi.GAME_ID || hostApi.CFG?.game || 'othello';
    const R = hostApi.CFG?.R || GAME_HTML_MAP[GAME_ID]?.R || 8;
    const C = hostApi.CFG?.C || GAME_HTML_MAP[GAME_ID]?.C || 8;
    const SESSION_KEY = SESSION_KEY_PREFIX + GAME_ID;
    const WORKER_BOT_SESSION_KEY = SESSION_KEY_PREFIX + 'worker_bot_' + GAME_ID;
    const WORKER_BOT_SESSION_MAX_BYTES = 1536 * 1024;

    function persistWorkerBotScript(botObj) {
      if (!botObj || !(botObj.bytes instanceof Uint8Array) || botObj.bytes.length === 0) return false;
      if (botObj.bytes.length > WORKER_BOT_SESSION_MAX_BYTES) return false;
      try {
        const payload = JSON.stringify({
          name: botObj.name || 'CustomBot',
          size: botObj.size || botObj.bytes.length,
          b64: base64UrlEncodeBytes(botObj.bytes),
        });
        return safeSessionSet(WORKER_BOT_SESSION_KEY, payload);
      } catch (_) {
        return false;
      }
    }

    function restoreWorkerBotScript() {
      const raw = safeSessionGet(WORKER_BOT_SESSION_KEY);
      if (!raw) return null;
      try {
        const parsed = JSON.parse(raw);
        if (!isPlainObject(parsed) || typeof parsed.b64 !== 'string' || !parsed.b64) return null;
        const bytes = base64UrlDecodeBytes(parsed.b64);
        if (!bytes || bytes.length === 0 || bytes.length > WORKER_BOT_MAX_BYTES) return null;
        return {
          name: sanitizeDisplayName(parsed.name, 'CustomBot'),
          bytes,
          size: Number.isInteger(parsed.size) && parsed.size > 0 ? parsed.size : bytes.length,
        };
      } catch (_) {
        return null;
      }
    }

    const $ = (id) => (typeof document !== 'undefined' ? document.getElementById(id) : null);
    const dom = Object.assign({
      btnOnline: $('btnOnline'),
      clockP1: $('clockP1'),
      clockP2: $('clockP2'),
      spectatorPill: $('spectatorPill'),
      seatBadgeP1: $('seatBadgeP1'),
      seatBadgeP2: $('seatBadgeP2'),
      onlineMatchBar: $('onlineMatchBar'),
      onlineBarInfo: $('onlineBarInfo'),
      btnOnlineChat: $('btnOnlineChat'),
      onlineChatUnreadBadge: $('onlineChatUnreadBadge'),
      btnOnlineInvite: $('btnOnlineInvite'),
      btnOnlineTakeback: $('btnOnlineTakeback'),
      btnOnlineDraw: $('btnOnlineDraw'),
      btnOnlineResign: $('btnOnlineResign'),
      btnOnlineLeave: $('btnOnlineLeave'),
      onlineOfferBanner: $('onlineOfferBanner'),
      tabBtnChat: $('tabBtnChat'),
      chatUnreadBadge: $('chatUnreadBadge'),
      tabChat: $('tab-chat'),
      chatModeNote: $('chatModeNote'),
      chatChanBar: $('chatChanBar'),
      btnChatMute: $('btnChatMute'),
      chatMessages: $('chatMessages'),
      chatForm: $('chatForm'),
      chatInput: $('chatInput'),
      btnChatSend: $('btnChatSend'),
      modalMount: $('bpOnlineModalMount') || (typeof document !== 'undefined' ? document.body : null),
    }, hostApi.dom || {});

    const isMockNet = typeof location !== 'undefined' && /[?&]net=mock\b/.test(location.search || '');
    const transport = hostApi.transportOverride || (isMockNet ? new MockBroadcastTransport() : new IrohWasmTransport());
    const confirmFn = hostApi.confirmFn || ((msg) => (typeof window !== 'undefined' && typeof window.confirm === 'function' ? window.confirm(msg) : true));

    let hostEngine = null;
    let clientEngine = null;
    let localBotRunner = null;
    let bridgeRunner = null;
    let localController = 'human'; // 'human' | 'builtin_ai' | 'worker_bot' | 'bridge_bot'
    let bridgeModalRefresh = null;
    let loadedBotScript = null; // { name, bytes, size }
    let offlineBotSeat = 0;
    let activeChatChan = 'match';
    let chatMuted = false;
    let unreadCount = 0;
    let clockRafId = 0;
    let hostPersistTimer = 0;
    let activeDialog = null;
    let aiTurnLockKey = '';
    let localPendingRematch = null;  // null | { swapSides: boolean }
    let incomingRematchOffer = null; // null | { bySeat: number, swapSides: boolean, superseded?: boolean, updated?: boolean }
    let lastRematchNotice = null;    // null | { kind: 'declined' | 'cancelled', text: string }
    let opponentLeftInfo = null;     // null | { permanent: boolean, reason: string, name: string, message: string }
    let lastRelayProbe = null;       // null | { bestId: string, rtts: Object, ts: number }
    let offerBannerOpen = false;
    let localAiEngineId = typeof hostApi.getSelectedOnlineEngine === 'function'
      ? (hostApi.getSelectedOnlineEngine() || null)
      : null;

    function getBuiltinEngines() {
      const list = typeof hostApi.getBuiltinEngines === 'function' ? hostApi.getBuiltinEngines() : null;
      return Array.isArray(list) && list.length > 1 ? list : null;
    }

    function parseSeatChoice(rawVal) {
      if (typeof rawVal === 'string' && rawVal.startsWith('builtin_ai:')) {
        return { seatType: 'builtin_ai', engineId: rawVal.slice('builtin_ai:'.length) || null };
      }
      return { seatType: rawVal || 'human', engineId: null };
    }

    function encodeSeatChoice(seatType, engineId) {
      if (seatType !== 'builtin_ai') return seatType || 'human';
      const engines = getBuiltinEngines();
      if (!engines) return 'builtin_ai';
      const chosen = engines.find((e) => e.id === engineId)
        || engines.find((e) => e.id === localAiEngineId)
        || engines[0];
      return `builtin_ai:${chosen.id}`;
    }

    function appendBuiltinAiOptions(sel) {
      const engines = getBuiltinEngines();
      if (engines) {
        for (const eng of engines) {
          const o = document.createElement('option');
          o.value = `builtin_ai:${eng.id}`;
          o.textContent = `🤖 ${eng.label}`;
          sel.appendChild(o);
        }
      } else {
        const o = document.createElement('option');
        o.value = 'builtin_ai';
        o.textContent = '🤖 Built-in BoardPack AI';
        sel.appendChild(o);
      }
    }

    function appendExternalBridgeOption(sel) {
      const o = document.createElement('option');
      o.value = 'bridge_bot';
      o.textContent = '⚡ External Bridge Bot (Local / UCI / GTP / TEI / NDJSON)';
      sel.appendChild(o);
    }

    function getLocalBridgeBadge() {
      if (bridgeRunner && bridgeRunner.connected) {
        return `⚡ ${bridgeRunner.engineName || 'Bridge Bot'}`;
      }
      if (bridgeRunner && bridgeRunner.status === 'disconnected') {
        return '⚡ Bridge (Offline)';
      }
      return '⚡ Bridge Bot';
    }

    function getLocalBuiltinBotBadge() {
      const info = typeof hostApi.getDifficultyInfo === 'function'
        ? hostApi.getDifficultyInfo(localAiEngineId)
        : null;
      const engines = getBuiltinEngines();
      const eng = engines ? (engines.find((e) => e.id === localAiEngineId) || engines[0]) : null;
      const baseName = eng ? eng.label : (info?.engineLabel || 'Built-in AI');
      const diffShort = info?.currentShort ? ` · ${info.currentShort}` : '';
      return `🤖 ${baseName}${diffShort}`;
    }

    function getAutoRelayEstimate() {
      if (lastRelayProbe && (Date.now() - lastRelayProbe.ts) < 120000) {
        const best = OFFICIAL_N0_RELAYS.find((r) => r.id === lastRelayProbe.bestId);
        if (best) {
          const ms = lastRelayProbe.rtts?.[best.id];
          return { relay: best, ms: Number.isFinite(ms) ? ms : null, source: 'probe' };
        }
      }
      const cachedId = safeSessionGet(STORAGE_LAST_N0_RELAY);
      if (cachedId) {
        const found = OFFICIAL_N0_RELAYS.find((r) => r.id === cachedId);
        if (found) return { relay: found, ms: null, source: 'session' };
      }
      return { relay: estimateNearestN0Relay(), ms: null, source: 'tz' };
    }

    async function probeOfficialN0Relays(signal) {
      if (isMockNet || typeof fetch !== 'function' || safeLocalGet(STORAGE_ACK_N0_HOST) !== '1') {
        return null;
      }
      const nowMs = () => (typeof performance !== 'undefined' && typeof performance.now === 'function' ? performance.now() : Date.now());
      const probeOne = async (relay) => {
        const ac = typeof AbortController === 'function' ? new AbortController() : null;
        const onParentAbort = () => { try { ac?.abort(); } catch (_) {} };
        if (signal) {
          if (signal.aborted) return { id: relay.id, ms: Infinity };
          signal.addEventListener('abort', onParentAbort, { once: true });
        }
        const timer = setTimeout(() => { try { ac?.abort(); } catch (_) {} }, 2400);
        try {
          const pingUrl = relay.url + 'ping';
          const fetchOpts = { method: 'GET', mode: 'cors', cache: 'no-store', ...(ac ? { signal: ac.signal } : {}) };
          const t0 = nowMs();
          const r1 = await fetch(pingUrl, fetchOpts);
          const firstMs = Math.max(1, Math.round(nowMs() - t0));
          if (!r1.ok) return { id: relay.id, ms: Infinity };
          // Second ping on warmed keep-alive connection measures true HTTP RTT
          try {
            const t1 = nowMs();
            const r2 = await fetch(pingUrl, fetchOpts);
            if (r2.ok) {
              return { id: relay.id, ms: Math.max(1, Math.round(nowMs() - t1)) };
            }
          } catch (_) {}
          return { id: relay.id, ms: firstMs };
        } catch (_) {
          return { id: relay.id, ms: Infinity };
        } finally {
          clearTimeout(timer);
          if (signal) signal.removeEventListener('abort', onParentAbort);
        }
      };

      const results = await Promise.all(OFFICIAL_N0_RELAYS.map(probeOne));
      if (signal && signal.aborted) return null;
      const rtts = {};
      let bestId = null;
      let bestMs = Infinity;
      for (const res of results) {
        if (Number.isFinite(res.ms)) {
          rtts[res.id] = res.ms;
          if (res.ms < bestMs) {
            bestMs = res.ms;
            bestId = res.id;
          }
        }
      }
      if (!bestId) return null;
      lastRelayProbe = { bestId, rtts, ts: Date.now() };
      safeSessionSet(STORAGE_LAST_N0_RELAY, bestId);
      return lastRelayProbe;
    }

    function createAiDifficultyPicker(getSeatChoiceFn) {
      const wrap = document.createElement('div');
      wrap.className = 'bp-onl-row';
      wrap.style.display = 'none';

      const head = document.createElement('div');
      head.style.cssText = 'display:flex;align-items:center;justify-content:space-between;gap:8px;flex-wrap:wrap;';
      const lbl = document.createElement('label');
      lbl.className = 'bp-onl-lbl';
      lbl.textContent = 'Bot Difficulty';
      const meta = document.createElement('span');
      meta.className = 'bp-onl-diff-meta';
      head.appendChild(lbl);
      head.appendChild(meta);

      const grid = document.createElement('div');
      grid.className = 'bp-onl-diff-grid';
      wrap.appendChild(head);
      wrap.appendChild(grid);

      const refresh = () => {
        if (typeof hostApi.getDifficultyInfo !== 'function') {
          wrap.style.display = 'none';
          return;
        }
        const choice = getSeatChoiceFn();
        if (!choice || choice.seatType !== 'builtin_ai') {
          wrap.style.display = 'none';
          return;
        }
        const targetEngineId = choice.engineId || localAiEngineId;
        const info = hostApi.getDifficultyInfo(targetEngineId);
        if (!info || !Array.isArray(info.presets) || info.presets.length === 0) {
          wrap.style.display = 'none';
          return;
        }
        wrap.style.display = 'flex';
        lbl.textContent = info.engineLabel ? `${info.engineLabel} Difficulty` : 'Bot Difficulty';
        meta.textContent = `${info.currentLabel} · ~${info.currentElo} Elo · ${info.simsText}`;
        grid.innerHTML = '';
        for (const pr of info.presets) {
          const btn = document.createElement('button');
          btn.type = 'button';
          btn.className = 'bp-onl-diff-btn' + (info.currentPresetId === pr.id ? ' active' : '');
          btn.dataset.presetId = pr.id;
          btn.title = pr.desc || `${pr.name} (${pr.shortText}, ~${pr.elo} Elo)`;
          const nm = document.createElement('span');
          nm.className = 'bp-onl-diff-name';
          nm.textContent = pr.name;
          const lv = document.createElement('span');
          lv.className = 'bp-onl-diff-lv';
          lv.textContent = pr.shortText || `~${pr.elo}`;
          btn.appendChild(nm);
          btn.appendChild(lv);
          btn.addEventListener('click', () => {
            if (choice.engineId) localAiEngineId = choice.engineId;
            hostApi.setDifficultyPreset?.(targetEngineId, pr.id);
            refresh();
          });
          grid.appendChild(btn);
        }
      };

      refresh();
      return { el: wrap, refresh };
    }

    let btnOnlineStart = $('btnOnlineStart');
    let btnOnlineBridge = $('btnOnlineBridge');
    let onlineRematchCombo = $('onlineRematchCombo');
    let btnOnlineRematch = $('btnOnlineRematch');
    let btnOnlineRematchSwap = $('btnOnlineRematchSwap');
    if (dom.onlineMatchBar && typeof document !== 'undefined') {
      const actionsWrap = dom.onlineMatchBar.querySelector?.('.online-bar-actions');
      if (actionsWrap) {
        if (!btnOnlineStart) {
          btnOnlineStart = document.createElement('button');
          btnOnlineStart.type = 'button';
          btnOnlineStart.id = 'btnOnlineStart';
          btnOnlineStart.className = 'btn compact primary';
          btnOnlineStart.title = 'Start the match once spectators have joined';
          btnOnlineStart.textContent = '▶ Start Match';
          btnOnlineStart.style.display = 'none';
          actionsWrap.insertBefore(btnOnlineStart, dom.btnOnlineChat || actionsWrap.firstChild || null);
        }
        if (!btnOnlineBridge) {
          btnOnlineBridge = document.createElement('button');
          btnOnlineBridge.type = 'button';
          btnOnlineBridge.id = 'btnOnlineBridge';
          btnOnlineBridge.className = 'btn compact';
          btnOnlineBridge.title = 'Open External Bridge Bot pairing and status';
          btnOnlineBridge.textContent = '⚡ Bridge';
          btnOnlineBridge.style.display = 'none';
          actionsWrap.insertBefore(btnOnlineBridge, dom.btnOnlineChat || actionsWrap.firstChild || null);
        }
        if (!onlineRematchCombo) {
          onlineRematchCombo = document.createElement('div');
          onlineRematchCombo.id = 'onlineRematchCombo';
          onlineRematchCombo.className = 'rematch-combo compact is-split';
          onlineRematchCombo.style.display = 'none';

          btnOnlineRematch = document.createElement('button');
          btnOnlineRematch.type = 'button';
          btnOnlineRematch.id = 'btnOnlineRematch';
          btnOnlineRematch.className = 'btn compact primary';
          btnOnlineRematch.title = 'Offer rematch with the same sides';
          btnOnlineRematch.textContent = 'Rematch';

          btnOnlineRematchSwap = document.createElement('button');
          btnOnlineRematchSwap.type = 'button';
          btnOnlineRematchSwap.id = 'btnOnlineRematchSwap';
          btnOnlineRematchSwap.className = 'btn compact primary rematch-swap-btn';
          btnOnlineRematchSwap.title = 'Offer rematch and swap sides';
          btnOnlineRematchSwap.textContent = '⇄ Swap';

          onlineRematchCombo.appendChild(btnOnlineRematch);
          onlineRematchCombo.appendChild(btnOnlineRematchSwap);
          actionsWrap.insertBefore(onlineRematchCombo, dom.btnOnlineLeave || null);
        }
      }
    }

    const boardDriver = {
      getState: () => hostApi.getGameState(),
      getStateHash: () => hostApi.getStateHash(),
      getMoveHistory: () => hostApi.getMoveHistory(),
      formatMove: (mv) => hostApi.formatMove(mv),
      applyGoRules: (r) => hostApi.setGoRules?.(r),
      applyMove: (mv, meta) => hostApi.applyRemoteMove(mv, meta),
      applyTakeback: (targetPly) => hostApi.applyTakeback(targetPly),
      applySnapshot: (snap) => hostApi.applyOnlineSnapshot(snap),
      resetForRematch: () => hostApi.applyRematchStart(null),
    };

    function getActiveClockObj() {
      if (hostEngine) return hostEngine.clocks;
      if (clientEngine) return clientEngine.clocks;
      return null;
    }

    function getMyRole() {
      if (hostEngine) return 'player';
      if (clientEngine) return clientEngine.role;
      return 'offline';
    }

    function getMySeat() {
      if (hostEngine) return hostEngine.hostSeat;
      if (clientEngine) return clientEngine.assignedSeat;
      return 0;
    }

    function getMySeatType() {
      if (hostEngine) return hostEngine.hostSeatType;
      if (clientEngine) return clientEngine.seatType;
      return 'human';
    }

    function getMyLocalController() {
      if (!isSessionActive() || getMyRole() !== 'player') return 'human';
      return localController;
    }

    function isSessionActive() {
      return Boolean(hostEngine || clientEngine);
    }

    function isSessionEnded() {
      if (hostEngine) return hostEngine.matchEnded;
      if (clientEngine) return clientEngine.matchEnded;
      return false;
    }

    function isMatchAwaitingStart() {
      if (hostEngine) {
        return Boolean(hostEngine.guestProfile && !hostEngine.matchEnded && !hostEngine.matchStarted);
      }
      if (clientEngine) {
        return Boolean(!clientEngine.matchEnded && clientEngine.matchStarted === false);
      }
      return false;
    }

    function startMatchNow() {
      if (!hostEngine || !isMatchAwaitingStart()) return false;
      if (localController === 'bridge_bot' && (!bridgeRunner || !bridgeRunner.connected)) {
        hostApi.setStatus('Connect your External Bridge Bot before starting the match.', false);
        openBridgePairingModal();
        return false;
      }
      const res = hostEngine.startMatchFromHost();
      return Boolean(res && res.ok);
    }

    function getOpponentDisplayName() {
      if (hostEngine) return hostEngine.guestProfile?.name || 'Opponent';
      if (clientEngine) {
        const oppSeat = clientEngine.assignedSeat ? (3 - clientEngine.assignedSeat) : 0;
        return clientEngine.seats?.[oppSeat]?.name || clientEngine.ticket?.hostName || 'Opponent';
      }
      return 'Opponent';
    }

    function buildRematchUiState() {
      if (!isSessionActive() || !isSessionEnded() || getMyRole() !== 'player') return null;
      const oppName = getOpponentDisplayName();
      if (opponentLeftInfo) {
        return {
          state: opponentLeftInfo.permanent ? 'opponent_left' : 'opponent_disconnected',
          swapSides: false,
          superseded: false,
          updated: false,
          opponentName: opponentLeftInfo.name || oppName,
          message: opponentLeftInfo.message || (
            opponentLeftInfo.permanent
              ? `${oppName} left the room — rematch unavailable.`
              : `${oppName} disconnected — waiting for reconnect…`
          ),
        };
      }
      if (incomingRematchOffer) {
        return {
          state: 'incoming',
          swapSides: Boolean(incomingRematchOffer.swapSides),
          superseded: Boolean(incomingRematchOffer.superseded),
          updated: Boolean(incomingRematchOffer.updated),
          opponentName: oppName,
        };
      }
      if (localPendingRematch) {
        return {
          state: 'outgoing',
          swapSides: Boolean(localPendingRematch.swapSides),
          superseded: false,
          updated: false,
          opponentName: oppName,
        };
      }
      if (lastRematchNotice) {
        return {
          state: lastRematchNotice.kind,
          swapSides: false,
          superseded: false,
          updated: false,
          opponentName: oppName,
          message: lastRematchNotice.text,
        };
      }
      return {
        state: 'idle',
        swapSides: false,
        superseded: false,
        updated: false,
        opponentName: oppName,
      };
    }

    function buildShellSeats(seatsDesc, mySeat, myRole, mySeatType) {
      const myCtrl = getMyLocalController();
      const mk = (sNum) => {
        const d = seatsDesc?.[sNum];
        const isMine = myRole === 'player' && mySeat === sNum;
        const kind = isMine ? mapSeatKind(myCtrl === 'bridge_bot' ? 'bridge_bot' : mySeatType) : 'remote';
        let localBotBadge = '';
        if (isMine && kind === 'builtin_ai') localBotBadge = getLocalBuiltinBotBadge();
        else if (isMine && kind === 'bridge_bot') localBotBadge = getLocalBridgeBadge();
        const isLeft = Boolean(!isMine && d && d.left);
        const isOffline = Boolean(!isMine && d && d.connected === false && d.name && d.name !== 'Waiting for opponent…');
        let badge = localBotBadge || d?.badge || '';
        if (isLeft) badge = badge ? `${badge} · Left` : 'Left';
        else if (isOffline) badge = badge ? `${badge} · Offline` : 'Offline';
        return {
          kind,
          isLocal: isMine,
          isAi: kind === 'builtin_ai' || kind === 'worker_bot' || kind === 'bridge_bot',
          label: d?.name || (isMine ? 'You' : `Seat ${sNum}`),
          badge,
          connected: d ? d.connected !== false : true,
          left: isLeft,
        };
      };
      return { 1: mk(1), 2: mk(2) };
    }

    function syncShellOnlineState(extra = {}) {
      if (!hostEngine && !clientEngine) {
        hostApi.applyOnlineState({
          active: false,
          matchEnded: false,
          role: 'offline',
          mySeat: 0,
          localSeat: 0,
          policy: 'fair',
          goRules: null,
          spectatorCount: 0,
          rematch: null,
          ...extra,
        });
        updateCompanionDom();
        return;
      }

      const isHost = Boolean(hostEngine);
      const role = getMyRole();
      const mySeat = getMySeat();
      const mySeatType = getMySeatType();
      const seatsDesc = isHost ? hostEngine.buildSeatsDescriptor() : clientEngine.seats;
      const policy = isHost ? hostEngine.policy : clientEngine.policy;
      const matchEnded = isSessionEnded();
      const awaitingStart = isMatchAwaitingStart();
      const specCount = isHost ? hostEngine.spectators.size : clientEngine.spectatorCount;
      const canAct = role === 'player' && !matchEnded && !opponentLeftInfo?.permanent &&
        (!awaitingStart || (isHost && mySeatType === 'human')) && (
        isHost ? Boolean(hostEngine.guestProfile) : Boolean(clientEngine.conn && !clientEngine.superseded && !clientEngine.roomClosedByHost)
      );
      const clkObj = getActiveClockObj();
      const regionLabel = isHost
        ? (hostEngine.relayInfo?.isOfficialN0 ? `n0 ${hostEngine.relayInfo.regionInfo?.label || 'Official'}` : `Custom · ${hostEngine.relayInfo?.hostname || 'relay'}`)
        : (clientEngine.ticket.isOfficialN0 ? `n0 ${clientEngine.ticket.regionInfo?.label || 'Official'}` : `Custom · ${clientEngine.ticket.relayHost}`);

      hostApi.applyOnlineState({
        active: true,
        isHost,
        role,
        mySeat,
        localSeat: mySeat,
        canAct,
        roomId: isHost ? hostEngine.roomId : clientEngine.roomId,
        matchId: isHost ? hostEngine.matchId : clientEngine.matchId,
        stateEpoch: isHost ? hostEngine.stateEpoch : clientEngine.stateEpoch,
        timed: Boolean(clkObj && clkObj.isTimed()),
        clocks: clkObj ? clkObj.snapshot() : null,
        policy,
        goRules: isHost ? hostEngine.goRules : clientEngine.goRules,
        matchEnded,
        allowSpectators: isHost ? hostEngine.allowSpectators : clientEngine.allowSpectators,
        allowAiSeats: isHost ? hostEngine.allowAiSeats : clientEngine.allowAiSeats,
        spectatorCount: specCount,
        relayRegion: regionLabel,
        seats: buildShellSeats(seatsDesc, mySeat, role, mySeatType),
        rematch: buildRematchUiState(),
        ...extra,
      });

      updateCompanionDom();
      ensureClockTicker();
      maybeDriveLocalAiOrBotTurn();
    }

    function updateCompanionDom() {
      const active = isSessionActive();
      const ended = isSessionEnded();
      const role = getMyRole();
      const mySeat = getMySeat();
      const isHost = Boolean(hostEngine);
      const barMain = dom.onlineMatchBar?.querySelector?.('.online-bar-main');

      if (dom.onlineMatchBar) {
        if (active) {
          if (barMain) barMain.style.display = '';
          dom.onlineMatchBar.style.display = 'flex';
        } else if (offerBannerOpen) {
          if (barMain) barMain.style.display = 'none';
          dom.onlineMatchBar.style.display = 'flex';
        } else {
          if (barMain) barMain.style.display = '';
          dom.onlineMatchBar.style.display = 'none';
        }
      }
      if (dom.tabBtnChat) dom.tabBtnChat.style.display = active ? 'inline-flex' : 'none';
      if (dom.spectatorPill) {
        const allowSpec = isHost ? hostEngine.allowSpectators : clientEngine?.allowSpectators;
        const cnt = isHost ? hostEngine.spectators.size : (clientEngine?.spectatorCount || 0);
        const cap = isHost ? hostEngine.maxSpectators : (clientEngine?.maxSpectators || MAX_SPECTATORS);
        dom.spectatorPill.style.display = (active && (allowSpec || cnt > 0)) ? 'inline-flex' : 'none';
        dom.spectatorPill.textContent = `👁 ${cnt}`;
        dom.spectatorPill.title = allowSpec
          ? `${cnt}/${cap} spectator${cnt === 1 ? '' : 's'} watching`
          : `${cnt} spectator${cnt === 1 ? '' : 's'} watching`;
      }

      const seatsDesc = isHost ? hostEngine.buildSeatsDescriptor() : clientEngine?.seats;
      const mySeatType = getMySeatType();
      const myCtrl = getMyLocalController();
      const seatBadgeInfoFor = (sNum) => {
        if (!active) return { text: offlineBotSeat === sNum ? '⚙ Worker Bot' : '', offline: false };
        const d = seatsDesc?.[sNum];
        const isMine = role === 'player' && mySeat === sNum;
        let text = '';
        let bridgeOffline = false;
        if (isMine && mySeatType === 'builtin_ai') {
          text = getLocalBuiltinBotBadge();
        } else if (isMine && myCtrl === 'bridge_bot') {
          text = getLocalBridgeBadge();
          bridgeOffline = !Boolean(bridgeRunner && bridgeRunner.connected);
        }
        if (!text) text = d?.badge || '';
        const isLeft = Boolean(!isMine && d && d.left);
        const isOffline = Boolean(!isMine && d && d.connected === false && d.name && d.name !== 'Waiting for opponent…');
        if (isLeft) text = text ? `${text} · Left` : 'Left';
        else if (isOffline) text = text ? `${text} · Offline` : 'Offline';
        return { text, offline: isLeft || isOffline || bridgeOffline };
      };
      if (dom.seatBadgeP1) {
        const b1 = seatBadgeInfoFor(1);
        dom.seatBadgeP1.textContent = b1.text;
        dom.seatBadgeP1.title = b1.text;
        dom.seatBadgeP1.style.display = b1.text ? 'inline-block' : 'none';
        dom.seatBadgeP1.classList.toggle('offline', b1.offline);
      }
      if (dom.seatBadgeP2) {
        const b2 = seatBadgeInfoFor(2);
        dom.seatBadgeP2.textContent = b2.text;
        dom.seatBadgeP2.title = b2.text;
        dom.seatBadgeP2.style.display = b2.text ? 'inline-block' : 'none';
        dom.seatBadgeP2.classList.toggle('offline', b2.offline);
      }

      if (!active) {
        if (dom.clockP1) dom.clockP1.style.display = 'none';
        if (dom.clockP2) dom.clockP2.style.display = 'none';
        if (btnOnlineStart) btnOnlineStart.style.display = 'none';
        if (btnOnlineBridge) btnOnlineBridge.style.display = 'none';
        if (onlineRematchCombo) onlineRematchCombo.style.display = 'none';
        if (!offerBannerOpen && dom.onlineOfferBanner) dom.onlineOfferBanner.style.display = 'none';
        return;
      }

      const policy = isHost ? hostEngine.policy : clientEngine.policy;
      const regionLbl = isHost
        ? (hostEngine.relayInfo?.isOfficialN0 ? `n0 ${hostEngine.relayInfo.regionInfo?.region || 'Official'}` : `Custom (${hostEngine.relayInfo?.hostname})`)
        : (clientEngine.ticket.isOfficialN0 ? `n0 ${clientEngine.ticket.regionInfo?.region || 'Official'}` : `Custom (${clientEngine.ticket.relayHost})`);

      if (dom.onlineBarInfo) {
        const roleTag = role === 'spectator' ? 'Spectating' : (isHost ? `Host (P${mySeat})` : `Guest (P${mySeat})`);
        const polTag = policy === 'fair' ? 'Fair Play' : 'Open';
        const curGoRules = isHost ? hostEngine.goRules : clientEngine.goRules;
        const rulesPart = curGoRules ? ` · ${formatGoRulesLabel(curGoRules, true)}` : '';
        dom.onlineBarInfo.textContent = `${roleTag} · ${polTag}${rulesPart} · ${regionLbl}`;
      }

      const awaitingStart = isMatchAwaitingStart();
      const canControl = role === 'player' && !ended && !awaitingStart && !opponentLeftInfo?.permanent && (isHost ? Boolean(hostEngine.guestProfile) : Boolean(clientEngine && !clientEngine.roomClosedByHost));
      const hist = hostApi.getMoveHistory();
      const canTakeback = canControl && computeTakebackTargetPly(hist, mySeat) >= 0;

      if (btnOnlineStart) {
        const showStart = isHost && awaitingStart && !opponentLeftInfo?.permanent;
        btnOnlineStart.style.display = showStart ? 'inline-flex' : 'none';
      }
      if (btnOnlineBridge) {
        const showBridge = role === 'player' && myCtrl === 'bridge_bot';
        btnOnlineBridge.style.display = showBridge ? 'inline-flex' : 'none';
        if (showBridge) {
          const isReady = Boolean(bridgeRunner && bridgeRunner.connected);
          btnOnlineBridge.textContent = isReady
            ? `⚡ ${bridgeRunner.engineName || 'Bridge'} ✓`
            : '⚡ Bridge';
          btnOnlineBridge.title = isReady
            ? `External Bridge Ready: ${bridgeRunner.engineName} (${bridgeRunner.protocol || bridgeRunner.mode})`
            : 'Open External Bridge pairing dialog to connect your local bot';
        }
      }

      if (onlineRematchCombo && btnOnlineRematch) {
        const showRematchBar = ended && role === 'player' && !opponentLeftInfo?.permanent;
        onlineRematchCombo.style.display = showRematchBar ? 'inline-flex' : 'none';
        if (showRematchBar) {
          btnOnlineRematch.disabled = false;
          if (opponentLeftInfo && !opponentLeftInfo.permanent) {
            onlineRematchCombo.classList.remove('is-split');
            btnOnlineRematch.className = 'btn compact';
            btnOnlineRematch.disabled = true;
            btnOnlineRematch.textContent = 'Opponent Offline…';
            btnOnlineRematch.title = 'Rematch is unavailable while opponent is disconnected';
            if (btnOnlineRematchSwap) btnOnlineRematchSwap.style.display = 'none';
          } else if (incomingRematchOffer) {
            const swTxt = incomingRematchOffer.swapSides ? 'Swap Sides' : 'Same Sides';
            onlineRematchCombo.classList.remove('is-split');
            btnOnlineRematch.className = 'btn compact primary';
            btnOnlineRematch.textContent = `Accept (${swTxt})`;
            btnOnlineRematch.title = `Accept ${getOpponentDisplayName()}'s rematch offer (${swTxt})`;
            if (btnOnlineRematchSwap) btnOnlineRematchSwap.style.display = 'none';
          } else if (localPendingRematch) {
            const swTxt = localPendingRematch.swapSides ? 'Swap Sides' : 'Same Sides';
            onlineRematchCombo.classList.remove('is-split');
            btnOnlineRematch.className = 'btn compact';
            btnOnlineRematch.textContent = 'Cancel Rematch';
            btnOnlineRematch.title = `Withdraw your pending rematch request (${swTxt})`;
            if (btnOnlineRematchSwap) btnOnlineRematchSwap.style.display = 'none';
          } else {
            onlineRematchCombo.classList.add('is-split');
            btnOnlineRematch.className = 'btn compact primary';
            btnOnlineRematch.textContent = 'Rematch';
            btnOnlineRematch.title = 'Offer rematch with the same sides';
            if (btnOnlineRematchSwap) {
              btnOnlineRematchSwap.style.display = 'inline-flex';
              btnOnlineRematchSwap.className = 'btn compact primary rematch-swap-btn';
              btnOnlineRematchSwap.textContent = '⇄ Swap';
              btnOnlineRematchSwap.title = 'Offer rematch and swap sides';
            }
          }
        }
      }
      if (dom.btnOnlineInvite) dom.btnOnlineInvite.style.display = isHost ? 'inline-flex' : 'none';
      if (dom.btnOnlineTakeback) {
        dom.btnOnlineTakeback.style.display = role === 'player' ? 'inline-flex' : 'none';
        dom.btnOnlineTakeback.disabled = !canTakeback;
      }
      if (dom.btnOnlineDraw) {
        dom.btnOnlineDraw.style.display = role === 'player' ? 'inline-flex' : 'none';
        dom.btnOnlineDraw.disabled = !canControl;
      }
      if (dom.btnOnlineResign) {
        dom.btnOnlineResign.style.display = role === 'player' ? 'inline-flex' : 'none';
        dom.btnOnlineResign.disabled = !canControl;
      }
      renderClockBadges();
      renderChatChannelBar();
    }

    function renderClockBadges() {
      const clk = getActiveClockObj();
      if (!clk || !clk.isTimed()) {
        if (dom.clockP1) dom.clockP1.style.display = 'none';
        if (dom.clockP2) dom.clockP2.style.display = 'none';
        return;
      }
      const p1 = clk.getLiveRemainingMs(1);
      const p2 = clk.getLiveRemainingMs(2);
      if (dom.clockP1) {
        dom.clockP1.style.display = 'inline-flex';
        dom.clockP1.textContent = formatClockMs(p1);
        dom.clockP1.classList.toggle('low-time', p1 < 20000);
        dom.clockP1.classList.toggle('active-clock', clk.running && !clk.ended && clk.activeSeat === 1);
      }
      if (dom.clockP2) {
        dom.clockP2.style.display = 'inline-flex';
        dom.clockP2.textContent = formatClockMs(p2);
        dom.clockP2.classList.toggle('low-time', p2 < 20000);
        dom.clockP2.classList.toggle('active-clock', clk.running && !clk.ended && clk.activeSeat === 2);
      }
      if (hostEngine) hostEngine.checkAuthoritativeClockNow();
    }

    function ensureClockTicker() {
      if (clockRafId || typeof requestAnimationFrame !== 'function') return;
      const step = () => {
        clockRafId = 0;
        const clk = getActiveClockObj();
        if (!clk || !clk.isTimed() || !isSessionActive()) return;
        renderClockBadges();
        if (!isSessionEnded()) {
          clockRafId = requestAnimationFrame(step);
        }
      };
      clockRafId = requestAnimationFrame(step);
    }

    // -------------------------------------------------------------------------
    // Offer Banner UI (Draw / Takeback / Rematch / Superseded Tab / Reload Resume)
    // -------------------------------------------------------------------------
    function showOfferBanner(text, onAccept, onDecline, acceptLabel = 'Accept', declineLabel = 'Decline') {
      if (!dom.onlineOfferBanner) return;
      offerBannerOpen = true;
      if (dom.onlineMatchBar) {
        const barMain = dom.onlineMatchBar.querySelector?.('.online-bar-main');
        if (!isSessionActive() && barMain) barMain.style.display = 'none';
        dom.onlineMatchBar.style.display = 'flex';
      }
      dom.onlineOfferBanner.innerHTML = '';
      dom.onlineOfferBanner.style.display = 'flex';
      const span = document.createElement('span');
      span.className = 'online-offer-text';
      span.textContent = text;
      const btns = document.createElement('div');
      btns.className = 'online-offer-actions';
      btns.style.cssText = 'display:flex;gap:6px;margin-left:auto;';
      if (onAccept) {
        const bAcc = document.createElement('button');
        bAcc.type = 'button';
        bAcc.className = 'btn compact primary';
        bAcc.dataset.offerAction = 'accept';
        bAcc.textContent = acceptLabel;
        bAcc.addEventListener('click', () => {
          hideOfferBanner();
          onAccept();
        });
        btns.appendChild(bAcc);
      }
      if (onDecline) {
        const bDec = document.createElement('button');
        bDec.type = 'button';
        bDec.className = 'btn compact';
        bDec.dataset.offerAction = 'decline';
        bDec.textContent = declineLabel;
        bDec.addEventListener('click', () => {
          hideOfferBanner();
          onDecline();
        });
        btns.appendChild(bDec);
      }
      dom.onlineOfferBanner.appendChild(span);
      dom.onlineOfferBanner.appendChild(btns);
    }

    function hideOfferBanner() {
      offerBannerOpen = false;
      if (!dom.onlineOfferBanner) return;
      dom.onlineOfferBanner.style.display = 'none';
      dom.onlineOfferBanner.innerHTML = '';
      if (!isSessionActive() && dom.onlineMatchBar) {
        const barMain = dom.onlineMatchBar.querySelector?.('.online-bar-main');
        if (barMain) barMain.style.display = '';
        dom.onlineMatchBar.style.display = 'none';
      }
    }

    // -------------------------------------------------------------------------
    // Unified Plain-Text Chat UI (With Strict Wire-Level Fair Play Isolation)
    // -------------------------------------------------------------------------
    function isBothSeatsBotsActive() {
      if (hostEngine) return hostEngine.bothSeatsAreBots();
      if (clientEngine) return clientEngine.bothSeatsAreBots();
      return false;
    }

    function getVisibleChatArrays() {
      const bothBots = isBothSeatsBotsActive();
      if (hostEngine) {
        return hostEngine.chat.buildSnapshotForRole('player', hostEngine.matchEnded, bothBots);
      }
      if (clientEngine) {
        const canSeeAllSpec = clientEngine.policy === 'open' || clientEngine.matchEnded || clientEngine.role === 'spectator' || bothBots;
        return {
          matchChat: clientEngine.matchChat,
          spectatorChat: canSeeAllSpec
            ? clientEngine.spectatorChat
            : clientEngine.spectatorChat.filter((e) => e && e.revealed === true),
        };
      }
      return { matchChat: [], spectatorChat: [] };
    }

    function getUnifiedChatList() {
      const { matchChat, spectatorChat } = getVisibleChatArrays();
      const merged = [];
      const seenIds = new Set();
      for (const arr of [matchChat, spectatorChat]) {
        if (!Array.isArray(arr)) continue;
        for (const item of arr) {
          if (!item) continue;
          if (Number.isInteger(item.id)) {
            if (seenIds.has(item.id)) continue;
            seenIds.add(item.id);
          }
          merged.push(item);
        }
      }
      merged.sort((a, b) => {
        const da = Number.isInteger(a.id) ? a.id : 0;
        const db = Number.isInteger(b.id) ? b.id : 0;
        if (da !== db) return da - db;
        return (a.ts || 0) - (b.ts || 0);
      });
      return merged;
    }

    function syncUnreadBadges() {
      const txt = unreadCount > 0 ? String(unreadCount) : '';
      const disp = unreadCount > 0 ? 'inline-flex' : 'none';
      if (dom.chatUnreadBadge) {
        dom.chatUnreadBadge.textContent = txt;
        dom.chatUnreadBadge.style.display = disp;
      }
      if (dom.onlineChatUnreadBadge) {
        dom.onlineChatUnreadBadge.textContent = txt;
        dom.onlineChatUnreadBadge.style.display = disp;
      }
    }

    function renderChatChannelBar() {
      if (!isSessionActive()) return;
      const policy = hostEngine ? hostEngine.policy : clientEngine.policy;
      const role = getMyRole();
      const ended = isSessionEnded();
      const bothBots = isBothSeatsBotsActive();
      const roomClosed = Boolean(clientEngine && clientEngine.roomClosedByHost);

      // Unified single-stream chat: keep legacy channel switcher hidden
      if (dom.chatChanBar) {
        dom.chatChanBar.style.display = 'none';
      }
      activeChatChan = (policy === 'fair' && role === 'spectator' && !ended && !bothBots) ? 'spectator' : 'match';

      if (dom.chatModeNote) {
        let noteText = '💬 Unified room chat · E2E encrypted';
        let isSpecTone = false;
        if (roomClosed) {
          noteText = 'Room closed — host left';
        } else if (policy === 'open') {
          noteText = '💬 Unified room chat · visible live to everyone';
        } else if (ended) {
          noteText = '🔓 Match over · spectator messages revealed';
          isSpecTone = true;
        } else if (bothBots) {
          noteText = '🤖 Bot vs Bot · spectator chat visible live to everyone';
          isSpecTone = true;
        } else if (role === 'spectator') {
          noteText = '👁 Spectator chat · hidden from players until game over';
          isSpecTone = true;
        } else {
          noteText = '⚖ Fair Play · spectator chat reveals at game over';
        }
        dom.chatModeNote.textContent = noteText;
        dom.chatModeNote.classList.toggle('fair-spec', isSpecTone);
      }

      if (dom.chatInput) {
        dom.chatInput.disabled = roomClosed;
        if (roomClosed) {
          dom.chatInput.placeholder = 'Room closed — host left';
        } else if (policy === 'open') {
          dom.chatInput.placeholder = 'Message room…';
        } else if (bothBots && !ended) {
          dom.chatInput.placeholder = 'Message players & spectators (live)…';
        } else if (role === 'spectator' && !ended) {
          dom.chatInput.placeholder = 'Chat with spectators (revealed to players after match)…';
        } else if (ended) {
          dom.chatInput.placeholder = 'Message players & spectators…';
        } else {
          dom.chatInput.placeholder = 'Message opponent…';
        }
      }
      if (dom.btnChatSend) {
        dom.btnChatSend.disabled = roomClosed;
      }
    }

    function renderChatMessages() {
      if (!dom.chatMessages) return;
      dom.chatMessages.innerHTML = '';
      if (chatMuted) {
        const m = document.createElement('div');
        m.style.cssText = 'color:var(--cream-faint,#9e8f7c);font-style:italic;font-size:.78rem;padding:8px;';
        m.textContent = 'Chat is muted locally. Click Unmute to view messages.';
        dom.chatMessages.appendChild(m);
        return;
      }
      const list = getUnifiedChatList();
      if (!list || list.length === 0) {
        const empty = document.createElement('div');
        empty.style.cssText = 'color:var(--cream-faint,#9e8f7c);font-style:italic;font-size:.78rem;padding:8px;';
        const policy = hostEngine ? hostEngine.policy : clientEngine?.policy;
        const role = getMyRole();
        const ended = isSessionEnded();
        const bothBots = isBothSeatsBotsActive();
        if (policy === 'fair' && !ended && bothBots) {
          empty.textContent = 'No messages yet. Spectator chat is visible live for Bot vs Bot matches!';
        } else if (policy === 'fair' && !ended && role === 'spectator') {
          empty.textContent = 'No messages yet. Your spectator messages stay hidden from players until the match ends.';
        } else if (policy === 'fair' && !ended) {
          empty.textContent = 'No messages yet. Spectator messages will appear here once the match ends.';
        } else {
          empty.textContent = 'No messages yet. Say hello!';
        }
        dom.chatMessages.appendChild(empty);
        return;
      }
      const frag = document.createDocumentFragment();
      for (const item of list) {
        const isSpecMsg = item.role === 'spectator' || item.channel === 'spectator';
        const row = document.createElement('div');
        row.className = 'bp-chat-row' + (isSpecMsg ? ' is-spectator' : '');
        row.style.cssText = 'padding:4px 6px;font-size:.8rem;line-height:1.38;word-break:break-word;';
        if (isSpecMsg) {
          const tag = document.createElement('span');
          tag.className = 'bp-chat-spec-tag';
          tag.textContent = 'Spectator';
          row.appendChild(tag);
        }
        const who = document.createElement('strong');
        who.style.color = item.seat === 1 ? '#f2cf88' : (item.seat === 2 ? '#9ed4ff' : '#9bf0c2');
        who.textContent = `${item.from}: `;
        const body = document.createElement('span');
        // Strict textContent rendering — zero HTML injection possible
        body.textContent = item.text;
        row.appendChild(who);
        row.appendChild(body);
        frag.appendChild(row);
      }
      dom.chatMessages.appendChild(frag);
      dom.chatMessages.scrollTop = dom.chatMessages.scrollHeight;
    }

    function bumpChatUnread(delta = 1) {
      if (chatMuted || delta <= 0) return;
      const chatPaneActive = dom.tabChat && dom.tabChat.classList.contains('active');
      if (chatPaneActive) {
        unreadCount = 0;
      } else {
        unreadCount += delta;
      }
      syncUnreadBadges();
    }

    // -------------------------------------------------------------------------
    // Local Built-In AI, Sandboxed Worker Bot & External Bridge Bot Turn Driver
    // -------------------------------------------------------------------------
    function sendBridgeInit() {
      if (!bridgeRunner || localController !== 'bridge_bot' || !isSessionActive()) return;
      const matchId = hostEngine ? hostEngine.matchId : clientEngine.matchId;
      const goRules = hostEngine ? hostEngine.goRules : clientEngine.goRules;
      bridgeRunner.sendInit({
        matchId,
        side: getMySeat(),
        goRules,
        moveHistory: hostApi.getMoveHistory().map((h) => ({ moveId: h.moveId, side: h.side, notation: h.notation })),
        stateHash: hostApi.getStateHash(),
      });
    }

    function sendBridgeSync(reason = 'sync') {
      if (!bridgeRunner || localController !== 'bridge_bot' || !isSessionActive()) return;
      const matchId = hostEngine ? hostEngine.matchId : clientEngine.matchId;
      const stateEpoch = hostEngine ? hostEngine.stateEpoch : clientEngine.stateEpoch;
      const hist = hostApi.getMoveHistory().map((h) => ({ moveId: h.moveId, side: h.side, notation: h.notation }));
      const st = hostApi.getGameState();
      bridgeRunner.sendSync({
        matchId,
        stateEpoch,
        ply: hist.length,
        turn: st?.turn || 1,
        moveHistory: hist,
        stateHash: hostApi.getStateHash(),
        reason,
      });
    }

    async function maybeDriveLocalAiOrBotTurn() {
      if (!isSessionActive() || isSessionEnded() || isMatchAwaitingStart()) return;
      const role = getMyRole();
      if (role !== 'player') return;
      const mySeat = getMySeat();
      const myCtrl = getMyLocalController();
      if (myCtrl !== 'builtin_ai' && myCtrl !== 'worker_bot' && myCtrl !== 'bridge_bot') return;
      if (myCtrl === 'worker_bot' && !localBotRunner) return;
      if (myCtrl === 'bridge_bot' && !bridgeRunner) return;
      if (hostEngine && !hostEngine.guestProfile) return; // Wait until opponent joins!

      const st = hostApi.getGameState();
      if (!st || st.terminal || st.autoPass || st.turn !== mySeat) return;

      const engineRef = hostEngine || clientEngine;
      const matchId = hostEngine ? hostEngine.matchId : clientEngine.matchId;
      const epoch = hostEngine ? hostEngine.stateEpoch : clientEngine.stateEpoch;
      const ply = hostApi.getMoveHistory().length;
      const stateHash = hostApi.getStateHash();
      const turn = st.turn;
      const lockKey = `${matchId}:${epoch}:${ply}:${stateHash}:${turn}`;
      if (aiTurnLockKey === lockKey) return;
      if (myCtrl === 'bridge_bot' && !bridgeRunner.connected) {
        hostApi.setStatus('Bridge disconnected — reconnect with token', false);
        return;
      }
      aiTurnLockKey = lockKey;

      const isStillSameTurn = () => {
        const curEng = hostEngine || clientEngine;
        if (curEng !== engineRef || !isSessionActive() || isSessionEnded()) return false;
        if (aiTurnLockKey !== lockKey) return false;
        const curMatchId = hostEngine ? hostEngine.matchId : clientEngine.matchId;
        const curEpoch = hostEngine ? hostEngine.stateEpoch : clientEngine.stateEpoch;
        const curSt = hostApi.getGameState();
        return (
          curMatchId === matchId &&
          curEpoch === epoch &&
          hostApi.getMoveHistory().length === ply &&
          hostApi.getStateHash() === stateHash &&
          Boolean(curSt && !curSt.terminal && !curSt.autoPass && curSt.turn === turn)
        );
      };

      const clk = getActiveClockObj();
      const myRemMs = clk && clk.isTimed() ? clk.getLiveRemainingMs(mySeat) : 0;
      const oppRemMs = clk && clk.isTimed() ? clk.getLiveRemainingMs(3 - mySeat) : 0;

      if (myCtrl === 'builtin_ai') {
        const incMs = clk ? clk.incMs : 0;
        const maxThinkMs = myRemMs > 0
          ? Math.max(200, Math.min(8000, Math.floor(myRemMs / 18) + Math.floor(incMs * 0.75), myRemMs - 400))
          : 0;
        await new Promise((r) => setTimeout(r, 75));
        if (!isStillSameTurn()) {
          if (aiTurnLockKey === lockKey) aiTurnLockKey = '';
          return;
        }
        if (typeof hostApi.runBuiltInAiMove === 'function') {
          let chosen = await hostApi.runBuiltInAiMove(maxThinkMs, localAiEngineId);
          if (!isStillSameTurn()) {
            if (aiTurnLockKey === lockKey) aiTurnLockKey = '';
            return;
          }
          if (!Number.isInteger(chosen)) {
            const curSt = hostApi.getGameState();
            chosen = Array.isArray(curSt?.legalMoves) && curSt.legalMoves.length > 0 ? curSt.legalMoves[0] : null;
          }
          if (Number.isInteger(chosen)) {
            onLocalMove(chosen);
          } else if (aiTurnLockKey === lockKey) {
            aiTurnLockKey = '';
          }
        }
        return;
      }

      if (myCtrl === 'worker_bot' && localBotRunner) {
        const legalCands = Array.isArray(st.legalMoves) ? st.legalMoves.slice() : [];
        if (st.specialBtn && !legalCands.includes(st.specialBtn.moveId)) {
          legalCands.push(st.specialBtn.moveId);
        }
        const res = await localBotRunner.think({
          ply,
          turn: st.turn,
          moveHistory: hostApi.getMoveHistory().map((h) => ({ moveId: h.moveId, side: h.side, notation: h.notation })),
          legalMoves: legalCands,
          stateHash,
          clockMs: myRemMs,
          opponentClockMs: oppRemMs,
          state: cloneStateForWorker(st),
        });
        if (!isStillSameTurn()) {
          if (aiTurnLockKey === lockKey) aiTurnLockKey = '';
          return;
        }
        if (res && !res.destroyed && Number.isInteger(res.moveId)) {
          onLocalMove(res.moveId);
        } else if (aiTurnLockKey === lockKey) {
          aiTurnLockKey = '';
        }
        return;
      }

      if (myCtrl === 'bridge_bot' && bridgeRunner) {
        const legalCands = Array.isArray(st.legalMoves) ? st.legalMoves.slice() : [];
        if (st.specialBtn && !legalCands.includes(st.specialBtn.moveId)) {
          legalCands.push(st.specialBtn.moveId);
        }
        const goRules = hostEngine ? hostEngine.goRules : clientEngine.goRules;
        const res = await bridgeRunner.think({
          matchId,
          stateEpoch: epoch,
          ply,
          turn: st.turn,
          moveHistory: hostApi.getMoveHistory().map((h) => ({ moveId: h.moveId, side: h.side, notation: h.notation })),
          legalMoves: legalCands,
          stateHash,
          clockMs: myRemMs,
          opponentClockMs: oppRemMs,
          incMs: clk ? clk.incMs : 0,
          goRules,
          state: cloneStateForWorker(st),
        });
        if (!isStillSameTurn()) {
          if (aiTurnLockKey === lockKey) aiTurnLockKey = '';
          return;
        }
        // STRICT FAILURE POLICY: NEVER play legalMoves[0] fallback on error/illegal move!
        if (res && res.ok && Number.isInteger(res.moveId) && legalCands.includes(res.moveId)) {
          onLocalMove(res.moveId);
        } else if (res && (res.cancelled || res.resigned || res.destroyed)) {
          if (aiTurnLockKey === lockKey) aiTurnLockKey = '';
        }
        // Note: on errorCode/illegal move, keep aiTurnLockKey so we don't spin;
        // reconnecting the bridge clears aiTurnLockKey and re-issues BRIDGE_THINK cleanly.
      }
    }

    function cloneStateForWorker(st) {
      const out = {};
      for (const k of Object.keys(st)) {
        const v = st[k];
        if (typeof v === 'function') continue;
        if (typeof v === 'bigint') {
          out[k] = v.toString(16).padStart(16, '0');
        } else if (ArrayBuffer.isView(v)) {
          out[k] = Array.from(v);
        } else {
          out[k] = v;
        }
      }
      return out;
    }

    // -------------------------------------------------------------------------
    // Engine Event Handlers (Host & Client -> Shell Bridge)
    // -------------------------------------------------------------------------
    function stopHostPersistHeartbeat() {
      if (hostPersistTimer) {
        clearInterval(hostPersistTimer);
        hostPersistTimer = 0;
      }
    }

    function startHostPersistHeartbeat() {
      stopHostPersistHeartbeat();
      hostPersistTimer = setInterval(() => {
        if (hostEngine && !hostEngine.closed) persistCurrentSession();
      }, 30000);
    }

    function persistCurrentSession() {
      const attachLocalControllerMeta = (data) => {
        if (!data) return data;
        data.localController = localController;
        if (localAiEngineId) data.localAiEngineId = localAiEngineId;
        if (localController === 'bridge_bot' && bridgeRunner) {
          data.bridgeConfig = {
            mode: bridgeRunner.mode,
            port: bridgeRunner.port,
            secret: bridgeRunner.secret,
            engineName: bridgeRunner.engineName || '',
          };
        }
        if (localController === 'worker_bot' && loadedBotScript) {
          data.workerBotName = loadedBotScript.name || 'CustomBot';
          data.workerBotPersisted = persistWorkerBotScript(loadedBotScript);
        }
        return data;
      };
      if (hostEngine) {
        const data = attachLocalControllerMeta(hostEngine.exportPersistedState());
        if (data) {
          safeSessionSet(SESSION_KEY, JSON.stringify(data));
        }
      } else if (clientEngine) {
        const data = attachLocalControllerMeta(clientEngine.exportPersistedState());
        if (data) {
          safeSessionSet(SESSION_KEY, JSON.stringify(data));
        }
      }
    }

    function handleEngineEvent(ev) {
      switch (ev.type) {
        case 'PERSIST_STATE':
          persistCurrentSession();
          break;
        case 'SNAPSHOT_APPLIED':
          hideOfferBanner();
          localPendingRematch = null;
          incomingRematchOffer = null;
          lastRematchNotice = null;
          opponentLeftInfo = null;
          aiTurnLockKey = '';
          if (localController === 'bridge_bot' && bridgeRunner) {
            bridgeRunner.cancelThink('snapshot');
            bridgeRunner.updateSide(getMySeat());
            sendBridgeInit();
          }
          renderChatChannelBar();
          renderChatMessages();
          if (clientEngine?.matchEnded && clientEngine.endInfo) {
            hostApi.applyMatchEnd(clientEngine.endInfo);
          }
          syncShellOnlineState();
          if (isMatchAwaitingStart() && clientEngine) {
            hostApi.setStatus(`Waiting for ${clientEngine.ticket.hostName} to start the match…`, false);
          }
          break;
        case 'GUEST_JOINED': {
          opponentLeftInfo = null;
          aiTurnLockKey = '';
          hostApi.playSound?.('hint');
          if (isMatchAwaitingStart()) {
            const oppName = getOpponentDisplayName();
            if (activeDialog && activeDialog.dataset?.bpModal === 'invite') {
              openInviteModal();
            }
            if (bridgeModalRefresh) bridgeModalRefresh();
            hostApi.setStatus(`${oppName} joined — invite spectators, then click Start Match!`, false);
            showOfferBanner(
              `${oppName} joined — invite spectators if desired, then click Start Match.`,
              () => startMatchNow(),
              () => openInviteModal(),
              '▶ Start Match',
              'Invite Spectators'
            );
          } else {
            if (activeDialog && activeDialog.dataset?.bpModal === 'invite' && activeDialog.dataset?.autoCloseOnJoin === '1') {
              closeActiveDialog();
            }
            hostApi.setStatus('Opponent joined — match is live!', false);
          }
          renderChatChannelBar();
          renderChatMessages();
          syncShellOnlineState();
          break;
        }
        case 'MATCH_START': {
          hideOfferBanner();
          aiTurnLockKey = '';
          if (activeDialog && activeDialog.dataset?.bpModal === 'invite' && activeDialog.dataset?.awaitingStart === '1') {
            closeActiveDialog();
          }
          hostApi.playSound?.('hint');
          const stNow = hostApi.getGameState();
          const role = getMyRole();
          if (role === 'spectator') {
            hostApi.setStatus('Match started!', false);
          } else if (stNow && stNow.turn === getMySeat() && getMySeatType() === 'human') {
            hostApi.setStatus('Match started — your turn!', false);
          } else {
            hostApi.setStatus('Match started!', false);
          }
          syncShellOnlineState();
          break;
        }
        case 'GUEST_RECONNECTED':
          opponentLeftInfo = null;
          aiTurnLockKey = '';
          hideOfferBanner();
          hostApi.setStatus('Opponent reconnected and resynced.', false);
          renderChatChannelBar();
          renderChatMessages();
          syncShellOnlineState();
          break;
        case 'GUEST_DISCONNECTED': {
          const oppName = getOpponentDisplayName();
          localPendingRematch = null;
          incomingRematchOffer = null;
          hideOfferBanner();
          const perm = Boolean(ev.permanent);
          const msg = perm
            ? `${oppName} left the room — rematch unavailable.`
            : `${oppName} disconnected — waiting for reconnect…`;
          opponentLeftInfo = { permanent: perm, reason: perm ? 'left' : 'disconnected', name: oppName, message: msg };
          const clk = getActiveClockObj();
          const liveTimed = !isSessionEnded() && Boolean(clk && clk.isTimed());
          hostApi.setStatus(
            perm
              ? msg
              : (liveTimed ? `${oppName} disconnected — clock keeps running while awaiting reconnect…` : msg),
            false
          );
          syncShellOnlineState();
          break;
        }
        case 'PEER_LEFT': {
          const leftName = ev.name || getOpponentDisplayName();
          localPendingRematch = null;
          incomingRematchOffer = null;
          lastRematchNotice = null;
          hideOfferBanner();
          const msg = `${leftName} left the room — rematch unavailable.`;
          opponentLeftInfo = { permanent: true, reason: 'left', name: leftName, message: msg };
          hostApi.playSound?.('hint');
          if (getMyRole() === 'player') {
            hostApi.setStatus(isSessionEnded() ? msg : `${leftName} left the room.`, false);
            if (!isSessionEnded()) {
              showOfferBanner(
                `${leftName} left the room.`,
                () => leaveRoom({ toOffline: true }),
                () => {},
                'Leave Room',
                'Stay'
              );
            }
          } else {
            hostApi.setStatus(`${leftName} left the room.`, false);
          }
          syncShellOnlineState();
          break;
        }
        case 'ROOM_CLOSED': {
          const hostName = ev.hostName || clientEngine?.ticket?.hostName || 'Host';
          localPendingRematch = null;
          incomingRematchOffer = null;
          lastRematchNotice = null;
          hideOfferBanner();
          safeSessionRemove(SESSION_KEY);
          const msg = `${hostName} left and closed the room.`;
          opponentLeftInfo = { permanent: true, reason: 'closed', name: hostName, message: msg };
          hostApi.playSound?.('hint');
          hostApi.setStatus(msg, false);
          if (!isSessionEnded() || getMyRole() === 'spectator') {
            showOfferBanner(
              msg,
              () => leaveRoom({ toOffline: true }),
              () => {},
              'Leave Room',
              'Dismiss'
            );
          }
          syncShellOnlineState();
          renderChatChannelBar();
          break;
        }
        case 'SPECTATOR_JOINED':
        case 'SPECTATOR_LEFT':
        case 'ROOM_META':
          if (ev.type === 'ROOM_META' && opponentLeftInfo && getMyRole() === 'player') {
            const oppSeat = getMySeat() ? (3 - getMySeat()) : 0;
            const oppDesc = ev.seats?.[oppSeat];
            if (oppDesc && oppDesc.connected === true && !oppDesc.left) {
              opponentLeftInfo = null;
            }
          }
          if (hostEngine && activeDialog && activeDialog.dataset?.bpModal === 'invite') {
            const noteEl = activeDialog.querySelector('[data-invite-status]');
            if (noteEl && hostEngine.guestProfile) {
              noteEl.textContent = isMatchAwaitingStart()
                ? `${hostEngine.guestProfile.name} joined! Share this link to invite spectators (${hostEngine.spectators.size}/${hostEngine.maxSpectators}), then click Start Match when ready.`
                : `Connected against ${hostEngine.guestProfile.name}. Spectators (${hostEngine.spectators.size}/${hostEngine.maxSpectators}) can still join with this link.`;
            }
          }
          renderChatChannelBar();
          syncShellOnlineState();
          break;
        case 'MOVE_COMMITTED':
        case 'MOVE_ACK':
          if (localController === 'bridge_bot' && bridgeRunner) {
            sendBridgeSync('move');
          }
          syncShellOnlineState();
          break;
        case 'MOVE_NACK':
          hostApi.setStatus(`Move superseded (${ev.reason || 'syncing'}) — resynced board.`, false);
          if (localController === 'bridge_bot' && bridgeRunner) {
            bridgeRunner.cancelThink('move_nack');
            sendBridgeSync('move_nack');
          }
          syncShellOnlineState();
          break;
        case 'TAKEBACK_REQUEST': {
          // Do NOT auto-decline for human or browser-paired External Bridge Bot!
          const autoDeclineBot = shouldAutoDeclineOffer(getMyLocalController());
          if (autoDeclineBot) {
            if (hostEngine) hostEngine.respondTakebackFromHost(false, ev.reqId);
            else clientEngine?.sendTakebackResponse(false, ev.reqId);
            break;
          }
          showOfferBanner(
            `Opponent requested a takeback to ply ${ev.targetPly}.`,
            () => {
              if (hostEngine) hostEngine.respondTakebackFromHost(true, ev.reqId);
              else clientEngine?.sendTakebackResponse(true, ev.reqId);
            },
            () => {
              if (hostEngine) hostEngine.respondTakebackFromHost(false, ev.reqId);
              else clientEngine?.sendTakebackResponse(false, ev.reqId);
            }
          );
          break;
        }
        case 'TAKEBACK_RESPONSE':
          if (!ev.accept) hostApi.setStatus('Takeback request declined.', false);
          break;
        case 'TAKEBACK_CANCELLED':
          hideOfferBanner();
          break;
        case 'TAKEBACK_APPLIED':
          hideOfferBanner();
          aiTurnLockKey = '';
          if (localController === 'bridge_bot' && bridgeRunner) {
            bridgeRunner.cancelThink('takeback');
            sendBridgeSync('takeback');
          }
          hostApi.playSound?.('undo');
          hostApi.setStatus(`Takeback applied to ply ${ev.targetPly}.`, false);
          syncShellOnlineState();
          break;
        case 'DRAW_OFFER': {
          // Do NOT auto-decline for human or browser-paired External Bridge Bot!
          const autoDeclineBot = shouldAutoDeclineOffer(getMyLocalController());
          if (autoDeclineBot) {
            if (hostEngine) hostEngine.respondDrawFromHost(false, ev.offerId);
            else clientEngine?.sendDrawResponse(false, ev.offerId);
            break;
          }
          showOfferBanner(
            'Opponent offered a draw.',
            () => {
              if (hostEngine) hostEngine.respondDrawFromHost(true, ev.offerId);
              else clientEngine?.sendDrawResponse(true, ev.offerId);
            },
            () => {
              if (hostEngine) hostEngine.respondDrawFromHost(false, ev.offerId);
              else clientEngine?.sendDrawResponse(false, ev.offerId);
            }
          );
          break;
        }
        case 'DRAW_RESPONSE':
          if (!ev.accept) hostApi.setStatus('Draw offer declined.', false);
          break;
        case 'DRAW_CANCELLED':
          hideOfferBanner();
          break;
        case 'MATCH_END':
          hideOfferBanner();
          localPendingRematch = null;
          incomingRematchOffer = null;
          lastRematchNotice = null;
          if (localController === 'bridge_bot' && bridgeRunner) {
            bridgeRunner.sendGameOver(ev);
          }
          hostApi.applyMatchEnd(ev);
          syncShellOnlineState({ matchEnded: true });
          renderChatChannelBar();
          renderChatMessages();
          break;
        case 'SPECTATOR_CHAT_UNLOCK':
          renderChatChannelBar();
          renderChatMessages();
          if (Array.isArray(ev.spectatorChat) && ev.spectatorChat.length > 0 && getMyRole() === 'player') {
            bumpChatUnread(ev.spectatorChat.length);
          }
          break;
        case 'REMATCH_OFFER_SENT': {
          incomingRematchOffer = null;
          lastRematchNotice = null;
          hideOfferBanner();
          const sw = Boolean(ev.swapSides);
          localPendingRematch = { swapSides: sw };
          const sideTxt = sw ? 'Swap Sides' : 'Same Sides';
          const oppName = getOpponentDisplayName();
          const verb = ev.superseded ? 'counter-offer sent' : (ev.updated ? 'offer updated' : 'offer sent');
          hostApi.setStatus(`Rematch ${verb} (${sideTxt}) — waiting for ${oppName}…`, false);
          syncShellOnlineState();
          break;
        }
        case 'REMATCH_OFFER': {
          localPendingRematch = null;
          lastRematchNotice = null;
          const sw = Boolean(ev.swapSides);
          incomingRematchOffer = {
            bySeat: ev.bySeat,
            swapSides: sw,
            superseded: Boolean(ev.superseded),
            updated: Boolean(ev.updated),
          };
          const swapTxt = sw ? 'Swap Sides' : 'Same Sides';
          const oppName = getOpponentDisplayName();
          const bannerMsg = ev.superseded
            ? `Different sides requested — ${oppName}'s Rematch (${swapTxt}) is active.`
            : `${oppName} offered a Rematch (${swapTxt}).`;
          hostApi.playSound?.('hint');
          hostApi.setStatus(bannerMsg, false);
          showOfferBanner(
            bannerMsg,
            () => acceptIncomingRematch(),
            () => declineIncomingRematch(),
            `Accept (${swapTxt})`,
            'Decline'
          );
          syncShellOnlineState();
          break;
        }
        case 'REMATCH_RESPONSE':
          localPendingRematch = null;
          incomingRematchOffer = null;
          if (!ev.accept && !ev.counter) {
            const msg = `${getOpponentDisplayName()} declined the rematch offer.`;
            lastRematchNotice = { kind: 'declined', text: msg };
            hostApi.setStatus(msg, false);
          }
          syncShellOnlineState();
          break;
        case 'REMATCH_CANCELLED':
          if (ev.bySeat !== getMySeat()) {
            if (incomingRematchOffer) {
              incomingRematchOffer = null;
              hideOfferBanner();
              const msg = `${getOpponentDisplayName()} cancelled the rematch request.`;
              lastRematchNotice = { kind: 'cancelled', text: msg };
              hostApi.setStatus(msg, false);
            }
          } else {
            localPendingRematch = null;
          }
          syncShellOnlineState();
          break;
        case 'REMATCH_START':
          hideOfferBanner();
          localPendingRematch = null;
          incomingRematchOffer = null;
          lastRematchNotice = null;
          opponentLeftInfo = null;
          aiTurnLockKey = '';
          renderChatChannelBar();
          renderChatMessages();
          if (getMyRole() === 'player' && getMyLocalController() === 'bridge_bot' && bridgeRunner) {
            bridgeRunner.cancelThink('rematch');
            bridgeRunner.updateSide(getMySeat());
            sendBridgeInit();
            syncShellOnlineState({ matchEnded: false, endInfo: null, rematch: null });
          } else if (getMyRole() === 'player' && getMySeatType() === 'worker_bot' && loadedBotScript) {
            if (localBotRunner) {
              localBotRunner.destroy();
              localBotRunner = null;
            }
            syncShellOnlineState({ matchEnded: false, endInfo: null, rematch: null });
            prepareLocalWorkerBotIfSelected('worker_bot', getMySeat())
              .then(() => {
                aiTurnLockKey = '';
                maybeDriveLocalAiOrBotTurn();
              })
              .catch((err) => hostApi.setStatus(`Worker Bot rematch init error: ${err?.message || err}`, false));
          } else {
            syncShellOnlineState({ matchEnded: false, endInfo: null, rematch: null });
          }
          break;
        case 'CHAT_EVENT':
          renderChatMessages();
          bumpChatUnread();
          break;
        case 'DISCONNECTED': {
          const oppName = getOpponentDisplayName();
          localPendingRematch = null;
          incomingRematchOffer = null;
          opponentLeftInfo = {
            permanent: false,
            reason: 'disconnected',
            name: oppName,
            message: `${oppName} disconnected — waiting for reconnect…`,
          };
          hostApi.setStatus('Connection interrupted — attempting automatic reconnect…', true);
          syncShellOnlineState();
          break;
        }
        case 'RECONNECTING':
          hostApi.setStatus(`Reconnecting to room (attempt ${ev.attempt})…`, true);
          break;
        case 'SESSION_SUPERSEDED':
          hostApi.setStatus('Connected in another browser tab — auto-reconnect paused.', false);
          showOfferBanner(
            'This match is active in another tab.',
            () => { clientEngine?.reclaimSupersededSeat().catch((e) => hostApi.setStatus('Reclaim failed: ' + e.message, false)); },
            () => { leaveRoom({ toOffline: true }); },
            'Reclaim Seat Here',
            'Detach Locally'
          );
          break;
        case 'RECONNECT_REJECTED':
        case 'RECONNECT_EXHAUSTED': {
          const oppName = getOpponentDisplayName();
          const detail = ev.error || 'host unreachable';
          opponentLeftInfo = {
            permanent: true,
            reason: 'unreachable',
            name: oppName,
            message: `Disconnected from room (${detail}) — rematch unavailable.`,
          };
          hostApi.setStatus(`Disconnected from room (${detail}).`, false);
          syncShellOnlineState();
          break;
        }
        case 'ERROR':
          if (ev.message) hostApi.setStatus(ev.message, false);
          break;
      }
    }

    // -------------------------------------------------------------------------
    // Dialog / Privacy Consent Gates (Zero Network Calls Before Explicit Click!)
    // -------------------------------------------------------------------------
    function closeActiveDialog() {
      bridgeModalRefresh = null;
      if (activeDialog) {
        const prev = activeDialog;
        activeDialog = null;
        try { prev.close(); } catch (_) {}
        try { prev.remove(); } catch (_) {}
      }
    }

    function createModalShell(eyebrow, titleText) {
      closeActiveDialog();
      const dlg = document.createElement('dialog');
      dlg.className = 'bp-onl-dialog';
      const head = document.createElement('div');
      head.className = 'bp-onl-head';
      const titles = document.createElement('div');
      const eye = document.createElement('div');
      eye.className = 'bp-onl-eye';
      eye.textContent = eyebrow;
      const h2 = document.createElement('h2');
      h2.className = 'bp-onl-title';
      h2.textContent = titleText;
      titles.appendChild(eye);
      titles.appendChild(h2);
      const xBtn = document.createElement('button');
      xBtn.type = 'button';
      xBtn.className = 'bp-tut-close';
      xBtn.textContent = '✕';
      xBtn.setAttribute('aria-label', 'Close dialog');
      xBtn.addEventListener('click', () => closeActiveDialog());
      head.appendChild(titles);
      head.appendChild(xBtn);

      const body = document.createElement('div');
      body.className = 'bp-onl-body';
      const foot = document.createElement('div');
      foot.className = 'bp-onl-foot';

      dlg.appendChild(head);
      dlg.appendChild(body);
      dlg.appendChild(foot);
      dlg.addEventListener('close', () => {
        if (activeDialog === dlg) activeDialog = null;
        try { dlg.remove(); } catch (_) {}
      });
      const mountParent = (dom.modalMount && dom.modalMount.isConnected !== false) ? dom.modalMount : document.body;
      mountParent.appendChild(dlg);
      activeDialog = dlg;
      if (typeof dlg.showModal === 'function') {
        try { dlg.showModal(); } catch (_) { dlg.setAttribute('open', ''); }
      } else {
        dlg.setAttribute('open', '');
      }
      return { dlg, body, foot };
    }

    // 1. Host Privacy Consent Gate (Fires BEFORE binding endpoint!)
    function openHostPrivacyGate(hostParams, onConsented) {
      const isCustom = hostParams.regionChoice === 'custom';
      let relayValidation = null;
      if (isCustom) {
        relayValidation = validateRelayUrl(hostParams.customRelayUrl);
        if (!relayValidation.ok) {
          return { ok: false, error: relayValidation.error };
        }
      }

      const isWarnCustom = isCustom && !relayValidation.isOfficialN0;
      const alreadyAckedN0 = !isWarnCustom && safeLocalGet(STORAGE_ACK_N0_HOST) === '1';
      if (alreadyAckedN0) {
        return { ok: true, showedGate: false, relayValidation };
      }

      const { dlg, body, foot } = createModalShell(
        isWarnCustom ? 'Custom Relay Privacy Warning' : 'Relay & Region Privacy Notice',
        isWarnCustom ? 'Confirm Third-Party Custom Relay' : 'Before Hosting Online Room'
      );
      dlg.dataset.bpModal = 'host_privacy';

      if (isWarnCustom) {
        const warn = document.createElement('div');
        warn.className = 'bp-onl-warn';
        const p1 = document.createElement('p');
        p1.textContent = 'You are about to host through a non-official custom relay server: ';
        const code = document.createElement('span');
        code.className = 'bp-onl-mono';
        code.textContent = relayValidation.hostname + (relayValidation.port ? ':' + relayValidation.port : '');
        p1.appendChild(code);
        const p2 = document.createElement('p');
        p2.style.marginTop = '8px';
        p2.textContent = '• Your IP address will be visible to this custom relay operator (and HTTPS /ping latency probes will contact this origin). Pkarr DNS publishing is automatically disabled.';
        const p3 = document.createElement('p');
        p3.style.marginTop = '6px';
        p3.textContent = '• Use a VPN if you do not want this relay operator to see your IP address.';
        warn.appendChild(p1);
        warn.appendChild(p2);
        warn.appendChild(p3);
        body.appendChild(warn);
      } else {
        const chosenReg = OFFICIAL_N0_RELAYS.find((r) => r.id === hostParams.regionChoice);
        const autoEst = getAutoRelayEstimate();
        const regText = chosenReg
          ? chosenReg.label
          : (autoEst.ms !== null
            ? `Auto-Selected Nearest Region (${autoEst.relay.label} · ${autoEst.ms} ms)`
            : `Auto-Selected Nearest Region (est. ${autoEst.relay.label})`);
        const box = document.createElement('div');
        box.className = 'bp-onl-notice';
        const lines = [
          '• Zero Peer-to-Peer IP Exposure: All moves and chat are end-to-end encrypted (QUIC v1 + TLS 1.3 + Post-Quantum X25519MLKEM768) over WebSockets. Other players and spectators never see your IP address.',
          '• Relay IP & Coarse Region Visibility: Official n0.computer relay servers see your IP address to forward encrypted packets, and your invite ticket embeds your relay server region (' + regText + '), revealing your coarse geographic region to anyone viewing the ticket.',
          '• VPN & Region Advice: If you want to hide your IP or coarse geographic region, enable a VPN before hosting or select a different n0 relay region in Advanced Relay Settings.',
        ];
        lines.forEach((txt, idx) => {
          const p = document.createElement('p');
          if (idx > 0) p.style.marginTop = '8px';
          p.textContent = txt;
          box.appendChild(p);
        });
        body.appendChild(box);
      }

      const gateErrEl = document.createElement('div');
      gateErrEl.className = 'bp-onl-err';
      body.appendChild(gateErrEl);

      let inFlightHost = false;
      let gateClosed = false;
      const abortInFlightHost = () => {
        if (gateClosed) return;
        gateClosed = true;
        if (inFlightHost && hostEngine) {
          leaveRoom({ silent: true, keepPersisted: true });
        }
      };
      dlg.addEventListener('close', abortInFlightHost);

      const btnCancel = document.createElement('button');
      btnCancel.type = 'button';
      btnCancel.className = 'btn';
      btnCancel.textContent = 'Cancel';
      btnCancel.addEventListener('click', () => {
        if (inFlightHost) return;
        openLobby();
      });

      const acceptLabel = isWarnCustom ? 'I Understand Risk — Host Room' : 'Accept & Host Room';
      const btnAccept = document.createElement('button');
      btnAccept.type = 'button';
      btnAccept.className = 'btn primary';
      btnAccept.textContent = acceptLabel;
      btnAccept.addEventListener('click', async () => {
        if (inFlightHost || gateClosed) return;
        if (!isWarnCustom) safeLocalSet(STORAGE_ACK_N0_HOST, '1');
        inFlightHost = true;
        gateErrEl.textContent = '';
        btnAccept.disabled = true;
        btnAccept.textContent = 'Starting Room…';
        btnCancel.disabled = true;
        try {
          await onConsented(relayValidation, () => gateClosed, () => { inFlightHost = false; });
        } catch (err) {
          inFlightHost = false;
          if (gateClosed) return;
          btnAccept.disabled = false;
          btnAccept.textContent = acceptLabel;
          btnCancel.disabled = false;
          gateErrEl.textContent = String(err?.message || err);
        }
      });

      foot.appendChild(btnCancel);
      foot.appendChild(btnAccept);
      if (isWarnCustom) queueMicrotask(() => btnCancel.focus());
      return { ok: true, showedGate: true };
    }

    // 2. Guest / Spectator Privacy Consent Gate (Zero auto-connect on #join=!)
    function openGuestJoinGate(decodedTicket, opts = {}) {
      const t = decodedTicket;
      const crossGame = t.gameId !== GAME_ID;
      const isCustomRelay = !t.isOfficialN0;
      const needFirstTimeN0Ack = t.isOfficialN0 && safeLocalGet(STORAGE_ACK_N0_GUEST) !== '1';

      const { dlg, body, foot } = createModalShell(
        isCustomRelay ? 'High-Severity IP Privacy Warning' : 'Online Match Invite',
        crossGame
          ? `Invite is for ${t.gameInfo.title}`
          : (isCustomRelay ? 'Unverified Custom Relay in Ticket' : `Join ${t.hostName}'s ${t.gameInfo.title} Room`)
      );

      // Room metadata summary card (100% textContent — zero XSS / Bidi spoofing)
      const kv = document.createElement('div');
      kv.className = 'bp-onl-kv';
      const addKv = (k, vNodeOrText) => {
        const kEl = document.createElement('span');
        kEl.textContent = k;
        const vEl = document.createElement('span');
        if (typeof vNodeOrText === 'string') vEl.textContent = vNodeOrText;
        else vEl.appendChild(vNodeOrText);
        kv.appendChild(kEl);
        kv.appendChild(vEl);
        return vEl;
      };
      addKv('Game', t.gameInfo.title);
      addKv('Host', t.hostName);
      if (t.goRules) addKv('Scoring', formatGoRulesLabel(t.goRules));
      addKv('Policy', t.policy === 'fair' ? 'Fair Play (Engine Locked)' : 'Open / Teaching');
      addKv('Clock', formatClockSpecLabel(t.clockCfg));
      const specKvVal = addKv('Spectators', t.allowSpectators ? `Allowed (up to ${t.maxSpectators || MAX_SPECTATORS})` : 'Disabled (1v1 Only)');

      const relayBadge = document.createElement('span');
      if (t.isOfficialN0) {
        relayBadge.className = 'bp-onl-badge-ok';
        relayBadge.textContent = `Official n0 Relay · ${t.regionInfo?.region || 'Verified'} ✓`;
      } else {
        relayBadge.className = 'bp-onl-badge-warn';
        relayBadge.textContent = `Custom Relay · ${t.relayHost}`;
      }
      addKv('Relay', relayBadge);
      body.appendChild(kv);

      if (crossGame) {
        const note = document.createElement('div');
        note.className = 'bp-onl-notice';
        note.textContent = `You currently have ${GAME_HTML_MAP[GAME_ID]?.title || GAME_ID} open. Click below to open ${t.gameInfo.title} with this invite ready (it will still ask before connecting).`;
        body.appendChild(note);

        const btnCancel = document.createElement('button');
        btnCancel.type = 'button';
        btnCancel.className = 'btn';
        btnCancel.textContent = 'Cancel';
        btnCancel.addEventListener('click', () => closeActiveDialog());

        const btnSwitch = document.createElement('a');
        btnSwitch.className = 'btn primary';
        btnSwitch.href = `./${t.gameInfo.file}#join=${encodeURIComponent(t.token)}`;
        btnSwitch.textContent = `Switch to ${t.gameInfo.title} →`;

        foot.appendChild(btnCancel);
        foot.appendChild(btnSwitch);
        return;
      }

      if (isCustomRelay) {
        const warn = document.createElement('div');
        warn.className = 'bp-onl-warn';
        const p1 = document.createElement('p');
        p1.textContent = '⚠ This invite specifies a non-n0 custom relay server: ';
        const hostSpan = document.createElement('span');
        hostSpan.className = 'bp-onl-mono';
        hostSpan.textContent = t.relayHost;
        p1.appendChild(hostSpan);
        const p2 = document.createElement('p');
        p2.style.marginTop = '8px';
        p2.textContent = 'Connecting will expose your IP address to the operator of this custom server (which may be controlled by the host). Pkarr and background HTTP /ping probes are disabled, so only a direct WSS relay tunnel is opened.';
        const p3 = document.createElement('p');
        p3.style.marginTop = '6px';
        p3.textContent = 'Only proceed if you trust this server operator or are connected through a VPN.';
        warn.appendChild(p1);
        warn.appendChild(p2);
        warn.appendChild(p3);
        body.appendChild(warn);
      } else if (needFirstTimeN0Ack) {
        const notice = document.createElement('div');
        notice.className = 'bp-onl-notice';
        notice.textContent = "Privacy Notice: End-to-end encrypted match traffic tunnels via n0.computer's official public WebSocket relay. Your IP address is visible to n0's relay server, never directly to your opponent or spectators. Use a VPN if you wish to hide your IP from the relay.";
        body.appendChild(notice);
      }

      const roomFullNotice = document.createElement('div');
      roomFullNotice.className = 'bp-onl-notice';
      roomFullNotice.style.display = 'none';
      body.appendChild(roomFullNotice);

      // Join options: Name, Role (Player / Spectator), Seat Controller
      const formGrid = document.createElement('div');
      formGrid.className = 'bp-onl-grid2';

      const nameWrap = document.createElement('div');
      nameWrap.className = 'bp-onl-row';
      const nameLbl = document.createElement('label');
      nameLbl.className = 'bp-onl-lbl';
      nameLbl.textContent = 'Your Display Name';
      const nameInp = document.createElement('input');
      nameInp.className = 'bp-onl-inp';
      nameInp.maxLength = 24;
      const savedPlayerName = safeLocalGet(STORAGE_PLAYER_NAME) || '';
      const savedSpectatorName = safeLocalGet(STORAGE_SPECTATOR_NAME) || '';
      const hostNameLower = String(t.hostName || '').toLowerCase();
      const savedPlayerMatchesHost = Boolean(savedPlayerName && hostNameLower && savedPlayerName.toLowerCase() === hostNameLower);
      const getDefaultJoinName = (role) => {
        if (role === 'spectator') {
          if (opts.defaultName) return sanitizeDisplayName(opts.defaultName, 'Anonymous');
          return savedSpectatorName || 'Anonymous';
        }
        if (opts.defaultName) return sanitizeDisplayName(opts.defaultName, 'Challenger');
        if (!savedPlayerName || savedPlayerMatchesHost) return 'Challenger';
        return savedPlayerName;
      };
      const initialRole = (t.allowSpectators && (opts.defaultRole === 'spectator' || opts.roomFullHint)) ? 'spectator' : 'player';
      let lastAutoName = getDefaultJoinName(initialRole);
      nameInp.value = lastAutoName;
      nameWrap.appendChild(nameLbl);
      nameWrap.appendChild(nameInp);

      const roleWrap = document.createElement('div');
      roleWrap.className = 'bp-onl-row';
      const roleLbl = document.createElement('label');
      roleLbl.className = 'bp-onl-lbl';
      roleLbl.textContent = 'Join Role';
      const roleSel = document.createElement('select');
      roleSel.className = 'bp-onl-sel';
      const optPlay = document.createElement('option');
      optPlay.value = 'player';
      optPlay.textContent = 'Play Match (Opponent)';
      roleSel.appendChild(optPlay);
      if (t.allowSpectators) {
        const optSpec = document.createElement('option');
        optSpec.value = 'spectator';
        optSpec.textContent = 'Watch as Spectator';
        if (initialRole === 'spectator') optSpec.selected = true;
        roleSel.appendChild(optSpec);
      }
      roleWrap.appendChild(roleLbl);
      roleWrap.appendChild(roleSel);
      formGrid.appendChild(nameWrap);
      formGrid.appendChild(roleWrap);
      body.appendChild(formGrid);

      const seatWrap = document.createElement('div');
      seatWrap.className = 'bp-onl-row';
      const seatLbl = document.createElement('label');
      seatLbl.className = 'bp-onl-lbl';
      seatLbl.textContent = 'Seat Controller';
      const seatSel = document.createElement('select');
      seatSel.className = 'bp-onl-sel';
      const sHuman = document.createElement('option');
      sHuman.value = 'human';
      sHuman.textContent = 'Human (You)';
      seatSel.appendChild(sHuman);
      if (t.allowAiSeats) {
        appendBuiltinAiOptions(seatSel);
        appendExternalBridgeOption(seatSel);
        if (loadedBotScript) {
          const sBot = document.createElement('option');
          sBot.value = 'worker_bot';
          sBot.textContent = `⚙ Sandboxed Bot (${loadedBotScript.name})`;
          seatSel.appendChild(sBot);
        }
      }
      seatWrap.appendChild(seatLbl);
      seatWrap.appendChild(seatSel);
      const defaultSeatVal = opts.defaultSeatType
        ? (opts.defaultSeatType === 'builtin_ai' ? encodeSeatChoice('builtin_ai', opts.defaultAiEngineId) : opts.defaultSeatType)
        : '';
      if (defaultSeatVal && Array.from(seatSel.options || []).some((o) => o.value === defaultSeatVal)) {
        seatSel.value = defaultSeatVal;
      }
      body.appendChild(seatWrap);

      const joinDiffPicker = createAiDifficultyPicker(() => (
        roleSel.value === 'spectator' ? null : parseSeatChoice(seatSel.value)
      ));
      body.appendChild(joinDiffPicker.el);

      const syncRoleUi = () => {
        const isSpec = roleSel.value === 'spectator';
        seatWrap.style.display = isSpec ? 'none' : 'flex';
        joinDiffPicker.refresh();
        if (!opts.defaultName && nameInp.value === lastAutoName) {
          lastAutoName = getDefaultJoinName(roleSel.value);
          nameInp.value = lastAutoName;
        }
      };

      seatSel.addEventListener('change', () => {
        joinDiffPicker.refresh();
      });
      roleSel.addEventListener('change', syncRoleUi);
      syncRoleUi();

      const errEl = document.createElement('div');
      errEl.className = 'bp-onl-err';
      body.appendChild(errEl);

      let inFlightJoin = false;
      let modalClosed = false;
      let probeAc = null;
      const cancelRoomProbe = () => {
        if (probeAc) {
          try { probeAc.abort(); } catch (_) {}
          probeAc = null;
        }
      };
      const abortInFlightJoin = () => {
        if (modalClosed) return;
        modalClosed = true;
        cancelRoomProbe();
        if (inFlightJoin && clientEngine) {
          leaveRoom({ silent: true, keepPersisted: true });
        }
      };
      dlg.addEventListener('close', abortInFlightJoin);

      const btnCancel = document.createElement('button');
      btnCancel.type = 'button';
      btnCancel.className = 'btn';
      btnCancel.textContent = 'Cancel';
      btnCancel.addEventListener('click', () => {
        abortInFlightJoin();
        closeActiveDialog();
      });

      const btnJoin = document.createElement('button');
      btnJoin.type = 'button';
      btnJoin.className = 'btn primary';
      btnJoin.textContent = isCustomRelay
        ? 'Confirm IP Risk & Connect'
        : (needFirstTimeN0Ack ? 'Accept & Join' : 'Connect & Join');

      let opponentSeatLocked = false;
      const applyRoomSeatTakenUI = (statusInfo = null) => {
        opponentSeatLocked = true;
        optPlay.disabled = true;
        optPlay.textContent = 'Play Match (Opponent — Seat Taken)';

        let pairText = '';
        if (statusInfo && statusInfo.seats) {
          const p1 = statusInfo.seats[1]?.name;
          const p2 = statusInfo.seats[2]?.name;
          if (p1 && p2 && !String(p2).includes('Waiting')) {
            pairText = ` (${p1} vs ${p2})`;
          }
        }
        const allowSpec = statusInfo && typeof statusInfo.allowSpectators === 'boolean'
          ? statusInfo.allowSpectators
          : t.allowSpectators;
        const specFull = Boolean(
          statusInfo &&
          Number.isInteger(statusInfo.spectatorCount) &&
          Number.isInteger(statusInfo.maxSpectators) &&
          statusInfo.spectatorCount >= statusInfo.maxSpectators
        );
        if (statusInfo && Number.isInteger(statusInfo.spectatorCount) && allowSpec) {
          specKvVal.textContent = `Allowed (${statusInfo.spectatorCount}/${statusInfo.maxSpectators || t.maxSpectators || MAX_SPECTATORS} watching)`;
        }

        if (allowSpec && !specFull) {
          roleSel.value = 'spectator';
          syncRoleUi();
          roomFullNotice.style.display = 'block';
          roomFullNotice.textContent = `Opponent seat is already taken${pairText} — Watch as Spectator is selected automatically.`;
          btnJoin.disabled = false;
          btnJoin.textContent = isCustomRelay
            ? 'Confirm IP Risk & Join as Spectator'
            : (needFirstTimeN0Ack ? 'Accept & Join as Spectator' : 'Join as Spectator');
        } else {
          roomFullNotice.style.display = 'none';
          btnJoin.disabled = true;
          errEl.textContent = specFull
            ? `Room and spectator lounge are full (${statusInfo.spectatorCount}/${statusInfo.maxSpectators}).`
            : `Opponent seat is already taken${pairText} and spectators are disabled for this room.`;
        }
      };

      if (opts.roomFullHint) {
        applyRoomSeatTakenUI(null);
      } else {
        const hasN0Consent = safeLocalGet(STORAGE_ACK_N0_GUEST) === '1' || safeLocalGet(STORAGE_ACK_N0_HOST) === '1';
        if (t.isOfficialN0 && !opts.resumeToken && hasN0Consent) {
          probeAc = typeof AbortController === 'function' ? new AbortController() : null;
          const sig = probeAc ? probeAc.signal : null;
          probeRoomStatus(transport, t, { signal: sig, timeoutMs: 8000 }).then((status) => {
            if (!status || modalClosed || inFlightJoin || (sig && sig.aborted)) return;
            if (status.roomFull) {
              applyRoomSeatTakenUI(status);
            } else if (status.allowSpectators && Number.isInteger(status.spectatorCount) && status.spectatorCount > 0) {
              specKvVal.textContent = `Allowed (${status.spectatorCount}/${status.maxSpectators || t.maxSpectators || MAX_SPECTATORS} watching)`;
            }
          }).catch(() => {});
        }
      }

      btnJoin.addEventListener('click', async () => {
        cancelRoomProbe();
        if (opponentSeatLocked && roleSel.value === 'player') {
          if (t.allowSpectators) {
            roleSel.value = 'spectator';
            syncRoleUi();
          } else {
            errEl.textContent = 'Opponent seat is already taken and spectators are disabled.';
            return;
          }
        }
        btnJoin.disabled = true;
        errEl.textContent = '';
        const isPlayerRole = roleSel.value === 'player';
        const chosenName = sanitizeDisplayName(nameInp.value, isPlayerRole ? 'Challenger' : 'Anonymous');
        if (isPlayerRole) {
          if (!savedPlayerMatchesHost || chosenName !== lastAutoName) {
            safeLocalSet(STORAGE_PLAYER_NAME, chosenName);
          }
        } else {
          safeLocalSet(STORAGE_SPECTATOR_NAME, chosenName);
        }
        if (t.isOfficialN0) safeLocalSet(STORAGE_ACK_N0_GUEST, '1');

        inFlightJoin = true;
        try {
          const seatChoice = isPlayerRole ? parseSeatChoice(seatSel.value) : { seatType: 'human', engineId: null };
          await startClientJoin(t, {
            role: roleSel.value,
            seatType: seatChoice.seatType,
            aiEngineId: seatChoice.engineId,
            displayName: chosenName,
            resumeToken: (isPlayerRole && typeof opts.resumeToken === 'string') ? opts.resumeToken : null,
            secretKeyHex: (isPlayerRole && isValidHex64(opts.secretKeyHex)) ? opts.secretKeyHex : '',
            bridgeConfig: (isPlayerRole && seatChoice.seatType === 'bridge_bot') ? (opts.bridgeConfig || null) : null,
          });
          inFlightJoin = false;
          if (modalClosed) return;
          closeActiveDialog();
          if (isPlayerRole && seatChoice.seatType === 'bridge_bot' && (!bridgeRunner || !bridgeRunner.connected)) {
            openBridgePairingModal();
          }
        } catch (err) {
          inFlightJoin = false;
          if (modalClosed) return;
          if (err?.protocolCode === 'ROOM_FULL' || String(err?.message || '').includes('already claimed')) {
            applyRoomSeatTakenUI({ roomFull: true, allowSpectators: t.allowSpectators });
            errEl.textContent = t.allowSpectators
              ? 'Opponent seat is already taken — switched to Spectator. Click "Join as Spectator" to watch.'
              : 'Opponent seat is already taken and spectators are disabled.';
            return;
          }
          btnJoin.disabled = false;
          errEl.textContent = String(err?.message || err);
        }
      });

      foot.appendChild(btnCancel);
      foot.appendChild(btnJoin);
      // Always focus Cancel by default on custom non-n0 relay warnings!
      if (isCustomRelay) queueMicrotask(() => btnCancel.focus());
    }

    // 3. Invite Share Modal (after Host binds)
    function openInviteModal() {
      if (!hostEngine || !hostEngine.ticket) return;
      const hasGuest = Boolean(hostEngine.guestProfile);
      const awaitingStart = isMatchAwaitingStart();
      const roleSuffix = hasGuest ? '&role=spectator' : '';
      const shareLink = typeof location !== 'undefined'
        ? `${location.origin}${location.pathname}#join=${hostEngine.ticket}${roleSuffix}`
        : `#join=${hostEngine.ticket}${roleSuffix}`;
      const regStr = hostEngine.relayInfo?.isOfficialN0
        ? `Official n0 · ${hostEngine.relayInfo.regionInfo?.label || hostEngine.relayInfo.hostname}`
        : `Custom Relay · ${hostEngine.relayInfo?.hostname || ''}`;

      const eyebrowText = awaitingStart
        ? 'Opponent Joined · Ready to Start'
        : (hasGuest ? 'Room Live · Invite Spectators' : 'Room Ready · Waiting for Peers');
      const { dlg, body, foot } = createModalShell(
        eyebrowText,
        hasGuest ? 'Invite Spectators or Share Ticket' : 'Share Invite Link or Ticket'
      );
      dlg.dataset.bpModal = 'invite';
      dlg.dataset.autoCloseOnJoin = (hasGuest || hostEngine.hostSeatType !== 'human') ? '0' : '1';
      dlg.dataset.awaitingStart = awaitingStart ? '1' : '0';

      const badgeRow = document.createElement('div');
      badgeRow.style.cssText = 'display:flex;flex-wrap:wrap;gap:8px;align-items:center;';
      const b = document.createElement('span');
      b.className = hostEngine.relayInfo?.isOfficialN0 ? 'bp-onl-badge-ok' : 'bp-onl-badge-warn';
      b.textContent = `Relay: ${regStr}`;
      badgeRow.appendChild(b);
      if (localController === 'bridge_bot' && bridgeRunner) {
        const bb = document.createElement('span');
        bb.dataset.inviteBridgeBadge = '1';
        bb.className = bridgeRunner.connected ? 'bp-onl-badge-ok' : 'bp-onl-badge-warn';
        bb.textContent = bridgeRunner.connected
          ? `⚡ Bridge Ready: ${bridgeRunner.engineName} ✓`
          : 'Waiting for External Bridge…';
        badgeRow.appendChild(bb);
      }
      body.appendChild(badgeRow);

      const linkRow = document.createElement('div');
      linkRow.className = 'bp-onl-row';
      const lLbl = document.createElement('label');
      lLbl.className = 'bp-onl-lbl';
      lLbl.textContent = hasGuest
        ? 'Direct Spectator Invite Link (#join= fragment — auto-selects Spectator)'
        : 'Direct Invite Link (#join= fragment — never sent to web server logs)';
      const lInp = document.createElement('input');
      lInp.className = 'bp-onl-inp';
      lInp.readOnly = true;
      lInp.value = shareLink;
      linkRow.appendChild(lLbl);
      linkRow.appendChild(lInp);
      body.appendChild(linkRow);

      const codeRow = document.createElement('div');
      codeRow.className = 'bp-onl-row';
      const cLbl = document.createElement('label');
      cLbl.className = 'bp-onl-lbl';
      cLbl.textContent = 'Compact Invite Code (for chat / headless bots)';
      const cInp = document.createElement('input');
      cInp.className = 'bp-onl-inp';
      cInp.readOnly = true;
      cInp.value = hostEngine.ticket;
      codeRow.appendChild(cLbl);
      codeRow.appendChild(cInp);
      body.appendChild(codeRow);

      const statusNote = document.createElement('div');
      statusNote.className = 'bp-onl-notice';
      statusNote.dataset.inviteStatus = '1';
      if (awaitingStart) {
        statusNote.textContent = `${hostEngine.guestProfile.name} joined! Share this link to invite spectators (${hostEngine.spectators.size}/${hostEngine.maxSpectators}), then click Start Match when ready.`;
      } else if (hasGuest) {
        statusNote.textContent = `Connected against ${hostEngine.guestProfile.name}. Spectators (${hostEngine.spectators.size}/${hostEngine.maxSpectators}) can still join with this link.`;
      } else if (hostEngine.hostSeatType !== 'human') {
        statusNote.textContent = 'Send this link to your opponent. Once they join, the match will wait for you to click Start Match so you have time to invite spectators.';
      } else {
        statusNote.textContent = 'Send this link to your friend. The board unlocks automatically as soon as they join.';
      }
      body.appendChild(statusNote);

      const copyText = async (txt, btn, doneLbl) => {
        try {
          await navigator.clipboard.writeText(txt);
          btn.textContent = doneLbl;
        } catch (_) {
          lInp.select();
          document.execCommand?.('copy');
          btn.textContent = doneLbl;
        }
      };

      const btnClose = document.createElement('button');
      btnClose.type = 'button';
      btnClose.className = 'btn';
      btnClose.textContent = 'Close';
      btnClose.addEventListener('click', () => closeActiveDialog());

      const btnCopyCode = document.createElement('button');
      btnCopyCode.type = 'button';
      btnCopyCode.className = 'btn';
      btnCopyCode.textContent = 'Copy Ticket';
      btnCopyCode.addEventListener('click', () => copyText(hostEngine.ticket, btnCopyCode, 'Copied Ticket ✓'));

      const btnCopyLink = document.createElement('button');
      btnCopyLink.type = 'button';
      btnCopyLink.className = awaitingStart ? 'btn' : 'btn primary';
      btnCopyLink.textContent = hasGuest ? 'Copy Spectator Link' : 'Copy Invite Link';
      btnCopyLink.addEventListener('click', () => copyText(shareLink, btnCopyLink, 'Copied Link ✓'));

      foot.appendChild(btnClose);
      if (localController === 'bridge_bot') {
        const btnPair = document.createElement('button');
        btnPair.type = 'button';
        btnPair.className = 'btn';
        btnPair.textContent = '⚡ Bridge Pairing';
        btnPair.addEventListener('click', () => openBridgePairingModal());
        foot.appendChild(btnPair);
      }
      foot.appendChild(btnCopyCode);
      foot.appendChild(btnCopyLink);
      if (awaitingStart) {
        const btnStart = document.createElement('button');
        btnStart.type = 'button';
        btnStart.className = 'btn primary';
        btnStart.textContent = '▶ Start Match';
        btnStart.addEventListener('click', () => {
          closeActiveDialog();
          startMatchNow();
        });
        foot.appendChild(btnStart);
      }
    }

    // 3b. External Bridge Bot Pairing Modal (Mode A: Local WS | Mode B: Encrypted iroh QUIC)
    function openBridgePairingModal() {
      if (!bridgeRunner || localController !== 'bridge_bot') return;
      const isHost = Boolean(hostEngine);
      const { dlg, body, foot } = createModalShell(
        'External Bridge Bot',
        'Connect Local Engine'
      );
      dlg.dataset.bpModal = 'bridge';
      dlg.dataset.autoAdvanceOnReady = bridgeRunner.connected ? '0' : '1';

      const statusRow = document.createElement('div');
      statusRow.style.cssText = 'display:flex;flex-wrap:wrap;gap:8px;align-items:center;justify-content:space-between;';
      const statusBadge = document.createElement('span');
      statusBadge.dataset.bridgeStatusBadge = '1';
      statusRow.appendChild(statusBadge);
      const roleNote = document.createElement('span');
      roleNote.style.cssText = 'font-size:.76rem;color:#b9aa96;';
      roleNote.textContent = `${isHost ? 'Host' : 'Guest'} · Seat ${getMySeat()} · ${GAME_HTML_MAP[GAME_ID]?.title || GAME_ID}`;
      statusRow.appendChild(roleNote);
      body.appendChild(statusRow);

      const errBanner = document.createElement('div');
      errBanner.className = 'bp-onl-warn';
      errBanner.dataset.bridgeErrorBox = '1';
      errBanner.style.display = 'none';
      body.appendChild(errBanner);

      const modeTabs = document.createElement('div');
      modeTabs.className = 'bp-onl-tabs2';
      const tabWs = document.createElement('button');
      tabWs.type = 'button';
      tabWs.className = 'bp-onl-tab';
      tabWs.dataset.bridgeMode = 'local_ws';
      tabWs.textContent = 'Local WebSocket (Fastest)';
      const tabIroh = document.createElement('button');
      tabIroh.type = 'button';
      tabIroh.className = 'bp-onl-tab';
      tabIroh.dataset.bridgeMode = 'iroh';
      tabIroh.textContent = 'Encrypted iroh (Safari / Remote)';
      modeTabs.appendChild(tabWs);
      modeTabs.appendChild(tabIroh);
      body.appendChild(modeTabs);

      const pane = document.createElement('div');
      pane.style.cssText = 'display:flex;flex-direction:column;gap:10px;';
      body.appendChild(pane);

      const formErr = document.createElement('div');
      formErr.className = 'bp-onl-err';
      body.appendChild(formErr);

      const copyWithFeedback = async (txt, selectEl, btn, okLabel) => {
        const orig = btn.textContent;
        let copied = false;
        try {
          if (navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
            await navigator.clipboard.writeText(txt);
            copied = true;
          }
        } catch (_) {}
        if (!copied) {
          try {
            if (selectEl && typeof selectEl.select === 'function') {
              selectEl.select();
              copied = Boolean(document.execCommand?.('copy'));
            } else {
              const ta = document.createElement('textarea');
              ta.value = txt;
              ta.setAttribute('readonly', '');
              ta.style.cssText = 'position:fixed;top:-9999px;left:-9999px;opacity:0;';
              document.body.appendChild(ta);
              ta.select();
              copied = Boolean(document.execCommand?.('copy'));
              ta.remove();
            }
          } catch (_) {}
        }
        btn.textContent = copied ? okLabel : 'Select & Copy';
        setTimeout(() => { if (btn.isConnected) btn.textContent = orig; }, 1600);
      };

      const syncLiveStatus = () => {
        if (!bridgeRunner || !dlg.isConnected) return;
        if (bridgeRunner.connected) {
          statusBadge.className = 'bp-onl-badge-ok';
          const protoPart = bridgeRunner.protocol ? ` (${bridgeRunner.protocol})` : '';
          statusBadge.textContent = `⚡ Bridge Ready: ${bridgeRunner.engineName}${protoPart} ✓`;
        } else if (bridgeRunner.status === 'disconnected') {
          statusBadge.className = 'bp-onl-badge-warn';
          statusBadge.textContent = 'Bridge disconnected — reconnect with token';
        } else {
          statusBadge.className = 'bp-onl-badge-warn';
          statusBadge.textContent = 'Waiting for External Bridge…';
        }
        if (bridgeRunner.lastError) {
          errBanner.style.display = 'block';
          errBanner.textContent = `Bridge error: ${bridgeRunner.lastError}`;
        } else {
          errBanner.style.display = 'none';
          errBanner.textContent = '';
        }
      };

      const renderModePane = () => {
        pane.innerHTML = '';
        formErr.textContent = '';
        const mode = bridgeRunner.mode;
        tabWs.classList.toggle('active', mode === 'local_ws');
        tabIroh.classList.toggle('active', mode === 'iroh');

        if (mode === 'iroh' && !isValidHex32(bridgeRunner.secret)) {
          bridgeRunner.regenerateSecret();
        }

        const transportHint = document.createElement('div');
        transportHint.className = 'bp-onl-hint';
        transportHint.textContent = mode === 'local_ws'
          ? 'Connects directly over loopback ws://127.0.0.1 with zero relay hop.'
          : 'End-to-end encrypted over QUIC — use for Safari on HTTPS or remote machines.';
        pane.appendChild(transportHint);

        // Single primary step: 1. Run this in your terminal
        const pairTok = mode === 'iroh' ? bridgeRunner.getIrohPairingToken() : bridgeRunner.getLocalPairingToken();
        const cliCmd = mode === 'iroh' && !pairTok
          ? 'Binding encrypted iroh endpoint…'
          : bridgeRunner.getCliCommand(mode);

        const stepRow = document.createElement('div');
        stepRow.className = 'bp-onl-row';
        const stepLbl = document.createElement('label');
        stepLbl.className = 'bp-onl-lbl';
        stepLbl.textContent = '1. Run this in your terminal';
        const codeBox = document.createElement('pre');
        codeBox.className = 'bp-onl-codebox';
        codeBox.dataset.bridgeCliInput = mode;
        codeBox.textContent = cliCmd;

        const actionsRow = document.createElement('div');
        actionsRow.className = 'bp-onl-actions-row';
        const btnCopyCli = document.createElement('button');
        btnCopyCli.type = 'button';
        btnCopyCli.className = 'btn compact primary';
        btnCopyCli.textContent = 'Copy Command';
        btnCopyCli.disabled = mode === 'iroh' && !pairTok;
        btnCopyCli.addEventListener('click', () => copyWithFeedback(cliCmd, null, btnCopyCli, 'Copied Command ✓'));

        const btnCopyTok = document.createElement('button');
        btnCopyTok.type = 'button';
        btnCopyTok.className = 'btn compact';
        btnCopyTok.textContent = 'Copy Token Only';
        btnCopyTok.disabled = !pairTok;
        btnCopyTok.dataset.bridgeCopyToken = mode;
        btnCopyTok.addEventListener('click', () => copyWithFeedback(pairTok, null, btnCopyTok, 'Copied Token ✓'));

        actionsRow.appendChild(btnCopyCli);
        actionsRow.appendChild(btnCopyTok);

        const engHint = document.createElement('div');
        engHint.className = 'bp-onl-hint';
        engHint.textContent = `Replace <your-engine> with your engine executable (e.g. ${getBridgeEngineHint(GAME_ID)}).`;

        stepRow.appendChild(stepLbl);
        stepRow.appendChild(codeBox);
        stepRow.appendChild(actionsRow);
        stepRow.appendChild(engHint);
        pane.appendChild(stepRow);

        // Secondary disclosure 1 (Local WS only): Bridge-first paste input
        if (mode === 'local_ws') {
          const pasteDet = document.createElement('details');
          pasteDet.className = 'bp-onl-details';
          pasteDet.dataset.bridgePasteDetails = '1';
          const pasteSum = document.createElement('summary');
          pasteSum.textContent = 'Already started bp_bot_bridge --listen? Paste URL or token';
          const pasteBody = document.createElement('div');
          pasteBody.className = 'bp-onl-details-body';
          const paInline = document.createElement('div');
          paInline.className = 'bp-onl-inline';
          const pasteInp = document.createElement('input');
          pasteInp.className = 'bp-onl-inp bp-onl-mono';
          pasteInp.dataset.bridgePasteInput = '1';
          pasteInp.placeholder = 'ws://127.0.0.1:42123#token=...';
          const btnConnectPaste = document.createElement('button');
          btnConnectPaste.type = 'button';
          btnConnectPaste.className = 'btn compact';
          btnConnectPaste.textContent = 'Connect';
          btnConnectPaste.addEventListener('click', () => {
            formErr.textContent = '';
            const res = bridgeRunner.applyPastedLocalBridge(pasteInp.value);
            if (!res.ok) {
              formErr.textContent = res.error;
              return;
            }
            pasteInp.value = '';
            persistCurrentSession();
            renderModePane();
          });
          paInline.appendChild(pasteInp);
          paInline.appendChild(btnConnectPaste);
          pasteBody.appendChild(paInline);
          pasteDet.appendChild(pasteSum);
          pasteDet.appendChild(pasteBody);
          pane.appendChild(pasteDet);
        }

        // Secondary disclosure 2 (Both modes): Advanced port & token settings
        const advDet = document.createElement('details');
        advDet.className = 'bp-onl-details';
        advDet.dataset.bridgeAdvancedDetails = '1';
        const advSum = document.createElement('summary');
        advSum.textContent = 'Advanced (Port & token settings)';
        const advBody = document.createElement('div');
        advBody.className = 'bp-onl-details-body';

        if (mode === 'local_ws') {
          const pLbl = document.createElement('label');
          pLbl.className = 'bp-onl-lbl';
          pLbl.textContent = 'Loopback Port (1024–65535)';
          const pInline = document.createElement('div');
          pInline.className = 'bp-onl-inline';
          const portInp = document.createElement('input');
          portInp.type = 'number';
          portInp.min = String(BRIDGE_PORT_MIN);
          portInp.max = String(BRIDGE_PORT_MAX);
          portInp.value = String(bridgeRunner.port);
          portInp.className = 'bp-onl-inp';
          portInp.dataset.bridgePortInput = '1';
          const btnApplyPort = document.createElement('button');
          btnApplyPort.type = 'button';
          btnApplyPort.className = 'btn compact';
          btnApplyPort.textContent = 'Apply Port';
          btnApplyPort.addEventListener('click', () => {
            formErr.textContent = '';
            const res = bridgeRunner.configureLocalWs({ port: Number(portInp.value) });
            if (!res.ok) { formErr.textContent = res.error; return; }
            persistCurrentSession();
            renderModePane();
          });
          const btnRegen = document.createElement('button');
          btnRegen.type = 'button';
          btnRegen.className = 'btn compact';
          btnRegen.textContent = 'New Token';
          btnRegen.addEventListener('click', () => {
            bridgeRunner.regenerateSecret();
            persistCurrentSession();
            renderModePane();
          });
          pInline.appendChild(portInp);
          pInline.appendChild(btnApplyPort);
          pInline.appendChild(btnRegen);
          advBody.appendChild(pLbl);
          advBody.appendChild(pInline);
        } else {
          const secHint = document.createElement('div');
          secHint.className = 'bp-onl-hint';
          secHint.textContent = 'Rotate the 32-hex pairing secret if you need to invalidate a previously shared token.';
          const secRow = document.createElement('div');
          secRow.className = 'bp-onl-actions-row';
          const btnRegenIroh = document.createElement('button');
          btnRegenIroh.type = 'button';
          btnRegenIroh.className = 'btn compact';
          btnRegenIroh.textContent = 'Regenerate Token';
          btnRegenIroh.addEventListener('click', () => {
            bridgeRunner.regenerateSecret();
            persistCurrentSession();
            renderModePane();
          });
          secRow.appendChild(btnRegenIroh);
          advBody.appendChild(secHint);
          advBody.appendChild(secRow);
        }
        advDet.appendChild(advSum);
        advDet.appendChild(advBody);
        pane.appendChild(advDet);

        syncLiveStatus();
      };

      tabWs.addEventListener('click', () => {
        bridgeRunner.setMode('local_ws');
        persistCurrentSession();
        renderModePane();
      });
      tabIroh.addEventListener('click', () => {
        bridgeRunner.setMode('iroh');
        persistCurrentSession();
        renderModePane();
      });

      const btnClose = document.createElement('button');
      btnClose.type = 'button';
      btnClose.className = 'btn';
      btnClose.textContent = 'Close';
      btnClose.addEventListener('click', () => closeActiveDialog());
      foot.appendChild(btnClose);

      if (isHost) {
        const btnInv = document.createElement('button');
        btnInv.type = 'button';
        btnInv.className = 'btn';
        btnInv.textContent = 'Share Invite Link';
        btnInv.addEventListener('click', () => openInviteModal());
        foot.appendChild(btnInv);
      }

      const btnStart = document.createElement('button');
      btnStart.type = 'button';
      btnStart.className = 'btn primary';
      btnStart.textContent = '▶ Start Match';
      btnStart.style.display = (isHost && isMatchAwaitingStart() && bridgeRunner.connected) ? 'inline-flex' : 'none';
      btnStart.addEventListener('click', () => {
        closeActiveDialog();
        startMatchNow();
      });
      foot.appendChild(btnStart);

      bridgeModalRefresh = () => {
        syncLiveStatus();
        btnStart.style.display = (isHost && isMatchAwaitingStart() && bridgeRunner && bridgeRunner.connected) ? 'inline-flex' : 'none';
      };
      dlg.addEventListener('close', () => {
        if (activeDialog === dlg) bridgeModalRefresh = null;
      });
      renderModePane();
    }

    // 4. Main Online Lobby Dialog (Create Room | Join Room | Sandboxed Worker Bot)
    function openLobby(initialTab = 'host') {
      if (typeof location !== 'undefined' && location.protocol === 'file:') {
        hostApi.setStatus('Online multiplayer requires HTTP/HTTPS (GitHub Pages or a local static server); offline AI & replays work normally over file:.', false);
        return;
      }
      if (hostEngine && initialTab === 'host') {
        if (!hostEngine.ticket) {
          hostApi.setStatus('Still binding encrypted iroh QUIC endpoint…', true);
          return;
        }
        if (localController === 'bridge_bot' && (!bridgeRunner || !bridgeRunner.connected)) {
          openBridgePairingModal();
        } else {
          openInviteModal();
        }
        return;
      }

      const { dlg, body, foot } = createModalShell('End-to-End Encrypted P2P · iroh QUIC', 'Online Tabletop & Custom Bots');
      dlg.dataset.bpModal = 'lobby';
      let relayProbeAc = null;
      let lobbyInFlightHost = false;
      let lobbyClosed = false;
      const cancelRelayProbe = () => {
        if (relayProbeAc) {
          try { relayProbeAc.abort(); } catch (_) {}
          relayProbeAc = null;
        }
      };
      dlg.addEventListener('close', () => {
        lobbyClosed = true;
        cancelRelayProbe();
        if (lobbyInFlightHost && hostEngine) {
          leaveRoom({ silent: true, keepPersisted: true });
        }
      });

      const tabBar = document.createElement('div');
      tabBar.className = 'bp-onl-tabs';
      const tabs = [
        { id: 'host', label: 'Create Room' },
        { id: 'join', label: 'Join / Spectate' },
        { id: 'bot', label: 'Worker Bot (.js)' },
      ];
      let curTab = initialTab;
      const paneContainer = document.createElement('div');
      paneContainer.style.cssText = 'display:flex;flex-direction:column;gap:11px;';
      const errEl = document.createElement('div');
      errEl.className = 'bp-onl-err';

      const renderPane = () => {
        cancelRelayProbe();
        paneContainer.innerHTML = '';
        foot.innerHTML = '';
        errEl.textContent = '';
        tabBar.querySelectorAll('.bp-onl-tab').forEach((b) => b.classList.toggle('active', b.dataset.t === curTab));

        const btnClose = document.createElement('button');
        btnClose.type = 'button';
        btnClose.className = 'btn';
        btnClose.textContent = 'Close';
        btnClose.addEventListener('click', () => closeActiveDialog());
        foot.appendChild(btnClose);

        if (curTab === 'host') {
          const g1 = document.createElement('div');
          g1.className = 'bp-onl-grid2';

          const nameRow = document.createElement('div');
          nameRow.className = 'bp-onl-row';
          nameRow.innerHTML = '<label class="bp-onl-lbl">Display Name</label>';
          const nameInp = document.createElement('input');
          nameInp.className = 'bp-onl-inp';
          nameInp.maxLength = 24;
          nameInp.value = safeLocalGet(STORAGE_PLAYER_NAME) || 'Host';
          nameRow.appendChild(nameInp);

          const sideRow = document.createElement('div');
          sideRow.className = 'bp-onl-row';
          sideRow.innerHTML = '<label class="bp-onl-lbl">Your Side</label>';
          const sideSel = document.createElement('select');
          sideSel.className = 'bp-onl-sel';
          [
            ['1', `Play First (${hostApi.CFG?.p1Label || 'P1'})`],
            ['2', `Play Second (${hostApi.CFG?.p2Label || 'P2'})`],
            ['rnd', 'Random Side'],
          ].forEach(([v, lbl]) => {
            const o = document.createElement('option');
            o.value = v;
            o.textContent = lbl;
            sideSel.appendChild(o);
          });
          sideRow.appendChild(sideSel);
          g1.appendChild(nameRow);
          g1.appendChild(sideRow);
          paneContainer.appendChild(g1);

          const g2 = document.createElement('div');
          g2.className = 'bp-onl-grid2';

          const polRow = document.createElement('div');
          polRow.className = 'bp-onl-row';
          polRow.innerHTML = '<label class="bp-onl-lbl">Room Policy</label>';
          const polSel = document.createElement('select');
          polSel.className = 'bp-onl-sel';
          [
            ['fair', 'Fair Play (Lock Hints/Eval Live)'],
            ['open', 'Open / Teaching (Analysis Unlocked)'],
          ].forEach(([v, lbl]) => {
            const o = document.createElement('option');
            o.value = v;
            o.textContent = lbl;
            polSel.appendChild(o);
          });
          polRow.appendChild(polSel);

          const clkRow = document.createElement('div');
          clkRow.className = 'bp-onl-row';
          clkRow.innerHTML = '<label class="bp-onl-lbl">Turn Clock</label>';
          const clkSel = document.createElement('select');
          clkSel.className = 'bp-onl-sel';
          CLOCK_PRESETS.forEach((p) => {
            const o = document.createElement('option');
            o.value = p.id;
            o.textContent = p.label;
            clkSel.appendChild(o);
          });
          const optCustClk = document.createElement('option');
          optCustClk.value = 'custom';
          optCustClk.textContent = 'Custom (min + inc)…';
          clkSel.appendChild(optCustClk);
          clkRow.appendChild(clkSel);
          g2.appendChild(polRow);
          g2.appendChild(clkRow);
          paneContainer.appendChild(g2);

          const custClkGrid = document.createElement('div');
          custClkGrid.className = 'bp-onl-grid2';
          custClkGrid.style.display = 'none';
          const minInp = document.createElement('input');
          minInp.type = 'number'; minInp.min = '1'; minInp.max = '180'; minInp.value = '5'; minInp.className = 'bp-onl-inp';
          const incInp = document.createElement('input');
          incInp.type = 'number'; incInp.min = '0'; incInp.max = '180'; incInp.value = '3'; incInp.className = 'bp-onl-inp';
          const rM = document.createElement('div'); rM.className = 'bp-onl-row'; rM.innerHTML = '<label class="bp-onl-lbl">Base Minutes</label>'; rM.appendChild(minInp);
          const rI = document.createElement('div'); rI.className = 'bp-onl-row'; rI.innerHTML = '<label class="bp-onl-lbl">Increment (sec)</label>'; rI.appendChild(incInp);
          custClkGrid.appendChild(rM); custClkGrid.appendChild(rI);
          paneContainer.appendChild(custClkGrid);
          clkSel.addEventListener('change', () => {
            custClkGrid.style.display = clkSel.value === 'custom' ? 'grid' : 'none';
          });

          let goRulesSel = null;
          if (isGoGame(GAME_ID)) {
            const grRow = document.createElement('div');
            grRow.className = 'bp-onl-row';
            grRow.innerHTML = '<label class="bp-onl-lbl">Go Scoring Rules (Synced)</label>';
            goRulesSel = document.createElement('select');
            goRulesSel.className = 'bp-onl-sel';
            const curLocalRules = normalizeGoRules(hostApi.getGoRules?.(), GAME_ID) || 'chinese';
            [
              ['chinese', 'Chinese (Area · 7.5 Komi)'],
              ['japanese', 'Japanese (Territory · 6.5 Komi)'],
            ].forEach(([v, lbl]) => {
              const o = document.createElement('option');
              o.value = v;
              o.textContent = lbl;
              if (v === curLocalRules) o.selected = true;
              goRulesSel.appendChild(o);
            });
            grRow.appendChild(goRulesSel);
            paneContainer.appendChild(grRow);
          }

          const seatRow = document.createElement('div');
          seatRow.className = 'bp-onl-row';
          seatRow.innerHTML = '<label class="bp-onl-lbl">Your Seat Controller</label>';
          const seatSel = document.createElement('select');
          seatSel.className = 'bp-onl-sel';
          const oHuman = document.createElement('option');
          oHuman.value = 'human';
          oHuman.textContent = 'Human (You)';
          seatSel.appendChild(oHuman);
          appendBuiltinAiOptions(seatSel);
          appendExternalBridgeOption(seatSel);
          if (loadedBotScript) {
            const o = document.createElement('option');
            o.value = 'worker_bot';
            o.textContent = `⚙ Sandboxed Bot (${loadedBotScript.name})`;
            seatSel.appendChild(o);
          }
          seatRow.appendChild(seatSel);
          paneContainer.appendChild(seatRow);

          const hostDiffPicker = createAiDifficultyPicker(() => parseSeatChoice(seatSel.value));
          paneContainer.appendChild(hostDiffPicker.el);
          seatSel.addEventListener('change', () => {
            hostDiffPicker.refresh();
          });

          // Allow Spectators is ON by default across all modes, with Host-configurable cap (1–100)
          const checks = document.createElement('div');
          checks.className = 'bp-onl-checks';
          const chkSpec = document.createElement('input');
          chkSpec.type = 'checkbox';
          chkSpec.checked = true;
          const lblSpec = document.createElement('label');
          lblSpec.appendChild(chkSpec);
          lblSpec.appendChild(document.createTextNode('Allow Spectators'));

          const specCapWrap = document.createElement('label');
          specCapWrap.style.cssText = 'display:inline-flex;align-items:center;gap:5px;font-size:.78rem;color:var(--cream-muted,#cbbba2);';
          specCapWrap.appendChild(document.createTextNode('Max:'));
          const specCapInp = document.createElement('input');
          specCapInp.type = 'number';
          specCapInp.min = '1';
          specCapInp.max = String(MAX_SPECTATORS_LIMIT);
          specCapInp.value = String(MAX_SPECTATORS);
          specCapInp.className = 'bp-onl-inp';
          specCapInp.style.cssText = 'width:62px;padding:3px 6px;font-size:.78rem;text-align:center;';
          specCapInp.setAttribute('aria-label', `Max spectators (1 to ${MAX_SPECTATORS_LIMIT})`);
          specCapWrap.appendChild(specCapInp);
          specCapWrap.appendChild(document.createTextNode(`(1–${MAX_SPECTATORS_LIMIT})`));

          chkSpec.addEventListener('change', () => {
            specCapInp.disabled = !chkSpec.checked;
            specCapWrap.style.opacity = chkSpec.checked ? '1' : '0.45';
          });

          const chkAi = document.createElement('input');
          chkAi.type = 'checkbox';
          chkAi.checked = true;
          const lblAi = document.createElement('label');
          lblAi.appendChild(chkAi);
          lblAi.appendChild(document.createTextNode('Allow AI / Bot Seats'));
          checks.appendChild(lblSpec);
          checks.appendChild(specCapWrap);
          checks.appendChild(lblAi);
          paneContainer.appendChild(checks);

          // Relay Region Selector (Auto Nearest n0 / Pinned n0 Region / Custom Relay)
          const regRow = document.createElement('div');
          regRow.className = 'bp-onl-row';
          regRow.innerHTML = '<label class="bp-onl-lbl">Relay Region (Privacy & Latency)</label>';
          const regSel = document.createElement('select');
          regSel.className = 'bp-onl-sel';
          const autoEst = getAutoRelayEstimate();
          const canLiveProbe = !isMockNet && safeLocalGet(STORAGE_ACK_N0_HOST) === '1' && typeof fetch === 'function';
          const oAuto = document.createElement('option');
          oAuto.value = 'auto';
          if (autoEst.ms !== null) {
            oAuto.textContent = `Auto (Nearest: ${autoEst.relay.label} · ${autoEst.ms} ms)`;
          } else if (autoEst.source === 'session') {
            oAuto.textContent = `Auto (Nearest: ${autoEst.relay.label})`;
          } else {
            oAuto.textContent = `Auto (Nearest: ${autoEst.relay.label} · ${canLiveProbe ? 'checking…' : 'est.'})`;
          }
          regSel.appendChild(oAuto);
          const relayOptionEls = new Map();
          OFFICIAL_N0_RELAYS.forEach((r) => {
            const o = document.createElement('option');
            o.value = r.id;
            const cachedMs = (lastRelayProbe && (Date.now() - lastRelayProbe.ts) < 120000)
              ? lastRelayProbe.rtts?.[r.id]
              : null;
            o.textContent = Number.isFinite(cachedMs)
              ? `Official n0 · ${r.label} (${cachedMs} ms)`
              : `Official n0 · ${r.label}`;
            regSel.appendChild(o);
            relayOptionEls.set(r.id, o);
          });
          const oCustom = document.createElement('option');
          oCustom.value = 'custom';
          oCustom.textContent = 'Custom Relay URL…';
          regSel.appendChild(oCustom);
          regRow.appendChild(regSel);
          paneContainer.appendChild(regRow);

          if (canLiveProbe && (!lastRelayProbe || (Date.now() - lastRelayProbe.ts) >= 60000)) {
            relayProbeAc = typeof AbortController === 'function' ? new AbortController() : null;
            const sig = relayProbeAc ? relayProbeAc.signal : null;
            probeOfficialN0Relays(sig).then((probe) => {
              if (!probe || (sig && sig.aborted) || !oAuto.isConnected) return;
              const best = OFFICIAL_N0_RELAYS.find((r) => r.id === probe.bestId);
              const bestMs = probe.rtts?.[probe.bestId];
              if (best && Number.isFinite(bestMs)) {
                oAuto.textContent = `Auto (Nearest: ${best.label} · ${bestMs} ms)`;
              }
              for (const r of OFFICIAL_N0_RELAYS) {
                const el = relayOptionEls.get(r.id);
                const ms = probe.rtts?.[r.id];
                if (el && Number.isFinite(ms)) {
                  el.textContent = `Official n0 · ${r.label} (${ms} ms)`;
                }
              }
            }).catch(() => {
              if (oAuto.isConnected && oAuto.textContent.includes('checking…')) {
                oAuto.textContent = `Auto (Nearest: ${autoEst.relay.label} · est.)`;
              }
            });
          }

          const custRelayRow = document.createElement('div');
          custRelayRow.className = 'bp-onl-row';
          custRelayRow.style.display = 'none';
          custRelayRow.innerHTML = '<label class="bp-onl-lbl">Custom Relay HTTPS/WSS Origin</label>';
          const custRelayInp = document.createElement('input');
          custRelayInp.className = 'bp-onl-inp';
          custRelayInp.placeholder = OFFICIAL_N0_RELAYS[0].url;
          custRelayRow.appendChild(custRelayInp);
          paneContainer.appendChild(custRelayRow);
          regSel.addEventListener('change', () => {
            custRelayRow.style.display = regSel.value === 'custom' ? 'flex' : 'none';
          });

          const btnCreate = document.createElement('button');
          btnCreate.type = 'button';
          btnCreate.className = 'btn primary';
          btnCreate.textContent = 'Continue →';
          btnCreate.addEventListener('click', () => {
            errEl.textContent = '';
            const seatChoice = parseSeatChoice(seatSel.value);
            if (seatChoice.seatType !== 'human' && !chkAi.checked) {
              errEl.textContent = 'Enable "Allow AI / Bot Seats" to use an AI controller.';
              return;
            }
            let clockCfg = { baseMs: 0, incMs: 0 };
            if (clkSel.value === 'custom') {
              const bm = Math.round(Number(minInp.value || 0) * 60000);
              const im = Math.round(Number(incInp.value || 0) * 1000);
              const vc = validateClockSpec({ baseMs: bm, incMs: im });
              if (!vc.ok) { errEl.textContent = vc.error; return; }
              clockCfg = vc.clockCfg;
            } else {
              const pr = CLOCK_PRESETS.find((p) => p.id === clkSel.value);
              if (pr) clockCfg = { baseMs: pr.baseMs, incMs: pr.incMs };
            }
            let maxSpectators = 0;
            if (chkSpec.checked) {
              const rawCapNum = Number(specCapInp.value);
              if (!Number.isInteger(rawCapNum) || rawCapNum < 1 || rawCapNum > MAX_SPECTATORS_LIMIT) {
                errEl.textContent = `Max spectators must be a whole number between 1 and ${MAX_SPECTATORS_LIMIT}.`;
                return;
              }
              maxSpectators = rawCapNum;
            }
            const hostName = sanitizeDisplayName(nameInp.value, 'Host');
            safeLocalSet(STORAGE_PLAYER_NAME, hostName);
            const hostSeat = sideSel.value === 'rnd' ? (Math.random() < 0.5 ? 1 : 2) : Number(sideSel.value);

            const hostParams = {
              hostName,
              hostSeat,
              hostSeatType: seatChoice.seatType,
              hostAiEngineId: seatChoice.engineId,
              policy: polSel.value,
              allowSpectators: chkSpec.checked,
              maxSpectators,
              allowAiSeats: chkAi.checked,
              clockCfg,
              goRules: goRulesSel ? normalizeGoRules(goRulesSel.value, GAME_ID) : null,
              regionChoice: regSel.value,
              customRelayUrl: custRelayInp.value.trim(),
            };

            const launchHostedRoom = async (validatedCustom, isCancelledFn, clearInFlightFn) => {
              hostApi.setStatus('Binding encrypted iroh QUIC endpoint…', true);
              try {
                await startHostingRoom(hostParams, validatedCustom);
                if (typeof clearInFlightFn === 'function') clearInFlightFn();
                if (typeof isCancelledFn === 'function' && isCancelledFn()) {
                  await leaveRoom({ silent: true, keepPersisted: true });
                  return;
                }
                if (hostParams.hostSeatType === 'bridge_bot') {
                  openBridgePairingModal();
                } else {
                  openInviteModal();
                }
              } catch (e) {
                if (typeof clearInFlightFn === 'function') clearInFlightFn();
                hostApi.setStatus('Failed to host room: ' + String(e?.message || e), false);
                throw e;
              }
            };

            const gateRes = openHostPrivacyGate(hostParams, launchHostedRoom);
            if (!gateRes.ok) {
              errEl.textContent = gateRes.error;
              return;
            }
            if (!gateRes.showedGate) {
              if (lobbyInFlightHost || lobbyClosed) return;
              lobbyInFlightHost = true;
              btnCreate.disabled = true;
              btnCreate.textContent = 'Starting Room…';
              Promise.resolve(
                launchHostedRoom(
                  gateRes.relayValidation || null,
                  () => lobbyClosed,
                  () => { lobbyInFlightHost = false; }
                )
              ).catch((e) => {
                lobbyInFlightHost = false;
                if (lobbyClosed) return;
                btnCreate.disabled = false;
                btnCreate.textContent = 'Continue →';
                errEl.textContent = String(e?.message || e);
              });
            }
          });
          foot.appendChild(btnCreate);
        } else if (curTab === 'join') {
          const row = document.createElement('div');
          row.className = 'bp-onl-row';
          row.innerHTML = '<label class="bp-onl-lbl">Paste Invite Link (#join=...) or Ticket Code (bp1_...)</label>';
          const inp = document.createElement('input');
          inp.className = 'bp-onl-inp';
          inp.placeholder = 'bp1_...';
          row.appendChild(inp);
          paneContainer.appendChild(row);

          const note = document.createElement('div');
          note.className = 'bp-onl-notice';
          note.textContent = 'Tickets are decoded locally first with zero network calls so you can inspect the game, host, clock, and relay server before connecting.';
          paneContainer.appendChild(note);

          const btnInspect = document.createElement('button');
          btnInspect.type = 'button';
          btnInspect.className = 'btn primary';
          btnInspect.textContent = 'Inspect Ticket →';
          btnInspect.addEventListener('click', () => {
            const rawVal = inp.value;
            const res = decodeTicket(rawVal);
            if (!res.ok) {
              errEl.textContent = res.error;
              return;
            }
            const roomFullHint = /[&#]role=spectator(?:&|$)/i.test(rawVal);
            openGuestJoinGate(res.ticket, roomFullHint ? { defaultRole: 'spectator', roomFullHint: true } : {});
          });
          foot.appendChild(btnInspect);
        } else if (curTab === 'bot') {
          const maxMb = Math.round(WORKER_BOT_MAX_BYTES / (1024 * 1024));
          const formatBotByteSize = (n) => {
            const sz = Math.max(0, Math.round(Number(n) || 0));
            if (sz >= 1024 * 1024) return `${(sz / (1024 * 1024)).toFixed(2).replace(/\.?0+$/, '')} MiB`;
            return `${sz.toLocaleString()} bytes`;
          };
          const desc = document.createElement('div');
          desc.className = 'bp-onl-notice';
          desc.textContent = `Load a local JavaScript bot (up to ${maxMb} MiB) speaking BoardPack Bot Protocol v1. Bots execute inside an opaque-origin sandboxed iframe + strict CSP3 Worker (connect-src none; no storage, DOM, or network access) with a ${Math.round(WORKER_BOT_FIRST_TURN_TIMEOUT_MS / 1000)}s first-turn cold-start budget (${Math.round(WORKER_BOT_DEFAULT_TIMEOUT_MS / 1000)}s subsequent turns) and mandatory WASM move-legality & clock enforcement.`;
          paneContainer.appendChild(desc);

          const fileRow = document.createElement('div');
          fileRow.className = 'bp-onl-row';
          fileRow.innerHTML = `<label class="bp-onl-lbl">Select Local Bot Script (.js, max ${maxMb} MiB)</label>`;
          const fileInp = document.createElement('input');
          fileInp.type = 'file';
          fileInp.accept = '.js,.mjs,text/javascript';
          fileInp.className = 'bp-onl-inp';
          fileRow.appendChild(fileInp);
          paneContainer.appendChild(fileRow);

          const curStatus = document.createElement('div');
          curStatus.style.fontSize = '.8rem';
          curStatus.textContent = loadedBotScript
            ? `Loaded bot: ${loadedBotScript.name} (${formatBotByteSize(loadedBotScript.size)}) — ready for Online or Offline seat!`
            : 'No custom bot script loaded yet (see docs/sample_bots/greedy_demo_bot.js).';
          paneContainer.appendChild(curStatus);

          let fileLoadSeq = 0;
          fileInp.addEventListener('change', async () => {
            const f = fileInp.files && fileInp.files[0];
            if (!f) return;
            if (f.size > WORKER_BOT_MAX_BYTES) {
              errEl.textContent = `Bot script exceeds ${maxMb} MiB size limit.`;
              return;
            }
            const seq = ++fileLoadSeq;
            errEl.textContent = '';
            const rawBuf = await f.arrayBuffer();
            if (seq !== fileLoadSeq) return;
            let bytes = new Uint8Array(rawBuf);
            if (bytes.length >= 3 && bytes[0] === 0xEF && bytes[1] === 0xBB && bytes[2] === 0xBF) {
              bytes = bytes.slice(3);
            }
            loadedBotScript = {
              name: sanitizeDisplayName(f.name.replace(/\.m?js$/i, ''), 'CustomBot'),
              bytes,
              size: f.size,
            };
            curStatus.textContent = `Loaded bot: ${loadedBotScript.name} (${formatBotByteSize(f.size)}) ✓`;
          });
        }
        paneContainer.appendChild(errEl);
      };

      tabs.forEach((t) => {
        const b = document.createElement('button');
        b.type = 'button';
        b.className = 'bp-onl-tab';
        b.dataset.t = t.id;
        b.textContent = t.label;
        b.addEventListener('click', () => { curTab = t.id; renderPane(); });
        tabBar.appendChild(b);
      });

      body.appendChild(tabBar);
      body.appendChild(paneContainer);
      renderPane();
    }

    // -------------------------------------------------------------------------
    // Room Lifecycle: Start Hosting, Join as Guest/Spectator, Reload Recovery
    // -------------------------------------------------------------------------
    async function prepareLocalWorkerBotIfSelected(seatType, side) {
      if (localBotRunner) {
        localBotRunner.destroy();
        localBotRunner = null;
      }
      if (seatType !== 'worker_bot') return;
      if (!loadedBotScript) throw new Error('Load a Worker Bot .js script first.');
      localBotRunner = new SandboxedWorkerBotRunner({
        botBytes: loadedBotScript.bytes,
        botName: loadedBotScript.name,
        mountParent: dom.modalMount,
        onError: (msg) => hostApi.setStatus(`Worker Bot error (${msg}) — played fallback legal move.`, false),
      });
      await localBotRunner.init({
        gameId: GAME_ID,
        rows: R,
        cols: C,
        side,
        unsignedMoves: Boolean(hostApi.CFG?.unsignedMoves),
      });
    }

    function setupExternalBridgeForSession(roleLabel, side, irohInfo, engineObj, savedBridgeConfig = null) {
      if (bridgeRunner) {
        bridgeRunner.destroy();
        bridgeRunner = null;
      }
      const goRules = hostEngine ? hostEngine.goRules : clientEngine?.goRules;
      const cfg = normalizeSavedBridgeConfig(savedBridgeConfig);
      bridgeRunner = new ExternalBridgeBotRunner({
        gameId: GAME_ID,
        R,
        C,
        role: roleLabel,
        side,
        goRules,
        mode: cfg ? cfg.mode : 'local_ws',
        ...(cfg && cfg.port ? { port: cfg.port } : {}),
        ...(cfg && cfg.secret ? { secret: cfg.secret } : {}),
        irohEndpointId: irohInfo?.endpointId || '',
        irohRelayUrl: irohInfo?.relayUrl || '',
        irohEnablePkarr: Boolean(irohInfo?.enablePkarr),
        webSocketFactory: hostApi.webSocketFactory,
        getClockSnapshot: () => {
          const clk = getActiveClockObj();
          return clk ? clk.snapshot() : null;
        },
        onStateChange: (st) => {
          if (bridgeModalRefresh) bridgeModalRefresh();
          if (activeDialog && activeDialog.dataset?.bpModal === 'invite') {
            const bEl = activeDialog.querySelector('[data-invite-bridge-badge]');
            if (bEl) {
              bEl.className = st.connected ? 'bp-onl-badge-ok' : 'bp-onl-badge-warn';
              bEl.textContent = st.connected ? `⚡ Bridge Ready: ${st.engineName} ✓` : 'Waiting for External Bridge…';
            }
          }
          if (st.status === 'disconnected') {
            hostApi.setStatus('Bridge disconnected — reconnect with token', false);
          }
          updateCompanionDom();
        },
        onReady: (info) => {
          hostApi.setStatus(`Bridge Ready: ${info.engineName}${info.protocol ? ' (' + info.protocol + ')' : ''}`, false);
          persistCurrentSession();
          if (bridgeModalRefresh) bridgeModalRefresh();
          // Only clear aiTurnLockKey when there isn't an in-flight think already being replayed by bridgeRunner
          if (!bridgeRunner || !bridgeRunner._pendingThink) {
            aiTurnLockKey = '';
          }
          syncShellOnlineState();
          const modalAction = decideBridgeReadyModalAction({
            modalOpen: Boolean(activeDialog && activeDialog.dataset?.bpModal === 'bridge'),
            autoAdvanceOnReady: Boolean(activeDialog && activeDialog.dataset?.autoAdvanceOnReady === '1'),
            isHost: Boolean(hostEngine),
            hasGuest: Boolean(hostEngine && hostEngine.guestProfile),
          });
          if (modalAction === 'open_invite') {
            openInviteModal();
          } else if (modalAction === 'close') {
            closeActiveDialog();
          }
        },
        onError: (err) => {
          const code = err?.code || 'BRIDGE_ERROR';
          const msg = err?.message || 'External bridge error';
          hostApi.setStatus(`External Bridge error [${code}]: ${msg}`, false);
          if (bridgeModalRefresh) bridgeModalRefresh();
          showOfferBanner(
            `External Bridge error (${code}): ${msg}`,
            () => openBridgePairingModal(),
            () => {},
            'Open Bridge',
            'Dismiss'
          );
          updateCompanionDom();
        },
        onResign: () => {
          if (!isSessionActive() || isSessionEnded() || getMyRole() !== 'player') return;
          hostApi.setStatus('External Bridge resigned.', false);
          if (hostEngine) hostEngine.resignHost();
          else if (clientEngine) clientEngine.sendResign();
        },
      });
      if (engineObj && typeof engineObj.setBridgeIncomingHandler === 'function') {
        engineObj.setBridgeIncomingHandler((conn, stream, hello) => (
          bridgeRunner ? bridgeRunner.handleIrohIncoming(conn, stream, hello) : false
        ));
      }
      sendBridgeInit();
      bridgeRunner.start();
      persistCurrentSession();
    }

    async function startHostingRoom(hostParams, validatedCustom, savedRestore = null) {
      await leaveRoom({ silent: true, keepPersisted: true });
      const chosenHostCtrl = hostParams.hostSeatType || 'human';
      localController = chosenHostCtrl;
      const wireHostSeatType = chosenHostCtrl === 'bridge_bot' ? 'native_bot' : chosenHostCtrl;
      const hostAiEngineId = savedRestore?.localAiEngineId || hostParams.hostAiEngineId || null;
      if (chosenHostCtrl === 'builtin_ai' && hostAiEngineId) {
        localAiEngineId = hostAiEngineId;
        hostApi.setSelectedOnlineEngine?.(localAiEngineId);
      }
      await prepareLocalWorkerBotIfSelected(chosenHostCtrl, hostParams.hostSeat);

      const hostGoRules = normalizeGoRules(
        savedRestore?.goRules !== undefined ? savedRestore.goRules : (hostParams.goRules !== undefined ? hostParams.goRules : hostApi.getGoRules?.()),
        GAME_ID
      );
      if (hostGoRules) {
        hostApi.setGoRules?.(hostGoRules);
      }

      if (!savedRestore) {
        hostApi.applyOnlineSnapshot({
          moveHistory: [],
          matchEnded: false,
          ...(hostGoRules ? { goRules: hostGoRules } : {}),
        });
      }

      hostEngine = new MatchRoomHost({
        transport,
        gameId: GAME_ID,
        R,
        C,
        boardDriver,
        hostName: hostParams.hostName,
        hostSeat: hostParams.hostSeat,
        hostSeatType: wireHostSeatType,
        policy: hostParams.policy,
        allowSpectators: hostParams.allowSpectators,
        maxSpectators: hostParams.maxSpectators,
        allowAiSeats: hostParams.allowAiSeats,
        clockCfg: hostParams.clockCfg,
        goRules: hostGoRules,
        onEvent: handleEngineEvent,
      });

      if (savedRestore) {
        hostApi.applyOnlineSnapshot({
          moveHistory: savedRestore.moveHistory || [],
          matchEnded: false,
          ...(hostGoRules ? { goRules: hostGoRules } : {}),
        });
        hostEngine.restorePersistedState(savedRestore);
      }

      let relayMode = 'default';
      let customRelayUrl = '';
      let enablePkarr = true;
      let enforceV3 = true;

      if (hostParams.regionChoice === 'custom' && validatedCustom) {
        relayMode = 'custom';
        customRelayUrl = validatedCustom.canonicalUrl;
        enablePkarr = Boolean(validatedCustom.isOfficialN0);
        enforceV3 = Boolean(validatedCustom.isOfficialN0);
      } else if (hostParams.regionChoice && hostParams.regionChoice !== 'auto') {
        const pinned = OFFICIAL_N0_RELAYS.find((r) => r.id === hostParams.regionChoice);
        if (pinned) {
          relayMode = 'custom';
          customRelayUrl = pinned.url;
          enablePkarr = false;
          enforceV3 = true;
        }
      }

      if (savedRestore && typeof savedRestore.enablePkarr === 'boolean') {
        enablePkarr = Boolean(validatedCustom?.isOfficialN0 && savedRestore.enablePkarr);
      }

      try {
        await hostEngine.start({
          relayMode,
          customRelayUrl,
          secretKeyHex: savedRestore?.secretKeyHex || '',
          enablePkarr,
          enforceV3,
        });
      } catch (err) {
        const he = hostEngine;
        hostEngine = null;
        if (localBotRunner) {
          localBotRunner.destroy();
          localBotRunner = null;
        }
        if (he) await he.close();
        syncShellOnlineState();
        throw err;
      }

      if (hostEngine.relayInfo?.isOfficialN0 && hostEngine.relayInfo?.regionInfo?.id) {
        safeSessionSet(STORAGE_LAST_N0_RELAY, hostEngine.relayInfo.regionInfo.id);
      }

      if (localController === 'bridge_bot') {
        setupExternalBridgeForSession('host', hostEngine.hostSeat, {
          endpointId: hostEngine.endpoint?.id() || '',
          relayUrl: hostEngine.relayInfo?.canonicalUrl || '',
          enablePkarr: hostEngine.enablePkarr,
        }, hostEngine, hostParams.bridgeConfig || savedRestore?.bridgeConfig || null);
      } else {
        persistCurrentSession();
      }

      startHostPersistHeartbeat();

      activeChatChan = 'match';
      unreadCount = 0;
      syncUnreadBadges();
      renderChatChannelBar();
      renderChatMessages();
      if (savedRestore?.matchEnded && savedRestore.endInfo) {
        hostApi.applyMatchEnd(savedRestore.endInfo);
        syncShellOnlineState({ matchEnded: true });
      } else {
        syncShellOnlineState();
        hostApi.setStatus(
          savedRestore
            ? 'Room restored — awaiting opponent auto-reconnect…'
            : (localController === 'bridge_bot'
              ? 'Waiting for External Bridge… (open Bridge Pairing to connect)'
              : 'Room open — share invite link to start!'),
          false
        );
      }
      hostApi.openChatTab?.({ silent: true });
    }

    async function startClientJoin(decodedTicket, opts) {
      await leaveRoom({ silent: true, keepPersisted: true });
      const chosenGuestCtrl = opts.role === 'player' ? (opts.seatType || 'human') : 'human';
      localController = chosenGuestCtrl;
      const wireGuestSeatType = chosenGuestCtrl === 'bridge_bot' ? 'native_bot' : chosenGuestCtrl;
      if (opts.role === 'player' && chosenGuestCtrl === 'builtin_ai' && opts.aiEngineId) {
        localAiEngineId = opts.aiEngineId;
        hostApi.setSelectedOnlineEngine?.(localAiEngineId);
      }

      hostApi.setStatus(`Connecting to ${decodedTicket.hostName}'s room via ${decodedTicket.relayHost}…`, true);
      const myClient = new MatchPeerClient({
        transport,
        ticket: decodedTicket,
        role: opts.role,
        seatType: wireGuestSeatType,
        displayName: opts.displayName,
        resumeToken: opts.resumeToken || null,
        secretKeyHex: opts.secretKeyHex || '',
        boardDriver,
        onEvent: handleEngineEvent,
      });
      clientEngine = myClient;

      try {
        await myClient.connect();
        if (clientEngine !== myClient || myClient.closed) {
          throw new Error('Join cancelled');
        }
        if (opts.role === 'player' && chosenGuestCtrl === 'worker_bot') {
          await prepareLocalWorkerBotIfSelected('worker_bot', myClient.assignedSeat);
          if (clientEngine !== myClient || myClient.closed) {
            throw new Error('Join cancelled');
          }
        } else if (opts.role === 'player' && chosenGuestCtrl === 'bridge_bot') {
          const guestRelay = myClient.endpoint?.homeRelay() || decodedTicket.relayUrl;
          setupExternalBridgeForSession('guest', myClient.assignedSeat, {
            endpointId: myClient.endpoint?.id() || '',
            relayUrl: guestRelay,
            enablePkarr: false,
          }, myClient, opts.bridgeConfig || null);
        } else {
          persistCurrentSession();
        }
      } catch (err) {
        if (clientEngine === myClient) {
          clientEngine = null;
          localController = 'human';
          if (localBotRunner) {
            localBotRunner.destroy();
            localBotRunner = null;
          }
          if (bridgeRunner) {
            bridgeRunner.destroy();
            bridgeRunner = null;
          }
        }
        await myClient.close();
        syncShellOnlineState();
        throw err;
      }

      activeChatChan = opts.role === 'spectator' && clientEngine.policy === 'fair' && !clientEngine.matchEnded
        ? 'spectator'
        : 'match';
      unreadCount = 0;
      syncUnreadBadges();
      renderChatChannelBar();
      renderChatMessages();
      syncShellOnlineState();
      hostApi.openChatTab?.({ silent: true });
      if (localController === 'bridge_bot') {
        hostApi.setStatus('Waiting for External Bridge… (open Bridge Pairing to connect)', false);
      } else if (isMatchAwaitingStart()) {
        hostApi.setStatus(`Waiting for ${decodedTicket.hostName} to start the match…`, false);
      } else {
        hostApi.setStatus(
          opts.role === 'spectator'
            ? `Spectating ${decodedTicket.hostName}'s room.`
            : `Connected as Seat ${clientEngine.assignedSeat}!`,
          false
        );
      }
    }

    async function leaveRoom(opts = {}) {
      stopHostPersistHeartbeat();
      hideOfferBanner();
      localPendingRematch = null;
      incomingRematchOffer = null;
      lastRematchNotice = null;
      opponentLeftInfo = null;
      unreadCount = 0;
      syncUnreadBadges();
      aiTurnLockKey = '';
      localController = 'human';
      if (!opts.keepPersisted) {
        safeSessionRemove(SESSION_KEY);
        safeSessionRemove(WORKER_BOT_SESSION_KEY);
      }
      if (localBotRunner) {
        localBotRunner.destroy();
        localBotRunner = null;
      }
      if (bridgeRunner) {
        bridgeRunner.destroy();
        bridgeRunner = null;
      }
      bridgeModalRefresh = null;
      const h = hostEngine;
      const c = clientEngine;
      hostEngine = null;
      clientEngine = null;
      // Detach shell state synchronously BEFORE awaiting transport close so local actions never race!
      if (opts.toOffline) {
        hostApi.detachToOffline?.();
      }
      if (!opts.silent) {
        syncShellOnlineState();
        hostApi.setStatus('Left online room — local play active.', false);
      }
      if (h) await (opts.silent ? h.close() : h.closeGracefully());
      if (c) await (opts.silent ? c.close() : c.leaveGracefully());
    }

    // Synchronous detach confirmation (works identically with sync `if (!confirmDetachIfOnline())` or `await`!)
    function confirmDetachIfOnline(actionDesc = 'Switching to local offline mode') {
      if (!isSessionActive()) return true;
      const ok = confirmFn(`${actionDesc} will leave the connected online room. Detach into local offline analysis?`);
      if (!ok) return false;
      leaveRoom({ toOffline: true });
      return true;
    }

    function onLocalMove(moveId) {
      if (!isSessionActive() || isSessionEnded()) return false;
      if (hostEngine) {
        const res = hostEngine.submitHostMove(moveId);
        return Boolean(res && res.ok);
      }
      if (clientEngine) {
        const res = clientEngine.submitLocalMove(moveId);
        return Boolean(res && res.ok);
      }
      return false;
    }

    function acceptIncomingRematch() {
      if (!isSessionActive() || !isSessionEnded() || getMyRole() !== 'player') return;
      incomingRematchOffer = null;
      localPendingRematch = null;
      lastRematchNotice = null;
      hideOfferBanner();
      if (hostEngine) {
        hostEngine.respondRematchFromHost(true);
      } else if (clientEngine) {
        clientEngine.sendRematchResponse(true);
      }
      syncShellOnlineState();
    }

    function declineIncomingRematch() {
      if (!isSessionActive() || !isSessionEnded() || getMyRole() !== 'player') return;
      incomingRematchOffer = null;
      lastRematchNotice = null;
      hideOfferBanner();
      if (hostEngine) {
        hostEngine.respondRematchFromHost(false);
      } else if (clientEngine) {
        clientEngine.sendRematchResponse(false);
      }
      hostApi.setStatus('Rematch offer declined.', false);
      syncShellOnlineState();
    }

    function cancelOutgoingRematch() {
      if (!isSessionActive() || !isSessionEnded() || getMyRole() !== 'player' || !localPendingRematch) return;
      localPendingRematch = null;
      lastRematchNotice = null;
      if (hostEngine) {
        hostEngine.cancelRematchFromHost();
      } else if (clientEngine) {
        clientEngine.sendRematchCancel();
      }
      hostApi.setStatus('Rematch request cancelled.', false);
      syncShellOnlineState();
    }

    function offerOrAcceptRematch(swapSides) {
      if (!isSessionActive() || !isSessionEnded() || getMyRole() !== 'player') return;
      if (opponentLeftInfo) {
        hostApi.setStatus(opponentLeftInfo.message || 'Opponent is unavailable for a rematch.', false);
        syncShellOnlineState();
        return;
      }
      if (typeof swapSides !== 'boolean') {
        const hasIncoming = Boolean(
          incomingRematchOffer || (hostEngine && hostEngine.pendingRematch[hostEngine.guestSeat])
        );
        if (hasIncoming) {
          acceptIncomingRematch();
          return;
        }
        swapSides = false;
      }

      const sw = Boolean(swapSides);
      const sideTxt = sw ? 'Swap Sides' : 'Same Sides';
      const oppName = getOpponentDisplayName();

      if (hostEngine) {
        if (localPendingRematch && localPendingRematch.swapSides === sw) return;
        lastRematchNotice = null;
        const res = hostEngine.offerRematchFromHost(sw);
        if (res?.outcome === 'opponent_unavailable') {
          const perm = Boolean(res.permanent);
          const msg = perm
            ? `${oppName} left the room — rematch unavailable.`
            : `${oppName} disconnected — waiting for reconnect…`;
          opponentLeftInfo = { permanent: perm, reason: perm ? 'left' : 'disconnected', name: oppName, message: msg };
          hostApi.setStatus(msg, false);
          syncShellOnlineState();
          return;
        }
        if (res?.outcome === 'started') return;
        if (res?.outcome === 'duplicate') {
          syncShellOnlineState();
          return;
        }
        return;
      }

      if (clientEngine) {
        if (incomingRematchOffer) {
          if (incomingRematchOffer.swapSides === sw) {
            acceptIncomingRematch();
            return;
          }
          // Deliberate counter-offer: decline incoming offer cleanly (marked counter) and send opposite side choice
          incomingRematchOffer = null;
          lastRematchNotice = null;
          hideOfferBanner();
          localPendingRematch = { swapSides: sw };
          clientEngine.sendRematchResponse(false, { counter: true });
          clientEngine.sendRematchOffer(sw);
          hostApi.setStatus(`Rematch counter-offer sent (${sideTxt}) — waiting for ${oppName}…`, false);
          syncShellOnlineState();
          return;
        }
        if (localPendingRematch && localPendingRematch.swapSides === sw) return;
        const updating = Boolean(localPendingRematch);
        lastRematchNotice = null;
        localPendingRematch = { swapSides: sw };
        clientEngine.sendRematchOffer(sw);
        hostApi.setStatus(`Rematch offer ${updating ? 'updated' : 'sent'} (${sideTxt}) — waiting for ${oppName}…`, false);
        syncShellOnlineState();
      }
    }

    // -------------------------------------------------------------------------
    // Wire DOM Buttons, Visibility Wakeup, Hash Listener & Session Resume
    // -------------------------------------------------------------------------
    if (btnOnlineStart) {
      btnOnlineStart.addEventListener('click', () => startMatchNow());
    }
    if (btnOnlineBridge) {
      btnOnlineBridge.addEventListener('click', () => openBridgePairingModal());
    }
    if (btnOnlineRematch) {
      btnOnlineRematch.addEventListener('click', () => {
        if (incomingRematchOffer) acceptIncomingRematch();
        else if (localPendingRematch) cancelOutgoingRematch();
        else offerOrAcceptRematch(false);
      });
    }
    if (btnOnlineRematchSwap) {
      btnOnlineRematchSwap.addEventListener('click', () => offerOrAcceptRematch(true));
    }
    if (dom.btnOnlineInvite) dom.btnOnlineInvite.addEventListener('click', () => openInviteModal());
    if (dom.btnOnlineChat) {
      dom.btnOnlineChat.addEventListener('click', () => {
        unreadCount = 0;
        syncUnreadBadges();
        hostApi.openChatTab?.();
        renderChatMessages();
      });
    }
    if (dom.btnOnlineTakeback) {
      dom.btnOnlineTakeback.addEventListener('click', () => {
        if (hostEngine) {
          const r = hostEngine.requestTakebackFromHost();
          if (r.ok) hostApi.setStatus('Takeback requested — waiting for opponent…', false);
        } else if (clientEngine) {
          clientEngine.sendTakebackRequest();
          hostApi.setStatus('Takeback requested — waiting for opponent…', false);
        }
      });
    }
    if (dom.btnOnlineDraw) {
      dom.btnOnlineDraw.addEventListener('click', () => {
        if (hostEngine) {
          const r = hostEngine.offerDrawFromHost();
          if (r.ok && !r.agreed) hostApi.setStatus('Draw offer sent.', false);
          else if (!r.ok && r.reason === 'ALREADY_OFFERED_THIS_PLY') hostApi.setStatus('Already offered a draw this turn.', false);
        } else if (clientEngine) {
          clientEngine.sendDrawOffer();
          hostApi.setStatus('Draw offer sent.', false);
        }
      });
    }
    if (dom.btnOnlineResign) {
      dom.btnOnlineResign.addEventListener('click', () => {
        if (!isSessionActive() || isSessionEnded() || getMyRole() !== 'player') return;
        if (!confirmFn('Resign this match?')) return;
        if (hostEngine) hostEngine.resignHost();
        else if (clientEngine) clientEngine.sendResign();
      });
    }
    if (dom.btnOnlineLeave) {
      dom.btnOnlineLeave.addEventListener('click', () => {
        if (!isSessionActive()) return;
        if (!isSessionEnded() && getMyRole() === 'player') {
          if (!confirmFn('Leave this live online room? (Your clock keeps running unless you return.)')) return;
        }
        leaveRoom({ toOffline: true });
      });
    }

    if (dom.chatChanBar) {
      dom.chatChanBar.addEventListener('click', (e) => {
        const btn = e.target && typeof e.target.closest === 'function' ? e.target.closest('[data-chan]') : null;
        if (!btn || btn.disabled) return;
        const ch = btn.getAttribute('data-chan');
        if (ch === 'match' || ch === 'spectator') {
          activeChatChan = ch;
          renderChatChannelBar();
          renderChatMessages();
        }
      });
    }
    if (dom.tabBtnChat) {
      dom.tabBtnChat.addEventListener('click', () => {
        unreadCount = 0;
        syncUnreadBadges();
        renderChatMessages();
      });
    }
    if (dom.btnChatMute) {
      dom.btnChatMute.addEventListener('click', () => {
        chatMuted = !chatMuted;
        dom.btnChatMute.textContent = chatMuted ? 'Unmute' : 'Mute';
        dom.btnChatMute.setAttribute('aria-pressed', chatMuted ? 'true' : 'false');
        renderChatMessages();
      });
    }
    if (dom.chatForm) {
      dom.chatForm.addEventListener('submit', (e) => {
        e.preventDefault();
        if (!dom.chatInput || !isSessionActive()) return;
        if (clientEngine && clientEngine.roomClosedByHost) return;
        const txt = dom.chatInput.value;
        if (!txt.trim()) return;
        if (hostEngine) {
          const r = hostEngine.sendChatFromHost('match', txt);
          if (!r.ok && r.error) hostApi.setStatus(r.error, false);
          else dom.chatInput.value = '';
        } else if (clientEngine) {
          const sendChan = (clientEngine.role === 'spectator' && clientEngine.policy === 'fair' && !clientEngine.matchEnded && !clientEngine.bothSeatsAreBots())
            ? 'spectator'
            : 'match';
          if (clientEngine.sendChat(sendChan, txt)) dom.chatInput.value = '';
        }
      });
    }

    if (typeof document !== 'undefined') {
      document.addEventListener('visibilitychange', () => {
        if (!document.hidden && isSessionActive()) {
          renderClockBadges();
          ensureClockTicker();
        }
      });
    }

    function checkUrlHashAndSessionBoot() {
      if (typeof location === 'undefined') return;
      if (location.hash && location.hash.startsWith('#join=')) {
        const rawHash = location.hash;
        // Immediately scrub #join= ticket from URL bar / history / screen-share
        try {
          history.replaceState(null, '', location.pathname + location.search);
        } catch (_) {}
        const res = decodeTicket(rawHash);
        if (!res.ok) {
          hostApi.setStatus('Invalid invite link: ' + res.error, false);
          return;
        }
        const roomFullHint = /[&#]role=spectator(?:&|$)/i.test(rawHash);
        // NEVER auto-connect — always display explicit Privacy / Join Gate!
        openGuestJoinGate(res.ticket, roomFullHint ? { defaultRole: 'spectator', roomFullHint: true } : {});
        return;
      }

      const rawSaved = safeSessionGet(SESSION_KEY);
      if (!rawSaved) return;
      let saved;
      try { saved = JSON.parse(rawSaved); } catch (_) { safeSessionRemove(SESSION_KEY); return; }
      if (!isPlainObject(saved) || saved.gameId !== GAME_ID) return;

      if (saved.role === 'host' && isValidHex64(saved.secretKeyHex)) {
        const ageMs = Date.now() - (saved.lastCheckpointWallMs || 0);
        if (ageMs > HOST_RELOAD_WINDOW_MS) {
          safeSessionRemove(SESSION_KEY);
          safeSessionRemove(WORKER_BOT_SESSION_KEY);
          return;
        }
        showOfferBanner(
          'Previous hosted room found in this tab — restore room & EndpointId?',
          () => {
            if (!loadedBotScript) {
              const restoredScript = restoreWorkerBotScript();
              if (restoredScript) loadedBotScript = restoredScript;
            }
            const restored = resolveRestoredSessionController(saved, Boolean(loadedBotScript));
            const rv = saved.relayUrl ? validateRelayUrl(saved.relayUrl) : null;
            startHostingRoom(
              {
                hostName: saved.hostName || 'Host',
                hostSeat: saved.hostSeat || 1,
                hostSeatType: restored.localController,
                hostAiEngineId: restored.localAiEngineId,
                bridgeConfig: restored.bridgeConfig,
                policy: saved.policy || 'fair',
                allowSpectators: saved.allowSpectators !== false,
                maxSpectators: saved.maxSpectators,
                allowAiSeats: saved.allowAiSeats !== false,
                clockCfg: saved.clockCfg || { baseMs: 0, incMs: 0 },
                goRules: saved.goRules,
                regionChoice: 'custom',
                customRelayUrl: saved.relayUrl,
              },
              rv && rv.ok ? rv : null,
              saved
            ).then(() => {
              if (restored.workerScriptMissing) {
                hostApi.setStatus('Room restored — Worker Bot script could not be reloaded after refresh; continuing as Human.', false);
              }
            }).catch((e) => hostApi.setStatus('Room restore failed: ' + e.message, false));
          },
          () => {
            safeSessionRemove(SESSION_KEY);
            safeSessionRemove(WORKER_BOT_SESSION_KEY);
          },
          'Restore Hosted Room',
          'Discard'
        );
      } else if ((saved.role === 'player' || saved.role === 'spectator') && saved.ticket) {
        const dec = decodeTicket(saved.ticket);
        if (!dec.ok) {
          safeSessionRemove(SESSION_KEY);
          safeSessionRemove(WORKER_BOT_SESSION_KEY);
          return;
        }
        // Never auto-connect custom relays without explicit click; show 1-click Reconnect banner!
        showOfferBanner(
          `Disconnected from ${dec.ticket.hostName}'s room — reconnect & resync?`,
          () => {
            if (!loadedBotScript) {
              const restoredScript = restoreWorkerBotScript();
              if (restoredScript) loadedBotScript = restoredScript;
            }
            const restored = resolveRestoredSessionController(saved, Boolean(loadedBotScript));
            const guestSecretHex = restored.shouldReuseGuestSecretKey ? (saved.secretKeyHex || '') : '';
            if (!dec.ticket.isOfficialN0) {
              openGuestJoinGate(dec.ticket, {
                defaultRole: saved.role,
                defaultName: saved.displayName || (saved.role === 'spectator' ? 'Anonymous' : 'Player'),
                defaultSeatType: encodeSeatChoice(restored.localController, restored.localAiEngineId),
                defaultAiEngineId: restored.localAiEngineId,
                bridgeConfig: restored.bridgeConfig,
                resumeToken: saved.sessionToken || null,
                secretKeyHex: guestSecretHex,
              });
              return;
            }
            startClientJoin(dec.ticket, {
              role: saved.role,
              seatType: restored.localController,
              aiEngineId: restored.localAiEngineId,
              bridgeConfig: restored.bridgeConfig,
              displayName: saved.displayName || (saved.role === 'spectator' ? 'Anonymous' : 'Player'),
              resumeToken: saved.sessionToken || null,
              secretKeyHex: guestSecretHex,
            }).then(() => {
              if (restored.workerScriptMissing) {
                hostApi.setStatus('Reconnected — Worker Bot script could not be reloaded after refresh; continuing as Human.', false);
              }
            }).catch((e) => hostApi.setStatus('Reconnect failed: ' + e.message, false));
          },
          () => {
            safeSessionRemove(SESSION_KEY);
            safeSessionRemove(WORKER_BOT_SESSION_KEY);
          },
          'Reconnect',
          'Dismiss'
        );
      }
    }

    if (typeof window !== 'undefined') {
      const onSessionUnloadCheckpoint = () => {
        if ((hostEngine && !hostEngine.closed) || (clientEngine && !clientEngine.closed)) {
          persistCurrentSession();
        }
      };
      window.addEventListener('pagehide', onSessionUnloadCheckpoint);
      window.addEventListener('beforeunload', onSessionUnloadCheckpoint);
      window.addEventListener('hashchange', () => {
        if (location.hash && location.hash.startsWith('#join=')) {
          checkUrlHashAndSessionBoot();
        }
      });
    }

    queueMicrotask(checkUrlHashAndSessionBoot);

    const ctrl = {
      openLobby,
      openInviteModal,
      openBridgePairingModal,
      getBridgeRunner: () => bridgeRunner,
      startMatch: startMatchNow,
      onLocalMove,
      submitLocalMove: onLocalMove,
      confirmDetachIfOnline,
      offerOrAcceptRematch,
      acceptIncomingRematch,
      declineIncomingRematch,
      cancelOutgoingRematch,
      leaveRoom,
      onDifficultyChanged: () => {
        if (isSessionActive() && getMyRole() === 'player' && getMySeatType() === 'builtin_ai') {
          syncShellOnlineState();
        }
      },
      isActive: isSessionActive,
      isMatchEnded: isSessionEnded,
      getTransport: () => transport,
    };
    return ctrl;
  }

  return {
    ALPN,
    PROTO_VERSION,
    BRIDGE_PROTO_VERSION,
    BRIDGE_PORT_MIN,
    BRIDGE_PORT_MAX,
    BRIDGE_EPHEMERAL_MIN,
    BRIDGE_EPHEMERAL_MAX,
    MAX_FRAME_BYTES,
    MIN_FRAME_BYTES,
    MAX_TICKET_CHARS,
    MAX_SPECTATORS,
    MAX_SPECTATORS_LIMIT,
    WORKER_BOT_MAX_BYTES,
    WORKER_BOT_DEFAULT_TIMEOUT_MS,
    WORKER_BOT_FIRST_TURN_TIMEOUT_MS,
    WORKER_BOT_SPAWN_TIMEOUT_MS,
    ERR_CODES,
    OFFICIAL_N0_RELAYS,
    estimateNearestN0Relay,
    GAME_HTML_MAP,
    GO_GAME_IDS,
    isGoGame,
    normalizeGoRules,
    validateGoRulesSpec,
    formatGoRulesLabel,
    CLOCK_PRESETS,
    sanitizeDisplayName,
    sanitizeChatText,
    validateRelayUrl,
    classifyRelayRegion,
    validateClockSpec,
    encodeTicket,
    decodeTicket,
    suggestBridgeProtocol,
    shouldAutoDeclineOffer,
    getBridgeEngineHint,
    decideBridgeReadyModalAction,
    shouldHideBuiltinEngineUi,
    shouldHideDifficultyCardUi,
    isBotSeatType,
    areBothSeatsBots,
    normalizeSavedBridgeConfig,
    resolveRestoredSessionController,
    validateLocalBridgeWsUrl,
    parseLocalBridgeInput,
    encodeLocalBridgeToken,
    decodeLocalBridgeToken,
    encodeIrohBridgeToken,
    decodeIrohBridgeToken,
    ProtocolFrameError,
    encodeFrame,
    validateFrameLength,
    readNextFrame,
    TurnClockAuthority,
    formatClockMs,
    FairPlayChatStore,
    computeTakebackTargetPly,
    MockBroadcastTransport,
    IrohWasmTransport,
    MatchRoomHost,
    MatchPeerClient,
    probeRoomStatus,
    SandboxedWorkerBotRunner,
    buildOpaqueIframeBotSrcdoc,
    ExternalBridgeBotRunner,
    attach,
  };
});
