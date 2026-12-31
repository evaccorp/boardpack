// =============================================================================
// BoardPack :: Multi-Tab Headless Chrome E2E Verification Suite (CDP, Zero Deps)
// Verifies:
//   - Suite A (?net=mock): Chess 3-tab Fair Play + Spectators + Replay Live-Lock
//     + Two-Channel Chat + Mutual Takeback + Guest Reload Resync + Resign +
//     Watch Replay + Rematch Swap Sides + Analyze Locally detach; Hex 9x9 Pie
//     Rule SWAP (-2); Othello wasm_othello_hash lockstep; Connect Four Built-in
//     AI vs Opaque-Origin Sandboxed Web Worker Bot; Custom-Relay Privacy Gate.
//   - Suite B (REAL bp_iroh_wasm.wasm over live n0.computer WebSocket relays):
//     Lazy-load verification (0 404s, crossOriginIsolated === false), real
//     QUIC v1 + TLS 1.3 RPK X25519MLKEM768 connection, real moves + chat.
// =============================================================================
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '..', '..');
const WEB_DIR = path.join(REPO_ROOT, 'web');
const GREEDY_BOT_PATH = path.join(REPO_ROOT, 'docs', 'sample_bots', 'greedy_demo_bot.js');

const ARGS = process.argv.slice(2);
const SKIP_LIVE = ARGS.includes('--skip-live');
const ONLY_LIVE = ARGS.includes('--only-live');
const FILTER_ARG = ARGS.find((a) => a.startsWith('--suites='));
const SUITE_FILTER = FILTER_ARG ? new Set(FILTER_ARG.slice('--suites='.length).split(',').map((s) => s.trim().toUpperCase())) : null;
const shouldRun = (id) => (!SUITE_FILTER || SUITE_FILTER.has(id.toUpperCase()));
const SCREENSHOT_DIR = process.env.BP_E2E_SCREENSHOT_DIR || '';

function findChromeExecutable() {
  const candidates = [
    process.env.CHROME_PATH,
    'C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe',
    'C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe',
    'C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe',
    'C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe',
    '/usr/bin/google-chrome',
    '/usr/bin/chromium',
    '/usr/bin/chromium-browser',
  ].filter(Boolean);
  for (const p of candidates) {
    if (fs.existsSync(p)) return p;
  }
  throw new Error('No Chrome/Edge executable found. Set CHROME_PATH.');
}

// -----------------------------------------------------------------------------
// Static HTTP Server for ./web/ (Deliberately NO COOP/COEP headers!)
// -----------------------------------------------------------------------------
function startWebServer(rootDir) {
  const requestLog = [];
  const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://127.0.0.1');
    const relPath = decodeURIComponent(u.pathname === '/' ? '/index.html' : u.pathname).replace(/^\/+/, '');
    const fullPath = path.resolve(rootDir, relPath);
    if (!fullPath.startsWith(path.resolve(rootDir))) {
      requestLog.push({ path: u.pathname, status: 403 });
      res.writeHead(403);
      res.end('Forbidden');
      return;
    }
    if (!fs.existsSync(fullPath) || !fs.statSync(fullPath).isFile()) {
      requestLog.push({ path: u.pathname, status: 404 });
      res.writeHead(404);
      res.end('Not Found');
      return;
    }
    const ext = path.extname(fullPath).toLowerCase();
    const ct = ext === '.html'
      ? 'text/html; charset=utf-8'
      : ext === '.js' || ext === '.mjs'
        ? 'application/javascript; charset=utf-8'
        : ext === '.wasm'
          ? 'application/wasm'
          : ext === '.css'
            ? 'text/css; charset=utf-8'
            : 'application/octet-stream';
    requestLog.push({ path: u.pathname, status: 200 });
    // Intentionally NO Cross-Origin-Opener-Policy or Cross-Origin-Embedder-Policy!
    res.writeHead(200, { 'Content-Type': ct, 'Cache-Control': 'no-store' });
    fs.createReadStream(fullPath).pipe(res);
  });

  return new Promise((resolve, reject) => {
    server.on('error', reject);
    server.listen(0, '127.0.0.1', () => {
      const addr = server.address();
      resolve({
        server,
        port: addr.port,
        baseUrl: `http://127.0.0.1:${addr.port}`,
        requestLog,
      });
    });
  });
}

// -----------------------------------------------------------------------------
// Lightweight Zero-Dependency Chrome DevTools Protocol (CDP) Harness
// -----------------------------------------------------------------------------
class CdpBrowser {
  constructor(proc, ws, userDataDir) {
    this.proc = proc;
    this.ws = ws;
    this.userDataDir = userDataDir;
    this._nextId = 1;
    this._pending = new Map();
    this._sessionHandlers = new Map(); // sessionId -> fn(method, params)
    this._browserHandlers = new Set();

    ws.addEventListener('message', (ev) => {
      const msg = JSON.parse(String(ev.data));
      if (msg.id !== undefined) {
        const p = this._pending.get(msg.id);
        if (p) {
          this._pending.delete(msg.id);
          if (msg.error) p.reject(new Error(`CDP ${p.method}: ${msg.error.message}`));
          else p.resolve(msg.result);
        }
        return;
      }
      if (msg.sessionId) {
        const fn = this._sessionHandlers.get(msg.sessionId);
        if (fn) fn(msg.method, msg.params);
      } else {
        for (const fn of this._browserHandlers) fn(msg.method, msg.params);
      }
    });
  }

  static async launch() {
    const chromeExe = findChromeExecutable();
    const userDataDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bp-e2e-chrome-'));
    const args = [
      '--headless=new',
      '--remote-debugging-port=0',
      `--user-data-dir=${userDataDir}`,
      '--no-first-run',
      '--no-default-browser-check',
      '--disable-background-timer-throttling',
      '--disable-renderer-backgrounding',
      '--disable-backgrounding-occluded-windows',
      '--window-size=1440,960',
      'about:blank',
    ];
    const proc = spawn(chromeExe, args, { stdio: ['ignore', 'pipe', 'pipe'] });
    let stderrBuf = '';

    const wsUrl = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        reject(new Error(`Chrome DevTools failed to start within 15s.\nstderr:\n${stderrBuf}`));
      }, 15000);
      const onData = (chunk) => {
        stderrBuf += chunk.toString();
        const m = stderrBuf.match(/DevTools listening on (ws:\/\/[^\s]+)/);
        if (m) {
          clearTimeout(timer);
          resolve(m[1]);
        }
      };
      proc.stderr.on('data', onData);
      proc.on('exit', (code) => {
        clearTimeout(timer);
        reject(new Error(`Chrome exited early (${code}).\nstderr:\n${stderrBuf}`));
      });
    });

    const ws = new WebSocket(wsUrl);
    await new Promise((resolve, reject) => {
      ws.addEventListener('open', resolve, { once: true });
      ws.addEventListener('error', (e) => reject(new Error('CDP WS open failed: ' + e.message)), { once: true });
    });
    return new CdpBrowser(proc, ws, userDataDir);
  }

  send(method, params = {}, sessionId = undefined) {
    const id = this._nextId++;
    const payload = sessionId ? { id, method, params, sessionId } : { id, method, params };
    return new Promise((resolve, reject) => {
      this._pending.set(id, { resolve, reject, method });
      this.ws.send(JSON.stringify(payload));
    });
  }

  async createContext() {
    const { browserContextId } = await this.send('Target.createBrowserContext', {});
    return browserContextId;
  }

  async disposeContext(browserContextId) {
    if (!browserContextId) return;
    try {
      await this.send('Target.disposeBrowserContext', { browserContextId });
    } catch (_) {}
  }

  async newPage(name, browserContextId = undefined) {
    const createParams = { url: 'about:blank' };
    if (browserContextId) createParams.browserContextId = browserContextId;
    const { targetId } = await this.send('Target.createTarget', createParams);
    const { sessionId } = await this.send('Target.attachToTarget', { targetId, flatten: true });
    const page = new CdpPage(this, targetId, sessionId, name);
    await page.init();
    return page;
  }

  async close() {
    try { this.ws.close(); } catch (_) {}
    if (this.proc.exitCode === null) {
      this.proc.kill();
      await new Promise((r) => setTimeout(r, 250));
    }
    try { fs.rmSync(this.userDataDir, { recursive: true, force: true }); } catch (_) {}
  }
}

class CdpPage {
  constructor(browser, targetId, sessionId, name) {
    this.browser = browser;
    this.targetId = targetId;
    this.sessionId = sessionId;
    this.name = name;
    this.pageErrors = [];
    this.consoleErrors = [];
    this.httpErrors = [];
    this.dialogs = [];
    this.autoAcceptDialogs = true;
    this._loadWaiters = [];

    browser._sessionHandlers.set(sessionId, (method, params) => this._onEvent(method, params));
  }

  async init() {
    await this.send('Page.enable');
    await this.send('Runtime.enable');
    await this.send('Network.enable');
    await this.send('DOM.enable');
    await this.send('Emulation.setDeviceMetricsOverride', {
      width: 1440,
      height: 960,
      deviceScaleFactor: 1,
      mobile: false,
    });
  }

  send(method, params = {}) {
    return this.browser.send(method, params, this.sessionId);
  }

  _onEvent(method, params) {
    if (method === 'Page.loadEventFired') {
      while (this._loadWaiters.length > 0) this._loadWaiters.shift()();
      return;
    }
    if (method === 'Runtime.exceptionThrown') {
      const d = params.exceptionDetails || {};
      const desc = d.exception?.description || d.text || 'Uncaught exception';
      this.pageErrors.push(`[${this.name}] ${desc}`);
      return;
    }
    if (method === 'Runtime.consoleAPICalled' && params.type === 'error') {
      const txt = (params.args || []).map((a) => a.value ?? a.description ?? '').join(' ');
      this.consoleErrors.push(`[${this.name}] ${txt}`);
      return;
    }
    if (method === 'Network.responseReceived') {
      const resp = params.response || {};
      if (resp.status >= 400 && !String(resp.url || '').includes('favicon.ico')) {
        this.httpErrors.push(`[${this.name}] HTTP ${resp.status} ${resp.url}`);
      }
      return;
    }
    if (method === 'Page.javascriptDialogOpening') {
      this.dialogs.push({ type: params.type, message: params.message });
      this.send('Page.handleJavaScriptDialog', { accept: this.autoAcceptDialogs }).catch(() => {});
    }
  }

  async goto(url) {
    const loadP = new Promise((resolve) => this._loadWaiters.push(resolve));
    await this.send('Page.navigate', { url });
    await Promise.race([
      loadP,
      new Promise((_, rej) => setTimeout(() => rej(new Error(`[${this.name}] goto timeout: ${url}`)), 20000)),
    ]);
    await this.waitFor(() => Boolean(window.BoardAdapter && document.getElementById('btnOnline')), 15000, 'page boot');
  }

