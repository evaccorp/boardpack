// =============================================================================
// BoardPack :: Adversarial Security, Privacy & /boardpack/match/1 Protocol Tests
// Run directly via: node engine/tests/online_protocol_test.mjs
// =============================================================================
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { createRequire } from 'node:module';

const require = createRequire(import.meta.url);
const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '..', '..');

const Online = require(path.join(REPO_ROOT, 'engine', 'net', 'boardpack_online.js'));
const DemoBot = require(path.join(REPO_ROOT, 'docs', 'sample_bots', 'greedy_demo_bot.js'));

let passed = 0;
async function runTest(name, fn) {
  await fn();
  passed++;
  console.log(`  [PASS] ${name}`);
}

// Deterministic toy board engine supporting configurable games (Connect4, Othello autoPass, Hex SWAP, Tak draw=3)
function makeFakeBoardDriver(kind = 'connect4') {
  let turn = 1;
  let history = [];
  let terminal = false;
  let winner = 0;
  let forceAutoPassOnPly = new Set();
  let goRules = (kind === 'go9' || kind === 'go13' || kind === 'go19') ? 'chinese' : null;

  function computeHash() {
    // Deterministic 64-bit SplitMix-style 16-hex hash over (kind, turn, ply, goRules, moveIds)
    const ruleSalt = goRules === 'japanese' ? 0x65 : (goRules === 'chinese' ? 0x75 : 0);
    let h1 = (0x9e3779b9 ^ ruleSalt) >>> 0;
    let h2 = (0x85ebca6b ^ turn ^ (history.length << 8) ^ (ruleSalt << 16)) >>> 0;
    for (let i = 0; i < history.length; i++) {
      const m = history[i].moveId | 0;
      h1 = Math.imul(h1 ^ (m + i * 31), 0xc2b2ae35) >>> 0;
      h2 = Math.imul(h2 ^ (h1 >>> 13) ^ m, 0x27d4eb2f) >>> 0;
    }
    return h1.toString(16).padStart(8, '0') + h2.toString(16).padStart(8, '0');
  }

  function recomputeFromHistory() {
    turn = 1;
    terminal = false;
    winner = 0;
    for (let i = 0; i < history.length; i++) {
      const mv = history[i].moveId;
      if (kind === 'hex9' && mv === -2 && i === 1) {
        // Hex Pie Swap transposes P1 opening stone into P2 stone, leaving P1 to move at ply 2!
        turn = 1;
      } else {
        turn = 3 - turn;
      }
      if (mv === 99) {
        terminal = true;
        winner = history[i].side;
      } else if (mv === 98) {
        terminal = true;
        winner = kind === 'tak' ? 3 : 0; // Tak uses 3 internally for draw!
      }
    }
  }

  function getState() {
    const ply = history.length;
    const isAutoPass = !terminal && kind === 'othello' && forceAutoPassOnPly.has(ply);
    let legalMoves = [];
    let specialBtn = null;
    if (!terminal) {
      if (isAutoPass) {
        legalMoves = [-1];
      } else if (kind === 'hex9') {
        legalMoves = [0, 1, 2, 3, 4, 40, 80, 99];
        if (ply === 1) {
          legalMoves.push(-2);
          specialBtn = { label: 'Swap (Pie Rule)', moveId: -2 };
        }
      } else if (kind === 'go9' || kind === 'go13' || kind === 'go19') {
        const passId = kind === 'go9' ? 81 : (kind === 'go13' ? 169 : 361);
        legalMoves = [0, 1, 2, 40, passId, 99];
        specialBtn = { label: 'Pass', moveId: passId };
      } else {
        legalMoves = [0, 1, 2, 3, 4, 5, 6, 98, 99];
      }
    }
    return {
      // Simulate Othello's `60 - empty` disc-count ply (does NOT increment on -1 pass!)
      ply: kind === 'othello' ? history.filter((h) => h.moveId !== -1).length : ply,
      turn,
      terminal,
      winner,
      autoPass: isAutoPass,
      legalMoves,
      specialBtn,
      goTitle: winner === 1 ? 'P1 Wins' : (winner === 2 ? 'P2 Wins' : 'Draw'),
      goScore: winner === 1 ? '1-0' : (winner === 2 ? '0-1' : '1/2-1/2'),
      goSub: 'Test match complete',
    };
  }

  return {
    setForceAutoPassPlies(plies) {
      forceAutoPassOnPly = new Set(plies);
    },
    corruptNextHash: false,
    omitStateHash: false,
    getState,
    getStateHash() {
      if (this.corruptNextHash) {
        this.corruptNextHash = false;
        return 'deadbeefcafebabe';
      }
      return computeHash();
    },
    getMoveHistory: () => history,
    formatMove: (mv) => (mv === -1 ? 'PASS' : (mv === -2 ? 'SWAP' : `M${mv}`)),
    applyMove(mv, _meta) {
      const st = getState();
      if (st.terminal) return { ok: false };
      const okSpecial = st.specialBtn && st.specialBtn.moveId === mv;
      if (!okSpecial && !st.legalMoves.includes(mv)) return { ok: false };
      history.push({ moveId: mv, side: turn, notation: mv === -1 ? 'PASS' : (mv === -2 ? 'SWAP' : `M${mv}`) });
      recomputeFromHistory();
      return { ok: true, notation: history[history.length - 1].notation };
    },
    applyTakeback(targetPly) {
      history = history.slice(0, Math.max(0, targetPly));
      recomputeFromHistory();
    },
    getGoRules: () => goRules,
    applyGoRules(r) {
      if (kind === 'go9' || kind === 'go13' || kind === 'go19') {
        goRules = (r === 'japanese' || r === 'jp' || r === 1) ? 'japanese' : 'chinese';
      }
    },
    applySnapshot(snap) {
      if (snap && snap.goRules && (kind === 'go9' || kind === 'go13' || kind === 'go19')) {
        goRules = (snap.goRules === 'japanese' || snap.goRules === 'jp') ? 'japanese' : 'chinese';
      }
      history = (snap.moveHistory || []).map((h) => ({ moveId: h.moveId, side: h.side, notation: h.notation }));
      recomputeFromHistory();
    },
    resetForRematch() {
      history = [];
      recomputeFromHistory();
    },
  };
}

async function waitUntil(pred, timeoutMs = 3000, label = 'condition') {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (pred()) return;
    await new Promise((r) => setTimeout(r, 12));
  }
  throw new Error(`Timed out waiting for ${label}`);
}

console.log('Running BoardPack Online Security, Privacy & Protocol Suite…');

// -----------------------------------------------------------------------------
// 1. Companion Asset PII & Hardcoded URL Self-Audit
// -----------------------------------------------------------------------------
await runTest('1. boardpack_online.js & greedy_demo_bot.js pass strict PII & n0 URL allowlist audit', () => {
  for (const rel of ['engine/net/boardpack_online.js', 'docs/sample_bots/greedy_demo_bot.js']) {
    const text = fs.readFileSync(path.join(REPO_ROOT, rel), 'utf8');
    assert.equal(/(?:[A-Za-z]:[/\\]Users[/\\]|\/Users\/|\/home\/(?!web_user\b))/i.test(text), false, `${rel} contains home path`);
    assert.equal(/(?:[A-Za-z]:\\[A-Za-z0-9_.\-\\]{2,})/.test(text), false, `${rel} contains Windows path`);
    assert.equal(/[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}/.test(text), false, `${rel} matched email regex`);
    const urlHits = text.match(/(?:https?|wss?):\/\/[^\s"'<>`)]+/gi) || [];
    for (const rawHit of urlHits) {
      const raw = rawHit.replace(/[.,;:]+$/, '');
      if (rel === 'engine/net/boardpack_online.js' && /^ws:\/\/127\.0\.0\.1(?::\d{1,5})?(?:\/)?(?:#[a-z0-9_=.&%-]*)?$/i.test(raw)) {
        const portMatch = raw.match(/^ws:\/\/127\.0\.0\.1:(\d{1,5})(?:[/?#]|$)/i);
        if (portMatch) {
          const pNum = Number(portMatch[1]);
          assert.ok(pNum >= 1024 && pNum <= 65535, `Invalid loopback port in ${rel}: ${raw}`);
        }
        continue;
      }
      const u = new URL(raw);
      assert.ok(u.protocol === 'https:' || u.protocol === 'wss:', `Non-TLS URL in ${rel}: ${raw}`);
      assert.match(u.hostname, /^([a-z0-9-]+\.)*iroh\.link\.?$/i, `Disallowed external domain in ${rel}: ${raw}`);
    }
  }
});

// -----------------------------------------------------------------------------
// 2. Relay Allowlist Red-Team Fuzzing
// -----------------------------------------------------------------------------
await runTest('2. Relay URL allowlist blocks every spoofing, credential, port, dot, IP & scheme vector', () => {
  // Official n0 prod & staging (with and without single trailing dot)
  for (const good of [
    'https://use1-1.relay.n0.iroh.link',
    'https://use1-1.relay.n0.iroh.link/',
    'https://usw1-1.relay.n0.iroh.link.',
    'wss://euc1-1.relay.n0.iroh.link.:443/',
    'https://aps1-1.relay.n0.iroh.link/',
    'https://use1-1.staging-relay.n0.iroh.link.',
  ]) {
    const r = Online.validateRelayUrl(good);
    assert.equal(r.ok, true, `Expected valid for ${good}: ${r.error}`);
    assert.equal(r.isOfficialN0, true, `Expected isOfficialN0=true for ${good}`);
  }

  // Valid custom non-n0 HTTPS/WSS relays MUST classify as isOfficialN0 === false (triggers mandatory warning!)
  for (const custom of [
    'https://relay.club-chess.org/',
    'wss://iroh.myserver.net:8443/subpath',
    'https://use1-1.relay.n0.iroh.link:8443/',          // Non-443 port -> NOT official n0!
    'https://use1-1.relay.n0.iroh.link/custom-prefix/', // Non-root path -> NOT official n0!
    'https://relay.n0.iroh.link.evil.example/',         // Suffix spoofing -> NOT official n0!
    'https://evil-relay.n0.iroh.link/',                 // Prefix boundary spoofing -> NOT official n0!
    'https://sub.use1-1.relay.n0.iroh.link/',           // Multi-level subdomain -> NOT official n0!
  ]) {
    const r = Online.validateRelayUrl(custom);
    assert.equal(r.ok, true, `Expected valid custom URL for ${custom}: ${r.error}`);
    assert.equal(r.isOfficialN0, false, `Allowlist bypass on ${custom}!`);
  }

  // Hard rejections (plaintext, userinfo, double dots, backslash authority trick, IP literals, query/hash, path traversal)
  for (const bad of [
    '',
    'http://use1-1.relay.n0.iroh.link/',
    'ws://use1-1.relay.n0.iroh.link/',
    'ftp://use1-1.relay.n0.iroh.link/',
    'javascript:alert(1)',
    'https://user@use1-1.relay.n0.iroh.link/',
    'https://user:pass@relay.custom.org/',
    'https://evil.org\\@use1-1.relay.n0.iroh.link/',
    'https://use1-1.relay.n0.iroh.link../',
    'https://.relay.n0.iroh.link/',
    'https://127.0.0.1/',
    'https://2130706433/',     // Integer IPv4 (127.0.0.1) normalized by WHATWG URL
    'https://0x7f000001/',     // Hex IPv4 normalized by WHATWG URL
    'https://[::1]/',
    'https://localhost/',
    'https://dev.localhost/',
    'https://use1-1.relay.n0.iroh.link/?track=1',
    'https://use1-1.relay.n0.iroh.link/#frag',
    'https://relay.custom.org/a/../b',
  ]) {
    const r = Online.validateRelayUrl(bad);
    assert.equal(r.ok, false, `Expected hard rejection for ${bad}`);
  }
});

// -----------------------------------------------------------------------------
// 3. Ticket Validation, Size DoS, Query-String Rejection & Bidi Anti-Spoofing
// -----------------------------------------------------------------------------
await runTest('3. Ticket codec enforces 512-char cap, rejects ?room= leaks, and strips Unicode Bidi spoofing', () => {
  const id = 'a'.repeat(64);
  const tok = Online.encodeTicket({
    g: 'chess',
    id,
    r: 'https://euc1-1.relay.n0.iroh.link.',
    host: 'Alice \u202Egninraw\u202C\u0007', // Bidi RLO override + BEL control char
    pol: 'fair',
    clk: { baseMs: 180000, incMs: 2000 },
  });
  assert.ok(tok.startsWith('bp1_'));

  const dec = Online.decodeTicket(`https://example.github.io/chess_poincare130k.html#join=${tok}`);
  assert.equal(dec.ok, true);
  assert.equal(dec.ticket.gameId, 'chess');
  assert.equal(dec.ticket.gameInfo.file, 'chess_poincare130k.html');
  assert.equal(dec.ticket.isOfficialN0, true);
  assert.equal(dec.ticket.regionInfo.region, 'Europe');
  assert.equal(dec.ticket.hostName.includes('\u202E'), false);
  assert.equal(dec.ticket.hostName, 'Alice gninraw');
  assert.equal(dec.ticket.allowSpectators, true);

  // Query-string ?room= / ?join= must be rejected
  const qLeak = Online.decodeTicket(`https://example.github.io/chess.html?room=${tok}`);
  assert.equal(qLeak.ok, false);

  // Oversized DoS ticket (> 512 chars) rejected before decode
  const huge = 'bp1_' + 'A'.repeat(600);
  assert.equal(Online.decodeTicket(huge).ok, false);

  // Prototype pollution attempt in raw JSON payload
  const protoJson = Buffer.from(
    JSON.stringify({ v: 1, g: 'othello', id, r: 'https://use1-1.relay.n0.iroh.link/', '__proto__': { admin: true } }),
    'utf8'
  ).toString('base64url');
  const pDec = Online.decodeTicket('bp1_' + protoJson);
  assert.equal(pDec.ok, true);
  assert.equal(({}).admin, undefined);
  assert.equal(pDec.ticket.admin, undefined);
});

// -----------------------------------------------------------------------------
// 4. Framing OOM Guardrails (uint32be checked BEFORE readExact allocation)
// -----------------------------------------------------------------------------
await runTest('4. Framing rejects 0, 1, >64 KiB, and 0xFFFFFFFF headers BEFORE allocating payload buffer', async () => {
  for (const badLen of [0, 1, 65537, 0x7fffffff, 0xffffffff]) {
    let payloadReadAttempted = false;
    const hdr = new Uint8Array(4);
    new DataView(hdr.buffer).setUint32(0, badLen >>> 0, false);
    const fakeStream = {
      async readExact(n) {
        if (n === 4) return hdr;
        payloadReadAttempted = true;
        return new Uint8Array(n);
      },
    };
    await assert.rejects(() => Online.readNextFrame(fakeStream), Online.ProtocolFrameError);
    assert.equal(payloadReadAttempted, false, `readExact(${badLen}) was called before bounds check!`);
  }

  // Valid roundtrip
  const bytes = Online.encodeFrame({ type: 'HELLO', proto: 1 });
  let offset = 0;
  const memStream = {
    async readExact(n) {
      const slice = bytes.subarray(offset, offset + n);
      offset += n;
      return slice;
    },
  };
  const decoded = await Online.readNextFrame(memStream);
  assert.equal(decoded.type, 'HELLO');
  assert.equal(decoded.proto, 1);
});

// -----------------------------------------------------------------------------
// 5. Drift-Bank Self-Reported Turn Clocks & Anti-Farming Tests
// -----------------------------------------------------------------------------
await runTest('5. TurnClockAuthority prevents cumulative drift gaming, post-flag increment rescue & takeback farming', () => {
  let mono = 10000;
  let wall = 1700000000000;
  const clk = new Online.TurnClockAuthority(
    { baseMs: 60000, incMs: 2000 },
    { nowMono: () => mono, nowWall: () => wall }
  );

  // Ply 0 opening move: 0 ms deducted, 0 ms increment added, starts P2's clock!
  mono += 8000; wall += 8000;
  const r0 = clk.applyMove(0, 1, 2, { isRemote: false });
  assert.equal(r0.flagged, false);
  assert.equal(clk.remainingMs[1], 60000);
  assert.equal(clk.running, true);

  // Adversarial Guest (Seat 2) thinks 3,000ms every move (RTT=40ms -> expected 2960ms)
  // but maliciously reports turnElapsedMs = 0ms every single move!
  for (let ply = 1; ply <= 15; ply += 2) {
    mono += 3000; wall += 3000;
    clk.applyMove(ply, 2, 1, { isRemote: true, rttUs: 40000, hostElapsedMs: 3000, reportedElapsedMs: 0 });
    mono += 500; wall += 500;
    clk.applyMove(ply + 1, 1, 2, { isRemote: false });
  }
  // Over 8 moves (8 * 2960ms = 23,680ms real think + 8 * 2000ms inc = -7,680ms net),
  // Guest's 2000ms drift bank bounded total lifetime jitter to <= 2000ms (so remaining <= 54,320ms, NOT 76,000ms!).
  assert.equal(clk.driftBankMs[2] < 2000, true);
  assert.ok(clk.remainingMs[2] <= 54400, `Drift bank failed to clamp cumulative under-reporting: ${clk.remainingMs[2]}`);

  // Anti-farming takeback: play move gaining +2000ms Fischer increment, then takeback -> must NOT gain +2000ms!
  const beforeMoveP2 = clk.remainingMs[2];
  mono += 200; wall += 200;
  clk.applyMove(17, 2, 1, { isRemote: false, hostElapsedMs: 200 });
  assert.equal(clk.remainingMs[2], beforeMoveP2 - 200 + 2000);
  clk.restoreOnTakeback(18, 17, 2);
  assert.ok(clk.remainingMs[2] <= beforeMoveP2, `Takeback farmed Fischer increment: ${clk.remainingMs[2]} > ${beforeMoveP2}`);

  // OS-sleep fallback: performance.now() freezes (+10ms) while Date.now() advances +5,000ms
  clk.startTurnFor(1);
  mono += 10;
  wall += 5000;
  assert.equal(clk.getCurrentTurnElapsedMs(), 5000);

  // Flag-before-increment: 1,000ms left, spends 1,500ms with +2,000ms increment -> MUST FLAG!
  const blitz = new Online.TurnClockAuthority({ baseMs: 10000, incMs: 2000 }, { nowMono: () => mono, nowWall: () => wall });
  blitz.applyMove(0, 1, 2, { isRemote: false });
  blitz.remainingMs[2] = 1000;
  const flagRes = blitz.applyMove(1, 2, 1, { isRemote: true, rttUs: 20000, hostElapsedMs: 1600, reportedElapsedMs: 1500 });
  assert.equal(flagRes.flagged, true, 'Increment erroneously rescued flagged player!');
  assert.equal(blitz.remainingMs[2], 0);
});

// -----------------------------------------------------------------------------
// 6. Full 1v1 Match, StateHash Desync Resync, Othello AutoPass & Hex SWAP
// -----------------------------------------------------------------------------
await runTest('6. 1v1 handshake, stateHash resync, Othello 380ms autoPass & Hex SWAP=-2 over MockBroadcastTransport', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hostBoard = makeFakeBoardDriver('othello');
  const guestBoard = makeFakeBoardDriver('othello');
  // Force Seat 2 autoPass at ply 1!
  hostBoard.setForceAutoPassPlies([1]);
  guestBoard.setForceAutoPassPlies([1]);

  const hostEvents = [];
  const guestEvents = [];

  const host = new Online.MatchRoomHost({
    transport,
    gameId: 'othello',
    R: 8,
    C: 8,
    boardDriver: hostBoard,
    hostName: 'HostAlice',
    hostSeat: 1,
    policy: 'fair',
    clockCfg: { baseMs: 180000, incMs: 2000 },
    onEvent: (e) => hostEvents.push(e),
  });
  const info = await host.start();
  const dec = Online.decodeTicket(info.ticket);
  assert.equal(dec.ok, true);

  const guest = new Online.MatchPeerClient({
    transport,
    ticket: dec.ticket,
    role: 'player',
    seatType: 'human',
    displayName: 'GuestBob',
    boardDriver: guestBoard,
    onEvent: (e) => guestEvents.push(e),
  });
  await guest.connect();
  await waitUntil(() => host.guestPeer !== null, 1500, 'guest attached');

  // Seat 1 (Host) plays move 2 -> triggers Seat 2 Othello autoPass (-1) after ~380ms -> back to Seat 1!
  const p2ClockBeforePass = host.clocks.remainingMs[2];
  assert.equal(host.submitHostMove(2).ok, true);
  await waitUntil(() => guestBoard.getMoveHistory().length === 2, 2000, 'Othello 380ms autoPass');
  assert.equal(guestBoard.getMoveHistory()[1].moveId, -1);
  assert.equal(hostBoard.getStateHash(), guestBoard.getStateHash());
  // Verify Othello autoPass added ZERO Fischer increment to Seat 2!
  assert.equal(host.clocks.remainingMs[2], p2ClockBeforePass);

  // Verify Othello chained-pass takeback calculation skips -1 and targets ply 0 for Seat 1!
  assert.equal(Online.computeTakebackTargetPly(hostBoard.getMoveHistory(), 1), 0);

  // Host plays move 3 -> now Seat 2 (Guest) plays move 4 with an intentionally corrupted stateHash
  // -> Host detects mismatch and pushes DESYNC_RESYNC restoring exact lockstep!
  assert.equal(host.submitHostMove(3).ok, true);
  await waitUntil(() => guestBoard.getMoveHistory().length === 3, 1500, 'ply 3');
  guestBoard.corruptNextHash = true;
  assert.equal(guest.submitLocalMove(4).ok, true);
  await waitUntil(() => hostBoard.getMoveHistory().length === 4, 1500, 'ply 4 on host');
  await new Promise((r) => setTimeout(r, 40));
  assert.equal(guestBoard.getStateHash(), hostBoard.getStateHash());

  await guest.close();
  await host.close();

  // Quick Hex SWAP (-2) verification
  const hHexBoard = makeFakeBoardDriver('hex9');
  const gHexBoard = makeFakeBoardDriver('hex9');
  const hexHost = new Online.MatchRoomHost({
    transport, gameId: 'hex9', R: 9, C: 9, boardDriver: hHexBoard, hostSeat: 1,
  });
  const hexInfo = await hexHost.start();
  const hexGuest = new Online.MatchPeerClient({
    transport, ticket: Online.decodeTicket(hexInfo.ticket).ticket, role: 'player', boardDriver: gHexBoard,
  });
  await hexGuest.connect();
  await waitUntil(() => hexHost.guestPeer !== null);
  assert.equal(hexHost.submitHostMove(40).ok, true);
  await waitUntil(() => gHexBoard.getMoveHistory().length === 1);
  assert.equal(hexGuest.submitLocalMove(-2).ok, true); // Pie Swap!
  await waitUntil(() => hHexBoard.getMoveHistory().length === 2);
  assert.equal(hHexBoard.getState().turn, 1);
  assert.equal(hHexBoard.getStateHash(), gHexBoard.getStateHash());
  await hexGuest.close();
  await hexHost.close();
});

// -----------------------------------------------------------------------------
// 7. Crossing Concurrency Races (Takeback+Move, Draw+Move, Rematch, Resign)
// -----------------------------------------------------------------------------
await runTest('7. Crossing MOVE cancels TAKEBACK_REQUEST & DRAW_OFFER; crossing REMATCH_OFFER resolves cleanly', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard = makeFakeBoardDriver('tak');
  const gBoard = makeFakeBoardDriver('tak');
  const hostEv = [];
  const guestEv = [];

  const host = new Online.MatchRoomHost({
    transport, gameId: 'tak', R: 5, C: 5, boardDriver: hBoard, hostSeat: 1, onEvent: (e) => hostEv.push(e),
  });
  const info = await host.start();
  const guest = new Online.MatchPeerClient({
    transport, ticket: Online.decodeTicket(info.ticket).ticket, role: 'player', boardDriver: gBoard, onEvent: (e) => guestEv.push(e),
  });
  await guest.connect();
  await waitUntil(() => host.guestPeer !== null);

  // Play 2 moves
  host.submitHostMove(0);
  await waitUntil(() => gBoard.getMoveHistory().length === 1);
  guest.submitLocalMove(1);
  await waitUntil(() => hBoard.getMoveHistory().length === 2);

  // Guest offers Draw AND requests Takeback while Host makes a crossing MOVE!
  guest.sendDrawOffer();
  guest.sendTakebackRequest();
  await waitUntil(() => host.pendingDraw !== null && host.pendingTakeback !== null);
  // Also verify 1 draw-offer per ply spam guard
  assert.equal(host._processDrawOffer(2, host.matchId).ok, false);

  // Host plays move 2 -> supersedes BOTH pending takeback and draw offer!
  assert.equal(host.submitHostMove(2).ok, true);
  assert.equal(host.pendingTakeback, null);
  assert.equal(host.pendingDraw, null);
  await waitUntil(() => guestEv.some((e) => e.type === 'TAKEBACK_CANCELLED'));

  // Guest plays Tak draw move (98 -> internal winner === 3, normalized to MATCH_END.winner === 0!)
  assert.equal(guest.submitLocalMove(98).ok, true);
  await waitUntil(() => host.matchEnded && guest.matchEnded);
  assert.equal(host.endInfo.winner, 0, 'Tak internal draw winner=3 must normalize to 0 on wire!');

  // Late RESIGN after MATCH_END must be a write-once no-op
  const matchIdBefore = host.matchId;
  guest.sendResign();
  await new Promise((r) => setTimeout(r, 30));
  assert.equal(host.endInfo.reason, 'terminal');
  assert.equal(host.matchId, matchIdBefore);

  // Conflicting REMATCH_OFFER: Guest offers swapSides=false, Host offers swapSides=true -> Host takes precedence
  guest.sendRematchOffer(false);
  await waitUntil(() => host.pendingRematch[2] !== null);
  host.offerRematchFromHost(true);
  await waitUntil(() => guestEv.some((e) => e.type === 'REMATCH_OFFER' && e.swapSides === true && e.superseded === true));
  assert.equal(host.matchId, 1); // Did NOT auto-start on mismatched swapSides!

  // Guest accepts Host's swapSides=true offer -> REMATCH_START swaps seats (Host=2, Guest=1) at matchId=2!
  guest.sendRematchResponse(true);
  await waitUntil(() => host.matchId === 2 && guest.matchId === 2 && !guest.matchEnded);
  assert.equal(host.hostSeat, 2);
  assert.equal(guest.assignedSeat, 1);

  await guest.close();
  await host.close();
});

// -----------------------------------------------------------------------------
// 8. Two-Channel Fair Play Chat Isolation & Snapshot Backlog Filtering
// -----------------------------------------------------------------------------
await runTest('8. Fair Play chat hides spectatorChat from live/reconnecting Players, unlocks post-game, and re-locks on rematch', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard = makeFakeBoardDriver('connect4');
  const gBoard = makeFakeBoardDriver('connect4');
  const sBoard = makeFakeBoardDriver('connect4');

  const host = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: hBoard, hostSeat: 1, policy: 'fair',
  });
  const info = await host.start();
  const ticketObj = Online.decodeTicket(info.ticket).ticket;

  const guest = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', displayName: 'PlayerTwo', boardDriver: gBoard,
  });
  const spec = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'spectator', displayName: 'Watcher', boardDriver: sBoard,
  });
  await guest.connect();
  await spec.connect();
  await waitUntil(() => host.spectators.size === 1);

  // Spectator sends chat while live (even requesting 'match' in unified UI) -> ALWAYS isolated in spectatorChat!
  spec.sendChat('match', 'Play column 4!');
  spec.sendChat('spectator', 'Engine says +1.8 in column 4');
  await waitUntil(() => spec.spectatorChat.length === 2);
  await new Promise((r) => setTimeout(r, 30));

  // Neither Host player events nor Guest receive spectatorChat while live!
  assert.equal(guest.spectatorChat.length, 0);
  assert.equal(guest.matchChat.length, 0);

  // Guest reloads/reconnects mid-match with resumeToken -> ROOM_SNAPSHOT MUST still filter spectatorChat to []!
  const savedGuest = guest.exportPersistedState();
  await guest.close();
  const guestReloaded = new Online.MatchPeerClient({
    transport,
    ticket: ticketObj,
    role: 'player',
    displayName: savedGuest.displayName,
    resumeToken: savedGuest.sessionToken,
    secretKeyHex: savedGuest.secretKeyHex,
    boardDriver: makeFakeBoardDriver('connect4'),
  });
  await guestReloaded.connect();
  assert.equal(guestReloaded.spectatorChat.length, 0, 'ROOM_SNAPSHOT leaked spectatorChat to reconnecting Player!');
  assert.equal(sBoard.getMoveHistory().length, 0);

  // Verify Spectator ROOM_SNAPSHOT never leaked player sessionToken
  const specSnap = host.buildRoomSnapshot('spectator', 0, true);
  assert.equal(specSnap.sessionToken, undefined);

  // Match ends -> SPECTATOR_CHAT_UNLOCK delivers Spectator backlog chronologically to Players!
  host.resignHost();
  await waitUntil(() => guestReloaded.matchEnded && guestReloaded.spectatorChat.length === 2);
  assert.equal(guestReloaded.spectatorChat[0].text, 'Play column 4!');
  assert.equal(guestReloaded.spectatorChat[1].text, 'Engine says +1.8 in column 4');

  // Rematch starts -> Game 1 matchChat & revealed spectatorChat STAY visible,
  // while NEW Game 2 spectator messages stay hidden from live players until Game 2 ends!
  host.offerRematchFromHost(false);
  guestReloaded.sendRematchOffer(false); // Crossing identical offer auto-starts!
  await waitUntil(() => host.matchId === 2 && !guestReloaded.matchEnded);
  assert.equal(guestReloaded.spectatorChat.length, 2, 'Previously revealed Game 1 spectator chat must stay visible during Game 2');
  assert.equal(guestReloaded.spectatorChat[0].revealed, true);
  assert.equal(guestReloaded.spectatorChat[1].revealed, true);
  spec.sendChat('spectator', 'Game 2 secret evaluation');
  await waitUntil(() => spec.spectatorChat.length === 3);
  await new Promise((r) => setTimeout(r, 30));
  assert.equal(guestReloaded.spectatorChat.length, 2, 'New Game 2 spectator message must stay hidden from players while live');
  const midGame2Snap = host.buildRoomSnapshot('player', host.guestSeat, false);
  assert.equal(midGame2Snap.spectatorChat.length, 2, 'Mid-Game-2 snapshot must include revealed Game 1 chat but exclude hidden Game 2 chat');

  // Game 2 ends -> ONLY the new Game 2 spectator message reveals without losing Game 1 messages!
  host.resignHost();
  await waitUntil(() => guestReloaded.matchEnded && guestReloaded.spectatorChat.length === 3);
  assert.equal(guestReloaded.spectatorChat[0].text, 'Play column 4!');
  assert.equal(guestReloaded.spectatorChat[1].text, 'Engine says +1.8 in column 4');
  assert.equal(guestReloaded.spectatorChat[2].text, 'Game 2 secret evaluation');
  assert.equal(guestReloaded.spectatorChat[2].revealed, true);

  // Close Host first while Spectator is still connected (regression check for spectators.keys() cleanup!)
  await host.close();
  await spec.close();
  await guestReloaded.close();
});

