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
    for (const raw of urlHits) {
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

  // Spectator tries to post to 'match' channel while live -> rejected/isolated!
  spec.sendChat('match', 'Play column 4!');
  spec.sendChat('spectator', 'Engine says +1.8 in column 4');
  await waitUntil(() => spec.spectatorChat.length === 1);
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

  // Match ends -> SPECTATOR_CHAT_UNLOCK delivers Spectator Lounge backlog to Players!
  host.resignHost();
  await waitUntil(() => guestReloaded.matchEnded && guestReloaded.spectatorChat.length === 1);
  assert.equal(guestReloaded.spectatorChat[0].text, 'Engine says +1.8 in column 4');

  // Rematch starts -> spectatorChat clears and re-locks immediately!
  host.offerRematchFromHost(false);
  guestReloaded.sendRematchOffer(false); // Crossing identical offer auto-starts!
  await waitUntil(() => host.matchId === 2 && !guestReloaded.matchEnded);
  assert.equal(guestReloaded.spectatorChat.length, 0);
  spec.sendChat('spectator', 'Game 2 secret evaluation');
  await waitUntil(() => spec.spectatorChat.length === 1);
  await new Promise((r) => setTimeout(r, 30));
  assert.equal(guestReloaded.spectatorChat.length, 0);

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
await runTest('10. Opaque-iframe CSP3 srcdoc, Worker Bot timeout/illegal fallback & 11-game greedy_demo_bot.js', async () => {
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

  // Verify greedy_demo_bot.js produces valid legal moves across all 8 games
  const gameSamples = [
    { gameId: 'othello', legalMoves: [19, 26, 37, 44, 0], expect: 0, state: {} },
    { gameId: 'chess', legalMoves: [(12 | (28 << 6) | (1 << 12)), (1 | (18 << 6))], state: { mailbox: new Array(64).fill(6) } },
    { gameId: 'connect4', legalMoves: [0, 1, 2, 3, 4, 5, 6], expect: 3, state: { board: new Array(42).fill(0), heights: [0,0,0,0,0,0,0] } },
    { gameId: 'hex9', legalMoves: [0, 12, 40, -2], expect: -2, state: { lastMove: 40 } },
    { gameId: 'hex11', legalMoves: [0, 60, 120], expect: 60, state: { lastMove: 0 } },
    { gameId: 'hexode', legalMoves: [0, 60, 120], expect: 60, state: { lastMove: 0 } },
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
// 11. Go Chinese/Japanese Ruleset Sync & New Games (go13, go19, hexode)
// -----------------------------------------------------------------------------
await runTest('11. Go Chinese/Japanese ruleset sync across ticket, snapshot, hash lockstep, reload & rematch + new games', async () => {
  // Verify new games are registered in GAME_HTML_MAP and encode/decode cleanly in tickets
  const dummyId = 'a'.repeat(64);
  for (const g of ['go13', 'go19', 'hexode']) {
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
  const transport = new Online.MockBroadcastTransport();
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
});

console.log(`\nAll ${passed} online security, privacy & protocol test suites PASSED.`);