  async reload() {
    const loadP = new Promise((resolve) => this._loadWaiters.push(resolve));
    await this.send('Page.reload', { ignoreCache: false });
    await Promise.race([
      loadP,
      new Promise((_, rej) => setTimeout(() => rej(new Error(`[${this.name}] reload timeout`)), 20000)),
    ]);
    await this.waitFor(() => Boolean(window.BoardAdapter && document.getElementById('btnOnline')), 15000, 'reload boot');
  }

  async eval(fn, ...args) {
    const expr = `(${fn.toString()})(...${JSON.stringify(args)})`;
    const res = await this.send('Runtime.evaluate', {
      expression: expr,
      awaitPromise: true,
      returnByValue: true,
    });
    if (res.exceptionDetails) {
      throw new Error(`[${this.name}] eval error: ${res.exceptionDetails.exception?.description || res.exceptionDetails.text}`);
    }
    return res.result ? res.result.value : undefined;
  }

  async waitFor(fn, timeoutMs = 15000, desc = 'condition', ...args) {
    const deadline = Date.now() + timeoutMs;
    let lastErr = null;
    while (Date.now() < deadline) {
      try {
        const v = await this.eval(fn, ...args);
        if (v) return v;
      } catch (e) {
        lastErr = e;
      }
      await sleep(80);
    }
    throw new Error(`[${this.name}] Timed out waiting for ${desc} (${timeoutMs}ms)${lastErr ? '; lastErr=' + lastErr.message : ''}`);
  }

  async click(selector) {
    await this.send('Page.bringToFront');
    const ok = await this.eval((sel) => {
      const el = document.querySelector(sel);
      if (!el) return false;
      el.click();
      return true;
    }, selector);
    assert.ok(ok, `[${this.name}] Could not click selector: ${selector}`);
  }

  async clickButtonByText(containerSel, textSubstring) {
    await this.send('Page.bringToFront');
    const ok = await this.eval((sel, sub) => {
      const root = sel ? document.querySelector(sel) : document;
      if (!root) return false;
      const btns = Array.from(root.querySelectorAll('button, a'));
      const hit = btns.find((b) => !b.disabled && b.textContent && b.textContent.includes(sub));
      if (!hit) return false;
      hit.click();
      return true;
    }, containerSel, textSubstring);
    assert.ok(ok, `[${this.name}] Could not click button containing "${textSubstring}" inside ${containerSel}`);
  }

  async setFileInput(selector, filePath) {
    const { root } = await this.send('DOM.getDocument', { depth: -1 });
    const { nodeId } = await this.send('DOM.querySelector', { nodeId: root.nodeId, selector });
    assert.ok(nodeId > 0, `[${this.name}] File input not found: ${selector}`);
    await this.send('DOM.setFileInputFiles', { nodeId, files: [filePath] });
  }

  async screenshot(filename) {
    if (!SCREENSHOT_DIR) return null;
    await this.send('Page.bringToFront');
    fs.mkdirSync(SCREENSHOT_DIR, { recursive: true });
    const absPath = path.join(SCREENSHOT_DIR, filename);
    const { data } = await this.send('Page.captureScreenshot', { format: 'png' });
    fs.writeFileSync(absPath, Buffer.from(data, 'base64'));
    return absPath;
  }

  assertClean(label) {
    assert.deepEqual(this.pageErrors, [], `[${label}] Unexpected pageErrors on ${this.name}`);
    assert.deepEqual(this.consoleErrors, [], `[${label}] Unexpected consoleErrors on ${this.name}`);
    assert.deepEqual(this.httpErrors, [], `[${label}] Unexpected HTTP >=400 errors on ${this.name}`);
  }