// -----------------------------------------------------------------------------
// 9. Host Reload Recovery, Duplicate-Tab Storm Halt & Native Bot Optional Hash
// -----------------------------------------------------------------------------
await runTest('9. Host reload re-binds same EndpointId + Guest resends un-ACKed move; duplicate tab halts on 4005', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard1 = makeFakeBoardDriver('connect4');
  const gBoard = makeFakeBoardDriver('connect4');

  const host1 = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: hBoard1, hostSeat: 1, allowAiSeats: false,
  });
  const info1 = await host1.start();
  const ticketObj = Online.decodeTicket(info1.ticket).ticket;

  // Verify allowAiSeats=false rejects native_bot with AI_SEATS_DISABLED
  const blockedBot = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', seatType: 'native_bot', boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false,
  });
  await assert.rejects(() => blockedBot.connect(), /disabled AI/);
  await blockedBot.close();

  // Human Guest joins and plays 1 ply
  const guestTabA = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', seatType: 'human', displayName: 'Alice', boardDriver: gBoard,
  });
  await guestTabA.connect();
  await waitUntil(() => host1.guestPeer !== null);
  host1.submitHostMove(3);
  await waitUntil(() => gBoard.getMoveHistory().length === 1);

  // Duplicate Tab B opens with cloned sessionStorage resumeToken -> evicts Tab A with 4005 ERR_SESSION_SUPERSEDED!
  // Tab A MUST set superseded = true and NOT auto-reconnect in an infinite ping-pong storm!
  const clonedSession = guestTabA.exportPersistedState();
  const guestTabB = new Online.MatchPeerClient({
    transport,
    ticket: ticketObj,
    role: 'player',
    displayName: clonedSession.displayName,
    resumeToken: clonedSession.sessionToken,
    boardDriver: makeFakeBoardDriver('connect4'),
  });
  await guestTabB.connect();
  await waitUntil(() => guestTabA.superseded === true, 1500, 'Tab A marked superseded');
  assert.equal(guestTabA._reconnectTimer, null, 'Superseded Tab A scheduled auto-reconnect storm!');
  await guestTabA.close();

  // Now simulate HOST F5 RELOAD: export persisted Host state, close host1, Guest plays move 4 while Host is down,
  // Host2 re-binds with saved secretKeyHex -> exact same EndpointId -> Guest reconnects & auto-resends move 4!
  const savedHost = host1.exportPersistedState();
  await host1.close();

  // Guest plays move 4 while Host is reloading (un-ACKed in-flight move)
  guestTabB.submitLocalMove(4);
  assert.notEqual(guestTabB.pendingUnackedMove, null);

  const hBoard2 = makeFakeBoardDriver('connect4');
  hBoard2.applySnapshot({ moveHistory: savedHost.moveHistory });
  const host2 = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: hBoard2, hostSeat: savedHost.hostSeat,
  });
  host2.restorePersistedState(savedHost);
  const info2 = await host2.start({ secretKeyHex: savedHost.secretKeyHex });
  assert.equal(info2.endpointId, info1.endpointId, 'Reloaded Host must re-bind identical EndpointId');

  // Guest auto-reconnects to restored Host and automatically re-transmits un-ACKed move 4!
  await waitUntil(() => hBoard2.getMoveHistory().length === 2, 3500, 'reloaded Host received re-sent Guest move');
  assert.equal(hBoard2.getMoveHistory()[1].moveId, 4);
  assert.equal(hBoard2.getStateHash(), guestTabB.boardDriver.getStateHash());

  await guestTabB.close();
  await host2.close();

  // Verify native_bot raw wire interoperability matching bp_native_bot_example.cc
  // (1-based MOVE_EVENT.ply & MOVE.ply, stateHash: null, MOVE_ACK)
  const botHostBoard = makeFakeBoardDriver('connect4');
  const botHost = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: botHostBoard, hostSeat: 1, allowAiSeats: true,
  });
  const bInfo = await botHost.start();
  const rawEp = await transport.bind({ relayMode: 'custom', customRelayUrl: bInfo.relayUrl });
  const rawConn = await rawEp.connect(bInfo.endpointId, bInfo.relayUrl, Online.ALPN);
  const rawStream = await rawConn.openBi();
  await rawStream.writeAll(Online.encodeFrame({
    type: 'HELLO', proto: 1, gameId: 'connect4', R: 6, C: 7, role: 'player', seatType: 'native_bot', name: 'BoardPack C++ Native Bot',
  }));
  const snapMsg = await Online.readNextFrame(rawStream);
  assert.equal(snapMsg.type, 'ROOM_SNAPSHOT');
  assert.equal(snapMsg.assignedSeat, 2);
  assert.equal(snapMsg.ply, 0);

  // Host (Seat 1) plays opening move -> native bot receives MOVE_EVENT with 1-based ply === 1
  assert.equal(botHost.submitHostMove(3).ok, true);
  let ev1 = await Online.readNextFrame(rawStream);
  while (ev1.type === 'ROOM_META') ev1 = await Online.readNextFrame(rawStream);
  assert.equal(ev1.type, 'MOVE_EVENT');
  assert.equal(ev1.ply, 1);
  assert.equal(ev1.moveId, 3);

  // Native bot (Seat 2) replies with raw 1-based ply === 2 and stateHash: null
  await rawStream.writeAll(Online.encodeFrame({
    type: 'MOVE',
    matchId: snapMsg.matchId,
    stateEpoch: ev1.stateEpoch,
    ply: 2,
    moveId: 4,
    stateHash: null,
    clockRemainingMs: 0,
    turnElapsedMs: 2,
  }));
  const ack2 = await Online.readNextFrame(rawStream);
  assert.equal(ack2.type, 'MOVE_ACK');
  assert.equal(ack2.ply, 2);
  assert.equal(botHostBoard.getMoveHistory().length, 2);

  rawConn.close(0, 'bot_done');
  await rawEp.close();
  await botHost.close();
});

// -----------------------------------------------------------------------------
// 10. Sandboxed Worker Bot Guardrails & 11-Game Reference Demo Bot
// -----------------------------------------------------------------------------
await runTest('10. Opaque-iframe CSP3 srcdoc, Worker Bot timeout/illegal fallback & 10-game greedy_demo_bot.js', async () => {
  const srcdoc = Online.buildOpaqueIframeBotSrcdoc('test_secret_123');
  assert.match(srcdoc, /connect-src 'none'/);
  assert.match(srcdoc, /worker-src blob:/);
  assert.match(srcdoc, /'wasm-unsafe-eval'/);

  // Verify illegal move return falls back to legalMoves[0] without deadlocking
  const badRunner = new Online.SandboxedWorkerBotRunner({
    defaultTimeoutMs: 250,
    customExecutor: async (msg) => (msg.type === 'think' ? { moveId: 999999 } : null),
  });
  await badRunner.init({ gameId: 'connect4', rows: 6, cols: 7, side: 1 });
  const fb1 = await badRunner.think({ ply: 0, turn: 1, legalMoves: [3, 2, 4], clockMs: 5000, state: {} });
  assert.equal(fb1.fallback, true);
  assert.equal(fb1.moveId, 3);
  badRunner.destroy();

  // Verify hung Worker terminates before clock flag and returns legalMoves[0]
  const hangRunner = new Online.SandboxedWorkerBotRunner({
    defaultTimeoutMs: 2000,
    customExecutor: (msg) => (msg.type === 'think' ? new Promise(() => {}) : Promise.resolve()),
  });
  await hangRunner.init({ gameId: 'connect4', rows: 6, cols: 7, side: 1 });
  const fb2 = await hangRunner.think({ ply: 2, turn: 1, legalMoves: [4, 2], clockMs: 420, state: {} });
  assert.equal(fb2.fallback, true);
  assert.equal(fb2.moveId, 4);
  hangRunner.destroy();

  // Verify greedy_demo_bot.js produces valid legal moves across all 10 games
  const gameSamples = [
    { gameId: 'othello', legalMoves: [19, 26, 37, 44, 0], expect: 0, state: {} },
    { gameId: 'chess', legalMoves: [(12 | (28 << 6) | (1 << 12)), (1 | (18 << 6))], state: { mailbox: new Array(64).fill(6) } },
    { gameId: 'connect4', legalMoves: [0, 1, 2, 3, 4, 5, 6], expect: 3, state: { board: new Array(42).fill(0), heights: [0,0,0,0,0,0,0] } },
    { gameId: 'hex9', legalMoves: [0, 12, 40, -2], expect: -2, state: { lastMove: 40 } },
    { gameId: 'hex11', legalMoves: [0, 60, 120], expect: 60, state: { lastMove: 0 } },
    { gameId: 'go9', legalMoves: [0, 40, 81], expect: 40, state: { passes: 0, scoreB: -7.5 } },
    { gameId: 'go13', legalMoves: [0, 84, 169], expect: 84, state: { passes: 0, scoreB: -7.5 } },
    { gameId: 'go19', legalMoves: [0, 180, 361], expect: 180, state: { passes: 0, scoreB: -7.5 } },
    { gameId: 'tak', legalMoves: [0, 12], expect: 0, ply: 0, state: {} }, // ply 0 opening swap -> corner (0) over center (12)!
    { gameId: 'santorini', legalMoves: [0x8000 | 6 | (7 << 5) | (8 << 10), 0x8000 | 6 | (12 << 5) | (31 << 10)], expect: 0x8000 | 6 | (12 << 5) | (31 << 10), state: { levels: new Array(25).fill(0) } },
  ];
  for (const s of gameSamples) {
    DemoBot.initBot({ gameId: s.gameId });
    const mv = DemoBot.selectMove({ ply: s.ply ?? 4, turn: 1, legalMoves: s.legalMoves, state: s.state });
    assert.ok(s.legalMoves.includes(mv), `${s.gameId} bot picked illegal move ${mv}`);
    if (s.expect !== undefined) {
      assert.equal(mv, s.expect, `${s.gameId} bot tactical choice mismatch`);
    }
  }
});

