import { spawn } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import path from "node:path";
import readline from "node:readline";
import { fileURLToPath } from "node:url";
import { chromium } from "playwright-core";

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const repoRoot = path.resolve(__dirname, "../..");

function findBrowserExecutable() {
  const candidates = [
    process.env.CHROME_PATH,
    "C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
    "C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
    "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
    "C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
    "/usr/bin/google-chrome",
    "/usr/bin/chromium",
    "/usr/bin/chromium-browser",
  ].filter(Boolean);

  for (const p of candidates) {
    if (fs.existsSync(p)) return p;
  }
  throw new Error(
    "No Chrome/Edge browser executable found. Set CHROME_PATH environment variable."
  );
}

function resolveArtifactPair(relDir, baseName) {
  const roots = [
    process.env.WASM_BIN_DIR,
    "C:\\Users\\user\\.cache\\iroh-bazel-wasm\\execroot\\_main\\bazel-out\\wasm-fastbuild\\bin",
    "C:\\Users\\user\\.cache\\iroh-bazel-wasm\\execroot\\_main\\bazel-out\\wasm-opt\\bin",
    path.join(repoRoot, "bazel-bin"),
    "C:\\users\\user\\_bazel_user\\55o37vfe\\execroot\\_main\\bazel-out\\wasm-fastbuild\\bin",
  ].filter(Boolean);

  for (const r of roots) {
    const jsPath = path.join(r, relDir, `${baseName}.js`);
    const wasmPath = path.join(r, relDir, `${baseName}.wasm`);
    if (fs.existsSync(jsPath) && fs.existsSync(wasmPath)) {
      return { dir: path.join(r, relDir), jsPath, wasmPath };
    }
  }
  throw new Error(
    `Could not locate ${relDir}/${baseName}.{js,wasm} in any Bazel output dir. ` +
      `Build with: bazel --output_base=C:/Users/user/.cache/iroh-bazel-wasm build --experimental_convenience_symlinks=ignore --config=wasm //${relDir.replace(/\\/g, "/")}:${baseName}`
  );
}

function startStaticServer(mountMap) {
  return new Promise((resolve, reject) => {
    const server = http.createServer((req, res) => {
      const url = new URL(req.url, "http://127.0.0.1");
      if (url.pathname === "/" || url.pathname === "/runner.html") {
        res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
        fs.createReadStream(path.join(__dirname, "runner.html")).pipe(res);
        return;
      }
      if (url.pathname === "/iroh_e2e.html") {
        res.writeHead(200, { "Content-Type": "text/html; charset=utf-8" });
        fs.createReadStream(path.join(__dirname, "iroh_e2e.html")).pipe(res);
        return;
      }
      if (url.pathname === "/sdk/iroh_browser.mjs") {
        res.writeHead(200, { "Content-Type": "application/javascript; charset=utf-8" });
        fs.createReadStream(path.join(repoRoot, "src", "wasm", "iroh_browser.mjs")).pipe(res);
        return;
      }

      const m = url.pathname.match(/^\/artifacts\/([^/]+)\/([^/]+)$/);
      if (m) {
        const [, suite, file] = m;
        const dir = mountMap.get(suite);
        if (dir) {
          const full = path.join(dir, path.basename(file));
          if (fs.existsSync(full)) {
            const ext = path.extname(full);
            const ct =
              ext === ".wasm"
                ? "application/wasm"
                : ext === ".js" || ext === ".mjs"
                ? "application/javascript; charset=utf-8"
                : "application/octet-stream";
            // Deliberately NO COOP/COEP headers to prove single-threaded WASM works
            // without SharedArrayBuffer / crossOriginIsolated.
            res.writeHead(200, { "Content-Type": ct });
            fs.createReadStream(full).pipe(res);
            return;
          }
        }
      }

      res.writeHead(404);
      res.end("Not found");
    });

    server.on("error", reject);
    server.listen(0, "127.0.0.1", () => {
      const addr = server.address();
      resolve({ server, port: addr.port });
    });
  });
}

async function runPageSuite(browser, url, suite) {
  const context = await browser.newContext();
  const page = await context.newPage();
  const pageErrors = [];

  page.on("pageerror", (err) => {
    pageErrors.push(String(err));
  });

  const t0 = Date.now();
  await page.goto(url, { waitUntil: "domcontentloaded" });

  let passed = false;
  let failureReason = "";
  const deadline = Date.now() + suite.timeoutMs;

  while (Date.now() < deadline) {
    const state = await page.evaluate(() => ({
      logs: window.__irohLogs || [],
      errors: window.__irohErrors || [],
      crossOriginIsolated: !!window.__irohCrossOriginIsolated,
    }));

    const joined = state.logs.join("\n");
    if (suite.failPattern && suite.failPattern.test(joined)) {
      failureReason = `Failure marker matched in logs:\n${joined}`;
      break;
    }
    if (pageErrors.length > 0) {
      failureReason = `Uncaught pageerror: ${pageErrors.join("; ")}\nLogs:\n${joined}`;
      break;
    }
    if (suite.passCheck(joined)) {
      passed = true;
      const elapsed = Date.now() - t0;
      console.log(
        `\n=== [PASS] ${suite.name} (${elapsed}ms, crossOriginIsolated=${state.crossOriginIsolated}) ===`
      );
      for (const line of state.logs) {
        console.log(`  ${line}`);
      }
      if (state.crossOriginIsolated) {
        passed = false;
        failureReason = "Expected crossOriginIsolated=false (no COOP/COEP)";
      }
      break;
    }
    await new Promise((r) => setTimeout(r, 100));
  }

  if (!passed && !failureReason) {
    const logs = await page.evaluate(() => window.__irohLogs || []);
    failureReason = `Timed out after ${suite.timeoutMs}ms. Logs:\n${logs.join("\n")}`;
  }

  await context.close();
  if (!passed) {
    console.error(`\n=== [FAIL] ${suite.name} ===\n${failureReason}`);
    return false;
  }
  return true;
}