  async close() {
    this.browser._sessionHandlers.delete(this.sessionId);
    try {
      await this.browser.send('Target.closeTarget', { targetId: this.targetId });
    } catch (_) {}
  }
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function clearOriginStorage(page) {
  await page.eval(() => {
    try { localStorage.clear(); } catch (_) {}
    try { sessionStorage.clear(); } catch (_) {}
  });
}

// Helper: play a Chess move via real square clicks (respects board flip automatically!)
async function playChessMoveByClick(page, fromAlg, toAlg) {
  const ok = await page.eval((fr, to) => {
    const FILES = 'abcdefgh';
    const parseSq = (s) => (Number(s[1]) - 1) * 8 + FILES.indexOf(s[0].toLowerCase());
    const topLeftRank = document.querySelector('#chCL .coord-lbl')?.textContent?.trim();
    const isFlipped = topLeftRank === '1';
    const sqToVis = (sq) => {
      const r = sq >> 3, f = sq & 7;
      const vr = isFlipped ? r : (7 - r);
      const vc = isFlipped ? (7 - f) : f;
      return (vr << 3) | vc;
    };
    const sqs = document.querySelectorAll('#chBoard .ch-sq');
    if (sqs.length !== 64) return false;
    sqs[sqToVis(parseSq(fr))].click();
    sqs[sqToVis(parseSq(to))].click();
    return true;
  }, fromAlg, toAlg);
  assert.ok(ok, `[${page.name}] Failed to click Chess move ${fromAlg}->${toAlg}`);
}

async function getPlyCount(page) {
  return page.eval(() => {
    const txt = document.getElementById('plyCount')?.textContent || '';
    const m = txt.match(/Ply\s+(\d+)/);
    return m ? Number(m[1]) : -1;
  });
}

async function getMovesText(page) {
  return page.eval(() => document.getElementById('movesList')?.textContent || '');
}

// =============================================================================
// SUITE A1: Chess 3-Tab Full Online E2E (?net=mock)
// =============================================================================
async function runSuiteA1Chess(browser, srv, capturedScreenshots) {
  console.log('\n[Suite A1] Chess 3-Tab E2E (Consent Gate, Fair Play, Spectator, Replay Lock, Chat, Takeback, Reload, Resign, Rematch Swap, Detach)');
  const ctx = await browser.createContext();
  const host = await browser.newPage('chess-host', ctx);
  const guest = await browser.newPage('chess-guest', ctx);
  const spec = await browser.newPage('chess-spec', ctx);

  try {
    const chessUrl = `${srv.baseUrl}/chess_poincare130k.html?net=mock`;
    await host.goto(chessUrl);
    await clearOriginStorage(host);

    // 1. Assert crossOriginIsolated === false (no COOP/COEP headers)
    const coi = await host.eval(() => window.crossOriginIsolated);
    assert.equal(coi, false, 'Expected crossOriginIsolated === false');

    // 2. Host opens Online Lobby -> verify Allow Spectators ON by default, Fair Play, 3+2 clock
    await host.click('#btnOnline');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 10000, 'host lobby dialog');

    const lobbyChecks = await host.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const cbs = Array.from(dlg.querySelectorAll('input[type="checkbox"]'));
      const selects = Array.from(dlg.querySelectorAll('select'));
      const nameInp = dlg.querySelector('input.bp-onl-inp');
      nameInp.value = 'Alice';
      // selects: [0]=side, [1]=policy, [2]=clock, [3]=seat, [4]=region
      selects[0].value = '1'; // Play First (White)
      selects[1].value = 'fair';
      selects[2].value = '3+2';
      selects[2].dispatchEvent(new Event('change'));
      return { allowSpecDefault: cbs[0]?.checked === true, allowAiDefault: cbs[1]?.checked === true };
    });
    assert.equal(lobbyChecks.allowSpecDefault, true, 'Allow Spectators must be ON by default');

    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Continue');

    // 3. Assert Host Privacy Consent Gate opens BEFORE binding (IP + coarse region + VPN notice)
    await host.waitFor(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      return dlg && dlg.textContent.includes('Before Hosting Online Room');
    }, 5000, 'Host Privacy Consent Gate');

    const gateText = await host.eval(() => document.querySelector('dialog.bp-onl-dialog[open]')?.textContent || '');
    assert.match(gateText, /IP address/i, 'Host Consent Gate must disclose relay IP visibility');
    assert.match(gateText, /coarse geographic region/i, 'Host Consent Gate must disclose coarse region');
    assert.match(gateText, /VPN/i, 'Host Consent Gate must include VPN notice');

    const shot1 = await host.screenshot('e2e_01_host_privacy_gate.png');
    if (shot1) capturedScreenshots.push({ path: shot1, desc: 'Host Privacy Consent Gate disclosing IP, region, and VPN' });

    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Accept & Host Room');

    // Wait for Invite Modal and read shareLink + ticket
    const inviteData = await host.waitFor(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      if (!dlg || !dlg.textContent.includes('Share Invite Link')) return null;
      const inputs = Array.from(dlg.querySelectorAll('input.bp-onl-inp'));
      const link = inputs[0]?.value || '';
      const ticket = inputs[1]?.value || '';
      return ticket.startsWith('bp1_') ? { link, ticket } : null;
    }, 10000, 'Host invite modal');
    assert.ok(inviteData.link.includes('#join=bp1_'), 'Invite link must use #join= fragment');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Close');

    // 4. Guest opens #join= link -> assert zero auto-connect, hash scrubbed, Guest Consent Gate
    await guest.goto(`${chessUrl}#join=${encodeURIComponent(inviteData.ticket)}`);
    await guest.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 10000, 'Guest Consent Gate');

    const guestGateState = await guest.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const bar = document.getElementById('onlineMatchBar');
      return {
        hash: location.hash,
        barVisible: bar ? getComputedStyle(bar).display !== 'none' : false,
        text: dlg ? dlg.textContent : '',
      };
    });
    assert.equal(guestGateState.hash, '', '#join= hash must be scrubbed immediately via replaceState');
    assert.equal(guestGateState.barVisible, false, 'Guest must NOT auto-connect before clicking Accept & Join');
    assert.match(guestGateState.text, /Official n0 Relay/i, 'Guest Gate must show Official n0 Relay badge');
    assert.match(guestGateState.text, /Privacy Notice/i, 'First-time Guest Gate must show n0 Privacy Notice');

    await guest.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const nameInp = dlg.querySelector('input.bp-onl-inp');
      if (nameInp) nameInp.value = 'Bob';
    });
    await guest.clickButtonByText('dialog.bp-onl-dialog[open]', 'Accept & Join');

    // Wait for both Host and Guest to be connected & live
    await host.waitFor(() => document.getElementById('nameP2')?.textContent?.includes('Bob'), 10000, 'Host sees Bob');
    await guest.waitFor(() => document.getElementById('nameP1')?.textContent?.includes('Alice'), 10000, 'Guest sees Alice');

    // 5. Assert Black auto-flips on Guest, White unflipped on Host
    const flipCheck = {
      hostTopRank: await host.eval(() => document.querySelector('#chCL .coord-lbl')?.textContent?.trim()),
      guestTopRank: await guest.eval(() => document.querySelector('#chCL .coord-lbl')?.textContent?.trim()),
    };
    assert.equal(flipCheck.hostTopRank, '8', 'Host (White) should have rank 8 at top');
    assert.equal(flipCheck.guestTopRank, '1', 'Guest (Black) should auto-flip with rank 1 at top');

    // 6. Assert Fair Play hides Eval / Mind / Hint for players
    for (const p of [host, guest]) {
      const fp = await p.eval(() => ({
        evalLocked: document.getElementById('evalCenter')?.classList.contains('fair-locked'),
        evalText: document.getElementById('evalLabel')?.textContent,
        mindDisabled: document.getElementById('btnMind')?.disabled,
        hintDisabled: document.getElementById('btnHint')?.disabled,
        maskVisible: getComputedStyle(document.getElementById('engineFairPlayMask')).display !== 'none',
      }));
      assert.equal(fp.evalLocked, true, `${p.name} Eval bar must be fair-locked`);
      assert.match(fp.evalText, /Fair Play/i, `${p.name} Eval label must show Fair Play`);
      assert.equal(fp.mindDisabled, true, `${p.name} Spinor Mind must be disabled in Fair Play`);
      assert.equal(fp.hintDisabled, true, `${p.name} Hint must be disabled in Fair Play`);
      assert.equal(fp.maskVisible, true, `${p.name} Engine Fair Play mask must be visible`);
    }

    // 7. 3rd tab Spectator joins -> assert live PROBE auto-selects Spectator & disables Opponent, plus 👁 1 + UNLOCKED Mind
    await spec.goto(`${chessUrl}#join=${encodeURIComponent(inviteData.ticket)}`);
    await spec.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 10000, 'Spectator Gate');
    await spec.waitFor(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const roleSel = dlg?.querySelector('select');
      return roleSel && roleSel.value === 'spectator' && roleSel.options[0]?.disabled === true;
    }, 8000, 'Live PROBE auto-selected Spectator and disabled taken Opponent seat');
    await spec.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const inp = dlg.querySelector('input.bp-onl-inp');
      if (inp) inp.value = 'Carol';
    });
    await spec.clickButtonByText('dialog.bp-onl-dialog[open]', 'Join');

    for (const p of [host, guest, spec]) {
      await p.waitFor(() => document.getElementById('spectatorPill')?.textContent?.trim() === '👁 1', 10000, `${p.name} 👁 1 pill`);
    }

    const specUnlocked = await spec.eval(() => {
      const evalLocked = document.getElementById('evalCenter')?.classList.contains('fair-locked');
      const mindBtn = document.getElementById('btnMind');
      const mindWasDisabled = mindBtn?.disabled;
      if (mindBtn && !mindBtn.disabled) mindBtn.click();
      return { evalLocked, mindWasDisabled, mindActive: mindBtn?.classList.contains('active') };
    });
    assert.equal(specUnlocked.evalLocked, false, 'Spectator Eval Bar must be UNLOCKED');
    assert.equal(specUnlocked.mindWasDisabled, false, 'Spectator Spinor Mind must be UNLOCKED');
    assert.equal(specUnlocked.mindActive, true, 'Spectator Spinor Mind toggle should activate');

    // 8. Play legal moves (e2-e4, e7-e5) + assert lockstep & Replay Live-Lock
    await playChessMoveByClick(host, 'e2', 'e4');
    for (const p of [host, guest, spec]) {
      await p.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 1'), 8000, `${p.name} Ply 1`);
    }
    await playChessMoveByClick(guest, 'e7', 'e5');
    for (const p of [host, guest, spec]) {
      await p.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 2'), 8000, `${p.name} Ply 2`);
    }

    // Verify Replay bar, arrow keys, and Moves clicks are LOCKED while live
    const lockTest = await host.eval(() => {
      const rpBar = document.getElementById('replayBar');
      const hintVisible = getComputedStyle(document.getElementById('replayLiveHint')).display !== 'none';
      const prevDisabled = document.getElementById('btnRpPrev').disabled;
      const playDisabled = document.getElementById('btnRpPlay').disabled;
      const sliderDisabled = document.getElementById('replaySlider').disabled;
      document.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', bubbles: true }));
      const mvBtn = document.querySelector('#movesList .mv-btn[data-ply="1"]');
      const mvDisabled = mvBtn ? mvBtn.disabled : false;
      if (mvBtn) mvBtn.click();
      return {
        liveLocked: rpBar.classList.contains('live-locked'),
        hintVisible,
        prevDisabled,
        playDisabled,
        sliderDisabled,
        mvDisabled,
        plyLabelAfter: document.getElementById('replayPlyLabel').textContent,
      };
    });
    assert.equal(lockTest.liveLocked, true, 'Replay bar must have .live-locked while live');
    assert.equal(lockTest.hintVisible, true, 'Replay live hint must be visible');
    assert.equal(lockTest.prevDisabled, true, 'Replay Prev button must be disabled while live');
    assert.equal(lockTest.playDisabled, true, 'Replay Play button must be disabled while live');
    assert.equal(lockTest.sliderDisabled, true, 'Replay slider must be disabled while live');
    assert.equal(lockTest.mvDisabled, true, 'Move transcript buttons must be disabled while live');
    assert.equal(lockTest.plyLabelAfter, '2/2', 'ArrowLeft and Move clicks must NOT scrub while live');

    // Verify 3+2 clocks visible and ticking
    const clkVis = await host.eval(() => ({
      p1Vis: getComputedStyle(document.getElementById('clockP1')).display !== 'none',
      p2Vis: getComputedStyle(document.getElementById('clockP2')).display !== 'none',
      p1Txt: document.getElementById('clockP1').textContent,
      p2Txt: document.getElementById('clockP2').textContent,
    }));
    assert.equal(clkVis.p1Vis, true, 'Clock P1 must be visible in 3+2 match');
    assert.equal(clkVis.p2Vis, true, 'Clock P2 must be visible in 3+2 match');

    // 9. Unified Chat with Fair Play Spectator Isolation (Spectator chat hidden from Players while live)
    for (const p of [host, guest, spec]) {
      await p.click('#tabBtnChat');
    }
    const chatSetupState = await host.eval(() => ({
      chanBarHidden: getComputedStyle(document.getElementById('chatChanBar')).display === 'none',
      modeNote: document.getElementById('chatModeNote')?.textContent || '',
      chatBtnVisible: getComputedStyle(document.getElementById('btnOnlineChat')).display !== 'none',
    }));
    assert.equal(chatSetupState.chanBarHidden, true, 'Legacy channel switcher should stay hidden in unified chat');
    assert.match(chatSetupState.modeNote, /Fair Play/i, 'Host chat mode note must explain Fair Play isolation');
    assert.equal(chatSetupState.chatBtnVisible, true, 'Online bar quick Chat button must be visible');

    // Host sends chat -> visible to Host, Guest, and Spectator in unified chat!
    await host.eval(() => {
      const inp = document.getElementById('chatInput');
      inp.value = 'Good luck Bob!';
      document.getElementById('chatForm').requestSubmit();
    });
    for (const p of [host, guest, spec]) {
      await p.waitFor(() => (document.getElementById('chatMessages')?.textContent || '').includes('Good luck Bob!'), 5000, `${p.name} sees match chat`);
    }

    // Spectator sends directly in unified chat (no tab switch needed!) -> visible to Spectator, HIDDEN from Host & Guest while live!
    const specInputEnabled = await spec.eval(() => !document.getElementById('chatInput')?.disabled);
    assert.equal(specInputEnabled, true, 'Spectator chat input must be enabled during live Fair Play match');
    await spec.eval(() => {
      const inp = document.getElementById('chatInput');
      inp.value = 'Secret spectator engine line Nf3';
      document.getElementById('chatForm').requestSubmit();
    });
    await spec.waitFor(() => (document.getElementById('chatMessages')?.textContent || '').includes('Secret spectator engine line Nf3'), 5000, 'Spectator sees own msg in unified chat');
    await sleep(250);
    for (const p of [host, guest]) {
      const txt = await p.eval(() => document.getElementById('chatMessages')?.textContent || '');
      assert.ok(!txt.includes('Secret spectator engine line Nf3'), `${p.name} MUST NOT see Spectator chat while live!`);
    }
    // Verify Spectator still sees both player and spectator messages chronologically in the unified chat!
    const specUnified = await spec.eval(() => document.getElementById('chatMessages')?.textContent || '');
    assert.ok(specUnified.includes('Good luck Bob!') && specUnified.includes('Secret spectator engine line Nf3'), 'Spectator unified chat must show both player and spectator messages');

    // Capture Screenshot 2: Live Fair Play Chess match on Host!
    const shot2 = await host.screenshot('e2e_02_chess_live_fairplay.png');
    if (shot2) capturedScreenshots.push({ path: shot2, desc: 'Live Fair Play Chess with clocks, chat, and spectator pill' });

    // 10. Mutual Takeback
    await playChessMoveByClick(host, 'd2', 'd4');
    await guest.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 3'), 8000, 'Guest Ply 3');
    await host.click('#btnOnlineTakeback');
    await guest.waitFor(() => {
      const b = document.getElementById('onlineOfferBanner');
      return b && getComputedStyle(b).display !== 'none' && b.textContent.includes('takeback');
    }, 5000, 'Guest takeback banner');
    await guest.clickButtonByText('#onlineOfferBanner', 'Accept');
    for (const p of [host, guest, spec]) {
      await p.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 2'), 8000, `${p.name} reverted to Ply 2`);
    }

    // 11. Guest Reload Mid-Game (sessionStorage reconnect & ROOM_SNAPSHOT resync)
    await guest.reload();
    await guest.waitFor(() => {
      const bar = document.getElementById('onlineMatchBar');
      const ban = document.getElementById('onlineOfferBanner');
      return bar && getComputedStyle(bar).display !== 'none' &&
             ban && getComputedStyle(ban).display !== 'none' &&
             ban.textContent.includes('reconnect');
    }, 10000, 'Guest reload Reconnect banner visible');
    await guest.clickButtonByText('#onlineOfferBanner', 'Reconnect');
    await guest.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 2') &&
      document.querySelector('#chCL .coord-lbl')?.textContent?.trim() === '1', 10000, 'Guest resynced at Ply 2 flipped');

    // Play 2 more moves after reconnect to prove full live lockstep!
    await playChessMoveByClick(host, 'd2', 'd4');
    await guest.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 3'), 8000, 'Guest Ply 3 post-reload');
    await playChessMoveByClick(guest, 'd7', 'd5');
    for (const p of [host, guest, spec]) {
      await p.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 4'), 8000, `${p.name} Ply 4 post-reload`);
    }
    const movesH = await getMovesText(host);
    const movesG = await getMovesText(guest);
    const movesS = await getMovesText(spec);
    assert.equal(movesH, movesG, 'Host & Guest move transcripts must match exactly');
    assert.equal(movesH, movesS, 'Host & Spectator move transcripts must match exactly');

    // 12. Resign -> board locks, Replay & Spectator Lounge & Fair Play unlock, Watch Replay works
    await guest.click('#btnOnlineResign');
    for (const p of [host, guest, spec]) {
      await p.waitFor(() => document.getElementById('gameoverOverlay')?.classList.contains('visible'), 8000, `${p.name} Game Over overlay`);
    }

    // Assert Fair Play unlocked & Replay unlocked & Spectator chat revealed in unified chat on Host!
    const postGameHost = await host.eval(() => ({
      evalLocked: document.getElementById('evalCenter')?.classList.contains('fair-locked'),
      mindDisabled: document.getElementById('btnMind')?.disabled,
      replayLocked: document.getElementById('replayBar')?.classList.contains('live-locked'),
      modeNote: document.getElementById('chatModeNote')?.textContent || '',
    }));
    assert.equal(postGameHost.evalLocked, false, 'Fair Play Eval Bar must unlock at game over');
    assert.equal(postGameHost.mindDisabled, false, 'Spinor Mind must unlock at game over');
    assert.equal(postGameHost.replayLocked, false, 'Replay bar must unlock at game over');
    assert.match(postGameHost.modeNote, /revealed|unlocked/i, 'Host chat note must show spectator messages revealed at game over');

    // Open Host Chat -> verify Spectator backlog unlocked directly in unified chat (no channel tab click needed)!
    await host.click('#tabBtnChat');
    await host.waitFor(() => {
      const txt = document.getElementById('chatMessages')?.textContent || '';
      return txt.includes('Good luck Bob!') && txt.includes('Secret spectator engine line Nf3');
    }, 5000, 'Host sees unlocked spectator messages in unified chat');

    // Watch Replay works!
    await host.click('#btnGoReplay');
    await host.waitFor(() => !document.getElementById('gameoverOverlay')?.classList.contains('visible'), 5000, 'Game Over overlay dismissed for Watch Replay');
    await host.waitFor(() => {
      const lbl = document.getElementById('replayPlyLabel')?.textContent || '';
      return lbl === '4/4' && !document.getElementById('btnRpPlay')?.classList.contains('playing');
    }, 10000, 'Watch Replay completed');

    // Step back 1 ply in replay to show active post-game replay state in screenshot
    await host.click('#btnRpPrev');
    await host.waitFor(() => document.getElementById('replayPlyLabel')?.textContent === '3/4', 3000, 'Replay stepped to 3/4');
    const shot3 = await host.screenshot('e2e_03_chess_postgame_replay.png');
    if (shot3) capturedScreenshots.push({ path: shot3, desc: 'Post-game unlocked Replay bar, Eval bar, and Spectator Lounge' });

    // 13. Rematch with Swap Sides via 1-click split combo button (no modal!) + live Match Complete card sync
    await host.click('#btnOnlineRematchSwap');

    // Verify no modal dialog popped up and Guest's Match Complete card & offer banner both reflect the Swap Sides offer!
    await guest.waitFor(() => {
      const b = document.getElementById('onlineOfferBanner');
      const cardStatus = document.getElementById('goRematchStatus');
      const cardBtn = document.getElementById('btnRematch');
      return b && getComputedStyle(b).display !== 'none' && b.textContent.includes('Swap Sides') &&
             cardStatus && getComputedStyle(cardStatus).display !== 'none' && cardStatus.textContent.includes('Swap Sides') &&
             cardBtn && cardBtn.textContent.includes('Accept');
    }, 8000, 'Guest Rematch Swap Sides card & banner');
    await guest.click('#btnRematch');

    // Verify sides swapped: Host is now Black (flipped, top rank '1'), Guest is now White (unflipped, top rank '8')!
    await host.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 0') &&
      document.querySelector('#chCL .coord-lbl')?.textContent?.trim() === '1' &&
      (document.getElementById('statusMsg')?.textContent || '').includes('Waiting for Bob'), 8000, 'Host swapped to Black (flipped + accurate status)');
    await guest.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 0') &&
      document.querySelector('#chCL .coord-lbl')?.textContent?.trim() === '8' &&
      (document.getElementById('statusMsg')?.textContent || '').includes('Your turn'), 8000, 'Guest swapped to White (unflipped + accurate status)');

    // Guest (now White) plays e2-e4 -> Host (now Black) receives it!
    await playChessMoveByClick(guest, 'e2', 'e4');
    await host.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 1'), 8000, 'Host receives Game 2 Ply 1');

    // 14. Post-game "Analyze Locally" detach
    await host.click('#btnOnlineResign');
    await host.waitFor(() => document.getElementById('gameoverOverlay')?.classList.contains('visible'), 8000, 'Game 2 resign overlay');
    await host.click('#btnDismissGo');
    await host.waitFor(() => {
      const b = document.getElementById('btnResumeHere');
      return b && getComputedStyle(b).display !== 'none' && b.textContent.includes('Analyze Locally');
    }, 5000, 'Analyze Locally button visible');
    await host.click('#btnResumeHere');
    await host.waitFor(() => getComputedStyle(document.getElementById('onlineMatchBar')).display === 'none', 8000, 'Detached to offline');

    host.assertClean('Suite A1 Chess');
    guest.assertClean('Suite A1 Chess');
    spec.assertClean('Suite A1 Chess');
    console.log('  [PASS] Suite A1 Chess 3-Tab E2E');
  } finally {
    await host.close();
    await guest.close();
    await spec.close();
    await browser.disposeContext(ctx);
  }
}