// -----------------------------------------------------------------------------
// 11. Pkarr Gating, Bitmask ABI & Resolve-Only Fallback (CROSS-1 / 10 / 46)
// -----------------------------------------------------------------------------
await runTest('11. Pinned n0 host emits pk=0, reload preserves enablePkarr, guest fallback is resolve-only', async () => {
  const bindCalls = [];
  let onlineCallsOnFallback = 0;
  let shouldFailDirect = false;
  const baseTransport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const spyTransport = {
    async bind(opts) {
      bindCalls.push({ ...opts });
      const ep = await baseTransport.bind(opts);
      const origOnline = ep.online;
      ep.online = async () => {
        if (opts.enablePkarrResolve) onlineCallsOnFallback++;
        return origOnline();
      };
      const origConnect = ep.connect;
      ep.connect = async (peerId, relayUrl, alpn) => {
        if (shouldFailDirect && relayUrl) {
          shouldFailDirect = false;
          throw new Error('simulated direct relay dial failure');
        }
        return origConnect(peerId, relayUrl, alpn);
      };
      return ep;
    },
  };

  // Host with enablePkarr=false on official n0 pinned relay must emit pk: 0
  const host1 = new Online.MatchRoomHost({
    transport: spyTransport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'), hostSeat: 1,
  });
  const info1 = await host1.start({
    relayMode: 'custom',
    customRelayUrl: 'https://euc1-1.relay.n0.iroh.link/',
    enablePkarr: false,
  });
  const dec1 = Online.decodeTicket(info1.ticket);
  assert.equal(dec1.ok, true);
  assert.equal(dec1.ticket.enablePkarr, false);
  assert.equal(bindCalls[0].enablePkarrPublish, false);
  assert.equal(bindCalls[0].enablePkarrResolve, false);
  const saved1 = host1.exportPersistedState();
  assert.equal(saved1.enablePkarr, false);
  await host1.close();

  // Host reload restores enablePkarr=false
  const host2 = new Online.MatchRoomHost({
    transport: spyTransport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'), hostSeat: 1,
  });
  host2.restorePersistedState(saved1);
  assert.equal(host2.enablePkarr, false);
  const info2 = await host2.start({
    relayMode: 'custom',
    customRelayUrl: saved1.relayUrl,
    secretKeyHex: saved1.secretKeyHex,
    enablePkarr: saved1.enablePkarr,
  });
  assert.equal(Online.decodeTicket(info2.ticket).ticket.enablePkarr, false);
  await host2.close();

  // Host with enablePkarr=true emits pk: 1 (publish-only)
  const host3 = new Online.MatchRoomHost({
    transport: spyTransport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'), hostSeat: 1,
  });
  const info3 = await host3.start({
    relayMode: 'custom',
    customRelayUrl: 'https://use1-1.relay.n0.iroh.link/',
    enablePkarr: true,
  });
  const host3Bind = bindCalls[bindCalls.length - 1];
  assert.equal(host3Bind.enablePkarrPublish, true);
  assert.equal(host3Bind.enablePkarrResolve, false);
  const dec3 = Online.decodeTicket(info3.ticket);
  assert.equal(dec3.ticket.enablePkarr, true);

  // Guest connects: initial bind has publish=false, resolve=false; fallback bind is resolve-only & minimalNetReport=true without online()
  const preGuestIdx = bindCalls.length;
  shouldFailDirect = true;
  const guest = new Online.MatchPeerClient({
    transport: spyTransport, ticket: dec3.ticket, role: 'player', displayName: 'FallbackGuest', boardDriver: makeFakeBoardDriver('connect4'),
  });
  await guest.connect();
  assert.equal(bindCalls[preGuestIdx].enablePkarrPublish, false);
  assert.equal(bindCalls[preGuestIdx].enablePkarrResolve, false);
  const fbBind = bindCalls[preGuestIdx + 1];
  assert.equal(fbBind.relayMode, 'custom');
  assert.equal(fbBind.customRelayUrl, dec3.ticket.relayUrl);
  assert.equal(fbBind.enablePkarrPublish, false);
  assert.equal(fbBind.enablePkarrResolve, true);
  assert.equal(fbBind.minimalNetReport, true);
  assert.equal(onlineCallsOnFallback, 0, 'Pkarr fallback must not call endpoint.online()');
  await guest.close();
  await host3.close();
});

// -----------------------------------------------------------------------------
// 12. Sanitization, Byte Budget, Flat DESYNC_RESYNC & Transactional Attach (CROSS-2 / 4)
// -----------------------------------------------------------------------------
await runTest('12. {toString:null} safe, chat trimmed <64KiB, flat DESYNC_RESYNC, transactional attach', async () => {
  // {toString:null} in ticket version must not throw
  const badObj = Object.create(null);
  badObj.v = { toString: null };
  badObj.g = 'connect4';
  const badJson = Buffer.from('{"v":{"toString":null},"g":"connect4"}', 'utf8').toString('base64url');
  const decBadV = Online.decodeTicket('bp1_' + badJson);
  assert.equal(decBadV.ok, false);
  assert.match(decBadV.error, /Unsupported ticket protocol version/);

  // Direct sanitizeDisplayName with null-prototype / {toString:null}
  assert.equal(Online.sanitizeDisplayName({ toString: null }, 'Fallback'), 'Fallback');
  assert.equal(Online.sanitizeChatText({ toString: null }), '');

  // Host transactional _attachPlayer with {toString:null} HELLO name
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard = makeFakeBoardDriver('connect4');
  const host = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: hBoard, hostSeat: 1, policy: 'fair',
  });
  const info = await host.start();
  const rawEp = await transport.bind({ relayMode: 'custom', customRelayUrl: info.relayUrl });
  const rawConn = await rawEp.connect(info.endpointId, info.relayUrl, Online.ALPN);
  const rawStream = await rawConn.openBi();
  await rawStream.writeAll(Online.encodeFrame({
    type: 'HELLO', proto: 1, gameId: 'connect4', R: 6, C: 7, role: 'player', seatType: 'human', name: { toString: null },
  }));
  const snap = await Online.readNextFrame(rawStream);
  assert.equal(snap.type, 'ROOM_SNAPSHOT');
  assert.equal(host.guestProfile.name, 'Challenger');
  rawConn.close(0, 'done');
  await rawEp.close();

  // Oversized chat trims below MAX_FRAME_BYTES - 512 in snapshot and unlock payload
  const bigText = 'X'.repeat(280);
  for (let i = 0; i < 40; i++) {
    host.chat.matchChat.push({ id: i + 1, matchId: 1, channel: 'match', from: 'A'.repeat(24), role: 'player', seat: 1, text: bigText.repeat(7), ts: i });
    host.chat.spectatorChat.push({ id: i + 100, matchId: 1, channel: 'spectator', from: 'S'.repeat(24), role: 'spectator', seat: 0, text: bigText.repeat(7), ts: i });
  }
  const trimmedSnap = host.buildRoomSnapshot('spectator', 0, false);
  const snapBytes = new TextEncoder().encode(JSON.stringify(trimmedSnap)).byteLength;
  assert.ok(snapBytes <= Online.MAX_FRAME_BYTES - 512, `Snapshot exceeded budget: ${snapBytes}`);
  const unlock = host.chat.buildUnlockPayload(1);
  const unlockBytes = new TextEncoder().encode(JSON.stringify({ type: 'SPECTATOR_CHAT_UNLOCK', matchId: 1, spectatorChat: unlock })).byteLength;
  assert.ok(unlockBytes <= Online.MAX_FRAME_BYTES - 512, `Unlock exceeded budget: ${unlockBytes}`);

  // Transactional _attachSpectator does not strand slots on encode error
  const specCountBefore = host.spectators.size;
  const origGetHash = hBoard.getStateHash;
  hBoard.getStateHash = () => 123n; // BigInt throws in JSON.stringify inside encodeFrame
  const fakeSpecConn = { remoteId: () => 'b'.repeat(64), close: () => {}, destroy: () => {}, onClosed: () => new Promise(() => {}) };
  const fakeSpecStream = { writeAll: async () => {}, destroy: () => {} };
  await assert.rejects(() => host._attachSpectator(fakeSpecConn, fakeSpecStream, { name: 'BadSpec' }));
  assert.equal(host.spectators.size, specCountBefore);
  hBoard.getStateHash = origGetHash;

  // Flat DESYNC_RESYNC (no nested .snapshot)
  const captured = [];
  const resyncHost = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'), hostSeat: 1,
  });
  resyncHost.guestProfile = { name: 'G', seatType: 'human' };
  resyncHost.guestSeat = 2;
  const fakePeer = {
    connSeq: 1,
    conn: { rttUs: () => 20000 },
    out: { enqueue: (m) => { captured.push(m); return true; } },
  };
  resyncHost.boardDriver.applyMove(3, { side: 1 });
  resyncHost._processMoveFromSeat(2, {
    matchId: resyncHost.matchId,
    stateEpoch: resyncHost.stateEpoch,
    ply: 2,
    moveId: 4,
    stateHash: '0000000000000000',
  }, true, fakePeer);
  const desync = captured.find((m) => m.type === 'DESYNC_RESYNC');
  assert.ok(desync, 'Expected DESYNC_RESYNC frame');
  assert.equal(desync.snapshot, undefined, 'DESYNC_RESYNC must be flat with no nested .snapshot');
  assert.equal(desync.reason, 'STATE_HASH_MISMATCH');
  assert.equal(desync.matchId, resyncHost.matchId);

  await resyncHost.close();
  await host.close();
});

// -----------------------------------------------------------------------------
// 13. Bounded Player Write Queue & REQ_SNAPSHOT Throttling/Coalescing (CROSS-3)
// -----------------------------------------------------------------------------
await runTest('13. Bounded player OutboundStreamQueue disconnects stalled peer; REQ_SNAPSHOT throttled/coalesced', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const host = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'), hostSeat: 1,
  });
  await host.start();

  let closedCode = null;
  let releaseWrite;
  const stalledStream = {
    writeAll: () => new Promise((r) => { releaseWrite = r; }),
    destroy: () => {},
  };
  const stalledConn = {
    remoteId: () => 'c'.repeat(64),
    rttUs: () => 10000,
    onClosed: () => new Promise(() => {}),
    close: (code) => { closedCode = code; },
    destroy: () => {},
  };
  await host._attachPlayer(stalledConn, stalledStream, { seatType: 'human', name: 'Stalled' });
  assert.notEqual(host.guestPeer, null);
  const peer = host.guestPeer;

  // Coalesce burst REQ_SNAPSHOT frames on Host
  const qLenBefore = peer.out._queue.length;
  for (let i = 0; i < 10; i++) {
    host._handleGuestFrame(peer, { type: 'REQ_SNAPSHOT' });
  }
  assert.ok(peer.out._queue.length - qLenBefore <= 1, 'REQ_SNAPSHOT burst was not coalesced/throttled');

  // Overflow player queue (> 128 frames) -> closes stalled peer
  for (let i = 0; i < 200; i++) {
    peer.out.enqueue({ type: 'ROOM_META', matchId: 1, spectatorCount: i });
  }
  assert.equal(host.guestPeer, null, 'Overflowed stalled guestPeer must be torn down');
  assert.equal(closedCode, Online.ERR_CODES.RATE_LIMIT);
  if (releaseWrite) releaseWrite();
  await host.close();
});

// -----------------------------------------------------------------------------
// 14. %2e Rejection & AutoPass Timer Preservation (CROSS-5 / CROSS-6)
// -----------------------------------------------------------------------------
await runTest('14. %2e dot-segments rejected by validateRelayUrl; illegal move does not cancel Othello autoPass', async () => {
  for (const bad of [
    'https://relay.custom.org/%2e%2e/evil',
    'https://relay.custom.org/%2E%2E/evil',
    'https://use1-1.relay.n0.iroh.link/%2e/',
  ]) {
    assert.equal(Online.validateRelayUrl(bad).ok, false, `Expected rejection for ${bad}`);
  }

  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard = makeFakeBoardDriver('othello');
  hBoard.setForceAutoPassPlies([1]);
  const host = new Online.MatchRoomHost({
    transport, gameId: 'othello', R: 8, C: 8, boardDriver: hBoard, hostSeat: 1,
  });
  await host.start();
  host.guestProfile = { name: 'Bot', seatType: 'native_bot' };
  host.guestPeer = {
    connSeq: 1,
    conn: { rttUs: () => 10000, close: () => {}, destroy: () => {} },
    stream: { destroy: () => {} },
    out: { enqueue: () => true, close: () => {} },
  };
  // Host plays move 2 -> schedules 380ms autoPass timer for seat 2
  assert.equal(host.submitHostMove(2).ok, true);
  assert.notEqual(host._autoPassTimer, null);

  // Send stale stateEpoch and wrong matchId with moveId=-1 -> MUST NOT cancel _autoPassTimer!
  const staleRes = host._processMoveFromSeat(2, {
    matchId: 999,
    stateEpoch: host.stateEpoch,
    ply: 2,
    moveId: -1,
  }, true, host.guestPeer);
  assert.equal(staleRes.ok, false);
  assert.notEqual(host._autoPassTimer, null, 'Stale move cancelled Othello autoPass timer!');

  const badEpochRes = host._processMoveFromSeat(2, {
    matchId: host.matchId,
    stateEpoch: host.stateEpoch - 1,
    ply: 2,
    moveId: -1,
  }, true, host.guestPeer);
  assert.equal(badEpochRes.ok, false);
  assert.notEqual(host._autoPassTimer, null, 'Wrong-epoch move cancelled Othello autoPass timer!');

  await waitUntil(() => hBoard.getMoveHistory().length === 2, 1500, 'autoPass still fired');
  assert.equal(hBoard.getMoveHistory()[1].moveId, -1);
  await host.close();
});

// -----------------------------------------------------------------------------
// 15. Stale Conn Guard, Strict Frame Validation & Duplicate MOVE_EVENT (CROSS-11..14)
// -----------------------------------------------------------------------------
await runTest('15. EOF closes conn, stale conn ignored, duplicate MOVE_EVENT keeps pendingUnackedMove, strict frames', async () => {
  // Host EOF closes peer.conn even without ProtocolFrameError
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const host = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'), hostSeat: 1,
  });
  await host.start();
  let eofClosed = false;
  const eofConn = {
    remoteId: () => 'd'.repeat(64),
    rttUs: () => 10000,
    onClosed: () => new Promise(() => {}),
    close: () => { eofClosed = true; },
    destroy: () => {},
  };
  const eofStream = {
    writeAll: async () => {},
    readExact: () => Promise.reject(new Error('EOF')),
    destroy: () => {},
  };
  await host._attachPlayer(eofConn, eofStream, { seatType: 'human', name: 'EOFPeer' });
  await waitUntil(() => eofClosed, 1000, 'EOF closed conn');

  // Strict host control validation: missing matchId / bad offerId / non-boolean accept / wrong matchId
  const p = { connSeq: 99, conn: { rttUs: () => 10000, close: () => {}, destroy: () => {} }, stream: { destroy: () => {} }, out: { enqueue: () => true, close: () => {} } };
  host.guestPeer = p;
  host.guestProfile = { name: 'G', seatType: 'human' };
  const moveNoMatchId = host._processMoveFromSeat(2, { stateEpoch: host.stateEpoch, ply: 1, moveId: 3 }, true, p);
  assert.equal(moveNoMatchId.ok, false);
  const drawNoMatchId = host._processDrawOffer(2, undefined);
  assert.equal(drawNoMatchId.ok, false);
  const tbNoMatchId = host._processTakebackRequest(2, {});
  assert.equal(tbNoMatchId.ok, false);
  host.pendingDraw = { offerId: 'abc123', bySeat: 1, atPly: 0, timer: setTimeout(() => {}, 5000) };
  host._processDrawResponse(2, { matchId: host.matchId, offerId: '', accept: true });
  assert.notEqual(host.pendingDraw, null, 'Empty offerId must not accept draw');
  host._processDrawResponse(2, { matchId: host.matchId, offerId: 'abc123', accept: 'yes' });
  assert.notEqual(host.pendingDraw, null, 'Non-boolean accept must not resolve draw');
  clearTimeout(host.pendingDraw.timer);
  host.pendingDraw = null;
  await host.close();

  // Client stale conn disconnect ignored; duplicate MOVE_EVENT does not roll back pendingUnackedMove; REMATCH_START requires > matchId
  const gBoard = makeFakeBoardDriver('connect4');
  const ticket = Online.decodeTicket(Online.encodeTicket({ g: 'connect4', id: 'a'.repeat(64), r: 'https://use1-1.relay.n0.iroh.link/' })).ticket;
  const client = new Online.MatchPeerClient({ transport, ticket, role: 'player', boardDriver: gBoard, autoReconnect: false });
  const oldConn = { tag: 'old', destroy: () => {}, close: () => {} };
  const curConn = { tag: 'cur', destroy: () => {}, close: () => {} };
  client.conn = curConn;
  client._handleDisconnect('stale_err', oldConn);
  assert.equal(client.conn, curConn, 'Stale connection disconnect killed active connection!');

  // Apply initial snapshot (seat 1 to move) and submit local move (ply 1 pending)
  client._applySnapshot({
    roomId: 'r1', matchId: 1, stateEpoch: 0, assignedSeat: 1, policy: 'fair', moveHistory: [], stateHash: gBoard.getStateHash(),
    clocks: { timed: false }, matchEnded: false,
  }, true);
  assert.equal(client.submitLocalMove(3).ok, true);
  assert.notEqual(client.pendingUnackedMove, null);
  assert.equal(gBoard.getMoveHistory().length, 1);

  // Duplicate MOVE_EVENT at ply=0 (even with higher stateEpoch=1) must NOT roll back pendingUnackedMove!
  client._handleHostFrame({
    type: 'MOVE_EVENT', matchId: 1, stateEpoch: 1, ply: 0, side: 2, moveId: 1, stateHash: gBoard.getStateHash(), clocks: { timed: false },
  });
  assert.notEqual(client.pendingUnackedMove, null, 'Duplicate MOVE_EVENT rolled back pendingUnackedMove!');
  assert.equal(gBoard.getMoveHistory().length, 1);
  assert.equal(client.stateEpoch, 0, 'Duplicate MOVE_EVENT must not advance stateEpoch!');

  // REMATCH_START with matchId <= current matchId must be ignored
  client._handleHostFrame({
    type: 'REMATCH_START', matchId: 1, stateEpoch: 0, clocks: { timed: false },
  });
  assert.notEqual(client.pendingUnackedMove, null, 'Stale REMATCH_START cleared pending state!');
  assert.equal(client.matchId, 1);
  client._handleHostFrame({
    type: 'REMATCH_START', matchId: 2, stateEpoch: 0, clocks: { timed: false },
  });
  assert.equal(client.matchId, 2);
  assert.equal(client.pendingUnackedMove, null);
  await client.close();
});

// -----------------------------------------------------------------------------
// 16. TurnClockAuthority Hardening (CROSS-16..21)
// -----------------------------------------------------------------------------
await runTest('16. Clock autoPassSuspended, ended reset, downtime clamp, persistence, sub-1s takeback & 1000ms RTT grace', () => {
  let mono = 1000;
  let wall = 1700000000000;
  const clk = new Online.TurnClockAuthority({ baseMs: 10000, incMs: 2000 }, { nowMono: () => mono, nowWall: () => wall });
  clk.applyMove(0, 1, 2, { isRemote: false });

  // CROSS-16: autoPassSuspended prevents elapsed from counting / flagging during 380ms forced pass
  clk.applyMove(1, 2, 1, { isRemote: false, hostElapsedMs: 100, holdNextTurnStart: true });
  assert.equal(clk.autoPassSuspended, true);
  mono += 50000; wall += 50000;
  assert.equal(clk.getCurrentTurnElapsedMs(), 0);
  clk.startTurnFor(1);
  assert.equal(clk.autoPassSuspended, false);

  // CROSS-17: loadFromWireSnapshot clears ended & autoPassSuspended
  clk.stop();
  assert.equal(clk.ended, true);
  clk.loadFromWireSnapshot({ timed: true, baseMs: 10000, incMs: 2000, p1Ms: 5000, p2Ms: 5000, activeSeat: 1, running: true });
  assert.equal(clk.ended, false);
  assert.equal(clk.autoPassSuspended, false);

  // CROSS-18: compensateHostReloadDowntime never shifts turnStart into future
  clk.compensateHostReloadDowntime(999999);
  assert.ok(clk.turnStartMono <= mono);
  assert.ok(clk.turnStartWallMs <= wall);

  // CROSS-19: exportAuthorityState / restoreAuthorityState preserves bounded driftBankMs & plySnapshots
  clk.driftBankMs[2] = 750;
  const savedAuth = clk.exportAuthorityState();
  const clk2 = new Online.TurnClockAuthority({ baseMs: 10000, incMs: 2000 }, { nowMono: () => mono, nowWall: () => wall });
  clk2.restoreAuthorityState(savedAuth);
  assert.equal(clk2.driftBankMs[2], 750);
  assert.ok(clk2.plySnapshots.has(1));
  // Out-of-bounds driftBank clamped
  clk2.restoreAuthorityState({ driftBankMs: { 1: 999999, 2: -50 } });
  assert.equal(clk2.driftBankMs[1], 2000);
  assert.equal(clk2.driftBankMs[2], 0);

  // CROSS-20: restoreOnTakeback never retains undone Fischer increments even below 1000ms!
  const lowClk = new Online.TurnClockAuthority({ baseMs: 10000, incMs: 2000 }, { nowMono: () => mono, nowWall: () => wall });
  lowClk.applyMove(0, 1, 2, { isRemote: false });
  lowClk.remainingMs[2] = 400; // < 1000ms!
  lowClk.applyMove(1, 2, 1, { isRemote: false, hostElapsedMs: 100 }); // 400 - 100 + 2000 = 2300ms
  assert.equal(lowClk.remainingMs[2], 2300);
  // Undo back to ply 1 -> must NOT exceed pre-move 400ms (even though < 1000ms!)
  lowClk.restoreOnTakeback(2, 1, 2);
  assert.ok(lowClk.remainingMs[2] <= 400, `Takeback retained undone increment below 1s: ${lowClk.remainingMs[2]}`);

  // CROSS-21: unified 1000ms RTT comp <= flagGrace at high RTT (2500ms)
  const highRttUs = 2500 * 1000;
  const graceMs = clk.getRemoteFlagGraceMs(highRttUs);
  assert.equal(graceMs, 1000);
  const flagClk = new Online.TurnClockAuthority({ baseMs: 10000, incMs: 0 }, { nowMono: () => mono, nowWall: () => wall });
  flagClk.applyMove(0, 1, 2, { isRemote: false });
  flagClk.remainingMs[2] = 500;
  // hostElapsed=1500, rttComp clamped to 1000 -> expected=500 -> flags at 0!
  const res = flagClk.applyMove(1, 2, 1, { isRemote: true, rttUs: highRttUs, hostElapsedMs: 1500, reportedElapsedMs: 500 });
  assert.equal(res.effectiveElapsedMs, 500, 'High RTT compensation must cap at 1000ms');
  assert.equal(res.flagged, true, 'High RTT compensation exceeded 1000ms cap');
});

