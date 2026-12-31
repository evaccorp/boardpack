# BoardPack Multiplayer & Custom Bot Protocol Specification (`/boardpack/match/1`)

This document specifies the wire protocol, cryptographic transport, relay privacy model, self-reported turn-clock authority, two-channel Fair Play chat isolation, Sandboxed Web Worker Bot API (`BoardPack Bot Protocol v1`), and exact per-game `moveId` encodings for all 8 BoardPack games.

---

## 1. Transport, Security & Privacy Model

### 1.1 Encrypted Transport (`iroh-cpp` v1.7.0)
- **ALPN:** `/boardpack/match/1`
- **Transport:** QUIC v1 (`ngtcp2` 1.27.1) + TLS 1.3 RFC 7250 Raw Public Keys (Ed25519 `EndpointId`) + Post-Quantum Hybrid Key Exchange (`X25519MLKEM768` via OpenSSL 4.1.1).
- **Browser Relay-Only Mode (Zero Peer-to-Peer IP Exposure):** Browser peers tunnel exclusively over encrypted WebSockets (`wss://`) through an `iroh-relay` server (`iroh-relay-v3` enforced on official `n0` infrastructure). Direct UDP hole-punching and WebRTC ICE are excluded in WASM builds, guaranteeing peers never learn each other's IP addresses.
- **Hardened `QuicTransportConfig`:**
  - `max_concurrent_bidi_streams = 2` (1 persistent match bi-stream per peer connection)
  - `max_concurrent_uni_streams = 0`
  - `max_datagram_frame_size = 0`
  - `initial_max_stream_data = 131072` (128 KiB)
  - `initial_max_data = 262144` (256 KiB)
  - `enable_0rtt = false` (eliminates TLS 1.3 0-RTT stream replay)

### 1.2 Invite Tickets (`bp1_`) & Relay Privacy Gates
Tickets are self-contained (`MAX_TICKET_CHARS = 512`), formatted as `bp1_<base64url(UTF-8 JSON)>`, and shared strictly via `#join=bp1_...` URL fragments (never `?room=` query strings, keeping tickets out of HTTP access logs and `Referer` headers).

```json
{
  "v": 1,
  "g": "chess",
  "id": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
  "r": "https://use1-1.relay.n0.iroh.link/",
  "pk": 1,
  "host": "Alice",
  "pol": "fair",
  "spec": 1,
  "ai": 1,
  "clk": { "baseMs": 180000, "incMs": 2000 }
}
```

- **Official `n0` Relay Allowlist:** Must parse as `https:` or `wss:`, empty `username`/`password`, empty `search`/`hash`, `port === ""` (implicit 443), `pathname === "/"`, and normalized hostname (stripping at most **one** trailing `.`) matching `/^[a-z0-9]{2,16}-[0-9]{1,4}\.(?:staging-)?relay\.n0\.iroh\.link$/`.
- **Zero Auto-Connect & Dual Consent Gates:**
  1. **Host Consent Gate:** Fires before binding an endpoint. Discloses that the relay server sees the host's IP, that official `n0` tickets embed the server's coarse region (`US East · use1-1`, `US West · usw1-1`, `Europe · euc1-1`, `Asia-Pacific · aps1-1`), advises using a VPN if hiding IP/region is desired, and allows pinning a specific `n0` region.
  2. **Guest Consent Gate:** Opening `#join=...` immediately scrubs `location.hash` via `history.replaceState` and decodes locally with zero network activity. Official `n0` relays require a one-time disclosure (`bp_n0_relay_ack_v1`); custom non-`n0` relays display an un-skippable warning every time naming the exact custom hostname, and bind with `Preset::Empty`, `enablePkarr = false`, and `NetReportConfig::minimal()` (`https_probes = false`) so zero Pkarr or `fetch('/ping')` redirect requests ever fire.

---

## 2. Binary Framing & Connection Lifecycle

Every message on the persistent bidirectional QUIC stream is framed as:

```text
+-------------------------+-----------------------------------------+
| Length: uint32be (4 B)  | Payload: UTF-8 JSON (2 .. 65,536 bytes) |
+-------------------------+-----------------------------------------+
```

- **Mandatory Pre-Allocation Bounds Check:** Readers MUST parse the unsigned 32-bit big-endian length `L` and reject `L < 2 || L > 65536` **before** allocating buffers or calling `RecvStream::read_exact(L)`.
- **Atomic Writes:** Writers MUST concatenate the 4-byte header and UTF-8 JSON payload into a single contiguous byte array per `write_all` call so concurrent queued messages never interleave headers and bodies.
- **Application Close Codes:**
  - `4001` `ERR_FRAME_SIZE`: Frame length `< 2` or `> 65536`.
  - `4002` `ERR_HELLO_TIMEOUT`: Peer did not send `HELLO` within 5,000 ms.
  - `4003` `ERR_DUPLICATE_HELLO`: Second `HELLO` received on an authenticated stream.
  - `4004` `ERR_SCHEMA_INVALID`: Malformed UTF-8/JSON or schema mismatch.
  - `4005` `ERR_SESSION_SUPERSEDED`: Newer connection presented valid `resumeToken` (clients receiving `4005` MUST halt automatic reconnect loops to prevent duplicate-tab ping-pong storms).
  - `4006` `ERR_RATE_LIMIT`: Inbound control flood (> 45 frames / 5s).
  - `4007` `ERR_SLOW_SPECTATOR`: Spectator outbound FIFO exceeded 64 frames or 128 KiB.
  - `4008` `ERR_ROOM_CLOSED`: Room closed or rejected (`ROOM_FULL`, `SPECTATORS_DISABLED`).

---

## 3. Message Catalog (`/boardpack/match/1`)

### 3.1 Handshake & Resync
- **`HELLO` (Client → Host):**
  `{ type: "HELLO", proto: 1, gameId, R, C, role: "player"|"spectator", seatType: "human"|"builtin_ai"|"worker_bot"|"native_bot", name, resumeToken? }`
- **`ROOM_SNAPSHOT` (Host → Client):**
  `{ type: "ROOM_SNAPSHOT", proto: 1, roomId, gameId, R, C, matchId, stateEpoch, assignedSeat: 1|2|0, policy: "fair"|"open", allowSpectators, allowAiSeats, spectatorCount, clockCfg, seats, ply, turn: 1|2, moveHistory: [{ moveId, side, notation }], stateHash, clocks, matchEnded, endInfo, matchChat, spectatorChat, sessionToken? }`
  - *Security invariants:* `sessionToken` is sent **only** to `role === "player"`. In Fair Play mode while `!matchEnded`, `spectatorChat` is strictly `[]` for Players. Both chat arrays are capped to the latest 40 messages (`<= 16 KiB`).
- **`ROOM_META` (Host → All):** `{ type: "ROOM_META", matchId, spectatorCount, seats }`
- **`REQ_SNAPSHOT` (Client → Host):** `{ type: "REQ_SNAPSHOT" }`
- **`DESYNC_RESYNC` (Host → Guest):** `{ type: "DESYNC_RESYNC", reason: "STATE_HASH_MISMATCH", ...ROOM_SNAPSHOT_FIELDS, snapshot }` (carries top-level `ROOM_SNAPSHOT` fields plus nested `snapshot` for native C++ and browser clients alike).

### 3.2 Gameplay & Terminal Linearization
- **`MOVE` (Guest → Host):**
  `{ type: "MOVE", matchId, stateEpoch, ply, moveId, stateHash, clockRemainingMs, turnElapsedMs }`
  - `ply` is **strictly the 1-based post-move `moveHistory.length`** (`1` for the opening move, `2` for the second move, incrementing by `1` on every `moveHistory` entry including Othello `-1` and Hex `-2`, matching `ROOM_SNAPSHOT.ply` after the move).
  - `stateHash` is a **16-char lowercase hex string** (`^[0-9a-f]{16}$`). May be `null` **only** when `seatType === "native_bot"`.
