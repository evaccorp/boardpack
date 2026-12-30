// =============================================================================
// BoardPack :: Physical Othello 8x8 Board Adapter (MarsV4 .mars WASM+WebGL2)
// =============================================================================
window.BoardAdapter = (() => {
  const FILES = ['A','B','C','D','E','F','G','H'];
  let W, cfg, mountEl, cbs;
  let blackBB = 0n, whiteBB = 0n, turn = 1, histPly = 0; // 1=Black, 2=White
  let cells = [], feltEl = null;
  let pendingAnim = null;
  let snapAllNext = false;
  const animTimers = new Map();

  function clearCellAnim(sq) {
    const t = animTimers.get(sq);
    if (t) { clearTimeout(t); animTimers.delete(sq); }
    const c = cells[sq];
    if (c) {
      c.sqEl.classList.remove('just-placed', 'flipping');
      c.sqEl.style.removeProperty('--flip-delay');
    }
  }
  function clearAllAnims() {
    for (let i = 0; i < 64; i++) clearCellAnim(i);
    pendingAnim = null;
  }

  const lo32 = (x) => Number(x & 0xFFFFFFFFn) >>> 0;
  const hi32 = (x) => Number((x >> 32n) & 0xFFFFFFFFn) >>> 0;
  const bit64 = (sq) => 1n << BigInt(sq);
  const hex64 = (x) => (hi32(x) >>> 0).toString(16).padStart(8, '0') + (lo32(x) >>> 0).toString(16).padStart(8, '0');
  function popcnt64(x) { let c = 0, v = x; while (v) { v &= v - 1n; c++; } return c; }

  function legalBB(my, opp) {
    const ptr = W.wasm_legal_moves(lo32(my), hi32(my), lo32(opp), hi32(opp));
    const u = new Uint32Array(W.memory.buffer, ptr, 2);
    return (BigInt(u[1]) << 32n) | BigInt(u[0]);
  }
  function flipsBB(my, opp, sq) {
    const ptr = W.wasm_flips(lo32(my), hi32(my), lo32(opp), hi32(opp), sq);
    const u = new Uint32Array(W.memory.buffer, ptr, 2);
    return (BigInt(u[1]) << 32n) | BigInt(u[0]);
  }
  function myOpp() { return turn === 1 ? [blackBB, whiteBB] : [whiteBB, blackBB]; }

  function formatMove(sq) {
    if (sq < 0 || sq >= 64) return 'PASS';
    return FILES[sq & 7] + ((sq >> 3) + 1);
  }

  function clearFlipPreview() {
    for (let i = 0; i < cells.length; i++) cells[i].sqEl.classList.remove('will-flip');
  }
  function clearSelection() {
    clearFlipPreview();
  }
  function previewFlips(sq) {
    clearFlipPreview();
    if (!cbs.isHumanTurn()) return;
    if (!Number.isInteger(sq) || sq < 0 || sq >= 64) return;
    const [my, opp] = myOpp();
    if (((my | opp) & bit64(sq)) !== 0n) return;
    const fl = flipsBB(my, opp, sq);
    if (!fl) return;
    for (let i = 0; i < 64; i++) {
      if ((fl & bit64(i)) !== 0n) cells[i].sqEl.classList.add('will-flip');
    }
  }

  function init(wasm, config, mount, callbacks) {
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    mountEl.innerHTML =
      '<div class="grid-frame">' +
        '<div class="coord-row top" id="otCT" style="grid-template-columns:repeat(8,1fr)"></div>' +
        '<div class="coord-col left" id="otCL" style="grid-template-rows:repeat(8,1fr)"></div>' +
        '<div class="board-well"><div class="board-felt" id="otFelt" role="grid" aria-label="Othello 8x8 board">' +
          '<div class="star-dot tl"></div><div class="star-dot tr"></div>' +
          '<div class="star-dot bl"></div><div class="star-dot br"></div>' +
        '</div></div>' +
        '<div class="coord-col right" id="otCR" style="grid-template-rows:repeat(8,1fr)"></div>' +
        '<div class="coord-row bottom" id="otCB" style="grid-template-columns:repeat(8,1fr)"></div>' +
      '</div>';

    const cT = mountEl.querySelector('#otCT'), cB = mountEl.querySelector('#otCB');
    const cL = mountEl.querySelector('#otCL'), cR = mountEl.querySelector('#otCR');
    for (let i = 0; i < 8; i++) {
      const f = FILES[i], rk = String(i + 1);
      for (const el of [cT, cB]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = f; el.appendChild(d); }
      for (const el of [cL, cR]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = rk; el.appendChild(d); }
    }

    feltEl = mountEl.querySelector('#otFelt');
    cells = [];
    for (let sq = 0; sq < 64; sq++) {
      const r = sq >> 3, c = sq & 7;
      const sqEl = document.createElement('div');
      sqEl.className = 'sq';
      sqEl.dataset.sq = String(sq);
      sqEl.dataset.row = String(r);
      sqEl.dataset.col = String(c);

      const pip = document.createElement('div'); pip.className = 'legal-pip';
      const ghost = document.createElement('div'); ghost.className = 'ghost-disc black';
      const stage = document.createElement('div'); stage.className = 'disc-stage';
      const disc = document.createElement('div'); disc.className = 'disc';
      const fB = document.createElement('div'); fB.className = 'disc-face black';
      const fW = document.createElement('div'); fW.className = 'disc-face white';
      disc.appendChild(fB); disc.appendChild(fW); stage.appendChild(disc);
      const pin = document.createElement('div'); pin.className = 'last-pin';
      const mind = document.createElement('div'); mind.className = 'mind-badge';
      const mindPct = document.createElement('div'); mindPct.className = 'mind-pct';
      const mindQ = document.createElement('div'); mindQ.className = 'mind-q';
      mind.appendChild(mindPct); mind.appendChild(mindQ);

      sqEl.appendChild(pip); sqEl.appendChild(ghost); sqEl.appendChild(stage);
      sqEl.appendChild(pin); sqEl.appendChild(mind);
      sqEl.addEventListener('click', () => cbs.onHumanMove(sq));
      sqEl.addEventListener('mouseenter', () => previewFlips(sq));
      sqEl.addEventListener('mouseleave', clearFlipPreview);
      feltEl.appendChild(sqEl);
      cells.push({ sqEl, ghost, disc, mind, mindPct, mindQ });
    }
    reset();
  }

  function reset() {
    blackBB = bit64(28) | bit64(35);
    whiteBB = bit64(27) | bit64(36);
    turn = 1;
    histPly = 0;
    clearAllAnims();
    snapAllNext = true;
    clearFlipPreview();
  }

  function getStateHash() {
    const ptr = W.wasm_othello_hash(lo32(blackBB), hi32(blackBB), lo32(whiteBB), hi32(whiteBB), turn >>> 0, histPly >>> 0);
    const u = new Uint32Array(W.memory.buffer, ptr, 2);
    return (u[1] >>> 0).toString(16).padStart(8, '0') + (u[0] >>> 0).toString(16).padStart(8, '0');
  }

  function getState() {
    const [my, opp] = myOpp();
    const leg = legalBB(my, opp);
    const oppLeg = legalBB(opp, my);
    const bc = popcnt64(blackBB), wc = popcnt64(whiteBB);
    const empty = 64 - bc - wc;
    const terminal = (leg === 0n && oppLeg === 0n);
    const legalMoves = [];
    if (!terminal) {
      if (leg === 0n) legalMoves.push(-1); // forced pass
      else { for (let i = 0; i < 64; i++) if ((leg & bit64(i)) !== 0n) legalMoves.push(i); }
    }
    let winner = 0, goTitle = 'Draw Game', goSub = 'Both sides finished dead even.';
    if (terminal) {
      if (bc > wc) { winner = 1; goTitle = 'Black Wins'; goSub = `Black claimed a +${bc - wc} disc victory.`; }
      else if (wc > bc) { winner = 2; goTitle = 'White Wins'; goSub = `White claimed a +${wc - bc} disc victory.`; }
    }
    const board = new Int8Array(64);
    for (let i = 0; i < 64; i++) {
      const b = bit64(i);
      board[i] = (blackBB & b) !== 0n ? 1 : ((whiteBB & b) !== 0n ? 2 : 0);
    }
    return {
      turn, ply: 60 - empty, empty,
      board,
      blackBB: hex64(blackBB),
      whiteBB: hex64(whiteBB),
      p1Score: bc, p2Score: wc,
      metaTag: `${empty} empty`,
      terminal, winner,
      goTitle, goScore: `${bc} — ${wc}`, goSub,
      legalMoves,
      autoPass: (!terminal && leg === 0n),
      specialBtn: null,
      statusHint: '',
    };
  }

  function playMove(sq) {
    if (!Number.isInteger(sq)) return { ok: false };
    const [my, opp] = myOpp();
    if (sq === -1) {
      if (legalBB(my, opp) !== 0n || legalBB(opp, my) === 0n) return { ok: false };
      turn = 3 - turn;
      histPly++;
      pendingAnim = null;
      clearFlipPreview();
      return { ok: true, notation: 'PASS', flippedCount: 0, soundType: 'pass' };
    }
    if (sq < 0 || sq >= 64) return { ok: false };
    if (((my | opp) & bit64(sq)) !== 0n) return { ok: false };
    const fl = flipsBB(my, opp, sq);
    if (!fl) return { ok: false };
    clearFlipPreview();
    const pr = sq >> 3, pc = sq & 7;
    const flippedList = [];
    for (let i = 0; i < 64; i++) {
      if ((fl & bit64(i)) !== 0n) {
        const dist = Math.max(Math.abs((i >> 3) - pr), Math.abs((i & 7) - pc));
        flippedList.push({ sq: i, delay: 52 + (dist - 1) * 56 });
      }
    }
    flippedList.sort((a, b) => a.delay - b.delay);
    pendingAnim = { placedSq: sq, flipped: new Map(flippedList.map(x => [x.sq, x.delay])) };

    const nMy = my | bit64(sq) | fl;
    const nOpp = opp & ~fl;
    if (turn === 1) { blackBB = nMy; whiteBB = nOpp; }
    else { whiteBB = nMy; blackBB = nOpp; }
    turn = 3 - turn;
    histPly++;
    return {
      ok: true,
      notation: formatMove(sq),
      flippedCount: flippedList.length,
      soundType: 'place',
      soundMeta: { flipDelays: flippedList.map(x => x.delay) },
      fxHandled: true,
    };
  }

  function replayHistory(moveIds) {
    reset();
    let applied = 0;
    let ok = true;
    for (const mv of moveIds) {
      const r = playMove(mv);
      if (!r || !r.ok) { ok = false; break; }
      applied++;
    }
    clearAllAnims();
    snapAllNext = true;
    return { ok, applied };
  }

  function render(state, uiCtx) {
    feltEl.classList.toggle('show-mind', !!uiCtx.showMind);
    if (!uiCtx.humanCanAct || state.terminal) clearFlipPreview();
    const anim = pendingAnim;
    pendingAnim = null;
    const snap = snapAllNext;
    snapAllNext = false;
    const legSet = new Set(state.legalMoves);
    const ghostCls = state.turn === 1 ? 'black' : 'white';
    for (let sq = 0; sq < 64; sq++) {
      const c = cells[sq];
      const b = bit64(sq);
      const isB = (blackBB & b) !== 0n;
      const isW = (whiteBB & b) !== 0n;
      const has = isB || isW;
      c.sqEl.classList.toggle('has-disc', has);

      if (snap) {
        c.disc.classList.add('no-anim');
        if (has) c.disc.classList.toggle('is-white', isW);
        void c.disc.offsetWidth;
        c.disc.classList.remove('no-anim');
      } else if (anim && anim.placedSq === sq && has) {
        // Snap newly placed disc face immediately (no 180deg spin), then play drop-pop!
        clearCellAnim(sq);
        c.disc.classList.add('no-anim');
        c.disc.classList.toggle('is-white', isW);
        void c.disc.offsetWidth;
        c.disc.classList.remove('no-anim');
        c.sqEl.classList.add('just-placed');
        animTimers.set(sq, setTimeout(() => clearCellAnim(sq), 280));
        if (cbs && cbs.fx) {
          cbs.fx.burstEl(c.sqEl, {
            count: 9,
            colors: isW ? ['#fffaf0', '#fae09c', '#7cebb0'] : ['#fae09c', '#7cebb0', '#d8d0c4'],
            speed: 1.45, size: 2.5, life: 410, shape: 'mixed',
          });
        }
      } else if (anim && anim.flipped.has(sq) && has) {
        // Staggered radial 3D wave flip with mid-air hop & golden ring glint!
        // Snap disc cleanly to its pre-flip face before starting the new wave so rapid re-flips never freeze sideways.
        const delay = anim.flipped.get(sq);
        clearCellAnim(sq);
        c.disc.classList.add('no-anim');
        c.disc.classList.toggle('is-white', !isW);
        void c.sqEl.offsetWidth;
        c.disc.classList.remove('no-anim');
        c.sqEl.style.setProperty('--flip-delay', delay + 'ms');
        c.sqEl.classList.add('flipping');
        void c.sqEl.offsetWidth;
        c.disc.classList.toggle('is-white', isW);
        animTimers.set(sq, setTimeout(() => clearCellAnim(sq), delay + 560));
        if (cbs && cbs.fx) {
          cbs.fx.burstEl(c.sqEl, {
            delay: delay + 95,
            count: 6,
            colors: isW ? ['#fffaf0', '#fae09c', '#7cebb0'] : ['#fae09c', '#7cebb0', '#c8c4bc'],
            speed: 1.35, size: 2.4, life: 420, shape: 'diamond',
          });
        }
      } else if (has) {
        c.disc.classList.toggle('is-white', isW);
      }
      const isLeg = !state.terminal && uiCtx.humanCanAct && legSet.has(sq);
      c.sqEl.classList.toggle('legal', isLeg);
      c.ghost.className = 'ghost-disc ' + ghostCls;
      c.sqEl.classList.toggle('last-move', uiCtx.lastMove === sq);
      c.sqEl.classList.toggle('hint-sq', uiCtx.hintMove === sq);

      const md = uiCtx.mindMap ? uiCtx.mindMap.get(sq) : null;
      if (!state.terminal && md && legSet.has(sq)) {
        c.mind.classList.add('has-data');
        const pct = Math.round(md.share * 100);
        c.mindPct.textContent = pct >= 1 ? (pct + '%') : '<1%';
        const qPct = Math.round((md.q + 1) * 50);
        c.mindQ.textContent = qPct + '%';
        const alpha = (0.24 + 0.60 * Math.min(1, md.share * 2.2)).toFixed(2);
        const hue = Math.round(Math.max(0, Math.min(130, 65 + md.q * 65)));
        c.mind.style.background = `hsla(${hue}, 70%, 38%, ${alpha})`;
        c.mind.style.border = md.isBest ? '1.8px solid #f2cf88' : '1px solid rgba(255,255,255,0.22)';
      } else {
        c.mind.classList.remove('has-data');
        c.mind.style.background = '';
        c.mind.style.border = '';
      }
    }
  }

  function prepareMctsReset(reuse, wasmInst) {
    const ww = wasmInst || W;
    const [my, opp] = myOpp();
    return ww.wasm_mcts_reset_root(lo32(my), hi32(my), lo32(opp), hi32(opp), reuse ? 1 : 0);
  }

  function prepareRootEval(wasmInst) {
    const ww = wasmInst || W;
    const [my, opp] = myOpp();
    ww.wasm_set_batch_board(0, lo32(my), hi32(my), lo32(opp), hi32(opp));
    ww.wasm_prepare_batch(1);
  }

  function peekMcts(useLcb, wasmInst) {
    const ww = wasmInst || W;
    if (typeof ww.wasm_mcts_peek_root !== 'function') return 0;
    const [my, opp] = myOpp();
    return ww.wasm_mcts_peek_root(lo32(my), hi32(my), lo32(opp), hi32(opp), useLcb ? 1 : 0);
  }

  function evalRootPriors(wasmInst) {
    const ww = wasmInst || W;
    if (typeof ww.wasm_mcts_eval_root_priors !== 'function') return 0;
    const [my, opp] = myOpp();
    return ww.wasm_mcts_eval_root_priors(lo32(my), hi32(my), lo32(opp), hi32(opp));
  }

  function trySolver(solverMode, state, evalOneFn) {
    if (solverMode <= 0 || state.empty > solverMode) return { found: false };
    const [my, opp] = myOpp();
    const isExact = (state.empty <= Math.min(solverMode, 16));
    const wdlOnly = isExact ? 0 : 1;
    // Order root moves with MarsV4 neural policy first
    prepareRootEval();
    evalOneFn();
    const ptr = W.wasm_solve_endgame(lo32(my), hi32(my), lo32(opp), hi32(opp), wdlOnly, 1, 25000000);
    const s32 = new Int32Array(W.memory.buffer, ptr, 5);
    if (s32[2] !== 1 || s32[0] < 0) return { found: false };
    const score = s32[1];
    const scoreB = (state.turn === 1) ? score : -score;
    const nodes = (s32[3] >>> 0) + (s32[4] >>> 0) * 4294967296;
    const label = wdlOnly
      ? `WDL ${scoreB > 0 ? 'Black Win' : scoreB < 0 ? 'White Win' : 'Draw'} (${nodes.toLocaleString()} nds)`
      : `Exact ${scoreB >= 0 ? '+' : ''}${scoreB} (B) (${nodes.toLocaleString()} nds)`;
    const qSide = wdlOnly ? (score > 0 ? 0.99 : score < 0 ? -0.99 : 0) : Math.max(-0.99, Math.min(0.99, score / 24));
    const evalP1 = (state.turn === 1) ? qSide : -qSide;
    return {
      found: true,
      move: s32[0],
      label,
      evalP1,
      marginText: wdlOnly
        ? (scoreB > 0 ? 'Solved Black Win' : scoreB < 0 ? 'Solved White Win' : 'Solved Draw')
        : `Exact ${scoreB >= 0 ? '+' : ''}${scoreB} discs (B)`,
    };
  }

  function evalFromP1(qSide, state) { return state.turn === 1 ? qSide : -qSide; }

  function formatMargin(mar, qP1, state) {
    const dSide = mar * 64;
    const dB = state.turn === 1 ? dSide : -dSide;
    return (dB >= 0 ? '+' : '') + dB.toFixed(1) + ' discs (B)';
  }

  function runParityTest(gpu) {
    prepareRootEval();
    W.wasm_eval_batch_cpu(1);
    const cpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const cpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const cpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), 64).slice();
    prepareRootEval();
    gpu.evalBatch(1);
    const glErr = gpu.gl.getError();
    const gpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const gpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const gpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), 64);
    let maxD = 0;
    for (let i = 0; i < 64; i++) maxD = Math.max(maxD, Math.abs(gpuLg[i] - cpuLg[i]));
    const dV = Math.abs(gpuVal - cpuVal), dM = Math.abs(gpuMar - cpuMar);
    const pass = (glErr === 0 && dV < 1e-4 && dM < 1e-4 && maxD < 1e-3);
    return {
      pass, glErr,
      summary: `${pass ? 'PASS' : 'DIFF'} · glErr=${glErr} · max|ΔV|=${dV.toExponential(2)} · max|ΔM|=${dM.toExponential(2)} · max|ΔLogit|=${maxD.toExponential(2)}`,
    };
  }

  return {
    init, reset, getState, getStateHash, playMove, replayHistory, render, formatMove, clearSelection,
    prepareMctsReset, prepareRootEval, peekMcts, evalRootPriors, trySolver, evalFromP1, formatMargin, runParityTest,
  };
})();