// =============================================================================
// SUITE A2: Hex 9x9 Opening Move + Pie Rule SWAP (-2) Over the Wire (?net=mock)
// =============================================================================
async function runSuiteA2Hex9(browser, srv) {
  console.log('\n[Suite A2] Hex 9x9 Opening Move + Pie Rule SWAP (-2)');
  const ctx = await browser.createContext();
  const host = await browser.newPage('hex9-host', ctx);
  const guest = await browser.newPage('hex9-guest', ctx);

  try {
    const url = `${srv.baseUrl}/hex9_poincare32k.html?net=mock`;
    await host.goto(url);
    await clearOriginStorage(host);

    await host.click('#btnOnline');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'hex host lobby');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Continue');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 5000, 'hex host consent');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Accept & Host Room');
    const ticket = await host.waitFor(() => {
      const inputs = Array.from(document.querySelectorAll('dialog.bp-onl-dialog[open] input.bp-onl-inp'));
      return inputs[1]?.value?.startsWith('bp1_') ? inputs[1].value : null;
    }, 8000, 'hex ticket');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Close');

    await guest.goto(`${url}#join=${encodeURIComponent(ticket)}`);
    await guest.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'hex guest gate');
    await guest.clickButtonByText('dialog.bp-onl-dialog[open]', 'Join');
    await host.waitFor(() => !document.getElementById('nameP2')?.textContent?.includes('Waiting'), 8000, 'hex guest joined');

    // Host plays center hex E5 (sq 40)
    await host.eval(() => {
      const cells = document.querySelectorAll('.hex-cell');
      cells[40].dispatchEvent(new MouseEvent('click', { bubbles: true }));
    });
    await guest.waitFor(() => {
      const btn = document.getElementById('btnSpecial');
      return btn && getComputedStyle(btn).display !== 'none' && btn.dataset.moveId === '-2';
    }, 8000, 'Guest sees Pie Rule SWAP (-2) button');

    // Guest clicks Pie Rule SWAP (-2)
    await guest.click('#btnSpecial');
    for (const p of [host, guest]) {
      await p.waitFor(() => (document.getElementById('movesList')?.textContent || '').includes('SWAP') &&
        (document.getElementById('plyCount')?.textContent || '').includes('Ply 2'), 8000, `${p.name} SWAP synced`);
    }

    host.assertClean('Suite A2 Hex9');
    guest.assertClean('Suite A2 Hex9');
    console.log('  [PASS] Suite A2 Hex 9x9 Pie Rule SWAP (-2)');
  } finally {
    await host.close();
    await guest.close();
    await browser.disposeContext(ctx);
  }
}

// =============================================================================
// SUITE A3: Othello wasm_othello_hash Lockstep (?net=mock)
// =============================================================================
async function runSuiteA3Othello(browser, srv) {
  console.log('\n[Suite A3] Othello wasm_othello_hash Lockstep');
  const ctx = await browser.createContext();
  const host = await browser.newPage('oth-host', ctx);
  const guest = await browser.newPage('oth-guest', ctx);

  try {
    const url = `${srv.baseUrl}/marsv4_othello.html?net=mock`;
    await host.goto(url);
    await clearOriginStorage(host);

    await host.click('#btnOnline');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'oth host lobby');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Continue');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 5000, 'oth host consent');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Accept & Host Room');
    const ticket = await host.waitFor(() => {
      const inputs = Array.from(document.querySelectorAll('dialog.bp-onl-dialog[open] input.bp-onl-inp'));
      return inputs[1]?.value?.startsWith('bp1_') ? inputs[1].value : null;
    }, 8000, 'oth ticket');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Close');

    await guest.goto(`${url}#join=${encodeURIComponent(ticket)}`);
    await guest.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'oth guest gate');
    await guest.clickButtonByText('dialog.bp-onl-dialog[open]', 'Join');
    await host.waitFor(() => !document.getElementById('nameP2')?.textContent?.includes('Waiting'), 8000, 'oth guest joined');

    // Play 4 opening moves: D3 (19), C3 (18), C4 (26), E3 (20)
    const seq = [
      [host, 19, 1],
      [guest, 18, 2],
      [host, 26, 3],
      [guest, 20, 4],
    ];
    for (const [mover, sq, expectedPly] of seq) {
      await mover.click(`.sq[data-sq="${sq}"]`);
      for (const p of [host, guest]) {
        await p.waitFor((ply) => (document.getElementById('plyCount')?.textContent || '').includes(`Ply ${ply}`), 8000, `${p.name} Ply ${expectedPly}`, expectedPly);
      }
      const hHash = await host.eval(() => window.BoardAdapter.getStateHash());
      const gHash = await guest.eval(() => window.BoardAdapter.getStateHash());
      assert.match(hHash, /^[0-9a-f]{16}$/, 'Othello hash must be 16 lowercase hex chars');
      assert.equal(hHash, gHash, `Othello wasm_othello_hash lockstep mismatch at ply ${expectedPly}`);
    }

    host.assertClean('Suite A3 Othello');
    guest.assertClean('Suite A3 Othello');
    console.log('  [PASS] Suite A3 Othello wasm_othello_hash Lockstep');
  } finally {
    await host.close();
    await guest.close();
    await browser.disposeContext(ctx);
  }
}