async function runNativeToChromeSuite(browser, port, nativeExe) {
  console.log(`\n[interop] Spawning native echo peer: ${nativeExe} --native-echo-peer`);
  const child = spawn(nativeExe, ["--native-echo-peer"], {
    env: {
      ...process.env,
      IROH_NATIVE_ECHO_PEER: "1",
      IROH_FORCE_STAGING_RELAYS: "1",
    },
    stdio: ["ignore", "pipe", "pipe"],
  });

  const stderrLines = [];
  child.stderr.on("data", (d) => stderrLines.push(d.toString()));

  let peerId = "";
  let doneSeen = false;
  const rl = readline.createInterface({ input: child.stdout });

  const readyPromise = new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      reject(new Error(`Native peer did not emit READY within 35s. stderr:\n${stderrLines.join("")}`));
    }, 35_000);
    rl.on("line", (line) => {
      console.log(`  [native-peer] ${line}`);
      if (line.startsWith("READY ")) {
        const parts = line.trim().split(/\s+/);
        peerId = parts[1] || "";
        clearTimeout(timer);
        resolve(peerId);
      } else if (line.trim() === "DONE") {
        doneSeen = true;
      }
    });
    child.on("exit", (code) => {
      if (!peerId) {
        clearTimeout(timer);
        reject(new Error(`Native peer exited (${code}) before READY. stderr:\n${stderrLines.join("")}`));
      }
    });
  });

  try {
    await readyPromise;
    const url =
      `http://127.0.0.1:${port}/iroh_e2e.html?mode=dial_peer` +
      `&peer=${encodeURIComponent(peerId)}` +
      `&alpn=${encodeURIComponent("iroh-cpp/interop/1")}` +
      `&relayMode=staging&pkarrMode=staging`;

    const ok = await runPageSuite(browser, url, {
      name: "Native C++ <-> Real Chrome Browser WASM Live n0.computer Staging Relay",
      timeoutMs: 30_000,
      passCheck: (logs) =>
        logs.includes("[e2e:dial_peer] bidi echo OK") &&
        logs.includes("[e2e:dial_peer] datagram echo OK") &&
        logs.includes("[e2e:dial_peer] PASS"),
      failPattern: /E2E_FAILED:|ABORT:/,
    });

    const exitCode = await new Promise((resolve) => {
      if (child.exitCode !== null) return resolve(child.exitCode);
      const t = setTimeout(() => {
        child.kill();
        resolve(-1);
      }, 5_000);
      child.once("exit", (c) => {
        clearTimeout(t);
        resolve(c);
      });
    });

    if (!ok || exitCode !== 0 || !doneSeen) {
      console.error(
        `[FAIL] Native<->Chrome interop failed (browserOk=${ok}, nativeExit=${exitCode}, doneSeen=${doneSeen})`
      );
      return false;
    }
    return true;
  } finally {
    rl.close();
    if (child.exitCode === null) child.kill();
  }
}