- **`MOVE_ACK` (Host → Guest):**
  `{ type: "MOVE_ACK", matchId, stateEpoch, ply, side, moveId, notation, turn, stateHash, clocks }`
- **`MOVE_EVENT` (Host → Guest & Spectators):**
  `{ type: "MOVE_EVENT", matchId, stateEpoch, ply, side, moveId, notation, autoPass?, turn, stateHash, clocks }`
- **`MOVE_NACK` (Host → Guest, non-fatal):**
  `{ type: "MOVE_NACK", reason, matchId, stateEpoch, expectedPly, expectedNextPly, turn, stateHash, clocks }` (`expectedPly` is the Host's current `moveHistory.length` to roll back to).
- **`MATCH_END` (Host → All, write-once per `matchId`):**
  `{ type: "MATCH_END", matchId, stateEpoch, reason: "terminal"|"resign"|"draw_agreed"|"clock_flag"|"abandoned", winner: 0|1|2, title, scoreText, subText, sub, finalPly, stateHash, clocks }`
  - `winner` is normalized across all 8 games: `0` = Draw / Aborted, `1` = Seat 1 (P1) wins, `2` = Seat 2 (P2) wins.

### 3.3 Match Controls & Two-Channel Chat
- **Resign:** `{ type: "RESIGN", matchId }`
- **Draw:** `{ type: "DRAW_OFFER", matchId }` (auto-expires on any applied move/takeback; max 1 offer per player per ply; 30s timeout) → `{ type: "DRAW_RESPONSE", matchId, offerId, accept: boolean }` / `{ type: "DRAW_CANCELLED", matchId, offerId, reason }`.
- **Mutual Takeback:** `{ type: "TAKEBACK_REQUEST", matchId }` → Host computes `targetPly` (latest ply where `h.side === requesterSeat && h.moveId !== -1`, skipping Othello forced passes) → `{ type: "TAKEBACK_RESPONSE", matchId, reqId, accept: boolean }` → `{ type: "TAKEBACK_APPLIED", matchId, stateEpoch, bySeat, targetPly, turn, stateHash, clocks }` (or `{ type: "TAKEBACK_CANCELLED", ... }` if superseded by a crossing `MOVE`).
- **Rematch:** `{ type: "REMATCH_OFFER", matchId, swapSides: boolean }` → `{ type: "REMATCH_RESPONSE", matchId, accept: boolean }` → `{ type: "REMATCH_START", matchId, stateEpoch: 0, assignedSeat, swapSides, seats, ply: 0, turn: 1, stateHash, clocks }`. Crossing offers with matching `swapSides` auto-start; conflicting `swapSides` gives Host deterministic tie-break precedence.
- **Chat:** `{ type: "CHAT", channel: "match"|"spectator", text }` (max 280 chars, 5 msgs/10s rate limit; Host stamps `from`, `role`, `seat`, `ts` into `CHAT_EVENT`; `SPECTATOR_CHAT_UNLOCK` delivered to Fair Play players at `MATCH_END`).
- **Errors:** `{ type: "ERROR", code, message, fatal: boolean }` (e.g. `GAME_MISMATCH`, `ROOM_FULL`, `AI_SEATS_DISABLED`, `SPECTATORS_DISABLED`).
  - *Headless Bot Rule:* Native bots that do not support takebacks or draw offers SHOULD immediately reply `{ accept: false }` to `TAKEBACK_REQUEST` and `DRAW_OFFER`.

---

## 4. Self-Reported Turn Clocks & Anti-Exploit Drift Bank

1. **Opening Start:** Main clocks start ticking after Seat 1 plays the opening move (`ply === 1`). At `ply === 0`, a separate 30-second first-move abort timer runs.
2. **OS-Sleep Safe Measurement:** Active clients measure `turnElapsedMs = Math.max(performance.now() - turnStartMono, Date.now() - turnStartWallMs)`.
3. **Host Drift-Bank Verification:**
   - Expected elapsed is `expectedMs = Math.max(0, hostWallElapsedMs - rttMs)`.
   - Per-move jitter cap `Math.min(600, Math.max(150, rttMs * 0.5 + 120))` draws from a finite match-wide **`driftAllowanceBankMs = 2000`** per seat. Once depleted, under-reported times are clamped to `expectedMs`.
   - **Flag Before Increment:** `prevRemainingMs - effectiveElapsedMs <= 0` triggers `clock_flag` **before** Fischer `incMs` is added.
   - **In-Flight `0.1s` Grace:** Host fires its authoritative flag timer for remote seats at `remainingMs + Math.min(1000, Math.max(250, rttMs * 1.5))`.
   - **Othello `autoPass` (`-1`):** Deducts `0 ms` and adds **`0 ms` Fischer increment**.
   - **Takeback Anti-Farming:** Restored clocks on `TAKEBACK_APPLIED` are capped to `Math.min(currentMs - undoneIncrementsMs, prePlySnapshotMs)`.

---

## 5. Sandboxed Web Worker Bot API (`BoardPack Bot Protocol v1`)

User-loaded `.js` bots (up to **64 MiB**, kept strictly local in browser memory and transferred as binary bytes into the sandboxed `Blob` Worker) execute inside a hidden **opaque-origin `<iframe sandbox="allow-scripts">` `srcdoc`** (no `allow-same-origin` → browser blocks `indexedDB`, `caches`, `OPFS`, and `BroadcastChannel`) governed by strict CSP3 (`default-src 'none'; script-src 'unsafe-inline' 'wasm-unsafe-eval' blob:; worker-src blob:; connect-src 'none'`).

- **Host → Worker `init`:** `{ type: "init", protocolVersion: 1, gameId, rows, cols, side: 1|2, unsignedMoves: boolean }`
- **Host → Worker `think`:** `{ type: "think", reqId, ply, turn, moveHistory, legalMoves, stateHash, clockMs, opponentClockMs, state }`
- **Worker → Host `move`:** `{ type: "move", reqId, moveId }`

The first turn of each Worker session gets an extended cold-start budget (`firstTurnTimeoutMs = 20,000 ms`, safely under `PLY0_ABORT_MS = 30,000 ms`, with a `10,000 ms` Worker spawn timeout) so large scripts, embedded neural weights, and WASM modules can initialize; subsequent turns use `defaultTimeoutMs = 4,000 ms`. On every turn, the budget is capped by `clockMs - 300` in timed games. If the Worker throws, exceeds `min(turnBudgetMs, clockMs - 300)`, or returns a `moveId` outside `legalMoves`, the sandbox terminates immediately, plays `legalMoves[0]` as fallback so matches never deadlock, and respawns cleanly on the next turn. See [greedy_demo_bot.js](sample_bots/greedy_demo_bot.js).

---

## 6. Per-Game `moveId` Bit-Layouts & Rules Reference (All 8 Games)

Across all 8 games, wire `moveId` fits in a **signed 32-bit integer (`int32_t`, range `-2 .. 33,554,431`)**. Always validate with integer checks (never truthiness, as `0` is a valid move in 7 of 8 games).

| `gameId` | Grid | Wire `moveId` Encoding (`int32`) | Coordinate System & Special Move Rules | Terminal & Draw Conditions |
|---|---|---|---|---|
| **`othello`** | `8×8` | Disc: `0..63` (`row * 8 + col`)<br>Forced Pass: **`-1`** | `row 0` = Rank 1 (**top**), `col 0` = File A (left). Opening: Black `28, 35`; White `27, 36`. Host emits `MOVE_EVENT { moveId: -1, autoPass: true }` authoritatively when active side has 0 moves while opponent has > 0 (if a native bot sends `-1` early, Host applies it once idempotently). | Both sides have 0 legal moves. Higher disc count wins; tie → `winner = 0`. |
| **`chess`** | `8×8` | `1..65535` (`uint16`):<br>`fr = m & 63`<br>`to = (m >> 6) & 63`<br>`fl = (m >> 12) & 15` | `sq = rank * 8 + file`, **`rank 0` = Rank 1 (White back rank, bottom!)**, `file 0` = File `a`.<br>**Exact `fl` flags REQUIRED** (`wasm_game_play` checks exact `uint16` equality):<br>`0` = quiet, `1` = double pawn push (e.g. `e2e4` MUST have `fl=1`!), `2` = `O-O`, `3` = `O-O-O`, `4` = normal capture, `5` = en-passant capture (`to = ep_sq`), `8..11` = quiet promo (`N,B,R,Q`), `12..15` = capture promo (`N,B,R,Q`). | Checkmate (`1`/`2`), Stalemate (`0`), Insufficient material (FIDE Art. 5.2.2), automatic 50-move rule (`halfmove >= 100`), 3-fold repetition (with FIDE Art. 9.2.2a legal-EP Zobrist gating). |
| **`go9`** | `9×9` | Stone: `0..80` (`row * 9 + col`)<br>Pass: **`81`** | `row 0` = Rank 9 (**top**), `col 0` = Col `A` (`A..H, J`, skipping `I`). Suicide forbidden; simple Ko (`ko_point` immediate single-stone recapture forbidden). | `passes >= 2` **or `ply >= 200` hard cap**. Chinese area scoring with `7.5` Komi (`score_black = b_area - w_area - 7.5`). |
| **`hex9`** | `9×9` | Stone: `0..80` (`row * 9 + col`)<br>Pie Swap (ply 1): **`-2`** | `row 0` = Row 1 (North), `col 0` = Col `A` (West). On `ply === 1`, Seat 2 may play `moveId = -2` (`SWAP` via `wasm_game_swap()`), transposing P1's stone `(r,c) → (c,r)` into a P2 Blue stone and handing turn back to P1 at `ply = 2`. | P1 (Red) connects North (`r=0`) ↔ South (`r=8`); P2 (Blue) connects West (`c=0`) ↔ East (`c=8`). No draws. |
| **`hex11`** | `11×11` | Stone: `0..120` (`row * 11 + col`)<br>Pie Swap (ply 1): **`-2`** | Same geometry and `moveId = -2` Pie Swap rule as `hex9` with `N = 11`. | P1 North (`r=0`) ↔ South (`r=10`); P2 West (`c=0`) ↔ East (`c=10`). No draws. |
| **`connect4`** | `6×7` | Column: `0..6` | `0` = Column 1 (leftmost) .. `6` = Column 7 (rightmost); piece drops to lowest empty row. | 4-in-a-row (`1`/`2`) or full 42-ply board (`winner = 0`). |
| **`tak`** | `5×5` | **Place (`bit 24 == 0`):**<br>`(sq & 31) \| ((pt & 3) << 16)`<br>**Slide (`bit 24 == 1`):**<br>`(1<<24) \| (fr & 31) \| ((dir & 3)<<5) \| ((cnt & 7)<<7) \| ((dmask & 0xFFF)<<10)` | `sq = row * 5 + col`, `row 0` = Rank 5 (**top**), `col 0` = File `a`.<br>`pt`: `0`=Flat, `1`=Wall, `2`=Capstone (`21` stones + `1` capstone each, max stack height `43`).<br>**Plies `0` & `1` Opening Swap:** `pt` MUST be `0` and places an **opponent-colored** Flat!<br>`dir`: `0=N(-r), 1=E(+c), 2=S(+r), 3=W(-c)`, `cnt`: `1..5`, `dmask`: up to four 3-bit drop counts `d0 \| (d1<<3) \| (d2<<6) \| (d3<<9)` summing to `cnt`. Capstone flattens Wall iff dropped alone (`drop == 1`) on final step. | Orthogonal Road (`N↔S` or `W↔E`, Flats+Capstones; double-road awards active mover!), or Flat count when board full, either reserve empty, **or `ply >= 240` hard cap**. |
| **`santorini`** | `5×5` | **Setup (`ply < 4`, `bit 15 == 0`):**<br>`sq` (`0..24`)<br>**Step (`ply >= 4`, `bit 15 == 1`):**<br>`0x8000 \| (fr & 31) \| ((to & 31)<<5) \| ((bld & 31)<<10)` | `sq = row * 5 + col`, `row 0` = Rank 5 (**top**), `col 0` = File `a`.<br>Plies `0..3` alternate `P1, P2, P1, P2` placing 1 Builder per ply.<br>Step moves an own Builder 8-way adjacent (`level[to] < 4` and `level[to] <= level[fr] + 1`).<br>**`bld = 31` (`SAN_NO_BUILD`) iff `level[to] == 3`** (instant L3 ascent win); otherwise `bld` (`0..24`) builds +1 floor/Dome adjacent to `to`. | Builder steps onto Level 3 (`bld == 31`), opponent has 0 legal moves, **or `ply >= 220` hard cap** (`winner = 0`). |

> [!IMPORTANT]
> **C Tactical Solver Bit-Masking Note for Native C++ Bots:**
> If a native C++ bot links `game.c` (`-DBP_NATIVE_ML_BRIDGE`) and calls `bp_env_try_solver()` / `wasm_game_try_solver()`, strip non-move metadata flags before sending `moveId` on the wire:
> - **Tak (`games/tak/game.c:518`):** Clear bit 29 (`mv = raw & ~0x20000000u`).
> - **Santorini (`games/santorini/game.c:398`):** Mask to 16 bits (`mv = raw & 0xFFFFu`).
> - **Hex 9×9 / 11×11 (`games/hex9/game.c`):** If `raw >= CELLS`, subtract `CELLS` (`mv = raw >= CELLS ? raw - CELLS : raw`).

---

## 7. External Bot Bridge (`bp_bot_bridge`) & Browser Pairing (`bplocal1_` / `bpbot1_`)

The standalone C++20 companion binary `bp_bot_bridge` (`//engine/net:bp_bot_bridge`) connects local engine subprocesses (UCI, GTP, Hex GTP, TEI, Othello GTP, or BoardPack NDJSON) to BoardPack matches on `/boardpack/match/1`.

### 7.1 Browser External Bridge Bot Seat (Host & Guest)
Both Host (`Create Room`) and Guest (`Join`) can select **External Bridge Bot** as their seat controller:
- **Wire Representation:** Advertises `seatType: "native_bot"` on `/boardpack/match/1` while keeping `localController: "bridge_bot"` locally (`isLocal: true`, `isAi: true`, UI badge `⚡ <engineName>`) so manual board clicks stay locked during bot turns while browser controls remain active.
- **Dual-Transport Pairing (default Local WS, optional Encrypted iroh QUIC):**
  - **Mode A — Local Loopback WebSocket (`bplocal1_` / `ws://127.0.0.1:<port>#token=<hex>`, default):** Binds strictly to `127.0.0.1` (`SO_EXCLUSIVEADDRUSE` on Windows), rejects non-loopback `Host` headers (`403`), requires RFC 6455 §5.1 masked client frames (`1002` otherwise), enforces a 5s `BRIDGE_AUTH` deadline with constant-time secret verification, and accepts ephemeral ports `1024..65535` (UI default range `42000..59999`). Note: `engine/sdk/bundler.py` permits only literal/template `ws://127.0.0.1` URLs in JS and blocks all `ws://` inside `.wasm` and all `http://` or non-loopback `ws://` hosts.
  - **Mode B — Encrypted iroh QUIC (`bpbot1_`, for Safari/HTTPS/remote):** Uses `/boardpack/match/1` with `BRIDGE_HELLO` → `BRIDGE_WELCOME`, constant-time secret verification, `gameId` matching, and the same SSRF / official-`n0` relay validation rules as `bp1_` tickets. Both Host and Guest reject any incoming connection that does not start with a valid `BRIDGE_HELLO v1`.
- **Pairing Token Schemas (`MAX_TICKET_CHARS = 512`, `base64url` unpadded UTF-8 JSON):**
  - **`bplocal1_<base64url>`:** `{ "v": 1, "g": "<gameId>", "p": 42000, "t": "<32-char lowercase hex secret>" }` (equivalent URL form: `ws://127.0.0.1:<port>#token=<hex>`).
  - **`bpbot1_<base64url>`:** `{ "v": 1, "g": "<gameId>", "id": "<64-hex EndpointId>", "r": "<canonical https:// relay URL/>", "t": "<32-char lowercase hex secret>", "pk": 0|1 }` (`pk: 1` only for official `n0` relays with Pkarr enabled).
- **Bridge Session Messages:** `BRIDGE_AUTH` / `BRIDGE_READY` (Local WS), `BRIDGE_HELLO` / `BRIDGE_WELCOME` (iroh), `BRIDGE_INIT`, `BRIDGE_THINK`, `BRIDGE_MOVE`, `BRIDGE_SYNC`, `BRIDGE_CANCEL`, `BRIDGE_GAME_OVER`, `BRIDGE_ERROR`, `BRIDGE_RESIGN`, `BRIDGE_PING` / `BRIDGE_PONG`.
- **UX & Gating:** Host `▶ Start Match` blocks until the bridge connects. Mid-turn disconnects preserve the seat and replay `BRIDGE_INIT` + `BRIDGE_THINK` on reconnect; `BRIDGE_RESIGN` runs normal resignation. Draw and Takeback offers are forwarded to the **browser UI** for `bridge_bot` seats (`shouldAutoDeclineOffer('bridge_bot') === false`), whereas headless native bots auto-decline them.
- **Strict Zero-Fallback Failure Policy:** Unlike sandboxed Web Worker bots (Section 5), `bp_bot_bridge`, `bridge_protocols`, and `ExternalBridgeBotRunner` **NEVER** auto-play `legalMoves[0]`. Engine crashes, timeouts, malformed output, or illegal moves emit `BRIDGE_ERROR` (e.g., `ILLEGAL_MOVE`) and halt cleanly.

### 7.2 `bp_bot_bridge` Modes & CLI Reference

Specify **exactly one** connection mode:

| Mode | Invocation | Behavior |
|---|---|---|
| **1. Browser-Paired** | `--pair <bplocal1_...\|bpbot1_...\|ws://127.0.0.1:<port>#token=<hex>>` or `--listen [--port N] [--token 32HEX] --game <id>` | Connects to (or listens on `127.0.0.1` for) a browser `bridge_bot` seat via Local WS or encrypted iroh QUIC. `--listen` prints both `ws://127.0.0.1:<port>#token=<hex>` and `bplocal1_...` for pasting into the browser pairing modal. |
| **2. Direct Headless Guest** | `--join <bp1_...\|#join=bp1_...>` (or positional `<bp1_...>`) or `--peer <64hex> --relay <https://...> --game <id>` | Joins an existing `/boardpack/match/1` room directly as `seatType: "native_bot"`. Gates moves strictly on `matchStarted` / `MATCH_START`, resyncs on `TAKEBACK_APPLIED`, auto-declines Draw/Takeback offers, and stops reconnecting on `4005 ERR_SESSION_SUPERSEDED`. |
| **3. Direct Headless Host** | `--host --game <id> [...]` | Hosts an authoritative `/boardpack/match/1` room (prints `bp1_...` and `#join=bp1_...`), handles concurrent `PROBE` → `ROOM_STATUS`, Guest + Spectator slots, Fair Play chat isolation, `4005`/`4006`/`4007` enforcement, and Othello 380 ms `-1` auto-pass. |

**Common Flags:**
- `--protocol <ndjson|uci|gtp|hex-gtp|tei|othello-gtp|auto>` (`auto` maps `chess→uci`, `go*→gtp`, `hex*→hex-gtp`, `tak→tei`, `othello→othello-gtp`, others→`ndjson`)
- `--cmd "<command...>"`, `--arg <arg>` (or `-- <args...>`), `--name <displayName>`
- `--uci-opt KEY=VALUE` (repeatable), `--timeout-ms <N>` (`>= 0`)

**Mode-Specific Flags:**
- Paired (`--listen`): `--port <0|1024..65535>`, `--token <32-hex>`, `--game <id>` (also required when `--pair` uses a `ws://` URL)
- Headless Guest: `--auto-rematch`
- Headless Host: `--side <1|2>`, `--clock <untimed|mins+inc_sec>` (e.g. `3+2`), `--go-rules <chinese|japanese>`, `--policy <fair|open>`, `--relay <auto|use1-1|usw1-1|euc1-1|aps1-1|use1-1-staging|euc1-1-staging|https://...>`, `--allow-spectators <1|0>`, `--max-spectators <1..N>`, `--allow-ai <1|0>`, `--pkarr <1|0>`, `--wait-start`, `--exit-after-match`

**Examples:**
```sh
# 1a. Browser-paired via Local WS token (copy bplocal1_... from browser pairing modal)
bp_bot_bridge --pair bplocal1_... --protocol uci --cmd stockfish --uci-opt Threads=2

# 1b. Browser-paired listener (paste printed ws:// URL or bplocal1_... into browser)
bp_bot_bridge --listen --port 42100 --game go9 --protocol gtp --cmd katago --arg gtp

# 1c. Browser-paired via encrypted iroh QUIC (Safari / HTTPS / remote)
bp_bot_bridge --pair bpbot1_... --protocol tei --cmd ./tak_engine

# 2. Direct headless Guest joining a match ticket
bp_bot_bridge --join bp1_... --protocol gtp --cmd katago --arg gtp --auto-rematch

# 3. Direct headless Host publishing a bp1_ invite ticket
bp_bot_bridge --host --game chess --protocol uci --cmd stockfish --side 1 --clock 3+2 --policy fair --relay use1-1
```

### 7.3 Supported Engine Protocols & Games

All 10 games recognized by `bp_bot_bridge` (`othello`, `chess`, `go9`, `go13`, `go19`, `hex9`, `hex11`, `connect4`, `tak`, `santorini`) are supported via the 6 adapters in `engine/net/bridge_protocols/`:

| Protocol Flag | Adapter | Supported Games | Key Protocol / Encoding Notes |
|---|---|---|---|
| `ndjson` | `kNdjson` | All 10 games (`othello`, `chess`, `go9`, `go13`, `go19`, `hex9`, `hex11`, `connect4`, `tak`, `santorini`) | Line-delimited JSON mirroring BoardPack Bot Protocol v1 (`init`, `think`, `sync`, `game_over`, `error`, `quit` → `move` / `resign`); stale `reqId` filtering. |
| `uci` | `kUci` | `chess` | `uci`/`uciok`, `setoption`, `isready`/`readyok`, `ucinewgame`, `position startpos moves ...`, `go wtime/btime/winc/binc` (or `movetime`), `stop`, `bestmove`. Matches `bestmove` against legal moves to restore exact `uint16` `fl` flags (castling, EP, double pawn, promotions). |
| `gtp` | `kGtp` | `go9`, `go13`, `go19` | `name`, `boardsize N`, `clear_board`, `komi` (`7.5` Chinese / `6.5` Japanese), best-effort `kgs-rules`, `time_settings`/`time_left`, incremental `play` + `clear_board` replay on takeback/desync, `genmove` (`A..H, J..T`, `pass`, `resign`). |
| `hex-gtp` | `kHexGtp` | `hex9`, `hex11` | `name`, `boardsize 9\|11`, `clear_board`, `play`/`genmove` over `a1..k11` (includes `i`), mapping `swap-pieces`/`swap` ↔ `moveId = -2` on ply 1; incremental `play` + replay on takeback. |
| `tei` | `kTei` | `tak` | `tei`/`teiok`, `isready`/`readyok`, `teinewgame 5`, `position startpos moves <PTN...>`, `go`, `stop`, `bestmove <PTN>`. Bidirectional PTN ↔ 25-bit Place/Slide `moveId` including ply 0–1 opening swap. |
| `othello-gtp` | `kOthelloGtp` | `othello` | `name`, best-effort `boardsize 8`, `clear_board`, `play`/`genmove` over `a1..h8`, mapping `pass`/`ps` ↔ `moveId = -1` when forced auto-pass applies. |