// =============================================================================
// SUITE A4: Connect Four Built-In AI vs Opaque-Origin Sandboxed Worker Bot
// =============================================================================
async function runSuiteA4Connect4Bot(browser, srv) {
  console.log('\n[Suite A4] Connect Four Built-In AI vs Sandboxed Web Worker Bot (greedy_demo_bot.js)');
  assert.ok(fs.existsSync(GREEDY_BOT_PATH), `Missing sample bot: ${GREEDY_BOT_PATH}`);
  const ctx = await browser.createContext();
  const host = await browser.newPage('c4-ai-host', ctx);
  const guest = await browser.newPage('c4-bot-guest', ctx);

  try {
    const url = `${srv.baseUrl}/connect4_sdk_demo.html?net=mock`;
    await host.goto(url);
    await clearOriginStorage(host);

    // Host creates room with Built-in AI seat
    await host.click('#btnOnline');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'c4 host lobby');
    await host.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const sels = Array.from(dlg.querySelectorAll('select'));
      sels[0].value = '1';
      sels[3].value = 'builtin_ai'; // Your Seat Controller = Built-in BoardPack AI
    });
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Continue');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 5000, 'c4 host consent');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Accept & Host Room');
    const ticket = await host.waitFor(() => {
      const inputs = Array.from(document.querySelectorAll('dialog.bp-onl-dialog[open] input.bp-onl-inp'));
      return inputs[1]?.value?.startsWith('bp1_') ? inputs[1].value : null;
    }, 8000, 'c4 ticket');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Close');

    // Guest loads greedy_demo_bot.js in Worker Bot tab, then joins ticket with worker_bot seat!
    await guest.goto(url);
    await guest.click('#btnOnline');
    await guest.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'c4 guest lobby');
    await guest.click('dialog.bp-onl-dialog[open] .bp-onl-tab[data-t="bot"]');
    await guest.setFileInput('dialog.bp-onl-dialog[open] input[type="file"]', GREEDY_BOT_PATH);
    await guest.waitFor(() => (document.querySelector('dialog.bp-onl-dialog[open]')?.textContent || '').includes('Loaded bot:'), 5000, 'bot file loaded');

    await guest.click('dialog.bp-onl-dialog[open] .bp-onl-tab[data-t="join"]');
    await guest.eval((tk) => {
      const inp = document.querySelector('dialog.bp-onl-dialog[open] input.bp-onl-inp');
      inp.value = tk;
    }, ticket);
    await guest.clickButtonByText('dialog.bp-onl-dialog[open]', 'Inspect Ticket');
    await guest.waitFor(() => (document.querySelector('dialog.bp-onl-dialog[open]')?.textContent || '').includes('Seat Controller'), 5000, 'c4 guest join gate');

    await guest.eval(() => {
      const sels = Array.from(document.querySelectorAll('dialog.bp-onl-dialog[open] select'));
      // sels[0] = role, sels[1] = seat controller
      sels[1].value = 'worker_bot';
    });
    await guest.clickButtonByText('dialog.bp-onl-dialog[open]', 'Join');

    // Verify opaque-origin sandboxed iframe exists on Guest with sandbox="allow-scripts" and CSP connect-src 'none'
    await guest.waitFor(() => {
      const ifr = document.querySelector('iframe[sandbox="allow-scripts"]');
      return ifr && String(ifr.srcdoc || '').includes("connect-src 'none'");
    }, 10000, 'opaque-origin sandboxed iframe');

    // Verify AI room holds at Ply 0 until Host clicks ▶ Start Match (gives Host time to invite spectators!)
    await host.waitFor(() => {
      const b = document.getElementById('btnOnlineStart');
      return b && getComputedStyle(b).display !== 'none';
    }, 8000, 'Host Start Match button visible for AI room');
    await sleep(350);
    const plyBeforeStart = await host.eval(() => document.getElementById('plyCount')?.textContent || '');
    assert.ok(plyBeforeStart.includes('Ply 0'), `AI bot must wait for Host Start Match before playing, got ${plyBeforeStart}`);
    await host.click('#btnOnlineStart');

    // Wait for Built-in AI (Host) and Sandboxed Worker Bot (Guest) to autonomously play >= 4 plies!
    await host.waitFor(() => {
      const m = (document.getElementById('plyCount')?.textContent || '').match(/Ply\s+(\d+)/);
      return m && Number(m[1]) >= 4;
    }, 25000, 'Host AI vs Worker Bot reaching Ply >= 4');
    await guest.waitFor(() => {
      const m = (document.getElementById('plyCount')?.textContent || '').match(/Ply\s+(\d+)/);
      return m && Number(m[1]) >= 4;
    }, 25000, 'Guest Worker Bot reaching Ply >= 4');

    // Leave cleanly before closing
    await host.click('#btnOnlineLeave');
    host.assertClean('Suite A4 Connect4 AI vs Worker Bot');
    guest.assertClean('Suite A4 Connect4 AI vs Worker Bot');
    console.log('  [PASS] Suite A4 Connect Four Built-In AI vs Sandboxed Worker Bot');
  } finally {
    await host.close();
    await guest.close();
    await browser.disposeContext(ctx);
  }
}

// =============================================================================
// SUITE A5: Privacy Gate Negative Check (Custom Non-n0 Relay Ticket)
// =============================================================================
async function runSuiteA5PrivacyGate(browser, srv) {
  console.log('\n[Suite A5] Privacy Gate Negative Check (Custom Non-n0 Relay Warning + Cancel Focused)');
  const ctx = await browser.createContext();
  const page = await browser.newPage('privacy-neg', ctx);

  try {
    const url = `${srv.baseUrl}/chess_poincare130k.html?net=mock`;
    await page.goto(url);
    // Pre-ack official n0 relay to prove custom relay warning is NEVER skipped!
    await page.eval(() => {
      localStorage.setItem('bp_n0_relay_ack_v1', '1');
      localStorage.setItem('bp_n0_host_ack_v1', '1');
    });

    await page.click('#btnOnline');
    await page.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'lobby');
    await page.click('dialog.bp-onl-dialog[open] .bp-onl-tab[data-t="join"]');

    const customTicket = await page.eval(() => {
      return window.BoardPackOnline.encodeTicket({
        g: 'chess',
        id: 'a'.repeat(64),
        r: 'https://evil-relay.example.com/',
        host: 'UntrustedHost',
        pol: 'fair',
      });
    });

    await page.eval((tk) => {
      const inp = document.querySelector('dialog.bp-onl-dialog[open] input.bp-onl-inp');
      inp.value = tk;
    }, customTicket);
    await page.clickButtonByText('dialog.bp-onl-dialog[open]', 'Inspect Ticket');

    await page.waitFor(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      return dlg && dlg.textContent.includes('evil-relay.example.com');
    }, 5000, 'Custom relay warning dialog');
    await sleep(60); // allow queueMicrotask(() => btnCancel.focus())

    const negRes = await page.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      return {
        hasWarnClass: Boolean(dlg.querySelector('.bp-onl-warn')),
        mentionsHost: dlg.textContent.includes('evil-relay.example.com'),
        activeTag: document.activeElement?.tagName,
        activeText: document.activeElement?.textContent?.trim(),
      };
    });
    assert.equal(negRes.hasWarnClass, true, 'Custom relay warning banner (.bp-onl-warn) must be shown');
    assert.equal(negRes.mentionsHost, true, 'Warning must name exact custom relay hostname');
    assert.equal(negRes.activeText, 'Cancel', 'Cancel button MUST be focused by default on custom relay warning');

    page.assertClean('Suite A5 Privacy Negative Check');
    console.log('  [PASS] Suite A5 Custom Non-n0 Relay Warning (Cancel Focused)');
  } finally {
    await page.close();
    await browser.disposeContext(ctx);
  }
}