// -----------------------------------------------------------------------------
// 17. Bot Runner Destroy, srcdoc activeReqId, Client Timeout & Spectator Persist (CROSS-23/24/25/VERIFY-CROSS-3)
// -----------------------------------------------------------------------------
await runTest('17. Destroyed bot suppresses fallback, srcdoc has activeReqId, dialHost timeout & spectator persist hygiene', async () => {
  // CROSS-24: iframe bridge srcdoc tracks activeReqId and validates strict move replies
  const srcdoc = Online.buildOpaqueIframeBotSrcdoc('sec_xyz');
  assert.match(srcdoc, /activeReqId/);
  assert.match(srcdoc, /Unsolicited or invalid bot message/);
  assert.match(srcdoc, /d\.type !== 'move'/);

  // CROSS-23: destroyed SandboxedWorkerBotRunner suppresses onError & fallback
  let errFired = false;
  const runner = new Online.SandboxedWorkerBotRunner({
    defaultTimeoutMs: 500,
    onError: () => { errFired = true; },
    customExecutor: (msg) => (msg.type === 'think' ? new Promise(() => {}) : Promise.resolve()),
  });
  await runner.init({ gameId: 'connect4', rows: 6, cols: 7, side: 1 });
  const pThink = runner.think({ ply: 0, turn: 1, legalMoves: [3, 4], clockMs: 5000, state: {} });
  runner.destroy();
  const resThink = await pThink;
  assert.equal(resThink.destroyed, true);
  assert.equal(resThink.fallback, false);
  assert.equal(resThink.moveId, null);
  assert.equal(errFired, false);

  // CROSS-25: _dialHost times out on hung ROOM_SNAPSHOT and closes conn/stream
  let hungClosed = false;
  let hungStreamDestroyed = false;
  const hungTransport = {
    async bind() {
      return {
        id: () => 'e'.repeat(64),
        secretKeyHex: () => 'f'.repeat(64),
        homeRelay: () => 'https://use1-1.relay.n0.iroh.link/',
        online: async () => {},
        connect: async () => ({
          remoteId: () => 'a'.repeat(64),
          rttUs: () => 10000,
          openBi: async () => ({
            writeAll: async () => {},
            readExact: () => new Promise(() => {}), // hangs forever!
            finish: () => {},
            destroy: () => { hungStreamDestroyed = true; },
          }),
          onClosed: () => new Promise(() => {}),
          close: () => { hungClosed = true; },
          destroy: () => { hungClosed = true; },
        }),
        close: async () => {},
      };
    },
  };
  const ticket = Online.decodeTicket(Online.encodeTicket({ g: 'connect4', id: 'a'.repeat(64), r: 'https://use1-1.relay.n0.iroh.link/' })).ticket;
  const timeoutClient = new Online.MatchPeerClient({
    transport: hungTransport, ticket, role: 'player', boardDriver: makeFakeBoardDriver('connect4'), helloTimeoutMs: 60, autoReconnect: false,
  });
  await assert.rejects(() => timeoutClient.connect(), /timed out/);
  assert.equal(hungClosed, true);
  assert.equal(hungStreamDestroyed, true);
  await timeoutClient.close();

  // VERIFY-CROSS-3 minor hygiene: spectator exportPersistedState omits secretKeyHex & sessionToken
  const specClient = new Online.MatchPeerClient({
    transport: new Online.MockBroadcastTransport({ useBroadcastChannel: false }),
    ticket,
    role: 'spectator',
    secretKeyHex: '1'.repeat(64),
    resumeToken: 'secret_tok',
    boardDriver: makeFakeBoardDriver('connect4'),
  });
  const specSaved = specClient.exportPersistedState();
  assert.equal(specSaved.secretKeyHex, undefined);
  assert.equal(specSaved.sessionToken, undefined);
  assert.equal(specSaved.role, 'spectator');
});

// -----------------------------------------------------------------------------
// 18. IrohWasmTransport Registry, HEAPU8 Alias Copy, Bitmask & Sync-Throw Cleanup (CROSS-47 / 49)
// -----------------------------------------------------------------------------
await runTest('18. IrohWasmTransport uses per-module promise registry, copies HEAPU8 alias, cleans up sync throw & pkarrFlags', async () => {
  const heapBuf = new ArrayBuffer(4096);
  const heap = new Uint8Array(heapBuf);
  let allocPtr = 64;
  let lastPkarrFlags = -1;
  let connDestroyCount = 0;
  let closeCalls = 0;
  let throwOnReadExact = true;
  let wroteBytes = null;

  const fakeMod = {
    HEAPU8: heap,
    lengthBytesUTF8: (s) => Buffer.byteLength(s, 'utf8'),
    stringToUTF8: (s, ptr, maxBytes) => {
      const b = Buffer.from(s, 'utf8');
      heap.set(b.subarray(0, maxBytes - 1), ptr);
      heap[ptr + Math.min(b.length, maxBytes - 1)] = 0;
    },
    UTF8ToString: (ptr) => {
      let end = ptr;
      while (end < heap.length && heap[end] !== 0) end++;
      return Buffer.from(heap.subarray(ptr, end)).toString('utf8');
    },
    _malloc: (n) => { const p = allocPtr; allocPtr += n + 16; return p; },
    _free: () => {},
    _bp_iroh_last_error: () => 0,
    _bp_iroh_bind: (_rm, _cu, _al, _sk, pkFlags) => { lastPkarrFlags = pkFlags; return 1; },
    _bp_iroh_id: () => 0,
    _bp_iroh_secret_key_hex: () => 0,
    _bp_iroh_home_relay: () => 0,
    _bp_iroh_connect: (_ep, _p, _r, _a, pid) => {
      queueMicrotask(() => {
        const d = fakeMod.__bpIrohPromises.map.get(pid);
        fakeMod.__bpIrohPromises.map.delete(pid);
        d.resolve(7);
      });
    },
    _bp_iroh_conn_remote_id: () => 0,
    _bp_iroh_conn_rtt_us: () => 0,
    _bp_iroh_conn_tls_info: () => 0,
    _bp_iroh_conn_open_bi: () => 9,
    _bp_iroh_stream_write_all: (_sid, ptr, len, pid) => {
      wroteBytes = Array.from(heap.subarray(ptr, ptr + len));
      queueMicrotask(() => {
        const d = fakeMod.__bpIrohPromises.map.get(pid);
        fakeMod.__bpIrohPromises.map.delete(pid);
        d.resolve();
      });
    },
    _bp_iroh_stream_read_exact: () => {
      if (throwOnReadExact) throw new Error('wasm trap');
    },
    _bp_iroh_stream_finish: () => {},
    _bp_iroh_stream_destroy: () => {},
    _bp_iroh_conn_close: () => {},
    _bp_iroh_conn_destroy: () => { connDestroyCount++; },
    _bp_iroh_close: (_ep, pid) => {
      closeCalls++;
      queueMicrotask(() => {
        const d = fakeMod.__bpIrohPromises.map.get(pid);
        fakeMod.__bpIrohPromises.map.delete(pid);
        d.resolve();
      });
    },
  };

  const tr = new Online.IrohWasmTransport({ wasmModule: fakeMod });
  const ep = await tr.bind({ enablePkarrPublish: false, enablePkarrResolve: true });
  assert.equal(lastPkarrFlags, 2, 'resolve-only must pass pkarrFlags=2');

  const conn = await ep.connect('a'.repeat(64), 'https://use1-1.relay.n0.iroh.link/');
  assert.ok(fakeMod.__bpIrohPromises.map instanceof Map, 'Expected per-module __bpIrohPromises registry');
  const stream = await conn.openBi();

  // HEAPU8 alias slice copy (CROSS-47): _malloc returns an overlapping address that mutates src during write
  const aliased = heap.subarray(16, 20);
  aliased.set([10, 20, 30, 40]);
  const origMalloc = fakeMod._malloc;
  fakeMod._malloc = () => { heap.fill(99, 16, 20); return 64; };
  await stream.writeAll(aliased);
  fakeMod._malloc = origMalloc;
  assert.deepEqual(wroteBytes, [10, 20, 30, 40]);

  // Sync throw cleanup leaves no leaked promise entry (EP-10)
  await assert.rejects(() => stream.readExact(4), /wasm trap/);
  assert.equal(fakeMod.__bpIrohPromises.map.size, 0, 'Sync throw leaked promise entry in registry');

  // Cached closePromise calls _bp_iroh_close exactly once on concurrent close()
  const c1 = ep.close();
  const c2 = ep.close();
  await Promise.all([c1, c2]);
  assert.equal(closeCalls, 1, 'Concurrent ep.close() must share cached closePromise');

  // wrapConn.close() schedules destroyHandle in finally
  conn.close(0, 'bye');
  await waitUntil(() => connDestroyCount === 1, 500, 'wrapConn.close() destroyed handle');
});

// -----------------------------------------------------------------------------
// 19. Go Chinese/Japanese Ruleset Sync, Security Hardening & Unified Hex 11x11 / Go 13 & 19
// -----------------------------------------------------------------------------
await runTest('19. Go ruleset sync, non-string/bait-and-switch hardening, 520-ply Go19 frame budget & unified hex11', async () => {
  // CROSS-2: isGoGame & validateGoRulesSpec must never throw on null-prototype / non-string objects
  assert.equal(Online.isGoGame({ toString: null }), false, 'isGoGame({toString:null}) must return false');
  assert.equal(Online.isGoGame(Object.create(null)), false);
  assert.equal(Online.isGoGame(null), false);
  assert.equal(Online.isGoGame(123), false);
  assert.equal(Online.validateGoRulesSpec(undefined, { toString: null }).ok, true);
  assert.equal(Online.validateGoRulesSpec('japanese', { toString: null }).ok, false);

  // Verify unified hex11 (dual-bot) and new Go games are registered cleanly in GAME_HTML_MAP
  assert.equal(Online.GAME_HTML_MAP.hex11?.file, 'hex11.html', 'hex11 must point to unified hex11.html');
  assert.equal(Online.GAME_HTML_MAP.hexode, undefined, 'separate hexode entry must be unified into hex11');
  const dummyId = 'a'.repeat(64);
  for (const g of ['go13', 'go19', 'hex11']) {
    assert.ok(Online.GAME_HTML_MAP[g], `${g} must be in GAME_HTML_MAP`);
    const tok = Online.encodeTicket({
      g,
      id: dummyId,
      r: 'https://use1-1.relay.n0.iroh.link/',
      host: 'Tester',
      gr: Online.isGoGame(g) ? 'japanese' : undefined,
    });
    const dec = Online.decodeTicket(tok);
    assert.equal(dec.ok, true, `ticket for ${g} must decode`);
    assert.equal(dec.ticket.gameId, g);
    assert.equal(dec.ticket.goRules, Online.isGoGame(g) ? 'japanese' : null);
  }

  // Default Chinese omits gr in ticket and decodes to 'chinese'; invalid gr or gr on non-Go rejected
  const cnTok = Online.encodeTicket({ g: 'go9', id: dummyId, r: 'https://use1-1.relay.n0.iroh.link/' });
  const cnDec = Online.decodeTicket(cnTok);
  assert.equal(cnDec.ok, true);
  assert.equal(cnDec.ticket.goRules, 'chinese');
  assert.throws(() => Online.encodeTicket({ g: 'chess', id: dummyId, r: 'https://use1-1.relay.n0.iroh.link/', gr: 'jp' }));
  assert.throws(() => Online.encodeTicket({ g: 'go9', id: dummyId, r: 'https://use1-1.relay.n0.iroh.link/', gr: 'aga' }));

  // Full Host -> Guest -> Spectator Go 13x13 match synced on Japanese 6.5 rules
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard = makeFakeBoardDriver('go13');
  const gBoard = makeFakeBoardDriver('go13');
  const sBoard = makeFakeBoardDriver('go13');
  assert.equal(gBoard.getGoRules(), 'chinese', 'Guest starts locally on Chinese before connecting');

  let guestDesynced = false;
  const host = new Online.MatchRoomHost({
    transport, gameId: 'go13', R: 13, C: 13, boardDriver: hBoard,
    hostName: 'GoHost', hostSeat: 1, policy: 'fair', allowSpectators: true, goRules: 'japanese',
  });
  const hInfo = await host.start();
  assert.equal(hBoard.getGoRules(), 'japanese', 'Host board synced to Japanese on room creation');
  const dec = Online.decodeTicket(hInfo.ticket);
  assert.equal(dec.ok, true);
  assert.equal(dec.ticket.goRules, 'japanese', 'Invite ticket advertises Japanese scoring');

  const guest = new Online.MatchPeerClient({
    transport, ticket: dec.ticket, role: 'player', displayName: 'GoGuest', boardDriver: gBoard,
    onEvent: (ev) => { if (ev.type === 'HASH_DESYNC_ERROR') guestDesynced = true; },
  });
  const spec = new Online.MatchPeerClient({
    transport, ticket: dec.ticket, role: 'spectator', displayName: 'GoSpec', boardDriver: sBoard,
  });
  await guest.connect();
  await spec.connect();

  assert.equal(guest.goRules, 'japanese');
  assert.equal(gBoard.getGoRules(), 'japanese', 'Guest board auto-switched to Japanese before hash check');
  assert.equal(sBoard.getGoRules(), 'japanese', 'Spectator board auto-switched to Japanese');
  assert.equal(guestDesynced, false, 'Zero hash desync after syncing Japanese rules');
  assert.equal(hBoard.getStateHash(), gBoard.getStateHash());

  // Security: Bait-and-switch / invalid goRules on initial ROOM_SNAPSHOT MUST throw fatal error
  const badInitBoard = makeFakeBoardDriver('go13');
  const badInitClient = new Online.MatchPeerClient({
    transport, ticket: dec.ticket, role: 'player', displayName: 'BaitTest', boardDriver: badInitBoard,
  });
  for (const badRules of ['chinese', 'aga', null, '', {}, { toString: null }]) {
    assert.throws(
      () => badInitClient._applySnapshot({
        type: 'ROOM_SNAPSHOT', matchId: 1, stateEpoch: 0, assignedSeat: 2,
        goRules: badRules, moveHistory: [], stateHash: hBoard.getStateHash(), clocks: null,
      }, true),
      (err) => err && err.protocolCode === 'GO_RULES_MISMATCH' && err.fatal === true,
      `Initial ROOM_SNAPSHOT with bad goRules=${JSON.stringify(badRules)} must fail closed`
    );
  }
  assert.equal(badInitClient._hasInitialSnapshot, false, 'Rejected initial snapshot must not mark client initialized');

  // Security: Mid-match DESYNC_RESYNC & REMATCH_START with invalid/bait-and-switch goRules MUST be ignored
  // without mutating goRules, stateEpoch, matchId, or wiping an in-flight pendingUnackedMove
  const preEpoch = guest.stateEpoch;
  const preMatchId = guest.matchId;
  const sentinelPending = { matchId: preMatchId, stateEpoch: preEpoch, prePly: 0, moveId: 40 };
  guest.pendingUnackedMove = sentinelPending;
  for (const badRules of ['chinese', 'aga', null, {}, { toString: null }]) {
    guest._handleHostFrame({
      type: 'DESYNC_RESYNC', matchId: preMatchId, stateEpoch: preEpoch + 5, assignedSeat: 2,
      goRules: badRules, moveHistory: [], stateHash: hBoard.getStateHash(), clocks: null,
    });
    assert.equal(guest.goRules, 'japanese', 'DESYNC_RESYNC must not mutate goRules');
    assert.equal(guest.stateEpoch, preEpoch, 'Rejected DESYNC_RESYNC must not advance stateEpoch');
    assert.equal(guest.pendingUnackedMove, sentinelPending, 'Rejected DESYNC_RESYNC must leave pendingUnackedMove intact');
    assert.equal(gBoard.getGoRules(), 'japanese');

    guest._handleHostFrame({
      type: 'REMATCH_START', matchId: preMatchId + 1, stateEpoch: 0, swapSides: false,
      goRules: badRules, seats: guest.seats, ply: 0, moveHistory: [], turn: 1, clocks: null,
    });
    assert.equal(guest.matchId, preMatchId, 'Rejected REMATCH_START must not advance matchId');
    assert.equal(guest.goRules, 'japanese');
    assert.equal(guest.pendingUnackedMove, sentinelPending, 'Rejected REMATCH_START must leave pendingUnackedMove intact');
    assert.equal(gBoard.getGoRules(), 'japanese');
  }
  // A valid DESYNC_RESYNC with matching goRules clears pendingUnackedMove cleanly
  guest._handleHostFrame({
    type: 'DESYNC_RESYNC', matchId: preMatchId, stateEpoch: preEpoch, assignedSeat: 2,
    goRules: 'japanese', moveHistory: [], stateHash: hBoard.getStateHash(), clocks: null,
  });
  assert.equal(guest.pendingUnackedMove, null, 'Valid DESYNC_RESYNC must clear pendingUnackedMove');

  // Security: Stale REMATCH_START (matchId <= current) must return BEFORE any applyGoRules call
  let applyGoCalls = 0;
  const origApplyGo = gBoard.applyGoRules;
  gBoard.applyGoRules = (r) => { applyGoCalls++; return origApplyGo(r); };
  guest._handleHostFrame({
    type: 'REMATCH_START', matchId: guest.matchId, stateEpoch: 0, swapSides: false,
    goRules: 'japanese', seats: guest.seats, ply: 0, moveHistory: [], turn: 1, clocks: null,
  });
  assert.equal(applyGoCalls, 0, 'Stale REMATCH_START must not invoke applyGoRules');
  gBoard.applyGoRules = origApplyGo;

  // Security: Non-Go game snapshots must strip injected wire goRules to null
  const hexTok = Online.encodeTicket({ g: 'hex11', id: dummyId, r: 'https://use1-1.relay.n0.iroh.link/' });
  const hexDec = Online.decodeTicket(hexTok);
  let lastNonGoSnap = null;
  const nonGoDriver = {
    ...makeFakeBoardDriver('hex9'),
    applySnapshot(s) { lastNonGoSnap = s; },
  };
  const nonGoClient = new Online.MatchPeerClient({
    transport, ticket: hexDec.ticket, role: 'player', displayName: 'HexPlayer', boardDriver: nonGoDriver,
  });
  nonGoClient._applySnapshot({
    type: 'ROOM_SNAPSHOT', matchId: 1, stateEpoch: 0, assignedSeat: 2,
    goRules: 'japanese', moveHistory: [], stateHash: nonGoDriver.getStateHash(), clocks: null,
  }, true);
  assert.equal(nonGoClient.goRules, null, 'Non-Go client goRules must stay null');
  assert.equal(lastNonGoSnap.goRules, null, 'Non-Go boardDriver.applySnapshot must receive goRules: null');

  // Play moves to terminal (move 99 ends toy game) & verify rematch restores synced Japanese rules
  assert.equal(host.submitHostMove(40).ok, true);
  await waitUntil(() => gBoard.getMoveHistory().length === 1, 2000, 'guest got ply 1');
  assert.equal(guest.submitLocalMove(99).ok, true);
  await waitUntil(() => host.matchEnded && guest.matchEnded, 2000, 'both reached terminal');

  // Simulate both players locally switching to Chinese during post-game review, then accepting Rematch
  hBoard.applyGoRules('chinese');
  gBoard.applyGoRules('chinese');
  host.offerRematchFromHost(true);
  await waitUntil(() => host.pendingRematch[1] !== null, 1000, 'host rematch offer recorded');
  guest.sendRematchResponse(true);
  await waitUntil(() => host.matchId === 2 && guest.matchId === 2, 2000, 'rematch started');
  assert.equal(hBoard.getGoRules(), 'japanese', 'Rematch restores synced Japanese rules on Host');
  assert.equal(gBoard.getGoRules(), 'japanese', 'Rematch restores synced Japanese rules on Guest');
  assert.equal(hBoard.getStateHash(), gBoard.getStateHash());

  // Host persistence preserves goRules across reload
  const saved = host.exportPersistedState();
  assert.equal(saved.goRules, 'japanese');

  await spec.close();
  await guest.close();
  await host.close();

  // Go 19x19 520-ply + oversized chat must stay <= SAFE_FRAME_BUDGET (65024 B) & flat DESYNC_RESYNC < MAX_FRAME_BYTES
  const go19Board = makeFakeBoardDriver('go19');
  const maxMoves = [];
  for (let i = 0; i < 520; i++) {
    maxMoves.push({ moveId: i % 361, side: (i % 2) + 1, notation: 'Q16' });
  }
  go19Board.applySnapshot({ goRules: 'japanese', moveHistory: maxMoves });
  const go19Host = new Online.MatchRoomHost({
    transport, gameId: 'go19', R: 19, C: 19, boardDriver: go19Board,
    hostName: 'Go19Host', hostSeat: 1, policy: 'open', allowSpectators: true, goRules: 'japanese',
  });
  for (let i = 0; i < 60; i++) {
    go19Host.chat.matchChat.push({ id: i + 1, matchId: 1, channel: 'match', from: 'Go19Host', role: 'player', seat: 1, text: 'X'.repeat(600), ts: i });
    go19Host.chat.spectatorChat.push({ id: i + 100, matchId: 1, channel: 'spectator', from: 'Watcher', role: 'spectator', seat: 0, text: 'Y'.repeat(600), ts: i });
  }
  const bigSnap = go19Host.buildRoomSnapshot('player', 2, false);
  const safeBudget = Online.MAX_FRAME_BYTES - 512;
  const bigSnapBytes = Buffer.byteLength(JSON.stringify(bigSnap), 'utf8');
  assert.equal(bigSnap.moveHistory.length, 520, '520-ply Go 19x19 moveHistory preserved intact');
  assert.equal(bigSnap.goRules, 'japanese', 'Go 19x19 snapshot preserves goRules');
  assert.ok(bigSnapBytes <= safeBudget, `520-ply Go 19x19 snapshot (${bigSnapBytes} B) exceeded SAFE_FRAME_BUDGET (${safeBudget} B)`);

  const flatResync = { ...bigSnap, type: 'DESYNC_RESYNC', reason: 'HASH_MISMATCH' };
  assert.equal(flatResync.snapshot, undefined, 'DESYNC_RESYNC must remain flat (no nested .snapshot)');
  const flatResyncBytes = Buffer.byteLength(JSON.stringify(flatResync), 'utf8');
  assert.ok(flatResyncBytes < Online.MAX_FRAME_BYTES, `Flat DESYNC_RESYNC (${flatResyncBytes} B) must be < MAX_FRAME_BYTES (${Online.MAX_FRAME_BYTES} B)`);
  const encodedResync = Online.encodeFrame(flatResync);
  assert.ok(encodedResync.byteLength <= Online.MAX_FRAME_BYTES + 4);
  await go19Host.close();
});

