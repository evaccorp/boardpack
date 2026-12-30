// =============================================================================
// BoardPack Bot Protocol v1 :: Reference Greedy Tactical Demo Bot (All 8 Games)
// Runs inside BoardPack's Opaque-Origin Sandboxed Web Worker (zero DOM/network).
//
// Wire messages received from host via self.onmessage:
//   1. { type: 'init', protocolVersion: 1, gameId, rows, cols, side, unsignedMoves }
//   2. { type: 'think', reqId, ply, turn, moveHistory, legalMoves, stateHash,
//        clockMs, opponentClockMs, state }
// Response posted via self.postMessage:
//   { type: 'move', reqId, moveId }
// =============================================================================
'use strict';

let botCfg = {
  gameId: 'othello',
  rows: 8,
  cols: 8,
  side: 1,
  unsignedMoves: false,
};

// Othello 8x8 static positional weights (corners +100, X-squares -35, C-squares -15)
const OTHELLO_WEIGHTS = [
  100, -18,  16,   8,   8,  16, -18, 100,
  -18, -36,  -4,  -3,  -3,  -4, -36, -18,
   16,  -4,  10,   4,   4,  10,  -4,  16,
    8,  -3,   4,   2,   2,   4,  -3,   8,
    8,  -3,   4,   2,   2,   4,  -3,   8,
   16,  -4,  10,   4,   4,  10,  -4,  16,
  -18, -36,  -4,  -3,  -3,  -4, -36, -18,
  100, -18,  16,   8,   8,  16, -18, 100,
];

const CHESS_PIECE_VALUE = [100, 320, 330, 500, 900, 20000, 0];

function c4CheckWinAfterDrop(board, heights, col, side) {
  const R = 6, C = 7;
  if (!board || !heights || col < 0 || col >= C || heights[col] >= R) return false;
  const r0 = R - 1 - heights[col];
  const dirs = [[0, 1], [1, 0], [1, 1], [1, -1]];
  for (let d = 0; d < dirs.length; d++) {
    const dr = dirs[d][0], dc = dirs[d][1];
    let count = 1;
    for (let s = -1; s <= 1; s += 2) {
      let r = r0 + dr * s, c = col + dc * s;
      while (r >= 0 && r < R && c >= 0 && c < C && board[r * C + c] === side) {
        count++;
        r += dr * s;
        c += dc * s;
      }
    }
    if (count >= 4) return true;
  }
  return false;
}

function chooseOthelloMove(legalMoves, state) {
  let bestMv = legalMoves[0];
  let bestScore = -1e9;
  for (let i = 0; i < legalMoves.length; i++) {
    const mv = legalMoves[i];
    if (mv < 0 || mv >= 64) return mv;
    const sc = OTHELLO_WEIGHTS[mv] + ((i * 7) % 3);
    if (sc > bestScore) {
      bestScore = sc;
      bestMv = mv;
    }
  }
  return bestMv;
}

function chooseChessMove(legalMoves, state) {
  const mb = state && Array.isArray(state.mailbox) ? state.mailbox : null;
  let bestMv = legalMoves[0];
  let bestScore = -1e9;

  for (let i = 0; i < legalMoves.length; i++) {
    const mv = legalMoves[i] >>> 0;
    const fr = mv & 63;
    const to = (mv >>> 6) & 63;
    const fl = (mv >>> 12) & 15;
    let sc = 0;

    // Promotions (flags 8..15; low 2 bits: 0=N, 1=B, 2=R, 3=Q)
    if ((fl & 8) !== 0) {
      const promoIdx = fl & 3;
      sc += [320, 330, 500, 920][promoIdx];
    }
    // Captures (flag bit 2)
    if ((fl & 4) !== 0) {
      if (fl === 5) {
        sc += 110; // En passant
      } else if (mb && mb[to] !== undefined && mb[to] !== 6) {
        const victimPt = mb[to] & 7;
        const attackerPt = (mb[fr] !== undefined && mb[fr] !== 6) ? (mb[fr] & 7) : 0;
        sc += CHESS_PIECE_VALUE[victimPt] * 10 - CHESS_PIECE_VALUE[attackerPt];
      } else {
        sc += 250;
      }
    }
    // Castling bonus
    if (fl === 2 || fl === 3) sc += 75;

    // Centrality preference
    const tr = to >>> 3, tf = to & 7;
    const centerDist = Math.abs(tr - 3.5) + Math.abs(tf - 3.5);
    sc += Math.round((7 - centerDist) * 6);

    if (sc > bestScore) {
      bestScore = sc;
      bestMv = legalMoves[i];
    }
  }
  return bestMv;
}