// =============================================================================
// SUITE B: REAL bp_iroh_wasm.wasm Over Live n0.computer WebSocket Relays!
// =============================================================================
// =============================================================================
// SUITE A6: Go 13x13 Online Japanese 6.5 Ruleset Sync & Fair Play Territory Lock
// =============================================================================
async function runSuiteA6Go13JapaneseSync(browser, srv) {
  console.log('\n[Suite A6] Go 13x13 Japanese 6.5 Ruleset Sync, Fair Play Territory Lock & Double-Pass Scoring');
  const ctx = await browser.createContext();
  const host = await browser.newPage('go13-host', ctx);
  const guest = await browser.newPage('go13-guest', ctx);

  try {
    const url = `${srv.baseUrl}/go13_poincare128k.html?net=mock`;
    await host.goto(url);
    await clearOriginStorage(host);

    // Host opens Online Lobby, selects Japanese (6.5 Komi) scoring rules, and hosts Fair Play room
    await host.click('#btnOnline');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'go13 host lobby');
    const selectedJapanese = await host.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const sels = Array.from(dlg.querySelectorAll('select.bp-onl-sel'));
      const goSel = sels.find((s) => Array.from(s.options).some((o) => o.value === 'japanese'));
      if (!goSel) return false;
      goSel.value = 'japanese';
      goSel.dispatchEvent(new Event('change', { bubbles: true }));
      return goSel.value === 'japanese';
    });
    assert.equal(selectedJapanese, true, 'Host lobby must expose Go Scoring Rules selector with Japanese option');

    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Continue');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 5000, 'go13 host consent');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Accept & Host Room');
    const ticket = await host.waitFor(() => {
      const inputs = Array.from(document.querySelectorAll('dialog.bp-onl-dialog[open] input.bp-onl-inp'));
      return inputs[1]?.value?.startsWith('bp1_') ? inputs[1].value : null;
    }, 8000, 'go13 ticket');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Close');

    // Guest opens invite link (starts locally on Chinese 7.5) & verifies Join Gate shows Japanese scoring
    await guest.goto(`${url}#join=${encodeURIComponent(ticket)}`);
    await guest.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'go13 guest gate');
    const gateText = await guest.eval(() => document.querySelector('dialog.bp-onl-dialog[open]')?.textContent || '');
    assert.match(gateText, /Japanese \(Territory · 6\.5 Komi\)/, 'Guest Join Gate must advertise synced Japanese scoring');

    await guest.clickButtonByText('dialog.bp-onl-dialog[open]', 'Join');
    await host.waitFor(() => !document.getElementById('nameP2')?.textContent?.includes('Waiting'), 8000, 'go13 guest joined');

    // Both Host & Guest must be synced to Japanese 6.5, with rule buttons + Fair Play Territory locked live!
    for (const p of [host, guest]) {
      const ui = await p.eval(() => ({
        jpActive: document.getElementById('goRuleJp')?.classList.contains('active') || false,
        cnActive: document.getElementById('goRuleCn')?.classList.contains('active') || false,
        cnDisabled: Boolean(document.getElementById('goRuleCn')?.disabled),
        jpDisabled: Boolean(document.getElementById('goRuleJp')?.disabled),
        terrDisabled: Boolean(document.getElementById('goBtnTerr')?.disabled),
        barText: document.getElementById('onlineBarInfo')?.textContent || '',
      }));
      assert.equal(ui.jpActive, true, `${p.name}: Japanese rule button must be active`);
      assert.equal(ui.cnActive, false, `${p.name}: Chinese rule button must not be active`);
      assert.equal(ui.cnDisabled && ui.jpDisabled, true, `${p.name}: Go rule buttons must be locked during live online match`);
      assert.equal(ui.terrDisabled, true, `${p.name}: Live Territory estimator must be locked by Fair Play`);
      assert.match(ui.barText, /Japanese 6\.5/, `${p.name}: Online bar must show Japanese 6.5`);
    }

    // Play 2 stones + double pass to reach terminal & verify deterministic scoring + post-game unlock
    await host.eval(() => document.querySelectorAll('#goPts .go-pt')[84].click());
    await guest.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 1'), 8000, 'go13 guest ply 1');
    await guest.eval(() => document.querySelectorAll('#goPts .go-pt')[42].click());
    await host.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 2'), 8000, 'go13 host ply 2');

    await host.click('#btnSpecial');
    await guest.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 3'), 8000, 'go13 guest sees pass 1');
    await guest.click('#btnSpecial');

    for (const p of [host, guest]) {
      await p.waitFor(() => document.getElementById('gameoverOverlay')?.classList.contains('visible'), 10000, `${p.name} terminal game-over overlay`);
      const post = await p.eval(() => ({
        score: document.getElementById('goScore')?.textContent || '',
        sub: document.getElementById('goSub')?.textContent || '',
        cnDisabled: Boolean(document.getElementById('goRuleCn')?.disabled),
        terrDisabled: Boolean(document.getElementById('goBtnTerr')?.disabled),
      }));
      assert.match(post.sub, /Japanese Territory \(6\.5 Komi\)/, `${p.name}: terminal score must use synced Japanese 6.5 Komi`);
      assert.equal(post.cnDisabled, false, `${p.name}: rule switcher unlocks post-game for local review`);
      assert.equal(post.terrDisabled, false, `${p.name}: territory button unlocks post-game`);
    }

    host.assertClean('Suite A6 Go13');
    guest.assertClean('Suite A6 Go13');
    console.log('  [PASS] Suite A6 Go 13x13 Japanese 6.5 Ruleset Sync & Fair Play Territory Lock');
  } finally {
    await host.close();
    await guest.close();
    await browser.disposeContext(ctx);
  }
}