// -----------------------------------------------------------------------------
// 20. Rematch Crossing (Same & Conflicting), Counter-Offer, Update & Cancel
// -----------------------------------------------------------------------------
await runTest('20. Rematch crossing (same/different sides), counter-offers, offer update & cancel', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard = makeFakeBoardDriver('othello');
  const gBoard = makeFakeBoardDriver('othello');
  const hostEv = [];
  const guestEv = [];

  const host = new Online.MatchRoomHost({
    transport, gameId: 'othello', R: 8, C: 8, boardDriver: hBoard,
    hostName: 'Alice', hostSeat: 1, policy: 'fair', onEvent: (e) => hostEv.push(e),
  });
  const info = await host.start();
  const guest = new Online.MatchPeerClient({
    transport, ticket: Online.decodeTicket(info.ticket).ticket, role: 'player',
    displayName: 'Bob', boardDriver: gBoard, onEvent: (e) => guestEv.push(e),
  });
  await guest.connect();
  await waitUntil(() => host.guestPeer !== null);

  // End Game 1 by resignation
  host.resignHost();
  await waitUntil(() => host.matchEnded && guest.matchEnded);

  // 1) Duplicate own offer is idempotent; switching own offer updates opponent in-place
  assert.equal(host.offerRematchFromHost(false).outcome, 'offered');
  assert.equal(host.offerRematchFromHost(false).outcome, 'duplicate');
  await waitUntil(() => guestEv.some((e) => e.type === 'REMATCH_OFFER' && e.swapSides === false));
  assert.equal(host.offerRematchFromHost(true).outcome, 'updated');
  await waitUntil(() => guestEv.some((e) => e.type === 'REMATCH_OFFER' && e.swapSides === true && e.updated === true));

  // 2) Host cancels own pending rematch offer -> REMATCH_CANCELLED delivered to Guest
  assert.equal(host.cancelRematchFromHost(), true);
  assert.equal(host.pendingRematch[1], null);
  await waitUntil(() => guestEv.some((e) => e.type === 'REMATCH_CANCELLED' && e.bySeat === 1));

  // 3) Guest offers Same Sides, then cancels -> Host clears pendingRematch[2] & receives REMATCH_CANCELLED
  guest.sendRematchOffer(false);
  await waitUntil(() => host.pendingRematch[2]?.swapSides === false);
  guest.sendRematchCancel();
  await waitUntil(() => host.pendingRematch[2] === null && hostEv.some((e) => e.type === 'REMATCH_CANCELLED' && e.bySeat === 2));

  // 4) Conflicting crossing (Host already offered Same Sides, Guest sends Swap Sides) -> Host takes precedence
  hostEv.length = 0;
  guestEv.length = 0;
  assert.equal(host.offerRematchFromHost(false).outcome, 'offered');
  await waitUntil(() => guestEv.some((e) => e.type === 'REMATCH_OFFER' && e.swapSides === false));
  guest.sendRematchOffer(true);
  await waitUntil(() => guestEv.some((e) => e.type === 'REMATCH_OFFER' && e.swapSides === false && e.superseded === true));
  assert.equal(host.matchId, 1, 'Conflicting crossing must not auto-start');
  assert.equal(host.pendingRematch[1]?.swapSides, false);
  assert.equal(host.pendingRematch[2], null);

  // 5) Deliberate Guest counter-offer (REMATCH_RESPONSE(false, counter:true) + REMATCH_OFFER(true))
  hostEv.length = 0;
  guest.sendRematchResponse(false, { counter: true });
  guest.sendRematchOffer(true);
  await waitUntil(() => host.pendingRematch[2]?.swapSides === true && host.pendingRematch[1] === null);
  assert.ok(hostEv.some((e) => e.type === 'REMATCH_RESPONSE' && e.accept === false && e.counter === true));
  assert.ok(hostEv.some((e) => e.type === 'REMATCH_OFFER' && e.bySeat === 2 && e.swapSides === true));

  // 6) Host accepts matching Swap Sides via offerRematchFromHost(true) -> starts Game 2 immediately & swaps seats!
  const startRes = host.offerRematchFromHost(true);
  assert.equal(startRes.outcome, 'started');
  await waitUntil(() => host.matchId === 2 && guest.matchId === 2 && !host.matchEnded && !guest.matchEnded);
  assert.equal(host.hostSeat, 2, 'Host swapped to Seat 2');
  assert.equal(guest.assignedSeat, 1, 'Guest swapped to Seat 1');

  // End Game 2 -> Crossing identical Same Sides offers auto-start Game 3 keeping swapped seats!
  guest.sendResign();
  await waitUntil(() => host.matchEnded && guest.matchEnded);
  guest.sendRematchOffer(false);
  await waitUntil(() => host.pendingRematch[1]?.swapSides === false);
  assert.equal(host.offerRematchFromHost(false).outcome, 'started');
  await waitUntil(() => host.matchId === 3 && guest.matchId === 3 && !host.matchEnded && !guest.matchEnded);
  assert.equal(host.hostSeat, 2, 'Same Sides rematch preserved Host at Seat 2');
  assert.equal(guest.assignedSeat, 1, 'Same Sides rematch preserved Guest at Seat 1');

  await guest.close();
  await host.close();
});

// -----------------------------------------------------------------------------
// 21. Graceful PEER_LEAVE / ROOM_CLOSED, Rematch Guard & Nearest Relay Estimate
// -----------------------------------------------------------------------------
await runTest('21. Graceful PEER_LEAVE & ROOM_CLOSED notify peers, block futile rematch, and relay estimator covers all 4 regions', async () => {
  // Verify deterministic zero-network nearest n0 relay estimation across all 4 global regions
  assert.equal(Online.estimateNearestN0Relay({ timeZone: 'America/New_York', offsetMinutes: 300 }).id, 'use1-1');
  assert.equal(Online.estimateNearestN0Relay({ timeZone: 'America/Los_Angeles', offsetMinutes: 480 }).id, 'usw1-1');
  assert.equal(Online.estimateNearestN0Relay({ timeZone: 'Europe/Berlin', offsetMinutes: -60 }).id, 'euc1-1');
  assert.equal(Online.estimateNearestN0Relay({ timeZone: 'Asia/Tokyo', offsetMinutes: -540 }).id, 'aps1-1');

  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard = makeFakeBoardDriver('othello');
  const gBoard = makeFakeBoardDriver('othello');
  const sBoard = makeFakeBoardDriver('othello');
  const hostEv = [];
  const specEv = [];

  const host = new Online.MatchRoomHost({
    transport, gameId: 'othello', R: 8, C: 8, boardDriver: hBoard,
    hostName: 'Alice', hostSeat: 1, policy: 'fair', onEvent: (e) => hostEv.push(e),
  });
  const info = await host.start();
  const ticketObj = Online.decodeTicket(info.ticket).ticket;

  const guest = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', displayName: 'Bob', boardDriver: gBoard,
  });
  const spec = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'spectator', displayName: 'Carol', boardDriver: sBoard,
    onEvent: (e) => specEv.push(e),
  });
  await guest.connect();
  await spec.connect();
  await waitUntil(() => host.guestPeer !== null && host.spectators.size === 1);

  // Match ends; Guest leaves gracefully via PEER_LEAVE -> Host & Spectator receive PEER_LEFT
  host.resignHost();
  await waitUntil(() => host.matchEnded && guest.matchEnded);
  await guest.leaveGracefully();
  await waitUntil(() => hostEv.some((e) => e.type === 'PEER_LEFT' && e.name === 'Bob'));
  await waitUntil(() => specEv.some((e) => e.type === 'PEER_LEFT' && e.name === 'Bob'));
  assert.equal(host.guestLeftPermanently, true);
  assert.equal(host.buildSeatsDescriptor()[2].left, true);

  // Host attempting rematch after Guest left MUST return opponent_unavailable (never hang waiting!)
  const rmAfterLeave = host.offerRematchFromHost(false);
  assert.equal(rmAfterLeave.outcome, 'opponent_unavailable');
  assert.equal(rmAfterLeave.permanent, true);

  // Now test Host graceful close (ROOM_CLOSED) -> Guest & Spectator receive ROOM_CLOSED & halt autoReconnect!
  const hBoard2 = makeFakeBoardDriver('othello');
  const gBoard2 = makeFakeBoardDriver('othello');
  const guest2Ev = [];
  const spec2Ev = [];
  const host2 = new Online.MatchRoomHost({
    transport, gameId: 'othello', R: 8, C: 8, boardDriver: hBoard2,
    hostName: 'Alice', hostSeat: 1, policy: 'fair',
  });
  const info2 = await host2.start();
  const ticket2 = Online.decodeTicket(info2.ticket).ticket;
  const guest2 = new Online.MatchPeerClient({
    transport, ticket: ticket2, role: 'player', displayName: 'Bob', boardDriver: gBoard2,
    onEvent: (e) => guest2Ev.push(e),
  });
  const spec2 = new Online.MatchPeerClient({
    transport, ticket: ticket2, role: 'spectator', displayName: 'Carol', boardDriver: makeFakeBoardDriver('othello'),
    onEvent: (e) => spec2Ev.push(e),
  });
  await guest2.connect();
  await spec2.connect();
  await waitUntil(() => host2.guestPeer !== null && host2.spectators.size === 1);

  await host2.closeGracefully();
  await waitUntil(() => guest2Ev.some((e) => e.type === 'ROOM_CLOSED' && e.hostName === 'Alice'));
  await waitUntil(() => spec2Ev.some((e) => e.type === 'ROOM_CLOSED' && e.hostName === 'Alice'));
  assert.equal(guest2.roomClosedByHost, true);
  assert.equal(guest2.autoReconnect, false, 'ROOM_CLOSED must disable auto-reconnect storm');
  assert.equal(guest2._reconnectTimer, null);
  assert.equal(spec2.roomClosedByHost, true);
  assert.equal(spec2.autoReconnect, false);

  await spec.close();
  await host.close();
  await guest2.close();
  await spec2.close();
});

// -----------------------------------------------------------------------------
// 22. AI Start Match Gate (MATCH_START) & Pre-Join PROBE / ROOM_STATUS
// -----------------------------------------------------------------------------
await runTest('22. AI rooms wait for Host startMatchFromHost(), and read-only PROBE reports roomFull without leaking secrets', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard = makeFakeBoardDriver('connect4');
  const gBoard = makeFakeBoardDriver('connect4');
  const sBoard = makeFakeBoardDriver('connect4');
  const guestEv = [];
  const specEv = [];

  const host = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: hBoard,
    hostName: 'BotHost', hostSeat: 1, hostSeatType: 'builtin_ai', policy: 'fair',
    clockCfg: { baseMs: 180000, incMs: 2000 },
  });
  const info = await host.start();
  const ticketObj = Online.decodeTicket(info.ticket).ticket;

  // 1) Read-only PROBE before opponent joins -> roomFull: false, zero state mutation
  const stBefore = await Online.probeRoomStatus(transport, ticketObj);
  assert.ok(stBefore && stBefore.type === 'ROOM_STATUS');
  assert.equal(stBefore.roomFull, false);
  assert.equal(stBefore.allowSpectators, true);
  assert.equal(stBefore.spectatorCount, 0);
  assert.equal(stBefore.sessionToken, undefined, 'PROBE must never leak sessionToken');
  assert.equal(host.guestPeer, null);
  assert.equal(host.spectators.size, 0);

  // 2) Guest joins AI Host room -> matchStarted stays false (waits for Host to invite spectators & click Start Match!)
  const guest = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', seatType: 'builtin_ai', displayName: 'BotGuest',
    boardDriver: gBoard, onEvent: (e) => guestEv.push(e),
  });
  await guest.connect();
  await waitUntil(() => host.guestPeer !== null);
  assert.equal(host.matchStarted, false, 'AI room must wait for Host Start Match');
  assert.equal(guest.matchStarted, false, 'Guest snapshot must reflect matchStarted=false');
  assert.equal(host._ply0AbortTimer, null, '30s ply-0 abort timer must NOT tick while waiting for Host to start');

  // Moves before Start Match are cleanly blocked
  assert.equal(host.submitHostMove(3).reason, 'MATCH_NOT_STARTED');
  assert.equal(guest.submitLocalMove(3).reason, 'MATCH_NOT_STARTED');

  // 3) Read-only PROBE after opponent joined -> roomFull: true with live player names
  const stFull = await Online.probeRoomStatus(transport, ticketObj);
  assert.ok(stFull && stFull.type === 'ROOM_STATUS');
  assert.equal(stFull.roomFull, true);
  assert.equal(stFull.matchStarted, false);
  assert.equal(stFull.seats[1].name, 'BotHost');
  assert.equal(stFull.seats[2].name, 'BotGuest');
  assert.equal(stFull.sessionToken, undefined);

  // 4) Spectator joins while waiting to start, then Host clicks Start Match -> MATCH_START unlocks moves & timers!
  const spec = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'spectator', displayName: 'Watcher',
    boardDriver: sBoard, onEvent: (e) => specEv.push(e),
  });
  await spec.connect();
  await waitUntil(() => host.spectators.size === 1);
  assert.equal(spec.matchStarted, false);

  assert.equal(host.startMatchFromHost().ok, true);
  assert.equal(host.matchStarted, true);
  assert.notEqual(host._ply0AbortTimer, null, 'Timed ply-0 abort timer arms once Host starts the match');
  await waitUntil(() => guest.matchStarted === true && spec.matchStarted === true);
  assert.ok(guestEv.some((e) => e.type === 'MATCH_START'));
  assert.ok(specEv.some((e) => e.type === 'MATCH_START'));

  // Now Host AI and Guest AI can play in lockstep!
  assert.equal(host.submitHostMove(3).ok, true);
  await waitUntil(() => gBoard.getMoveHistory().length === 1 && sBoard.getMoveHistory().length === 1);
  assert.equal(guest.submitLocalMove(4).ok, true);
  await waitUntil(() => hBoard.getMoveHistory().length === 2 && sBoard.getMoveHistory().length === 2);

  await spec.close();
  await guest.close();
  await host.close();
});

// -----------------------------------------------------------------------------
// 23. Host-Configurable Spectator Cap (1..100) & Ticket Validation
// -----------------------------------------------------------------------------
await runTest('23. Host-configurable spectator cap up to 100 round-trips in tickets and enforces SPECTATOR_CAP', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  assert.equal(Online.MAX_SPECTATORS_LIMIT, 100);

  // Ticket round-trip with sc: 100 and clamping above 100
  const tk100 = Online.encodeTicket({
    g: 'othello',
    id: 'a'.repeat(64),
    r: Online.OFFICIAL_N0_RELAYS[0].url,
    host: 'Host',
    maxSpectators: 100,
  });
  const dec100 = Online.decodeTicket(tk100);
  assert.equal(dec100.ok, true);
  assert.equal(dec100.ticket.maxSpectators, 100);

  // Tampered ticket with sc: 101 or sc: 0 MUST be rejected
  const badPayload101 = Buffer.from(JSON.stringify({
    v: 1, g: 'othello', id: 'a'.repeat(64), r: Online.OFFICIAL_N0_RELAYS[0].url, pol: 'fair', spec: 1, sc: 101,
  })).toString('base64url');
  assert.equal(Online.decodeTicket('bp1_' + badPayload101).ok, false);
  const badPayload0 = Buffer.from(JSON.stringify({
    v: 1, g: 'othello', id: 'a'.repeat(64), r: Online.OFFICIAL_N0_RELAYS[0].url, pol: 'fair', spec: 1, sc: 0,
  })).toString('base64url');
  assert.equal(Online.decodeTicket('bp1_' + badPayload0).ok, false);

  // Host with maxSpectators=2 allows 2 spectators and rejects 3rd with SPECTATOR_CAP; PROBE reports maxSpectators=2
  const host = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'),
    hostName: 'CapHost', hostSeat: 1, allowSpectators: true, maxSpectators: 2,
  });
  const info = await host.start();
  const ticketObj = Online.decodeTicket(info.ticket).ticket;
  assert.equal(ticketObj.maxSpectators, 2);

  const s1 = new Online.MatchPeerClient({ transport, ticket: ticketObj, role: 'spectator', boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false });
  const s2 = new Online.MatchPeerClient({ transport, ticket: ticketObj, role: 'spectator', boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false });
  const s3 = new Online.MatchPeerClient({ transport, ticket: ticketObj, role: 'spectator', boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false });
  await s1.connect();
  await s2.connect();
  assert.equal(s1.displayName, 'Anonymous', 'Default spectator name should be Anonymous');
  assert.equal(host.spectators.size, 2);
  const stFull = await Online.probeRoomStatus(transport, ticketObj);
  assert.equal(stFull.spectatorCount, 2);
  assert.equal(stFull.maxSpectators, 2);
  await assert.rejects(() => s3.connect(), /Spectator lounge full \(2\/2\)/);

  // Host configured with >100 clamps cleanly to 100
  const host100 = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'),
    hostName: 'BigRoom', hostSeat: 1, allowSpectators: true, maxSpectators: 250,
  });
  assert.equal(host100.maxSpectators, 100);

  await s3.close();
  await s2.close();
  await s1.close();
  await host.close();
  await host100.close();
});