function chooseConnect4Move(legalMoves, state, turn) {
  const board = state && state.board;
  const heights = state && state.heights;
  const opp = 3 - (turn || 1);

  // 1. Immediate 1-ply Connect Four win
  for (const col of legalMoves) {
    if (c4CheckWinAfterDrop(board, heights, col, turn)) return col;
  }
  // 2. Immediate forced block against opponent 4-in-a-row
  for (const col of legalMoves) {
    if (c4CheckWinAfterDrop(board, heights, col, opp)) return col;
  }
  // 3. Center-column preference
  const order = [3, 2, 4, 1, 5, 0, 6];
  for (const pref of order) {
    if (legalMoves.includes(pref)) return pref;
  }
  return legalMoves[0];
}

function chooseHexMove(legalMoves, N, state) {
  // Take Pie-Rule SWAP (-2) if opponent opened dead-center!
  if (legalMoves.includes(-2) && state && Number.isInteger(state.lastMove)) {
    const lr = Math.floor(state.lastMove / N), lc = state.lastMove % N;
    const mid = (N - 1) / 2;
    if (Math.abs(lr - mid) <= 1.2 && Math.abs(lc - mid) <= 1.2) {
      return -2;
    }
  }
  const mid = (N - 1) / 2;
  let best = legalMoves[0], bestDist = 1e9;
  for (const mv of legalMoves) {
    if (mv < 0) continue;
    const r = Math.floor(mv / N), c = mv % N;
    const d = Math.hypot(r - mid, c - mid);
    if (d < bestDist) {
      bestDist = d;
      best = mv;
    }
  }
  return best;
}

function chooseGoMove(legalMoves, N, state, turn) {
  const GO_PASS = N * N;
  if (state && state.passes >= 1) {
    const ahead = turn === 1 ? (state.scoreB > 0) : (state.scoreB < 0);
    if (ahead && legalMoves.includes(GO_PASS)) return GO_PASS;
  }
  const mid = (N - 1) / 2;
  let best = legalMoves[0], bestScore = -1e9;
  for (const mv of legalMoves) {
    if (mv === GO_PASS) continue;
    const r = Math.floor(mv / N), c = mv % N;
    const edgeDist = Math.min(r, N - 1 - r, c, N - 1 - c);
    const centerDist = Math.hypot(r - mid, c - mid);
    // Prefer 3rd/4th line points over 1st-line edge crawls
    const sc = (edgeDist >= 2 ? 30 : edgeDist * 10) - centerDist * 3;
    if (sc > bestScore) {
      bestScore = sc;
      best = mv;
    }
  }
  return best;
}

function chooseTakMove(legalMoves, ply) {
  let best = legalMoves[0], bestScore = -1e9;
  for (const mv of legalMoves) {
    const u = mv >>> 0;
    const isSlide = ((u >>> 24) & 1) === 1;
    let sc = 0;
    if (!isSlide) {
      const sq = u & 31;
      const pt = (u >>> 16) & 3;
      const r = Math.floor(sq / 5), c = sq % 5;
      const centerDist = Math.abs(r - 2) + Math.abs(c - 2);
      if (ply < 2) {
        // Opening swap: place opponent's flat in a corner!
        sc = centerDist * 15;
      } else {
        sc = (4 - centerDist) * 10 + (pt === 2 && ply >= 6 ? 22 : (pt === 0 ? 14 : -8));
      }
    } else {
      const cnt = (u >>> 7) & 7;
      sc = 16 + cnt * 3;
    }
    if (sc > bestScore) {
      bestScore = sc;
      best = mv;
    }
  }
  return best;
}