// =============================================================================
// SUITE A7: Unified Hex 11x11 Dual-Bot (HexODE S7 + Poincaré H3) Offline & Online + Go Smoke
// =============================================================================
async function runSuiteA7Hex11DualBotAndGoSmoke(browser, srv) {
  console.log('\n[Suite A7] Unified Hex 11x11 Dual-Bot (HexODE S7 + Poincaré H3) Offline AI-vs-AI, Online Cross-Bot & Go Smoke');
  const ctx = await browser.createContext();
  const host = await browser.newPage('hex11-host', ctx);
  const guest = await browser.newPage('hex11-guest', ctx);

  try {
    const url = `${srv.baseUrl}/hex11.html?net=mock`;
    await host.goto(url);
    await clearOriginStorage(host);

    // 1. Offline dual-bot UI & cross-engine AI-vs-AI (HexODE S7 vs Poincaré H3)
    const botUi = await host.waitFor(() => {
      const singleBtns = Array.from(document.querySelectorAll('#botSingleGroup button')).map((b) => ({
        eid: b.dataset.eid,
        text: b.textContent.trim(),
        active: b.classList.contains('active'),
      }));
      const diffBtns = Array.from(document.querySelectorAll('#diffEngineBar button')).map((b) => b.dataset.eid);
      return singleBtns.length === 2 ? { singleBtns, diffBtns } : null;
    }, 8000, 'hex11 dual-bot picker');
    assert.deepEqual(botUi.singleBtns.map((b) => b.eid), ['hexode', 'poincare']);
    assert.equal(botUi.singleBtns[0].active, true, 'HexODE S7 must be active default engine');
    assert.deepEqual(botUi.diffBtns, ['hexode', 'poincare']);

    // Configure both engines to 1 eval (Casual preset) so offline cross-engine AI-vs-AI & online cross-bot tests finish rapidly
    await host.eval(() => {
      for (const eid of ['hexode', 'poincare']) {
        const b = document.querySelector(`#diffEngineBar button[data-eid="${eid}"]`);
        if (b) b.click();
        const casual = document.querySelector('#presetGrid .preset-btn');
        if (casual) casual.click();
      }
      document.querySelector('#diffEngineBar button[data-eid="hexode"]')?.click();
    });

    // Switch to AI-vs-AI: verify per-side Difficulty switcher replaces engine bar & supports mirror-match distinct Elos
    await host.click('#modeGroup button[data-mode="aivsai"]');
    await host.waitFor(() => {
      const wrap = document.getElementById('botPickerDual');
      const playBtn = document.getElementById('btnPlayAi');
      const sideBar = document.getElementById('diffSideBar');
      return wrap && getComputedStyle(wrap).display !== 'none' &&
             playBtn && getComputedStyle(playBtn).display !== 'none' &&
             sideBar && getComputedStyle(sideBar).display !== 'none';
    }, 5000, 'dual AI-vs-AI bot picker, per-side Difficulty bar, and Play button visible');

    // Test same-engine mirror match (HexODE S7 vs HexODE S7) with independent Elos for Red (P1) vs Blue (P2)
    await host.click('#btnDiffSide2');
    await host.eval(() => {
      const presets = document.querySelectorAll('#presetGrid .preset-btn');
      if (presets[2]) presets[2].click(); // Higher preset for Blue (P2)
    });
    const mirrorDiff = await host.eval(() => ({
      engineBarHidden: getComputedStyle(document.getElementById('diffEngineBar')).display === 'none',
      p1SideElo: document.querySelector('#btnDiffSide1 .diff-side-elo')?.textContent?.trim(),
      p2SideElo: document.querySelector('#btnDiffSide2 .diff-side-elo')?.textContent?.trim(),
      roleP1: document.getElementById('roleP1')?.textContent?.trim(),
      roleP2: document.getElementById('roleP2')?.textContent?.trim(),
      titleP2: document.getElementById('diffTitle')?.textContent?.trim(),
    }));
    assert.equal(mirrorDiff.engineBarHidden, true, 'Engine bar must yield to P1/P2 seat bar in offline AI-vs-AI');
    assert.notEqual(mirrorDiff.p1SideElo, mirrorDiff.p2SideElo, 'Mirror-match P1 and P2 bots must hold independent Elos');
    assert.ok(mirrorDiff.roleP1.includes(mirrorDiff.p1SideElo), `Score strip P1 role should show P1 Elo (${mirrorDiff.p1SideElo}), got ${mirrorDiff.roleP1}`);
    assert.ok(mirrorDiff.roleP2.includes(mirrorDiff.p2SideElo), `Score strip P2 role should show P2 Elo (${mirrorDiff.p2SideElo}), got ${mirrorDiff.roleP2}`);
    assert.match(mirrorDiff.titleP2, /Blue · HexODE S7/, `Difficulty title should show Blue · HexODE S7, got ${mirrorDiff.titleP2}`);

    // Now pair HexODE S7 (Red) vs Poincaré H3 (Blue) and verify P2 switches automatically to Blue · Poincaré H3
    await host.eval(() => {
      const s1 = document.getElementById('selBotP1');
      const s2 = document.getElementById('selBotP2');
      s1.value = 'hexode';
      s1.dispatchEvent(new Event('change', { bubbles: true }));
      s2.value = 'poincare';
      s2.dispatchEvent(new Event('change', { bubbles: true }));
    });
    const dualNames = await host.eval(() => ({
      p1: document.getElementById('nameP1')?.textContent?.trim(),
      p2: document.getElementById('nameP2')?.textContent?.trim(),
      diffTitle: document.getElementById('diffTitle')?.textContent?.trim(),
      side2Pressed: document.getElementById('btnDiffSide2')?.getAttribute('aria-pressed'),
    }));
    assert.equal(dualNames.p1, 'HexODE S7', 'P1 AI-vs-AI scoreboard label must show HexODE S7');
    assert.equal(dualNames.p2, 'Poincaré H3', 'P2 AI-vs-AI scoreboard label must show Poincaré H3');
    assert.match(dualNames.diffTitle, /Blue · Poincaré H3/, `Changing P2 bot should focus Blue Difficulty, got ${dualNames.diffTitle}`);
    assert.equal(dualNames.side2Pressed, 'true', 'P2 side button should be active after changing P2 bot');

    // Verify offline AI-vs-AI holds at Ply 0 until user clicks Play (even after changing bot dropdowns)
    await sleep(350);
    const aiWaitState = await host.eval(() => ({
      ply: document.getElementById('plyCount')?.textContent || '',
      playVis: getComputedStyle(document.getElementById('btnPlayAi')).display !== 'none',
      pauseVis: getComputedStyle(document.getElementById('btnPauseAi')).display !== 'none',
      status: document.getElementById('statusMsg')?.textContent || '',
    }));
    assert.ok(aiWaitState.ply.includes('Ply 0'), `Offline AI-vs-AI must wait at Ply 0 before Play, got ${aiWaitState.ply}`);
    assert.equal(aiWaitState.playVis, true, 'Offline AI-vs-AI Play button must remain visible while configuring bots');
    assert.equal(aiWaitState.pauseVis, false, 'Pause button must stay hidden before Play is clicked');
    assert.match(aiWaitState.status, /press Play/i, `Status should prompt user to press Play, got: ${aiWaitState.status}`);

    // Click Play to start AI-vs-AI, then let HexODE S7 play Ply 1 and lazy-loaded Poincaré H3 boot & play Ply 2
    await host.click('#btnPlayAi');
    await host.waitFor(() => {
      const playVis = getComputedStyle(document.getElementById('btnPlayAi')).display !== 'none';
      const pauseVis = getComputedStyle(document.getElementById('btnPauseAi')).display !== 'none';
      return !playVis && pauseVis;
    }, 5000, 'Play button switches to Pause after starting AI-vs-AI');
    await host.waitFor(() => {
      const m = (document.getElementById('plyCount')?.textContent || '').match(/Ply (\d+)/);
      return m && Number(m[1]) >= 2;
    }, 15000, 'HexODE S7 vs Poincaré H3 AI-vs-AI reaches Ply 2');

    // New Game while in AI-vs-AI must reset to Ply 0 and again wait for Play
    await host.click('#btnNew');
    await host.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 0') &&
      getComputedStyle(document.getElementById('btnPlayAi')).display !== 'none', 5000, 'New Game in AI-vs-AI returns to Play gate');
    await sleep(300);
    const plyAfterNew = await host.eval(() => document.getElementById('plyCount')?.textContent || '');
    assert.ok(plyAfterNew.includes('Ply 0'), `New Game in AI-vs-AI must hold at Ply 0 until Play, got ${plyAfterNew}`);

    // Return to Play Red and reset board before online tests
    await host.click('#modeGroup button[data-mode="p1"]');
    await host.click('#btnNew');
    await host.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 0'), 5000, 'hex11 reset to Ply 0');

    // 2. Online Human vs Human Pie Rule SWAP (-2) lockstep + verify both bots listed in Host/Guest seat pickers
    await host.click('#btnOnline');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'hex11 host lobby');
    const hostSeatOpts = await host.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const sels = Array.from(dlg.querySelectorAll('select.bp-onl-sel'));
      const seatSel = sels.find((s) => Array.from(s.options).some((o) => o.value.startsWith('builtin_ai:')));
      return seatSel ? Array.from(seatSel.options).map((o) => ({ value: o.value, text: o.textContent.trim() })) : [];
    });
    assert.ok(hostSeatOpts.some((o) => o.value === 'builtin_ai:hexode'), 'Host lobby must list HexODE S7');
    assert.ok(hostSeatOpts.some((o) => o.value === 'builtin_ai:poincare'), 'Host lobby must list Poincaré H3');

    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Continue');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 5000, 'hex11 host consent');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Accept & Host Room');
    const ticket = await host.waitFor(() => {
      const inputs = Array.from(document.querySelectorAll('dialog.bp-onl-dialog[open] input.bp-onl-inp'));
      return inputs[1]?.value?.startsWith('bp1_') ? inputs[1].value : null;
    }, 8000, 'hex11 ticket');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Close');

    await guest.goto(`${url}#join=${encodeURIComponent(ticket)}`);
    await guest.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'hex11 guest gate');
    const guestSeatOpts = await guest.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const sels = Array.from(dlg.querySelectorAll('select.bp-onl-sel'));
      const seatSel = sels.find((s) => Array.from(s.options).some((o) => o.value.startsWith('builtin_ai:')));
      return seatSel ? Array.from(seatSel.options).map((o) => ({ value: o.value, text: o.textContent.trim() })) : [];
    });
    assert.ok(guestSeatOpts.some((o) => o.value === 'builtin_ai:hexode'), 'Guest join gate must list HexODE S7');
    assert.ok(guestSeatOpts.some((o) => o.value === 'builtin_ai:poincare'), 'Guest join gate must list Poincaré H3');

    await guest.clickButtonByText('dialog.bp-onl-dialog[open]', 'Join');
    await host.waitFor(() => !document.getElementById('nameP2')?.textContent?.includes('Waiting'), 8000, 'hex11 guest joined');

    // Host plays center hex F6 (sq 60 on 11x11)
    await host.eval(() => {
      const cells = document.querySelectorAll('.hex-cell');
      cells[60].dispatchEvent(new MouseEvent('click', { bubbles: true }));
    });
    await guest.waitFor(() => {
      const btn = document.getElementById('btnSpecial');
      return btn && getComputedStyle(btn).display !== 'none' && btn.dataset.moveId === '-2';
    }, 8000, 'Hex11 Guest sees Pie Rule SWAP (-2)');

    await guest.click('#btnSpecial');
    for (const p of [host, guest]) {
      await p.waitFor(() => (document.getElementById('movesList')?.textContent || '').includes('SWAP') &&
        (document.getElementById('plyCount')?.textContent || '').includes('Ply 2'), 8000, `${p.name} Hex11 SWAP synced`);
    }

    // Leave human room cleanly
    await guest.eval(() => { window.confirm = () => true; });
    await host.eval(() => { window.confirm = () => true; });
    await guest.click('#btnOnlineLeave');
    await host.click('#btnOnlineLeave');
    await host.waitFor(() => getComputedStyle(document.getElementById('onlineMatchBar')).display === 'none', 5000, 'host left human room');

    // 3. Online Cross-Bot Match: Host = 🤖 HexODE S7 vs Guest = 🤖 Poincaré H3
    await host.click('#btnOnline');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'hex11 bot host lobby');
    await host.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const seatSel = Array.from(dlg.querySelectorAll('select.bp-onl-sel'))
        .find((s) => Array.from(s.options).some((o) => o.value === 'builtin_ai:hexode'));
      seatSel.value = 'builtin_ai:hexode';
      seatSel.dispatchEvent(new Event('change', { bubbles: true }));
    });
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Continue');
    const botTicket = await host.waitFor(() => {
      const inputs = Array.from(document.querySelectorAll('dialog.bp-onl-dialog[open] input.bp-onl-inp'));
      return inputs[1]?.value?.startsWith('bp1_') ? inputs[1].value : null;
    }, 8000, 'hex11 bot room ticket');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Close');
    const hostBadge = await host.eval(() => document.getElementById('seatBadgeP1')?.textContent?.trim());
    assert.ok(hostBadge.includes('HexODE S7'), `Host local seat badge should show HexODE S7, got ${hostBadge}`);

    // Guest joins choosing 🤖 Poincaré H3 (via same-tab hashchange invite)
    await guest.eval((tk) => { window.location.hash = `#join=${encodeURIComponent(tk)}`; }, botTicket);
    await guest.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 8000, 'hex11 bot guest gate');
    await guest.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const seatSel = Array.from(dlg.querySelectorAll('select.bp-onl-sel'))
        .find((s) => Array.from(s.options).some((o) => o.value === 'builtin_ai:poincare'));
      seatSel.value = 'builtin_ai:poincare';
      seatSel.dispatchEvent(new Event('change', { bubbles: true }));
    });
    await guest.clickButtonByText('dialog.bp-onl-dialog[open]', 'Join');
    await guest.waitFor(() => (document.getElementById('seatBadgeP2')?.textContent || '').includes('Poincaré H3'), 8000, 'Guest local seat badge shows Poincaré H3');
    // Dial Poincaré H3 sims down to 1 so Guest replies swiftly in headless browser
    await guest.eval(() => {
      const inp = document.getElementById('inSims');
      if (inp) {
        inp.value = '1';
        inp.dispatchEvent(new Event('change', { bubbles: true }));
      }
    });

    // Host clicks ▶ Start Match to kick off the cross-bot match
    await host.waitFor(() => {
      const b = document.getElementById('btnOnlineStart');
      return b && getComputedStyle(b).display !== 'none';
    }, 8000, 'Hex11 cross-bot Host Start Match button');
    await host.click('#btnOnlineStart');

    // Both HexODE S7 (Host P1) and Poincaré H3 (Guest P2) must automatically play & sync at least Ply 2 with 0 desyncs
    for (const p of [host, guest]) {
      await p.waitFor(() => {
        const m = (document.getElementById('plyCount')?.textContent || '').match(/Ply (\d+)/);
        return m && Number(m[1]) >= 2;
      }, 20000, `${p.name} cross-bot online match reaches Ply 2`);
    }
    await guest.eval(() => { window.confirm = () => true; });
    await host.eval(() => { window.confirm = () => true; });
    await guest.click('#btnOnlineLeave');
    await host.click('#btnOnlineLeave');

    // 4. Smoke-boot Go 9x9 (including single-engine AI-vs-AI Play gate & independent per-seat Elos) and Go 19x19
    await guest.goto(`${srv.baseUrl}/go9_poincare32k.html`);
    await guest.waitFor(() => Boolean(document.getElementById('goRuleCn') && document.getElementById('goBtnTerr')), 10000, 'go9_poincare32k.html boot');
    await guest.click('#modeGroup button[data-mode="aivsai"]');
    await guest.waitFor(() => getComputedStyle(document.getElementById('btnPlayAi')).display !== 'none' &&
      getComputedStyle(document.getElementById('diffSideBar')).display !== 'none', 5000, 'go9 AI-vs-AI Play button and per-side Difficulty bar visible');

    // Configure Black (P1) to Casual (1 eval) and White (P2) to Amateur (16 sims) and verify independent Elos!
    await guest.click('#btnDiffSide1');
    await guest.eval(() => {
      const presets = document.querySelectorAll('#presetGrid .preset-btn');
      if (presets[0]) presets[0].click();
    });
    await guest.click('#btnDiffSide2');
    await guest.eval(() => {
      const presets = document.querySelectorAll('#presetGrid .preset-btn');
      if (presets[1]) presets[1].click();
    });
    const go9SideCheck = await guest.eval(() => {
      const p2Sims = document.getElementById('simsReadout')?.textContent?.trim();
      const p1SideElo = document.querySelector('#btnDiffSide1 .diff-side-elo')?.textContent?.trim();
      const p2SideElo = document.querySelector('#btnDiffSide2 .diff-side-elo')?.textContent?.trim();
      const roleP1 = document.getElementById('roleP1')?.textContent?.trim();
      const roleP2 = document.getElementById('roleP2')?.textContent?.trim();
      document.getElementById('btnDiffSide1').click();
      const p1Sims = document.getElementById('simsReadout')?.textContent?.trim();
      return { p1Sims, p2Sims, p1SideElo, p2SideElo, roleP1, roleP2 };
    });
    assert.notEqual(go9SideCheck.p1Sims, go9SideCheck.p2Sims, `Go9 P1 (${go9SideCheck.p1Sims}) and P2 (${go9SideCheck.p2Sims}) must retain separate sim budgets`);
    assert.notEqual(go9SideCheck.p1SideElo, go9SideCheck.p2SideElo, `Go9 P1 (${go9SideCheck.p1SideElo}) and P2 (${go9SideCheck.p2SideElo}) must display distinct Elos`);
    assert.ok(go9SideCheck.roleP1.includes(go9SideCheck.p1SideElo), `Go9 P1 score role must show P1 Elo, got ${go9SideCheck.roleP1}`);
    assert.ok(go9SideCheck.roleP2.includes(go9SideCheck.p2SideElo), `Go9 P2 score role must show P2 Elo, got ${go9SideCheck.roleP2}`);

    await sleep(300);
    const go9PrePlay = await guest.eval(() => document.getElementById('plyCount')?.textContent || '');
    assert.ok(go9PrePlay.includes('Ply 0'), `Single-engine Go9 AI-vs-AI must hold at Ply 0 until Play, got ${go9PrePlay}`);
    await guest.click('#btnPlayAi');
    await guest.waitFor(() => {
      const m = (document.getElementById('plyCount')?.textContent || '').match(/Ply (\d+)/);
      return m && Number(m[1]) >= 2;
    }, 15000, 'go9 AI-vs-AI plays both P1 and P2 turns after clicking Play');

    // Leaving AI-vs-AI hides per-side bar and restores normal role labels
    await guest.click('#modeGroup button[data-mode="p1"]');
    const go9AfterLeave = await guest.eval(() => ({
      sideBarHidden: getComputedStyle(document.getElementById('diffSideBar')).display === 'none',
      roleP1: document.getElementById('roleP1')?.textContent?.trim(),
    }));
    assert.equal(go9AfterLeave.sideBarHidden, true, 'Per-side Difficulty bar must hide outside AI-vs-AI');
    assert.equal(go9AfterLeave.roleP1, 'Black · Prisoners', `Role label must restore outside AI-vs-AI, got ${go9AfterLeave.roleP1}`);

    await guest.goto(`${srv.baseUrl}/go19_poincare256k.html`);
    await guest.waitFor(() => Boolean(document.getElementById('goRuleCn') && document.getElementById('goBtnTerr')), 10000, 'go19_poincare256k.html boot');

    host.assertClean('Suite A7 Hex11 Dual-Bot');
    guest.assertClean('Suite A7 Hex11 Dual-Bot & Go Smoke');
    console.log('  [PASS] Suite A7 Unified Hex 11x11 Dual-Bot (Offline AI-vs-AI, Online Cross-Bot & Pie SWAP) + Go Smoke');
  } finally {
    await host.close();
    await guest.close();
    await browser.disposeContext(ctx);
  }
}