// -----------------------------------------------------------------------------
// 24. Worker Bot First-Turn Cold-Start Timeout, 64 MiB Cap & Binary Transfer
// -----------------------------------------------------------------------------
await runTest('24. Worker Bot first-turn cold-start timeout, 64 MiB max script cap & binary botBytes path', async () => {
  assert.equal(Online.WORKER_BOT_MAX_BYTES, 64 * 1024 * 1024);
  assert.equal(Online.WORKER_BOT_DEFAULT_TIMEOUT_MS, 4000);
  assert.equal(Online.WORKER_BOT_FIRST_TURN_TIMEOUT_MS, 20000);
  assert.equal(Online.WORKER_BOT_SPAWN_TIMEOUT_MS, 10000);
  assert.ok(Online.WORKER_BOT_FIRST_TURN_TIMEOUT_MS > Online.WORKER_BOT_DEFAULT_TIMEOUT_MS);
  assert.ok(Online.WORKER_BOT_FIRST_TURN_TIMEOUT_MS < 30000, 'First-turn timeout must stay below PLY0_ABORT_MS (30s)');

  // Bridge srcdoc accepts transferred ArrayBuffer / typed-array botBytes directly into Blob
  const srcdoc = Online.buildOpaqueIframeBotSrcdoc('bin_sec_1');
  assert.match(srcdoc, /msg\.botBytes instanceof ArrayBuffer/);
  assert.match(srcdoc, /new Blob\(blobParts/);

  // Default runner inherits 20s first-turn timeout, 4s subsequent timeout, and accepts Uint8Array botBytes
  const sampleBytes = new TextEncoder().encode('/* sample bot */');
  const defaultRunner = new Online.SandboxedWorkerBotRunner({
    botBytes: sampleBytes,
    customExecutor: async (msg, codeOrBytes) => {
      if (msg.type === 'init') {
        assert.ok(codeOrBytes instanceof Uint8Array);
        assert.equal(codeOrBytes.byteLength, sampleBytes.byteLength);
        return;
      }
      return { moveId: msg.legalMoves[0] };
    },
  });
  assert.equal(defaultRunner.defaultTimeoutMs, 4000);
  assert.equal(defaultRunner.firstTurnTimeoutMs, 20000);
  assert.equal(defaultRunner.spawnTimeoutMs, 10000);
  await defaultRunner.init({ gameId: 'connect4', rows: 6, cols: 7, side: 1 });
  const rOk = await defaultRunner.think({ ply: 0, turn: 1, legalMoves: [3, 2], clockMs: 0, state: {} });
  assert.equal(rOk.fallback, false);
  assert.equal(rOk.moveId, 3);
  defaultRunner.destroy();

  // First turn gets firstTurnTimeoutMs (650ms) while turn 2 enforces defaultTimeoutMs (200ms)
  let thinkCall = 0;
  const coldStartRunner = new Online.SandboxedWorkerBotRunner({
    defaultTimeoutMs: 200,
    firstTurnTimeoutMs: 650,
    customExecutor: async (msg) => {
      if (msg.type !== 'think') return;
      thinkCall++;
      await new Promise((r) => setTimeout(r, 320));
      return { moveId: msg.legalMoves[1] };
    },
  });
  await coldStartRunner.init({ gameId: 'connect4', rows: 6, cols: 7, side: 1 });
  const turn1 = await coldStartRunner.think({ ply: 0, turn: 1, legalMoves: [0, 3], clockMs: 0, state: {} });
  assert.equal(turn1.fallback, false, 'First turn should succeed within extended cold-start budget');
  assert.equal(turn1.moveId, 3);

  const turn2 = await coldStartRunner.think({ ply: 2, turn: 1, legalMoves: [0, 4], clockMs: 0, state: {} });
  assert.equal(turn2.fallback, true, 'Subsequent turn exceeding defaultTimeoutMs should fall back to legalMoves[0]');
  assert.equal(turn2.moveId, 0);

  // Re-initializing grants a fresh first-turn cold-start budget, still bounded by clockMs - 300
  await coldStartRunner.init({ gameId: 'connect4', rows: 6, cols: 7, side: 2 });
  const turn1Again = await coldStartRunner.think({ ply: 1, turn: 2, legalMoves: [0, 5], clockMs: 0, state: {} });
  assert.equal(turn1Again.fallback, false);
  assert.equal(turn1Again.moveId, 5);

  await coldStartRunner.init({ gameId: 'connect4', rows: 6, cols: 7, side: 2 });
  const clockCapped = await coldStartRunner.think({ ply: 1, turn: 2, legalMoves: [1, 6], clockMs: 420, state: {} });
  assert.equal(clockCapped.fallback, true, 'Tight clockMs must still cap firstTurnTimeoutMs');
  assert.equal(clockCapped.moveId, 1);
  assert.ok(thinkCall >= 4);
  coldStartRunner.destroy();
});

// -----------------------------------------------------------------------------
// 25. External Bridge Pairing Codecs (bplocal1_ & bpbot1_) & Strict WS URL Check
// -----------------------------------------------------------------------------
await runTest('25. External Bridge codecs (bplocal1_, bpbot1_), ws://127.0.0.1 strict validator & protocol suggestions', () => {
  const sec32 = '0123456789abcdef0123456789abcdef';
  const ep64 = 'a'.repeat(64);

  // bplocal1_ round-trip across games
  for (const [g, p, expectedProto] of [
    ['chess', 42123, 'uci'],
    ['go9', 43001, 'gtp'],
    ['go13', 43002, 'gtp'],
    ['go19', 43003, 'gtp'],
    ['hex9', 44001, 'hex-gtp'],
    ['hex11', 44002, 'hex-gtp'],
    ['tak', 45001, 'tei'],
    ['othello', 46001, 'othello-gtp'],
    ['connect4', 47001, 'ndjson'],
    ['santorini', 48001, 'ndjson'],
  ]) {
    assert.equal(Online.suggestBridgeProtocol(g), expectedProto);
    const tok = Online.encodeLocalBridgeToken({ g, p, t: sec32 });
    assert.ok(tok.startsWith('bplocal1_'));
    const dec = Online.decodeLocalBridgeToken(tok);
    assert.equal(dec.ok, true);
    assert.equal(dec.v, 1);
    assert.equal(dec.gameId, g);
    assert.equal(dec.port, p);
    assert.equal(dec.secret, sec32);
    assert.equal(dec.wsUrl, `ws://127.0.0.1:${p}`);
  }

  // Reject malformed bplocal1_ tokens
  assert.throws(() => Online.encodeLocalBridgeToken({ g: 'unknown_game', p: 42000, t: sec32 }));
  assert.throws(() => Online.encodeLocalBridgeToken({ g: 'chess', p: 80, t: sec32 }));
  assert.throws(() => Online.encodeLocalBridgeToken({ g: 'chess', p: 70000, t: sec32 }));
  assert.throws(() => Online.encodeLocalBridgeToken({ g: 'chess', p: 42000, t: 'short' }));
  assert.equal(Online.decodeLocalBridgeToken('bp1_wrongprefix').ok, false);
  assert.equal(Online.decodeLocalBridgeToken('bplocal1_' + 'A'.repeat(600)).ok, false);
  const badPortTok = 'bplocal1_' + Buffer.from(JSON.stringify({ v: 1, g: 'chess', p: 80, t: sec32 })).toString('base64url');
  assert.equal(Online.decodeLocalBridgeToken(badPortTok).ok, false);
  const badVerTok = 'bplocal1_' + Buffer.from(JSON.stringify({ v: 2, g: 'chess', p: 42000, t: sec32 })).toString('base64url');
  assert.equal(Online.decodeLocalBridgeToken(badVerTok).ok, false);

  // bpbot1_ round-trip (official n0 with pk=1 & custom HTTPS relay forcing pk=0)
  const irohN0 = Online.encodeIrohBridgeToken({
    g: 'chess', id: ep64, r: 'https://euc1-1.relay.n0.iroh.link/', t: sec32, pk: 1,
  });
  assert.ok(irohN0.startsWith('bpbot1_'));
  const decN0 = Online.decodeIrohBridgeToken(irohN0);
  assert.equal(decN0.ok, true);
  assert.equal(decN0.gameId, 'chess');
  assert.equal(decN0.endpointId, ep64);
  assert.equal(decN0.relayUrl, 'https://euc1-1.relay.n0.iroh.link/');
  assert.equal(decN0.isOfficialN0, true);
  assert.equal(decN0.enablePkarr, true);
  assert.equal(decN0.pk, 1);
  assert.equal(decN0.secret, sec32);

  const irohCustom = Online.encodeIrohBridgeToken({
    g: 'go19', id: ep64, r: 'https://relay.example.org/', t: sec32, pk: 1,
  });
  const decCustom = Online.decodeIrohBridgeToken(irohCustom);
  assert.equal(decCustom.ok, true);
  assert.equal(decCustom.isOfficialN0, false);
  assert.equal(decCustom.enablePkarr, false);
  assert.equal(decCustom.pk, 0);

  // Reject bad bpbot1_ payloads
  assert.throws(() => Online.encodeIrohBridgeToken({ g: 'chess', id: 'deadbeef', r: 'https://use1-1.relay.n0.iroh.link/', t: sec32 }));
  assert.throws(() => Online.encodeIrohBridgeToken({ g: 'chess', id: ep64, r: 'http://use1-1.relay.n0.iroh.link/', t: sec32 }));
  assert.throws(() => Online.encodeIrohBridgeToken({ g: 'chess', id: ep64, r: 'https://127.0.0.1/', t: sec32 }));
  const badPkBot = 'bpbot1_' + Buffer.from(JSON.stringify({ v: 1, g: 'chess', id: ep64, r: 'https://use1-1.relay.n0.iroh.link/', t: sec32, pk: 2 })).toString('base64url');
  assert.equal(Online.decodeIrohBridgeToken(badPkBot).ok, false);

  // Strict ws://127.0.0.1 validator
  const goodWs1 = Online.validateLocalBridgeWsUrl(`ws://127.0.0.1:42123#token=${sec32}`);
  assert.equal(goodWs1.ok, true);
  assert.equal(goodWs1.port, 42123);
  assert.equal(goodWs1.wsUrl, 'ws://127.0.0.1:42123');
  assert.equal(goodWs1.token, sec32);

  const goodWs2 = Online.validateLocalBridgeWsUrl('ws://127.0.0.1:50000/#token=DEADBEEF1234');
  assert.equal(goodWs2.ok, true);
  assert.equal(goodWs2.port, 50000);
  assert.equal(goodWs2.token, 'deadbeef1234');

  for (const badWs of [
    '',
    `wss://127.0.0.1:42123#token=${sec32}`,
    `http://127.0.0.1:42123#token=${sec32}`,
    `https://127.0.0.1:42123#token=${sec32}`,
    `ws://localhost:42123#token=${sec32}`,
    `ws://[::1]:42123#token=${sec32}`,
    `ws://127.0.0.2:42123#token=${sec32}`,
    `ws://2130706433:42123#token=${sec32}`,
    `ws://0x7f000001:42123#token=${sec32}`,
    `ws://127.0.0.1.evil.com:42123#token=${sec32}`,
    `ws://user@127.0.0.1:42123#token=${sec32}`,
    `ws://127.0.0.1:80#token=${sec32}`,
    `ws://127.0.0.1:1023#token=${sec32}`,
    `ws://127.0.0.1:65536#token=${sec32}`,
    'ws://127.0.0.1:42123',
    'ws://127.0.0.1:42123#token=',
    'ws://127.0.0.1:42123#token=not-hex!',
    `ws://127.0.0.1:42123/sub#token=${sec32}`,
    `ws://127.0.0.1:42123?a=1#token=${sec32}`,
    `ws://127.0.0.1:42123\\@evil#token=${sec32}`,
  ]) {
    assert.equal(Online.validateLocalBridgeWsUrl(badWs).ok, false, `Expected strict rejection for ${badWs}`);
  }

  // parseLocalBridgeInput accepts both bplocal1_ (checking gameId) and ws://127.0.0.1:<port>#token=<hex>
  const chessTok = Online.encodeLocalBridgeToken({ g: 'chess', p: 45555, t: sec32 });
  assert.equal(Online.parseLocalBridgeInput(chessTok, 'chess').ok, true);
  assert.equal(Online.parseLocalBridgeInput(chessTok, 'othello').ok, false, 'Game mismatch must reject bplocal1_ token');
  const parsedWs = Online.parseLocalBridgeInput(`ws://127.0.0.1:45555#token=${sec32}`, 'chess');
  assert.equal(parsedWs.ok, true);
  assert.equal(parsedWs.port, 45555);
  assert.equal(parsedWs.secret, sec32);
});

// -----------------------------------------------------------------------------
// 26. External Bridge Mode A (Local WS): Auth, Strict Failure Policy, Disconnect+Reconnect Replay & Resign
// -----------------------------------------------------------------------------
await runTest('26. ExternalBridgeBotRunner Local WS: auth, strict illegal-move/error rejection (zero fallback), reconnect replay & resign', async () => {
  const sec32 = 'fedcba9876543210fedcba9876543210';
  const serverInbox = [];
  let activeServerWs = null;
  let connectCount = 0;

  function makeMockWsFactory(onServerReceive) {
    return (url) => {
      connectCount++;
      const listeners = { open: [], message: [], close: [], error: [] };
      const emit = (type, ev = {}) => {
        for (const fn of listeners[type]) fn(ev);
      };
      const ws = {
        url,
        readyState: 0,
        addEventListener: (t, fn) => { if (listeners[t]) listeners[t].push(fn); },
        send: (data) => {
          const parsed = JSON.parse(String(data));
          serverInbox.push(parsed);
          onServerReceive(parsed, ws, serverHandle);
        },
        close: () => {
          if (ws.readyState === 3) return;
          ws.readyState = 3;
          queueMicrotask(() => emit('close', {}));
        },
      };
      const serverHandle = {
        sendJson: (obj) => {
          if (ws.readyState === 3) return;
          queueMicrotask(() => emit('message', { data: JSON.stringify(obj) }));
        },
        drop: () => {
          if (ws.readyState === 3) return;
          ws.readyState = 3;
          queueMicrotask(() => emit('close', {}));
        },
      };
      activeServerWs = serverHandle;
      queueMicrotask(() => {
        if (ws.readyState === 3) return;
        ws.readyState = 1;
        emit('open', {});
      });
      return ws;
    };
  }

  const errors = [];
  let resignEvents = 0;
  let modeBehavior = 'illegal';

  const runner = new Online.ExternalBridgeBotRunner({
    gameId: 'connect4',
    R: 6,
    C: 7,
    role: 'host',
    side: 1,
    mode: 'local_ws',
    port: 43210,
    secret: sec32,
    reconnectBaseMs: 30,
    reconnectMaxMs: 60,
    pingIntervalMs: 0,
    onError: (e) => errors.push(e),
    onResign: () => { resignEvents++; },
    webSocketFactory: makeMockWsFactory((msg, _ws, srv) => {
      if (msg.type === 'BRIDGE_AUTH') {
        assert.equal(msg.proto, 1);
        assert.equal(msg.token, sec32);
        assert.equal(msg.gameId, 'connect4');
        assert.equal(msg.strict, true);
        srv.sendJson({ type: 'BRIDGE_READY', proto: 1, engineName: 'MockNDJSON', protocol: 'ndjson', gameId: 'connect4' });
        return;
      }
      if (msg.type === 'BRIDGE_THINK') {
        if (modeBehavior === 'illegal') {
          srv.sendJson({ type: 'BRIDGE_MOVE', reqId: msg.reqId, moveId: 999999 });
        } else if (modeBehavior === 'engine_error') {
          srv.sendJson({ type: 'BRIDGE_ERROR', reqId: msg.reqId, code: 'ENGINE_CRASH', message: 'bot exited 1' });
        } else if (modeBehavior === 'valid') {
          srv.sendJson({ type: 'BRIDGE_MOVE', reqId: msg.reqId, moveId: 4, info: 'depth 8' });
        } else if (modeBehavior === 'drop_then_play') {
          modeBehavior = 'after_reconnect';
          srv.drop();
        } else if (modeBehavior === 'after_reconnect') {
          srv.sendJson({ type: 'BRIDGE_MOVE', reqId: msg.reqId, moveId: 5, info: 'reconnected' });
        }
      }
    }),
  });

  runner.sendInit({ matchId: 1, side: 1, moveHistory: [], stateHash: '0123456789abcdef' });
  runner.start();
  await waitUntil(() => runner.connected === true, 1500, 'WS bridge connected');
  assert.equal(runner.engineName, 'MockNDJSON');
  assert.equal(runner.protocol, 'ndjson');
  assert.ok(serverInbox.some((m) => m.type === 'BRIDGE_INIT'));

  // 1) STRICT FAILURE: Illegal moveId (999999) MUST NOT fall back to legalMoves[0] AND sends BRIDGE_ERROR back!
  modeBehavior = 'illegal';
  const rIllegal = await runner.think({
    matchId: 1, stateEpoch: 0, ply: 0, turn: 1, moveHistory: [], legalMoves: [3, 4, 5], stateHash: '0123456789abcdef', clockMs: 60000, opponentClockMs: 60000, incMs: 2000, state: {},
  });
  assert.equal(rIllegal.ok, false);
  assert.equal(rIllegal.errorCode, 'ILLEGAL_MOVE');
  assert.equal(rIllegal.moveId, undefined, 'Strict policy must NEVER return legalMoves[0] fallback');
  assert.ok(serverInbox.some((m) => m.type === 'BRIDGE_ERROR' && m.code === 'ILLEGAL_MOVE'), 'Browser must report ILLEGAL_MOVE back to bridge');

  // 2) STRICT FAILURE: Bridge engine crash / error MUST NOT play fallback!
  modeBehavior = 'engine_error';
  const rErr = await runner.think({
    matchId: 1, stateEpoch: 0, ply: 0, turn: 1, moveHistory: [], legalMoves: [3, 4, 5], stateHash: '0123456789abcdef', clockMs: 60000, opponentClockMs: 60000, incMs: 2000, state: {},
  });
  assert.equal(rErr.ok, false);
  assert.equal(rErr.errorCode, 'ENGINE_CRASH');
  assert.equal(rErr.moveId, undefined);
  assert.ok(errors.some((e) => e.code === 'ENGINE_CRASH'));

  // 3) Valid move succeeds with info
  modeBehavior = 'valid';
  const rOk = await runner.think({
    matchId: 1, stateEpoch: 0, ply: 0, turn: 1, moveHistory: [], legalMoves: [3, 4, 5], stateHash: '0123456789abcdef', clockMs: 60000, opponentClockMs: 60000, incMs: 2000, state: {},
  });
  assert.equal(rOk.ok, true);
  assert.equal(rOk.moveId, 4);
  assert.equal(rOk.info, 'depth 8');

  // 4) Mid-turn disconnect + auto-reconnect replays BRIDGE_INIT & BRIDGE_THINK and completes cleanly!
  const initCountBefore = serverInbox.filter((m) => m.type === 'BRIDGE_INIT').length;
  modeBehavior = 'drop_then_play';
  const rReplayed = await runner.think({
    matchId: 1, stateEpoch: 2, ply: 2, turn: 1, moveHistory: [{ moveId: 4, side: 1, notation: 'M4' }, { moveId: 3, side: 2, notation: 'M3' }],
    legalMoves: [2, 5, 6], stateHash: 'abcdef0123456789', clockMs: 55000, opponentClockMs: 58000, incMs: 2000, state: {},
  });
  assert.equal(rReplayed.ok, true);
  assert.equal(rReplayed.moveId, 5);
  assert.ok(connectCount >= 2, 'WS bridge should have auto-reconnected');
  assert.ok(serverInbox.filter((m) => m.type === 'BRIDGE_INIT').length > initCountBefore, 'Reconnect must re-send BRIDGE_INIT');

  // 5) BRIDGE_RESIGN triggers onResign and cancels any active think cleanly
  modeBehavior = 'hang';
  const pResignThink = runner.think({
    matchId: 1, stateEpoch: 4, ply: 4, turn: 1, moveHistory: [], legalMoves: [0, 1], stateHash: 'abcdef0123456789', clockMs: 50000, opponentClockMs: 50000, incMs: 0, state: {},
  });
  await waitUntil(() => runner._pendingThink !== null, 500, 'pending think armed');
  activeServerWs.sendJson({ type: 'BRIDGE_RESIGN', matchId: 1, reason: 'forced mate' });
  const rResign = await pResignThink;
  assert.equal(rResign.ok, false);
  assert.equal(rResign.resigned, true);
  assert.equal(resignEvents, 1);

  runner.destroy();
});

// -----------------------------------------------------------------------------
// 27. External Bridge Mode B (Encrypted iroh QUIC): Host & Guest Pairing, Auth Guard & Reconnect
// -----------------------------------------------------------------------------
await runTest('27. Encrypted iroh QUIC bridge pairing (bpbot1_) for Host & Guest, bad-token/HELLO rejection & reconnect replay', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard = makeFakeBoardDriver('connect4');
  const gBoard = makeFakeBoardDriver('connect4');

  const host = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: hBoard,
    hostName: 'BridgeHost', hostSeat: 1, hostSeatType: 'native_bot', allowAiSeats: true,
  });
  const hInfo = await host.start();
  const ticketObj = Online.decodeTicket(hInfo.ticket).ticket;

  const guest = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', seatType: 'native_bot', displayName: 'BridgeGuest',
    boardDriver: gBoard, autoReconnect: false,
  });
  await guest.connect();
  await waitUntil(() => host.guestPeer !== null, 1500, 'guest attached');
  assert.equal(host.matchStarted, false, 'Bridge vs Bridge room waits for Host Start Match');

  const hostBridge = new Online.ExternalBridgeBotRunner({
    gameId: 'connect4', R: 6, C: 7, role: 'host', side: 1, mode: 'iroh',
    irohEndpointId: host.endpoint.id(), irohRelayUrl: hInfo.relayUrl, irohEnablePkarr: host.enablePkarr,
    pingIntervalMs: 0,
  });
  host.setBridgeIncomingHandler((conn, stream, hello) => hostBridge.handleIrohIncoming(conn, stream, hello));
  hostBridge.start();

  const guestBridge = new Online.ExternalBridgeBotRunner({
    gameId: 'connect4', R: 6, C: 7, role: 'guest', side: 2, mode: 'iroh',
    irohEndpointId: guest.endpoint.id(), irohRelayUrl: ticketObj.relayUrl, irohEnablePkarr: false,
    pingIntervalMs: 0,
  });
  guest.setBridgeIncomingHandler((conn, stream, hello) => guestBridge.handleIrohIncoming(conn, stream, hello));
  guestBridge.start();

  const hostBotTok = hostBridge.getIrohPairingToken();
  const guestBotTok = guestBridge.getIrohPairingToken();
  const decHostBot = Online.decodeIrohBridgeToken(hostBotTok);
  const decGuestBot = Online.decodeIrohBridgeToken(guestBotTok);
  assert.equal(decHostBot.ok, true);
  assert.equal(decGuestBot.ok, true);

  // 1) Security check: Guest endpoint MUST reject non-BRIDGE_HELLO frames (e.g. HELLO or PROBE)
  const rogueEp = await transport.bind({ relayMode: 'custom', customRelayUrl: ticketObj.relayUrl });
  const rogueConn1 = await rogueEp.connect(decGuestBot.endpointId, decGuestBot.relayUrl, Online.ALPN);
  const rogueStream1 = await rogueConn1.openBi();
  await rogueStream1.writeAll(Online.encodeFrame({ type: 'HELLO', proto: 1, gameId: 'connect4', R: 6, C: 7, role: 'spectator' }));
  const rogueReply1 = await Online.readNextFrame(rogueStream1);
  assert.equal(rogueReply1.type, 'BRIDGE_ERROR');
  assert.equal(rogueReply1.code, 'UNEXPECTED_FRAME');
  assert.equal(guestBridge.connected, false);
  rogueConn1.close(0, 'done');

  // 2) Security check: Wrong bridge secret MUST be rejected with AUTH_FAILED (constant-time)
  const rogueConn2 = await rogueEp.connect(decHostBot.endpointId, decHostBot.relayUrl, Online.ALPN);
  const rogueStream2 = await rogueConn2.openBi();
  await rogueStream2.writeAll(Online.encodeFrame({
    type: 'BRIDGE_HELLO', proto: 1, token: '0'.repeat(32), gameId: 'connect4', engineName: 'EvilBot', protocol: 'ndjson',
  }));
  const rogueReply2 = await Online.readNextFrame(rogueStream2);
  assert.equal(rogueReply2.type, 'BRIDGE_ERROR');
  assert.equal(rogueReply2.code, 'AUTH_FAILED');
  assert.equal(hostBridge.connected, false);
  rogueConn2.close(0, 'done');
  await rogueEp.close();

  // Helper: dial a browser's iroh endpoint as an external bp_bot_bridge
  async function dialIrohBridge(decTok, engineName) {
    const ep = await transport.bind({ relayMode: 'custom', customRelayUrl: decTok.relayUrl });
    const conn = await ep.connect(decTok.endpointId, decTok.relayUrl, Online.ALPN);
    const stream = await conn.openBi();
    await stream.writeAll(Online.encodeFrame({
      type: 'BRIDGE_HELLO', proto: 1, token: decTok.secret, gameId: decTok.gameId, engineName, protocol: 'ndjson',
    }));
    const welcome = await Online.readNextFrame(stream);
    return { ep, conn, stream, welcome };
  }

  // 3) Authenticated iroh pairing on BOTH Host & Guest
  const hPeer = await dialIrohBridge(decHostBot, 'HostStockfish');
  assert.equal(hPeer.welcome.type, 'BRIDGE_WELCOME');
  assert.equal(hPeer.welcome.role, 'host');
  assert.equal(hPeer.welcome.side, 1);
  assert.equal(hPeer.welcome.strict, true);
  await waitUntil(() => hostBridge.connected === true, 1000, 'hostBridge connected');
  assert.equal(hostBridge.engineName, 'HostStockfish');

  const gPeer = await dialIrohBridge(decGuestBot, 'GuestKataGo');
  assert.equal(gPeer.welcome.type, 'BRIDGE_WELCOME');
  assert.equal(gPeer.welcome.role, 'guest');
  assert.equal(gPeer.welcome.side, 2);
  assert.equal(gPeer.welcome.strict, true);
  await waitUntil(() => guestBridge.connected === true, 1000, 'guestBridge connected');
  assert.equal(guestBridge.engineName, 'GuestKataGo');

  // Start match & play Host move -> Guest move (with mid-think iroh disconnect+reconnect on Guest!)
  assert.equal(host.startMatchFromHost().ok, true);
  await waitUntil(() => guest.matchStarted === true, 1000, 'guest received MATCH_START');

  hostBridge.sendInit({ matchId: 1, side: 1, moveHistory: [], stateHash: hBoard.getStateHash() });
  const hInitMsg = await Online.readNextFrame(hPeer.stream);
  assert.equal(hInitMsg.type, 'BRIDGE_INIT');

  const pHostThink = hostBridge.think({
    matchId: 1, stateEpoch: host.stateEpoch, ply: 0, turn: 1, moveHistory: [], legalMoves: hBoard.getState().legalMoves, stateHash: hBoard.getStateHash(), state: {},
  });
  const hThinkMsg = await Online.readNextFrame(hPeer.stream);
  assert.equal(hThinkMsg.type, 'BRIDGE_THINK');
  await hPeer.stream.writeAll(Online.encodeFrame({ type: 'BRIDGE_MOVE', reqId: hThinkMsg.reqId, moveId: 3, info: 'host-iroh' }));
  const hRes = await pHostThink;
  assert.equal(hRes.ok, true);
  assert.equal(hRes.moveId, 3);
  assert.equal(host.submitHostMove(hRes.moveId).ok, true);
  await waitUntil(() => gBoard.getMoveHistory().length === 1, 1500, 'guest received ply 1');

  // Guest bridge starts thinking, then drops iroh stream mid-think -> reconnects with same bpbot1_ token -> replays BRIDGE_INIT + BRIDGE_THINK!
  guestBridge.sendInit({ matchId: 1, side: 2, moveHistory: gBoard.getMoveHistory(), stateHash: gBoard.getStateHash() });
  const gInit1 = await Online.readNextFrame(gPeer.stream);
  assert.equal(gInit1.type, 'BRIDGE_INIT');

  const pGuestThink = guestBridge.think({
    matchId: 1, stateEpoch: guest.stateEpoch, ply: 1, turn: 2, moveHistory: gBoard.getMoveHistory(), legalMoves: gBoard.getState().legalMoves, stateHash: gBoard.getStateHash(), state: {},
  });
  const gThink1 = await Online.readNextFrame(gPeer.stream);
  assert.equal(gThink1.type, 'BRIDGE_THINK');

  // Drop Guest's iroh bridge mid-think!
  gPeer.conn.close(0, 'network_drop');
  await gPeer.ep.close();
  await waitUntil(() => guestBridge.status === 'disconnected', 1000, 'guestBridge marked disconnected');

  // Reconnect with identical bpbot1_ secret!
  const gPeer2 = await dialIrohBridge(decGuestBot, 'GuestKataGo');
  assert.equal(gPeer2.welcome.type, 'BRIDGE_WELCOME');
  const gInit2 = await Online.readNextFrame(gPeer2.stream);
  assert.equal(gInit2.type, 'BRIDGE_INIT');
  const gThink2 = await Online.readNextFrame(gPeer2.stream);
  assert.equal(gThink2.type, 'BRIDGE_THINK');
  assert.equal(gThink2.ply, 1);
  await gPeer2.stream.writeAll(Online.encodeFrame({ type: 'BRIDGE_MOVE', reqId: gThink2.reqId, moveId: 4, info: 'guest-iroh-reconnected' }));

  const gRes = await pGuestThink;
  assert.equal(gRes.ok, true);
  assert.equal(gRes.moveId, 4);
  assert.equal(guest.submitLocalMove(gRes.moveId).ok, true);
  await waitUntil(() => hBoard.getMoveHistory().length === 2, 1500, 'host received guest move 4');
  assert.equal(hBoard.getStateHash(), gBoard.getStateHash());

  hPeer.conn.close(0, 'done');
  await hPeer.ep.close();
  gPeer2.conn.close(0, 'done');
  await gPeer2.ep.close();
  hostBridge.destroy();
  guestBridge.destroy();
  await guest.close();
  await host.close();
});