function chooseSantoriniMove(legalMoves, state) {
  const levels = state && state.levels;
  let best = legalMoves[0], bestScore = -1e9;
  for (const mv of legalMoves) {
    const u = mv >>> 0;
    const isStep = ((u >>> 15) & 1) === 1;
    if (!isStep) {
      const sq = u & 31;
      const r = Math.floor(sq / 5), c = sq % 5;
      const sc = 10 - (Math.abs(r - 2) + Math.abs(c - 2)) * 2;
      if (sc > bestScore) { bestScore = sc; best = mv; }
      continue;
    }
    const fr = u & 31;
    const to = (u >>> 5) & 31;
    const bld = (u >>> 10) & 31;
    // bld === 31 (SAN_NO_BUILD) means stepping onto Level 3 -> instant victory!
    if (bld === 31) return mv;

    let sc = 0;
    if (levels) {
      const hFr = levels[fr] || 0;
      const hTo = levels[to] || 0;
      const hBld = levels[bld] || 0;
      sc += (hTo - hFr) * 45 + hTo * 20;
      if (hBld === 2 && hTo === 2) sc += 30; // Build L3 next to our L2 builder
      else if (hBld === 3) sc += 18;         // Dome cap defense
      else sc += hBld * 6;
    }
    const r = Math.floor(to / 5), c = to % 5;
    sc -= (Math.abs(r - 2) + Math.abs(c - 2)) * 2;
    if (sc > bestScore) {
      bestScore = sc;
      best = mv;
    }
  }
  return best;
}

function selectMove(msg) {
  const legal = Array.isArray(msg.legalMoves) ? msg.legalMoves : [];
  if (legal.length === 0) return null;
  if (legal.length === 1) return legal[0];

  const g = botCfg.gameId;
  if (g === 'othello') return chooseOthelloMove(legal, msg.state);
  if (g === 'chess') return chooseChessMove(legal, msg.state);
  if (g === 'connect4') return chooseConnect4Move(legal, msg.state, msg.turn);
  if (g === 'hex9') return chooseHexMove(legal, 9, msg.state);
  if (g === 'hex11' || g === 'hexode') return chooseHexMove(legal, 11, msg.state);
  if (g === 'go9') return chooseGoMove(legal, 9, msg.state, msg.turn);
  if (g === 'go13') return chooseGoMove(legal, 13, msg.state, msg.turn);
  if (g === 'go19') return chooseGoMove(legal, 19, msg.state, msg.turn);
  if (g === 'tak') return chooseTakMove(legal, msg.ply || 0);
  if (g === 'santorini') return chooseSantoriniMove(legal, msg.state);
  return legal[0];
}

if (typeof self !== 'undefined' && typeof self.postMessage === 'function') {
  self.onmessage = (ev) => {
    const msg = ev.data;
    if (!msg || typeof msg !== 'object') return;
    if (msg.type === 'init') {
      botCfg = {
        gameId: String(msg.gameId || 'othello'),
        rows: Number(msg.rows || 8),
        cols: Number(msg.cols || 8),
        side: Number(msg.side || 1),
        unsignedMoves: Boolean(msg.unsignedMoves),
      };
      return;
    }
    if (msg.type === 'think') {
      const moveId = selectMove(msg);
      self.postMessage({ type: 'move', reqId: msg.reqId, moveId });
    }
  };
}

if (typeof module === 'object' && module.exports) {
  module.exports = {
    initBot: (cfg) => { botCfg = Object.assign({}, botCfg, cfg); },
    selectMove,
  };
}