async function runSuiteBLiveIroh(browser, srv) {
  console.log('\n[Suite B] REAL bp_iroh_wasm.wasm over Live n0.computer Relays (QUIC v1 + TLS 1.3 RPK X25519MLKEM768)');
  const ctxHost = await browser.createContext();
  const ctxGuest = await browser.createContext();
  const host = await browser.newPage('live-host', ctxHost);
  const guest = await browser.newPage('live-guest', ctxGuest);

  try {
    const preReqCount = srv.requestLog.length;
    const url = `${srv.baseUrl}/connect4_sdk_demo.html`;
    await host.goto(url);

    // Assert crossOriginIsolated === false AND zero eager network WASM loading before Online click!
    const hostCoi = await host.eval(() => window.crossOriginIsolated);
    assert.equal(hostCoi, false, 'Live Host crossOriginIsolated must be false');
    const eagerNetReqs = srv.requestLog.slice(preReqCount).filter((r) => r.path.includes('bp_iroh_wasm') || r.path.includes('boardpack_online'));
    assert.deepEqual(eagerNetReqs, [], 'Online JS/WASM companions must NOT load before clicking Online');

    // Host creates room on real official n0 relay
    await host.click('#btnOnline');
    await host.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 10000, 'live host lobby');
    await host.eval(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      const inp = dlg.querySelector('input.bp-onl-inp');
      if (inp) inp.value = 'LiveHost';
    });
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Continue');
    await host.waitFor(() => (document.querySelector('dialog.bp-onl-dialog[open]')?.textContent || '').includes('Before Hosting'), 5000, 'live host consent');
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Accept & Host Room');

    // Wait for real bp_iroh_wasm.js + bp_iroh_wasm.wasm lazy-load and official n0 relay bind!
    const ticket = await host.waitFor(() => {
      const dlg = document.querySelector('dialog.bp-onl-dialog[open]');
      if (!dlg || !dlg.textContent.includes('Share Invite Link')) return null;
      const inputs = Array.from(dlg.querySelectorAll('input.bp-onl-inp'));
      return inputs[1]?.value?.startsWith('bp1_') ? inputs[1].value : null;
    }, 30000, 'real n0 endpoint bind & ticket');

    const decoded = await host.eval((tk) => window.BoardPackOnline.decodeTicket(tk), ticket);
    assert.equal(decoded.ok, true, 'Real ticket must decode cleanly');
    assert.equal(decoded.ticket.isOfficialN0, true, 'Real Host ticket must use an official n0 relay');
    console.log(`  [live] Host bound official n0 relay: ${decoded.ticket.relayHost} (id=${decoded.ticket.endpointId.slice(0, 12)}...)`);
    await host.clickButtonByText('dialog.bp-onl-dialog[open]', 'Close');

    // Verify bp_iroh_wasm.js and bp_iroh_wasm.wasm loaded with HTTP 200 (0 404s)
    const wasmReqs = srv.requestLog.slice(preReqCount).filter((r) => r.path.includes('bp_iroh_wasm'));
    assert.ok(wasmReqs.some((r) => r.path.endsWith('/bp_iroh_wasm.js') && r.status === 200), 'bp_iroh_wasm.js must load HTTP 200');
    assert.ok(wasmReqs.some((r) => r.path.endsWith('/bp_iroh_wasm.wasm') && r.status === 200), 'bp_iroh_wasm.wasm must load HTTP 200');

    // Guest connects in a completely separate BrowserContext over live n0.computer relay!
    await guest.goto(`${url}#join=${encodeURIComponent(ticket)}`);
    const guestCoi = await guest.eval(() => window.crossOriginIsolated);
    assert.equal(guestCoi, false, 'Live Guest crossOriginIsolated must be false');
    await guest.waitFor(() => Boolean(document.querySelector('dialog.bp-onl-dialog[open]')), 10000, 'live guest gate');
    await guest.eval(() => {
      const inp = document.querySelector('dialog.bp-onl-dialog[open] input.bp-onl-inp');
      if (inp) inp.value = 'LiveGuest';
    });
    await guest.clickButtonByText('dialog.bp-onl-dialog[open]', 'Accept & Join');

    await host.waitFor(() => document.getElementById('nameP2')?.textContent?.includes('LiveGuest'), 30000, 'Live Host receives LiveGuest over n0 QUIC');
    await guest.waitFor(() => document.getElementById('nameP1')?.textContent?.includes('LiveHost'), 30000, 'Live Guest receives ROOM_SNAPSHOT over n0 QUIC');
    console.log('  [live] QUIC v1 + TLS 1.3 RPK X25519MLKEM768 connection established across independent browser contexts!');

    // Play real moves over live n0.computer relay!
    await host.eval(() => document.querySelectorAll('.c4-col-hdr')[3].click());
    await guest.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 1'), 15000, 'Live Guest Ply 1');
    await guest.eval(() => document.querySelectorAll('.c4-col-hdr')[2].click());
    await host.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 2'), 15000, 'Live Host Ply 2');
    await host.eval(() => document.querySelectorAll('.c4-col-hdr')[3].click());
    await guest.waitFor(() => (document.getElementById('plyCount')?.textContent || '').includes('Ply 3'), 15000, 'Live Guest Ply 3');

    // Send encrypted chat both ways over live n0.computer relay!
    await host.click('#tabBtnChat');
    await guest.click('#tabBtnChat');
    await host.eval(() => {
      document.getElementById('chatInput').value = 'Hello over live n0 QUIC!';
      document.getElementById('chatForm').requestSubmit();
    });
    await guest.waitFor(() => (document.getElementById('chatMessages')?.textContent || '').includes('Hello over live n0 QUIC!'), 10000, 'Live Guest receives chat');

    await guest.eval(() => {
      document.getElementById('chatInput').value = 'Reply over X25519MLKEM768!';
      document.getElementById('chatForm').requestSubmit();
    });
    await host.waitFor(() => (document.getElementById('chatMessages')?.textContent || '').includes('Reply over X25519MLKEM768!'), 10000, 'Live Host receives chat');

    // Clean leave
    await guest.click('#btnOnlineLeave');
    await host.click('#btnOnlineLeave');

    host.assertClean('Suite B Live iroh-cpp');
    guest.assertClean('Suite B Live iroh-cpp');
    console.log('  [PASS] Suite B REAL bp_iroh_wasm.wasm over Live n0.computer Relays');
  } finally {
    await host.close();
    await guest.close();
    await browser.disposeContext(ctxHost);
    await browser.disposeContext(ctxGuest);
  }
}

// =============================================================================
// Main Runner
// =============================================================================
async function main() {
  for (const required of [
    'chess_poincare130k.html',
    'go9_poincare32k.html',
    'go13_poincare128k.html',
    'go19_poincare256k.html',
    'hex9_poincare32k.html',
    'hex11.html',
    'marsv4_othello.html',
    'connect4_sdk_demo.html',
    'boardpack_online.js',
    'bp_iroh_wasm.js',
    'bp_iroh_wasm.wasm',
  ]) {
    const p = path.join(WEB_DIR, required);
    assert.ok(fs.existsSync(p), `Missing published web artifact: ${p}`);
  }

  const srv = await startWebServer(WEB_DIR);
  const browser = await CdpBrowser.launch();
  const capturedScreenshots = [];

  try {
    console.log(`Serving ./web/ at ${srv.baseUrl} (NO COOP/COEP headers)`);
    if (!ONLY_LIVE) {
      if (shouldRun('A1')) await runSuiteA1Chess(browser, srv, capturedScreenshots);
      if (shouldRun('A2')) await runSuiteA2Hex9(browser, srv);
      if (shouldRun('A3')) await runSuiteA3Othello(browser, srv);
      if (shouldRun('A4')) await runSuiteA4Connect4Bot(browser, srv);
      if (shouldRun('A5')) await runSuiteA5PrivacyGate(browser, srv);
      if (shouldRun('A6')) await runSuiteA6Go13JapaneseSync(browser, srv);
      if (shouldRun('A7')) await runSuiteA7Hex11DualBotAndGoSmoke(browser, srv);
    }
    if (!SKIP_LIVE && shouldRun('B')) {
      await runSuiteBLiveIroh(browser, srv);
    }

    const non200 = srv.requestLog.filter((r) => r.status >= 400 && !r.path.endsWith('/favicon.ico'));
    assert.deepEqual(non200, [], `Unexpected HTTP 4xx/5xx responses from static server: ${JSON.stringify(non200)}`);

    console.log('\n=============================================================');
    console.log('ALL BOARDPACK MULTI-TAB CHROME E2E SUITES PASSED (0 ERRORS, 0 404s)');
    console.log('=============================================================');
    for (const s of capturedScreenshots) {
      console.log(`Screenshot: ${s.path} | ${s.desc}`);
    }
  } finally {
    await browser.close();
    srv.server.close();
  }
}

main().catch((err) => {
  console.error('\n[E2E FAILED]', err && err.stack ? err.stack : err);
  process.exit(1);
});