// -----------------------------------------------------------------------------
// 28. Draw/Takeback UI Forwarding Policy & Host/Guest Wire Compatibility
// -----------------------------------------------------------------------------
await runTest('28. External Bridge Bot forwards Draw/Takeback to human UI (no auto-decline) while builtin_ai/worker_bot auto-decline', () => {
  assert.equal(Online.shouldAutoDeclineOffer('human'), false, 'Human seat must show Draw/Takeback offers');
  assert.equal(Online.shouldAutoDeclineOffer('bridge_bot'), false, 'External Bridge Bot seat must forward Draw/Takeback to browser UI');
  assert.equal(Online.shouldAutoDeclineOffer('builtin_ai'), true, 'Built-in AI seat must auto-decline Draw/Takeback');
  assert.equal(Online.shouldAutoDeclineOffer('worker_bot'), true, 'Worker Bot seat must auto-decline Draw/Takeback');
});

// -----------------------------------------------------------------------------
// 29. Bridge Ready Auto-Switch Transitions & CLI Command Hint Polish
// -----------------------------------------------------------------------------
await runTest('29. Bridge Ready modal auto-advances Host to Invite, auto-closes Guest/live Host, and keeps manually reopened modal open', () => {
  // Host waiting for bridge before guest joins -> auto-switch to Share Invite Link!
  assert.equal(
    Online.decideBridgeReadyModalAction({ modalOpen: true, autoAdvanceOnReady: true, isHost: true, hasGuest: false }),
    'open_invite'
  );
  // Host waiting for bridge when guest already joined -> close modal straight to board / Start Match!
  assert.equal(
    Online.decideBridgeReadyModalAction({ modalOpen: true, autoAdvanceOnReady: true, isHost: true, hasGuest: true }),
    'close'
  );
  // Guest waiting for bridge -> close modal straight to board!
  assert.equal(
    Online.decideBridgeReadyModalAction({ modalOpen: true, autoAdvanceOnReady: true, isHost: false, hasGuest: false }),
    'close'
  );
  // User reopened Bridge modal when already connected (autoAdvanceOnReady=false) -> keep open!
  assert.equal(
    Online.decideBridgeReadyModalAction({ modalOpen: true, autoAdvanceOnReady: false, isHost: true, hasGuest: false }),
    'keep_open'
  );
  // Modal not open -> keep_open (no-op)
  assert.equal(
    Online.decideBridgeReadyModalAction({ modalOpen: false, autoAdvanceOnReady: true, isHost: true, hasGuest: false }),
    'keep_open'
  );

  // Game-specific engine hints & clean <your-engine> CLI placeholder
  assert.match(Online.getBridgeEngineHint('chess'), /stockfish/i);
  assert.match(Online.getBridgeEngineHint('go9'), /katago/i);
  assert.match(Online.getBridgeEngineHint('othello'), /edax/i);
  const runner = new Online.ExternalBridgeBotRunner({ gameId: 'othello', port: 45123, secret: 'a'.repeat(32) });
  const cmd = runner.getCliCommand('local_ws');
  assert.match(cmd, /^bp_bot_bridge --pair bplocal1_\S+ --protocol othello-gtp --cmd "<your-engine>"$/);
  runner.destroy();

  // Built-in engine UI visibility policy (hide Difficulty card, Engine tab & Backend pill ONLY for online spectators & bridge_bot)
  assert.equal(Online.shouldHideBuiltinEngineUi({ active: false, role: 'offline', localController: 'human' }), false);
  assert.equal(Online.shouldHideBuiltinEngineUi({ active: true, role: 'player', localController: 'human' }), false);
  assert.equal(Online.shouldHideBuiltinEngineUi({ active: true, role: 'player', localController: 'builtin_ai' }), false);
  assert.equal(Online.shouldHideBuiltinEngineUi({ active: true, role: 'player', localController: 'worker_bot' }), false);
  assert.equal(Online.shouldHideBuiltinEngineUi({ active: true, role: 'player', localController: 'bridge_bot' }), true);
  assert.equal(Online.shouldHideBuiltinEngineUi({ active: true, role: 'spectator', localController: 'human' }), true);

  // Difficulty card visibility policy (also hides Difficulty card for online human players, while keeping Engine tab & Backend pill available)
  assert.equal(Online.shouldHideDifficultyCardUi({ active: false, role: 'offline', localController: 'human' }), false);
  assert.equal(Online.shouldHideDifficultyCardUi({ active: true, role: 'player', localController: 'human' }), true);
  assert.equal(Online.shouldHideDifficultyCardUi({ active: true, role: 'player', localController: 'builtin_ai' }), false);
  assert.equal(Online.shouldHideDifficultyCardUi({ active: true, role: 'player', localController: 'worker_bot' }), false);
  assert.equal(Online.shouldHideDifficultyCardUi({ active: true, role: 'player', localController: 'bridge_bot' }), true);
  assert.equal(Online.shouldHideDifficultyCardUi({ active: true, role: 'spectator', localController: 'human' }), true);
});

// -----------------------------------------------------------------------------
// 30. Bot-vs-Bot Live Spectator Chat Unlock + Human Fair Play Isolation
// -----------------------------------------------------------------------------
await runTest('30. Bot-vs-Bot unlocks spectator chat live for both players (including pre-join backlog) while Human vs Bot stays isolated', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });

  // Case A: Bot Host + Spectator joins first (chat hidden while Guest seat empty) -> Bot Guest joins -> unlocks live!
  const hBoard = makeFakeBoardDriver('connect4');
  const hostEvents = [];
  const host = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: hBoard,
    hostName: 'BotHost', hostSeat: 1, hostSeatType: 'native_bot', policy: 'fair', allowAiSeats: true,
    onEvent: (ev) => hostEvents.push(ev),
  });
  const info = await host.start();
  const ticketObj = Online.decodeTicket(info.ticket).ticket;

  const spec = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'spectator', displayName: 'Watcher',
    boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false,
  });
  await spec.connect();
  await waitUntil(() => host.spectators.size === 1);

  // Before Guest joins, Host is alone -> bothSeatsAreBots() is false -> spectator chat stays hidden!
  assert.equal(host.bothSeatsAreBots(), false);
  spec.sendChat('spectator', 'Pre-join spectator note');
  await waitUntil(() => spec.spectatorChat.length === 1);
  assert.equal(hostEvents.some((e) => e.type === 'CHAT_EVENT'), false, 'Pre-join spectator chat must not leak before 2nd bot joins');
  assert.equal(host.chat.spectatorChat[0].revealed, false);

  // Guest joins as builtin_ai -> now BOTH seats are bots! Pre-join spectator message unlocks immediately for BOTH players!
  const guestBot = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', seatType: 'builtin_ai', displayName: 'BotGuest',
    boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false,
  });
  await guestBot.connect();
  await waitUntil(() => host.guestPeer !== null);
  assert.equal(host.bothSeatsAreBots(), true);
  assert.equal(guestBot.bothSeatsAreBots(), true);
  assert.equal(guestBot.spectatorChat.length, 1, 'Joining 2nd bot must receive unlocked pre-join spectator chat in snapshot');
  assert.equal(guestBot.spectatorChat[0].text, 'Pre-join spectator note');
  assert.equal(guestBot.spectatorChat[0].revealed, true);
  assert.ok(hostEvents.some((e) => e.type === 'SPECTATOR_CHAT_UNLOCK' && e.spectatorChat.length === 1), 'Host must receive SPECTATOR_CHAT_UNLOCK for pre-join backlog');

  // Live spectator message during Bot-vs-Bot match is delivered immediately to BOTH players!
  host.startMatchFromHost();
  await waitUntil(() => guestBot.matchStarted === true);
  spec.sendChat('spectator', 'Live Bot vs Bot commentary!');
  await waitUntil(() => guestBot.spectatorChat.length === 2, 1500, 'Guest bot received live spectator chat');
  assert.equal(guestBot.spectatorChat[1].text, 'Live Bot vs Bot commentary!');
  assert.equal(guestBot.spectatorChat[1].revealed, true);
  assert.ok(hostEvents.some((e) => e.type === 'CHAT_EVENT' && e.entry?.text === 'Live Bot vs Bot commentary!'));

  // Rematch in Bot-vs-Bot keeps all chat & keeps spectator chat live
  host.resignHost();
  await waitUntil(() => guestBot.matchEnded);
  host.offerRematchFromHost(false);
  guestBot.sendRematchOffer(false);
  await waitUntil(() => host.matchId === 2 && !guestBot.matchEnded);
  assert.equal(guestBot.spectatorChat.length, 2);
  spec.sendChat('spectator', 'Game 2 live Bot vs Bot!');
  await waitUntil(() => guestBot.spectatorChat.length === 3, 1500, 'Game 2 live Bot vs Bot chat delivered immediately');

  await guestBot.close();
  await spec.close();
  await host.close();

  // Case B: Bot Host + Human Guest in Fair Play mode MUST still keep live spectator chat hidden!
  const host2 = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'),
    hostName: 'BotHost2', hostSeat: 1, hostSeatType: 'native_bot', policy: 'fair', allowAiSeats: true,
  });
  const info2 = await host2.start();
  const ticket2 = Online.decodeTicket(info2.ticket).ticket;
  const humanGuest = new Online.MatchPeerClient({
    transport, ticket: ticket2, role: 'player', seatType: 'human', displayName: 'HumanGuest',
    boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false,
  });
  await humanGuest.connect();
  const spec2 = new Online.MatchPeerClient({
    transport, ticket: ticket2, role: 'spectator', displayName: 'Watcher2',
    boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false,
  });
  await spec2.connect();
  await waitUntil(() => host2.spectators.size === 1 && host2.guestPeer !== null);
  assert.equal(host2.bothSeatsAreBots(), false);
  assert.equal(humanGuest.bothSeatsAreBots(), false);
  spec2.sendChat('spectator', 'Secret hint vs Human');
  await waitUntil(() => spec2.spectatorChat.length === 1);
  await new Promise((r) => setTimeout(r, 30));
  assert.equal(humanGuest.spectatorChat.length, 0, 'Bot vs Human must keep Fair Play spectator chat hidden while live');

  await humanGuest.close();
  await spec2.close();
  await host2.close();
});

// -----------------------------------------------------------------------------
// 31. Host Reload Chat Continuity (_nextMsgId Collision Fix + Revealed Persistence)
// -----------------------------------------------------------------------------
await runTest('31. Host reload preserves chat _nextMsgId (zero ID collisions), spectator messages, and per-entry revealed flags across rematches', async () => {
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const hBoard1 = makeFakeBoardDriver('connect4');
  const host1 = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: hBoard1,
    hostName: 'Host', hostSeat: 1, policy: 'fair',
  });
  const info1 = await host1.start();
  const ticketObj = Online.decodeTicket(info1.ticket).ticket;

  const guest = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', displayName: 'Guest',
    boardDriver: makeFakeBoardDriver('connect4'),
  });
  await guest.connect();
  const spec = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'spectator', displayName: 'Spec',
    boardDriver: makeFakeBoardDriver('connect4'),
  });
  await spec.connect();
  await waitUntil(() => host1.guestPeer !== null && host1.spectators.size === 1);

  // Game 1: match chat + spectator chat -> match ends (reveals Game 1 spectator chat) -> rematch to Game 2!
  host1.sendChatFromHost('match', 'Game 1 GLHF');
  spec.sendChat('spectator', 'Game 1 spectator analysis');
  await waitUntil(() => guest.matchChat.length === 1 && spec.spectatorChat.length === 1);
  host1.resignHost();
  await waitUntil(() => guest.matchEnded && guest.spectatorChat.length === 1);

  host1.offerRematchFromHost(false);
  guest.sendRematchOffer(false);
  await waitUntil(() => host1.matchId === 2 && !guest.matchEnded);

  // Game 2: spectator sends a NEW unrevealed message, then Host reloads!
  spec.sendChat('spectator', 'Game 2 hidden analysis');
  await waitUntil(() => host1.chat.spectatorChat.length === 2);
  const savedHost = host1.exportPersistedState();
  const maxIdBeforeReload = Math.max(
    ...savedHost.matchChat.map((m) => m.id),
    ...savedHost.spectatorChat.map((m) => m.id)
  );
  await host1.close();

  // Restore Host2 from savedHost
  const hBoard2 = makeFakeBoardDriver('connect4');
  hBoard2.applySnapshot({ moveHistory: savedHost.moveHistory });
  const host2 = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: hBoard2,
    hostName: savedHost.hostName, hostSeat: savedHost.hostSeat, policy: savedHost.policy,
  });
  host2.restorePersistedState(savedHost);
  assert.ok(host2.chat._nextMsgId > maxIdBeforeReload, '_nextMsgId must advance past restored max ID to prevent collisions');
  assert.equal(host2.chat.spectatorChat.length, 2);
  assert.equal(host2.chat.spectatorChat[0].revealed, true, 'Game 1 spectator entry must stay revealed after Host reload');
  assert.equal(host2.chat.spectatorChat[1].revealed, false, 'Game 2 spectator entry must stay hidden after Host reload');

  await host2.start({ secretKeyHex: savedHost.secretKeyHex });
  await waitUntil(() => host2.guestPeer !== null && host2.spectators.size === 1, 3500, 'Guest and Spec reconnected to reloaded Host2');

  // Guest after reconnecting to Host2 MUST see Game 1 match chat + Game 1 revealed spectator chat, NOT Game 2 hidden chat!
  assert.equal(guest.matchChat.length, 1);
  assert.equal(guest.spectatorChat.length, 1);
  assert.equal(guest.spectatorChat[0].text, 'Game 1 spectator analysis');

  // Post-reload message MUST get a strictly greater unique ID (never colliding with id=1!)
  const newChatRes = host2.sendChatFromHost('match', 'Back after reload!');
  assert.equal(newChatRes.ok, true);
  assert.ok(newChatRes.entry.id > maxIdBeforeReload, 'Post-reload chat entry must have a strictly higher unique ID');
  await waitUntil(() => guest.matchChat.length === 2, 1500, 'Guest received post-reload match chat without ID collision');
  assert.equal(guest.matchChat[1].text, 'Back after reload!');

  // Game 2 ends -> Game 2 hidden spectator message reveals cleanly alongside Game 1 revealed message!
  host2.resignHost();
  await waitUntil(() => guest.matchEnded && guest.spectatorChat.length === 2, 1500, 'Game 2 spectator chat unlocked after Host reload');
  assert.equal(guest.spectatorChat[0].text, 'Game 1 spectator analysis');
  assert.equal(guest.spectatorChat[1].text, 'Game 2 hidden analysis');

  await guest.close();
  await spec.close();
  await host2.close();
});