async function main() {
  const args = process.argv.slice(2);
  const withNativePeer = args.includes("--with-native-peer") || !!process.env.NATIVE_PEER_EXE;
  const requested = new Set(args.filter((a) => !a.startsWith("--")));

  const allSuites = [
    {
      id: "quic_rpk_smoke",
      name: "QUIC + TLS 1.3 RFC 7250 RPK + X25519MLKEM768 + BLAKE3 (in-memory)",
      artifact: { key: "quic_rpk_smoke", relDir: "smoke", baseName: "quic_rpk_smoke_wasm" },
      buildUrl: (port) =>
        `http://127.0.0.1:${port}/runner.html?script=${encodeURIComponent(
          "/artifacts/quic_rpk_smoke/quic_rpk_smoke_wasm.js"
        )}`,
      timeoutMs: 20_000,
      passCheck: (logs) =>
        /ok:\s+true/.test(logs) &&
        /tls_version:\s+TLSv1\.3/.test(logs) &&
        /client_cert_type:\s+2/.test(logs) &&
        /server_cert_type:\s+2/.test(logs) &&
        /bidi_stream_echo_ok:\s+true/.test(logs) &&
        /datagram_ok:\s+true/.test(logs) &&
        /wrong_peer_rejected:\s+true/.test(logs),
      failPattern: /SMOKE FAILED:|ABORT:|SCRIPT_LOAD_ERROR:/,
    },
    {
      id: "wasm_io_smoke",
      name: "Live Browser fetch(/ping) + WebSocket(staging-relay.n0.iroh.link) + Timers",
      artifact: { key: "wasm_io_smoke", relDir: path.join("tests", "io"), baseName: "wasm_io_smoke_wasm" },
      buildUrl: (port) =>
        `http://127.0.0.1:${port}/runner.html?script=${encodeURIComponent(
          "/artifacts/wasm_io_smoke/wasm_io_smoke_wasm.js"
        )}`,
      timeoutMs: 25_000,
      passCheck: (logs) =>
        logs.includes("[wasm-io] HTTP /ping -> 200 OK") &&
        logs.includes("[wasm-io] WSS open subprotocol=iroh-relay-v3") &&
        logs.includes("[wasm-io] WSS received 17-byte ServerChallenge (tag=0x00)") &&
        logs.includes("[wasm-io] ALL CHECKS PASSED"),
      failPattern: /\[wasm-io\] FAILED:|ABORT:|SCRIPT_LOAD_ERROR:/,
    },
    {
      id: "browser_to_browser_live_n0_staging",
      name: "Chrome<->Chrome Full IrohEndpoint E2E over Live n0.computer STAGING Relays + Pkarr",
      artifact: { key: "iroh_wasm", relDir: path.join("src", "wasm"), baseName: "iroh_wasm" },
      buildUrl: (port) => `http://127.0.0.1:${port}/iroh_e2e.html?mode=staging`,
      timeoutMs: 35_000,
      passCheck: (logs) =>
        logs.includes("[e2e:staging] bidi stream OK") &&
        logs.includes("[e2e:staging] QUIC datagram OK") &&
        logs.includes("[e2e:staging] PASS"),
      failPattern: /E2E_FAILED:|ABORT:/,
    },
    {
      id: "browser_to_browser_live_n0_production",
      name: "Chrome<->Chrome Full IrohEndpoint E2E over Live n0.computer PRODUCTION Relays + Pkarr",
      artifact: { key: "iroh_wasm", relDir: path.join("src", "wasm"), baseName: "iroh_wasm" },
      buildUrl: (port) => `http://127.0.0.1:${port}/iroh_e2e.html?mode=production`,
      timeoutMs: 35_000,
      passCheck: (logs) =>
        logs.includes("[e2e:default] bidi stream OK") &&
        logs.includes("[e2e:default] QUIC datagram OK") &&
        logs.includes("[e2e:default] PASS"),
      failPattern: /E2E_FAILED:|ABORT:/,
    },
  ];

  const suites =
    requested.size > 0
      ? allSuites.filter((s) => requested.has(s.id))
      : allSuites;

  const mountMap = new Map();
  const artifactsToMount = [...suites.map((s) => s.artifact)];
  if (withNativePeer) {
    artifactsToMount.push({
      key: "iroh_wasm",
      relDir: path.join("src", "wasm"),
      baseName: "iroh_wasm",
    });
  }
  for (const a of artifactsToMount) {
    if (mountMap.has(a.key)) continue;
    const pair = resolveArtifactPair(a.relDir, a.baseName);
    mountMap.set(a.key, pair.dir);
    console.log(`[artifact] ${a.key}: ${pair.wasmPath} (${fs.statSync(pair.wasmPath).size} bytes)`);
  }

  const exe = findBrowserExecutable();
  console.log(`[browser] Launching headless Chrome: ${exe}`);

  const { server, port } = await startStaticServer(mountMap);
  const browser = await chromium.launch({
    executablePath: exe,
    headless: true,
    args: ["--no-sandbox", "--disable-gpu"],
  });

  let allOk = true;
  let totalRun = 0;
  try {
    for (const s of suites) {
      ++totalRun;
      const ok = await runPageSuite(browser, s.buildUrl(port), s);
      if (!ok) allOk = false;
    }

    if (withNativePeer) {
      const nativeExe =
        process.env.NATIVE_PEER_EXE ||
        "C:\\users\\user\\_bazel_user\\55o37vfe\\execroot\\_main\\bazel-out\\x64_windows-fastbuild\\bin\\tests\\integration\\live_n0_relay_test.exe";
      if (!fs.existsSync(nativeExe)) {
        throw new Error(`Native echo peer executable not found at ${nativeExe}`);
      }
      ++totalRun;
      const ok = await runNativeToChromeSuite(browser, port, nativeExe);
      if (!ok) allOk = false;
    }
  } finally {
    await browser.close();
    server.close();
  }

  if (!allOk) {
    process.exit(1);
  }
  console.log(`\nALL ${totalRun} CHROME BROWSER WASM SUITES PASSED!`);
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