// -----------------------------------------------------------------------------
// 32. Bot Choice Reload Persistence + Reconnect SeatType Preservation & Ephemeral Key
// -----------------------------------------------------------------------------
await runTest('32. Bot controller reload resolver preserves Host & Guest bots (bridge_bot/builtin_ai/worker_bot) and Host preserves bot seatType across reconnect', async () => {
  const sec32 = 'a'.repeat(32);
  const key64 = 'b'.repeat(64);

  // 1) Host bridge_bot (Local WS) restores exact mode, port, secret, engineName
  const hostBridge = Online.resolveRestoredSessionController({
    role: 'host',
    hostSeatType: 'native_bot',
    localController: 'bridge_bot',
    bridgeConfig: { mode: 'local_ws', port: 45123, secret: sec32, engineName: 'Stockfish' },
  }, false);
  assert.equal(hostBridge.localController, 'bridge_bot');
  assert.equal(hostBridge.wireSeatType, 'native_bot');
  assert.deepEqual(hostBridge.bridgeConfig, { mode: 'local_ws', port: 45123, secret: sec32, engineName: 'Stockfish' });

  // 2) Guest bridge_bot (Local WS) preserves config AND mints fresh ephemeral key (avoids relay collision!)
  const guestWsBridge = Online.resolveRestoredSessionController({
    role: 'player',
    seatType: 'native_bot',
    localController: 'bridge_bot',
    secretKeyHex: key64,
    bridgeConfig: { mode: 'local_ws', port: 45999, secret: sec32, engineName: 'KataGo' },
  }, false);
  assert.equal(guestWsBridge.localController, 'bridge_bot');
  assert.equal(guestWsBridge.wireSeatType, 'native_bot');
  assert.equal(guestWsBridge.bridgeConfig.port, 45999);
  assert.equal(guestWsBridge.shouldReuseGuestSecretKey, false, 'Local WS Guest should use fresh ephemeral key on reload');

  // 3) Guest bridge_bot (iroh mode) reuses secretKeyHex so bpbot1_ EndpointId stays stable!
  const guestIrohBridge = Online.resolveRestoredSessionController({
    role: 'player',
    seatType: 'native_bot',
    localController: 'bridge_bot',
    secretKeyHex: key64,
    bridgeConfig: { mode: 'iroh', secret: sec32, engineName: 'RemoteBot' },
  }, false);
  assert.equal(guestIrohBridge.localController, 'bridge_bot');
  assert.equal(guestIrohBridge.bridgeConfig.mode, 'iroh');
  assert.equal(guestIrohBridge.shouldReuseGuestSecretKey, true, 'iroh bridge Guest must keep EndpointId key on reload');

  // 4) Built-in AI preserves engine ID; Worker Bot restores when script available and warns cleanly when missing
  const builtin = Online.resolveRestoredSessionController({
    role: 'player', seatType: 'builtin_ai', localController: 'builtin_ai', localAiEngineId: 'alphazero', secretKeyHex: key64,
  }, false);
  assert.equal(builtin.localController, 'builtin_ai');
  assert.equal(builtin.localAiEngineId, 'alphazero');
  assert.equal(builtin.shouldReuseGuestSecretKey, false);

  const workerOk = Online.resolveRestoredSessionController({
    role: 'host', hostSeatType: 'worker_bot', localController: 'worker_bot',
  }, true);
  assert.equal(workerOk.localController, 'worker_bot');
  assert.equal(workerOk.workerScriptMissing, false);

  const workerMissing = Online.resolveRestoredSessionController({
    role: 'host', hostSeatType: 'worker_bot', localController: 'worker_bot',
  }, false);
  assert.equal(workerMissing.localController, 'human');
  assert.equal(workerMissing.workerScriptMissing, true);

  // 5) Protocol test: Guest bot reconnects with a FRESH ephemeral EndpointId (new secretKeyHex) + resumeToken
  //    Host MUST preserve guest's bot seatType (even at ply 0 if matchStarted or seatType omitted) & update guestEndpointId!
  const transport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
  const host = new Online.MatchRoomHost({
    transport, gameId: 'connect4', R: 6, C: 7, boardDriver: makeFakeBoardDriver('connect4'),
    hostName: 'Host', hostSeat: 1, hostSeatType: 'human', allowAiSeats: true,
  });
  const info = await host.start();
  const ticketObj = Online.decodeTicket(info.ticket).ticket;

  const guest1 = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', seatType: 'native_bot', displayName: 'BridgeGuest',
    boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false,
  });
  await guest1.connect();
  await waitUntil(() => host.guestPeer !== null);
  assert.equal(host.guestProfile.seatType, 'native_bot');
  const firstGuestEpId = host.guestEndpointId;
  const savedGuest = guest1.exportPersistedState();

  // Start match (still ply 0!) then close guest1 and reconnect with fresh ephemeral key & resumeToken
  host.startMatchFromHost();
  await waitUntil(() => guest1.matchStarted === true);
  await guest1.close();
  await waitUntil(() => host.guestPeer === null);

  // Even if a reconnecting client sends seatType='human' after matchStarted at ply 0, Host locks and preserves 'native_bot'!
  const guest2 = new Online.MatchPeerClient({
    transport, ticket: ticketObj, role: 'player', seatType: 'human', displayName: savedGuest.displayName,
    resumeToken: savedGuest.sessionToken, secretKeyHex: '', // Fresh ephemeral key!
    boardDriver: makeFakeBoardDriver('connect4'), autoReconnect: false,
  });
  await guest2.connect();
  await waitUntil(() => host.guestPeer !== null);
  assert.equal(host.guestProfile.seatType, 'native_bot', 'Host must preserve Guest bot seatType on reconnect after match started');
  assert.notEqual(host.guestEndpointId, firstGuestEpId, 'Host must update guestEndpointId to reconnected ephemeral EndpointId');
  assert.equal(guest2.seats[2].connected, true);
  assert.equal(guest2.seats[2].seatType, 'native_bot');
  assert.equal(guest2.roomClosedByHost, false);

  await guest2.close();
  await host.close();
});

// -----------------------------------------------------------------------------
// 33. First-Time Host Privacy Gate & Custom Relay Consent -> Next Modal Transition
// -----------------------------------------------------------------------------
await runTest('33. First-time Host Privacy Gate & custom relay consent stay open during async bind and transition to Invite / Bridge modal', async () => {
  // Minimal deterministic DOM harness supporting HTMLDialogElement (showModal/close/remove),
  // async close event queuing (matching real browsers!), localStorage & sessionStorage.
  class MiniEl {
    constructor(tag) {
      this.tagName = String(tag).toUpperCase();
      this.children = [];
      this.parentNode = null;
      this.style = {};
      this.dataset = {};
      this.attributes = new Map();
      this.listeners = new Map();
      this.className = '';
      this.type = '';
      this.value = '';
      this.checked = false;
      this.disabled = false;
      this.open = false;
      this._textContent = '';
      this.classList = {
        add: (...cls) => {
          const s = new Set(this.className.split(/\s+/).filter(Boolean));
          cls.forEach((c) => s.add(c));
          this.className = Array.from(s).join(' ');
        },
        remove: (...cls) => {
          const s = new Set(this.className.split(/\s+/).filter(Boolean));
          cls.forEach((c) => s.delete(c));
          this.className = Array.from(s).join(' ');
        },
        toggle: (c, force) => {
          const s = new Set(this.className.split(/\s+/).filter(Boolean));
          const has = s.has(c);
          const want = force !== undefined ? Boolean(force) : !has;
          if (want) s.add(c); else s.delete(c);
          this.className = Array.from(s).join(' ');
        },
        contains: (c) => this.className.split(/\s+/).filter(Boolean).includes(c),
      };
    }
    get isConnected() {
      let cur = this;
      while (cur) {
        if (cur === doc.body || cur === doc.head) return true;
        cur = cur.parentNode;
      }
      return false;
    }
    get textContent() {
      if (this.children.length === 0) return this._textContent;
      return this._textContent + this.children.map((c) => c.textContent).join('');
    }
    set textContent(v) {
      this.children = [];
      this._textContent = String(v ?? '');
    }
    set innerHTML(v) {
      this.children = [];
      this._textContent = v ? String(v) : '';
    }
    get options() {
      return this.children.filter((c) => c.tagName === 'OPTION');
    }
    appendChild(child) {
      if (child.parentNode) child.remove();
      child.parentNode = this;
      this.children.push(child);
      if (this.tagName === 'SELECT' && child.tagName === 'OPTION' && (this.value === '' || child.selected)) {
        this.value = child.value;
      }
      return child;
    }
    insertBefore(child, ref) {
      if (child.parentNode) child.remove();
      child.parentNode = this;
      const idx = ref ? this.children.indexOf(ref) : -1;
      if (idx >= 0) this.children.splice(idx, 0, child);
      else this.children.push(child);
      return child;
    }
    remove() {
      if (!this.parentNode) return;
      const idx = this.parentNode.children.indexOf(this);
      if (idx >= 0) this.parentNode.children.splice(idx, 1);
      this.parentNode = null;
    }
    setAttribute(k, v) {
      this.attributes.set(k, String(v));
      if (k === 'open') this.open = true;
    }
    getAttribute(k) { return this.attributes.get(k) ?? null; }
    addEventListener(ev, fn) {
      let arr = this.listeners.get(ev);
      if (!arr) { arr = []; this.listeners.set(ev, arr); }
      arr.push(fn);
    }
    removeEventListener(ev, fn) {
      const arr = this.listeners.get(ev);
      if (!arr) return;
      const idx = arr.indexOf(fn);
      if (idx >= 0) arr.splice(idx, 1);
    }
    dispatchEvent(evObj) {
      const type = typeof evObj === 'string' ? evObj : evObj.type;
      const arr = (this.listeners.get(type) || []).slice();
      for (const fn of arr) fn(evObj);
    }
    click() {
      if (this.disabled) return;
      this.dispatchEvent({ type: 'click', target: this, preventDefault() {} });
    }
    focus() {}
    showModal() {
      if (!this.isConnected) throw new Error('InvalidStateError: dialog not connected');
      this.open = true;
      this.setAttribute('open', '');
    }
    close() {
      if (!this.open) return;
      this.open = false;
      this.attributes.delete('open');
      // Queue close event asynchronously just like HTMLDialogElement in real browsers!
      setTimeout(() => this.dispatchEvent({ type: 'close', target: this }), 0);
    }
    findAll(pred, out = []) {
      for (const c of this.children) {
        if (pred(c)) out.push(c);
        c.findAll(pred, out);
      }
      return out;
    }
    querySelector(sel) {
      const m = sel.match(/^\[data-([a-z0-9-]+)\]$/i);
      if (m) {
        const camel = m[1].replace(/-([a-z])/g, (_, ch) => ch.toUpperCase());
        return this.findAll((el) => el.dataset[camel] !== undefined)[0] || null;
      }
      if (sel.startsWith('.')) {
        const cls = sel.slice(1);
        return this.findAll((el) => el.classList.contains(cls))[0] || null;
      }
      return this.findAll((el) => el.tagName === sel.toUpperCase())[0] || null;
    }
    querySelectorAll(sel) {
      if (sel.startsWith('.')) {
        const cls = sel.slice(1);
        return this.findAll((el) => el.classList.contains(cls));
      }
      return this.findAll((el) => el.tagName === sel.toUpperCase());
    }
  }

  const mkStorage = () => {
    const m = new Map();
    return {
      getItem: (k) => (m.has(k) ? m.get(k) : null),
      setItem: (k, v) => { m.set(k, String(v)); },
      removeItem: (k) => { m.delete(k); },
      clear: () => { m.clear(); },
    };
  };

  const doc = {
    head: new MiniEl('head'),
    body: new MiniEl('body'),
    hidden: false,
    createElement: (tag) => new MiniEl(tag),
    createTextNode: (t) => { const e = new MiniEl('#text'); e._textContent = String(t); return e; },
    createDocumentFragment: () => new MiniEl('#frag'),
    getElementById: () => null,
    addEventListener: () => {},
  };
  const modalMount = new MiniEl('div');
  doc.body.appendChild(modalMount);

  const prevGlobals = {
    document: globalThis.document,
    window: globalThis.window,
    localStorage: globalThis.localStorage,
    sessionStorage: globalThis.sessionStorage,
    location: globalThis.location,
  };
  const mockLocal = mkStorage();
  const mockSession = mkStorage();
  globalThis.document = doc;
  globalThis.localStorage = mockLocal;
  globalThis.sessionStorage = mockSession;
  globalThis.window = { addEventListener: () => {}, removeEventListener: () => {}, confirm: () => true };
  globalThis.location = { protocol: 'https:', origin: 'https://boardpack.example', pathname: '/chess.html', search: '?net=mock', hash: '' };

  try {
    // Wrap MockBroadcastTransport with controllable async bind delay (simulating real bp_iroh_wasm.wasm load + ep.online())
    const innerTransport = new Online.MockBroadcastTransport({ useBroadcastChannel: false });
    let bindGate = null;
    let shouldFailBind = false;
    const delayedTransport = {
      async bind(opts) {
        if (bindGate) await bindGate.promise;
        if (shouldFailBind) throw new Error('Simulated relay bind failure');
        return innerTransport.bind(opts);
      },
    };

    const makeDeferred = () => {
      let resolve;
      const promise = new Promise((r) => { resolve = r; });
      return { promise, resolve };
    };

    const board = makeFakeBoardDriver('connect4');
    const statuses = [];
    const ctrl = Online.attach({
      GAME_ID: 'connect4',
      CFG: { game: 'connect4', R: 6, C: 7, p1Label: 'Red', p2Label: 'Yellow' },
      transportOverride: delayedTransport,
      webSocketFactory: () => ({ addEventListener() {}, close() {}, send() {} }),
      dom: { modalMount },
      getGameState: () => board.getState(),
      getStateHash: () => board.getStateHash(),
      getMoveHistory: () => board.getMoveHistory(),
      applyOnlineSnapshot: (s) => board.applySnapshot(s),
      applyOnlineMove: (mv, meta) => board.applyMove(mv, meta),
      applyOnlineTakeback: (ply) => board.applyTakeback(ply),
      applyOnlineState: () => {},
      applyMatchEnd: () => {},
      setStatus: (msg) => statuses.push(msg),
    });

    const getOpenDialog = () => modalMount.findAll((el) => el.tagName === 'DIALOG' && el.open)[0] || null;
    const findBtn = (dlg, sub) => dlg.findAll((el) => el.tagName === 'BUTTON' && el.textContent.includes(sub))[0];

    // 1) First-time official n0 host (human) -> Privacy Gate stays open while async bind runs -> Invite modal opens!
    mockLocal.clear();
    mockSession.clear();
    bindGate = makeDeferred();
    ctrl.openLobby('host');
    let dlg = getOpenDialog();
    assert.equal(dlg?.dataset.bpModal, 'lobby');
    findBtn(dlg, 'Continue').click();

    dlg = getOpenDialog();
    assert.equal(dlg?.dataset.bpModal, 'host_privacy', 'First-time host must open privacy consent gate');
    assert.match(dlg.textContent, /Before Hosting Online Room/);
    const acceptBtn1 = findBtn(dlg, 'Accept & Host Room');
    acceptBtn1.click();

    // While bindGate is pending (simulating slow bp_iroh_wasm.wasm + ep.online()), modal MUST stay open!
    await new Promise((r) => setTimeout(r, 15));
    assert.equal(getOpenDialog()?.dataset.bpModal, 'host_privacy', 'Privacy gate must remain open while endpoint is binding');
    assert.equal(acceptBtn1.disabled, true);
    assert.equal(acceptBtn1.textContent, 'Starting Room…');

    bindGate.resolve();
    await waitUntil(() => getOpenDialog()?.dataset.bpModal === 'invite', 1500, 'Human host transitions to Invite modal');
    assert.match(getOpenDialog().textContent, /Share Invite Link or Ticket/);
    await ctrl.leaveRoom({ silent: true });

    // 2) First-time official n0 host (bridge_bot) -> Privacy Gate -> transitions to Connect Local Engine modal!
    mockLocal.clear();
    mockSession.clear();
    bindGate = makeDeferred();
    ctrl.openLobby('host');
    dlg = getOpenDialog();
    const seatSel2 = dlg.findAll((el) => el.tagName === 'SELECT' && el.options.some((o) => o.value === 'bridge_bot'))[0];
    seatSel2.value = 'bridge_bot';
    findBtn(dlg, 'Continue').click();

    dlg = getOpenDialog();
    assert.equal(dlg?.dataset.bpModal, 'host_privacy');
    findBtn(dlg, 'Accept & Host Room').click();
    await new Promise((r) => setTimeout(r, 15));
    assert.equal(getOpenDialog()?.dataset.bpModal, 'host_privacy', 'Privacy gate stays open while binding bridge_bot room');

    bindGate.resolve();
    await waitUntil(() => getOpenDialog()?.dataset.bpModal === 'bridge', 1500, 'Bridge Bot host transitions to Connect Local Engine modal');
    assert.match(getOpenDialog().textContent, /Connect Local Engine/);
    await ctrl.leaveRoom({ silent: true });

    // 3) Custom third-party relay warning (even after n0 acked) with bridge_bot -> stays open while binding -> Bridge modal!
    bindGate = makeDeferred();
    ctrl.openLobby('host');
    dlg = getOpenDialog();
    const seatSel3 = dlg.findAll((el) => el.tagName === 'SELECT' && el.options.some((o) => o.value === 'bridge_bot'))[0];
    seatSel3.value = 'bridge_bot';
    const regSel3 = dlg.findAll((el) => el.tagName === 'SELECT' && el.options.some((o) => o.value === 'use1-1'))[0];
    regSel3.value = 'custom';
    const customInp3 = dlg.findAll((el) => el.tagName === 'INPUT').pop();
    customInp3.value = 'https://relay.example.com/';
    findBtn(dlg, 'Continue').click();

    dlg = getOpenDialog();
    assert.equal(dlg?.dataset.bpModal, 'host_privacy');
    assert.match(dlg.textContent, /Confirm Third-Party Custom Relay/);
    findBtn(dlg, 'I Understand Risk').click();
    await new Promise((r) => setTimeout(r, 15));
    assert.equal(getOpenDialog()?.dataset.bpModal, 'host_privacy', 'Custom relay gate stays open while binding');

    bindGate.resolve();
    await waitUntil(() => getOpenDialog()?.dataset.bpModal === 'bridge', 1500, 'Custom relay Bridge Bot host transitions to Connect Local Engine modal');
    await ctrl.leaveRoom({ silent: true });

    // 4) Bind error after clicking Accept -> Privacy Gate stays open, re-enables button & shows inline error!
    mockLocal.clear();
    bindGate = null;
    shouldFailBind = true;
    ctrl.openLobby('host');
    findBtn(getOpenDialog(), 'Continue').click();
    dlg = getOpenDialog();
    assert.equal(dlg?.dataset.bpModal, 'host_privacy');
    const acceptBtn4 = findBtn(dlg, 'Accept & Host Room');
    acceptBtn4.click();
    await waitUntil(() => acceptBtn4.disabled === false && dlg.querySelector('.bp-onl-err')?.textContent.includes('Simulated relay bind failure'), 1500, 'Error displayed inline in privacy gate');
    assert.equal(getOpenDialog()?.dataset.bpModal, 'host_privacy', 'Privacy gate remains open on bind error so user can retry');
    shouldFailBind = false;
    acceptBtn4.click();
    await waitUntil(() => getOpenDialog()?.dataset.bpModal === 'invite', 1500, 'Retry inside privacy gate opens Invite modal');
    await ctrl.leaveRoom({ silent: true });
  } finally {
    globalThis.document = prevGlobals.document;
    globalThis.window = prevGlobals.window;
    globalThis.localStorage = prevGlobals.localStorage;
    globalThis.sessionStorage = prevGlobals.sessionStorage;
    globalThis.location = prevGlobals.location;
  }
});

console.log(`\nAll ${passed} online security, privacy & protocol test suites PASSED.`);
