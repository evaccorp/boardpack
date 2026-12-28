// =============================================================================
// BoardPack SDK Reference Display Adapter :: Connect Four (6x7)
// =============================================================================
window.BoardAdapter = (() => {
  const R = 6, C = 7, N = 42;
  const COLS = ['1','2','3','4','5','6','7'];
  let W, cfg, mountEl, cbs;
  let hdrEls = [], holeEls = [];
  let hoverCol = -1;
  let cachedState = null;
  let pendingDrop = null;
  const dropTimers = new Map();

  function clearAllDrops() {
    dropTimers.forEach((id) => clearTimeout(id));
    dropTimers.clear();
    for (let i = 0; i < holeEls.length; i++) holeEls[i].el.classList.remove('dropping');
  }

  function clearSelection() {
    hoverCol = -1;
    updateHoverVisuals(false);
  }

  function formatMove(col) {
    if (typeof col !== 'number' || !Number.isInteger(col) || col < 0 || col >= C) return '—';
    return 'Col ' + COLS[col];
  }

  function setHover(c) {
    if (hoverCol === c) return;
    hoverCol = c;
    updateHoverVisuals();
  }

  function updateHoverVisuals(humanCanActOverride) {
    const st = cachedState;
    const canAct = (humanCanActOverride !== undefined)
      ? (!!humanCanActOverride && !!st && !st.terminal)
      : (!!st && !st.terminal && cbs && cbs.isHumanTurn());
    const gCls = st && st.turn === 1 ? 'p1' : 'p2';
    for (let c = 0; c < C; c++) {
      const ok = canAct && st.heights[c] < R;
      if (hdrEls[c]) hdrEls[c].classList.toggle('hovered', ok && hoverCol === c);
    }
    for (let r = 0; r < R; r++) {
      for (let c = 0; c < C; c++) {
        const el = holeEls[r * C + c];
        if (!el) continue;
        const ok = canAct && st.heights[c] < R;
        const dropRow = ok ? (R - 1 - st.heights[c]) : -1;
        el.el.classList.toggle('col-hover', ok && hoverCol === c);
        el.el.classList.toggle('drop-preview', ok && hoverCol === c && r === dropRow);
        el.ghost.className = 'c4-ghost ' + gCls;
      }
    }
  }

  function isWinDrop(board, heights, col, side) {
    if (col < 0 || col >= C || heights[col] >= R) return false;
    const r0 = R - 1 - heights[col];
    const dirs = [[0, 1], [1, 0], [1, 1], [1, -1]];
    for (const [dr, dc] of dirs) {
      let cnt = 1;
      for (let s = -1; s <= 1; s += 2) {
        let r = r0 + dr * s, c = col + dc * s;
        while (r >= 0 && r < R && c >= 0 && c < C && board[r * C + c] === side) {
          cnt++; r += dr * s; c += dc * s;
        }
      }
      if (cnt >= 4) return true;
    }
    return false;
  }

  function init(wasm, config, mount, callbacks) {
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    document.getElementById('boardCabinet')?.classList.add('c4-cabinet');

    mountEl.innerHTML =
      '<div class="c4-stage">' +
        '<div class="c4-dropbar" id="c4Hdr"></div>' +
        '<div class="c4-rack" id="c4Rack" role="grid" aria-label="Connect Four 6x7 board"></div>' +
      '</div>';

    const stage = mountEl.querySelector('.c4-stage');
    const hdr = mountEl.querySelector('#c4Hdr');
    const rack = mountEl.querySelector('#c4Rack');
    stage.addEventListener('pointerleave', () => setHover(-1));
    hdrEls = [];
    for (let c = 0; c < C; c++) {
      const h = document.createElement('div');
      h.className = 'c4-col-hdr';
      h.textContent = COLS[c];
      h.addEventListener('pointerenter', (e) => { if (e.pointerType !== 'touch') setHover(c); });
      h.addEventListener('click', () => cbs.onHumanMove(c));
      hdr.appendChild(h);
      hdrEls.push(h);
    }

    holeEls = [];
    for (let r = 0; r < R; r++) {
      for (let c = 0; c < C; c++) {
        const el = document.createElement('div');
        el.className = 'c4-hole';
        const ghost = document.createElement('div'); ghost.className = 'c4-ghost p1';
        const disc = document.createElement('div'); disc.className = 'c4-disc';
        const mind = document.createElement('div'); mind.className = 'c4-mind-pill';
        el.appendChild(ghost); el.appendChild(disc); el.appendChild(mind);
        el.addEventListener('pointerenter', (e) => { if (e.pointerType !== 'touch') setHover(c); });
        el.addEventListener('click', () => cbs.onHumanMove(c));
        rack.appendChild(el);
        holeEls.push({ el, ghost, mind });
      }
    }
    reset();
  }

  function reset() {
    W.wasm_game_reset();
    clearAllDrops();
    hoverCol = -1;
    pendingDrop = null;
    getState();
  }

  function getState() {
    const s = new Int32Array(W.memory.buffer, W.wasm_game_get_state(), 12 + 2 * N);
    const turn = s[0], ply = s[1], winner = s[2], term = s[3] === 1, lastSq = s[4];
    const heights = new Int32Array(C);
    const legalMoves = [];
    for (let c = 0; c < C; c++) {
      heights[c] = s[5 + c];
      if (!term && heights[c] < R) legalMoves.push(c);
    }
    const board = new Int32Array(N), wmask = new Int32Array(N);
    let p1 = 0, p2 = 0;
    for (let i = 0; i < N; i++) {
      board[i] = s[12 + i];
      wmask[i] = s[12 + N + i];
      if (board[i] === 1) p1++; else if (board[i] === 2) p2++;
    }
    let goTitle = 'Draw Game', goSub = 'The rack filled with no four-in-a-row.';
    if (winner === 1) { goTitle = 'Crimson Connects Four!'; goSub = `Crimson won in ${ply} plies.`; }
    else if (winner === 2) { goTitle = 'Gold Connects Four!'; goSub = `Gold won in ${ply} plies.`; }

    cachedState = {
      turn, ply, winner, lastSq, heights, board, wmask,
      p1Score: p1, p2Score: p2,
      metaTag: `6×7 · ${N - ply} slots open`,
      terminal: term,
      goTitle, goScore: `${p1} — ${p2}`, goSub,
      legalMoves, specialBtn: null, statusHint: '',
    };
    return cachedState;
  }

  function playMove(col) {
    if (typeof col !== 'number' || !Number.isInteger(col) || col < 0 || col >= C) return { ok: false };
    const stBefore = getState();
    if (stBefore.terminal || stBefore.heights[col] >= R) return { ok: false };
    const prevH = stBefore.heights[col];
    const dropRow = Math.max(0, R - 1 - prevH);
    const ok = W.wasm_game_play(col);
    if (!ok) return { ok: false };
    pendingDrop = { sq: dropRow * C + col, rows: dropRow + 1, side: stBefore.turn };
    getState();
    return { ok: true, notation: formatMove(col), soundType: 'drop', soundMeta: { rows: dropRow + 1 }, fxHandled: true };
  }

  function replayHistory(mvs) {
    reset();
    let applied = 0, ok = true;
    for (const m of mvs) {
      if (typeof m !== 'number' || !Number.isInteger(m) || m < 0 || m >= C || !W.wasm_game_play(m)) {
        ok = false; break;
      }
      applied++;
    }
    pendingDrop = null;
    getState();
    return { ok, applied };
  }

  function render(st, ui) {
    const drop = pendingDrop;
    pendingDrop = null;
    const hintCol = (ui.hintMove !== null && ui.hintMove !== undefined && ui.hintMove >= 0) ? ui.hintMove : -1;
    for (let c = 0; c < C; c++) {
      const ok = !st.terminal && ui.humanCanAct && st.heights[c] < R;
      hdrEls[c].classList.toggle('legal', ok);
      hdrEls[c].textContent = COLS[c];
    }
    for (let r = 0; r < R; r++) {
      for (let c = 0; c < C; c++) {
        const sq = r * C + c;
        const h = holeEls[sq];
        const v = st.board[sq];
        const ok = !st.terminal && ui.humanCanAct && st.heights[c] < R;
        const dropRow = st.heights[c] < R ? (R - 1 - st.heights[c]) : -1;

        h.el.classList.toggle('p1', v === 1);
        h.el.classList.toggle('p2', v === 2);
        h.el.classList.toggle('legal', ok);
        h.el.classList.toggle('last-move', st.lastSq === sq && v !== 0);
        h.el.classList.toggle('win-cell', st.wmask[sq] === 1);
        h.el.classList.toggle('hint-cell', hintCol === c && r === dropRow);

        const md = (ui.showMind && ui.mindMap && r === dropRow && v === 0) ? ui.mindMap.get(c) : null;
        if (md && md.share >= 0.01) {
          h.mind.classList.add('show');
          h.mind.textContent = Math.round(md.share * 100) + '%';
          const alpha = (0.30 + 0.58 * Math.min(1, md.share * 2.2)).toFixed(2);
          const hue = Math.round(Math.max(0, Math.min(130, 65 + md.q * 65)));
          h.mind.style.background = `hsla(${hue}, 70%, 36%, ${alpha})`;
          h.mind.style.border = md.isBest ? '2px solid #f2cf88' : '1px solid rgba(255,255,255,0.25)';
        } else {
          h.mind.classList.remove('show');
          h.mind.style.background = '';
          h.mind.style.border = '';
        }
      }
    }
    if (drop && holeEls[drop.sq]) {
      const el = holeEls[drop.sq].el;
      const dur = 185 + (drop.rows - 1) * 44;
      if (dropTimers.has(drop.sq)) {
        clearTimeout(dropTimers.get(drop.sq));
        dropTimers.delete(drop.sq);
      }
      el.classList.remove('dropping');
      el.style.setProperty('--drop-y', `-${Math.round(drop.rows * 116)}%`);
      el.style.setProperty('--drop-dur', `${dur}ms`);
      void el.offsetWidth;
      el.classList.add('dropping');
      dropTimers.set(drop.sq, setTimeout(() => {
        el.classList.remove('dropping');
        dropTimers.delete(drop.sq);
      }, dur + 90));
      if (cbs && cbs.fx) {
        const isP1 = drop.side === 1;
        cbs.fx.burstEl(el, {
          delay: Math.round(dur * 0.72),
          count: 13,
          colors: isP1 ? ['#ff7878', '#fae09c', '#fff0d8'] : ['#ffe07a', '#f7be42', '#fff7d6'],
          speed: 1.9, gravity: 0.085, vyBias: -1.25, size: 2.8, life: 520, shape: 'mixed',
          ring: { color: isP1 ? '#ff8a8a' : '#fae09c', radius: 30, width: 1.8, alpha: 0.55 },
        });
      }
    }
    updateHoverVisuals(ui.humanCanAct);
  }

  function prepareMctsReset(r) { return W.wasm_game_reset_mcts(r ? 1 : 0); }
  function prepareRootEval() { W.wasm_game_prepare_root_eval(); }

  function trySolver(mode, st, evalOneFn) {
    if (mode <= 0 || st.terminal) return { found: false };
    const col = W.wasm_game_try_solver(mode);
    if (col < 0) return { found: false };
    if (isWinDrop(st.board, st.heights, col, st.turn)) {
      return {
        found: true, move: col,
        label: '1-Ply Connect Four!',
        evalP1: st.turn === 1 ? 0.99 : -0.99,
        marginText: 'Instant Win',
      };
    }
    // Forced block: check whether opponent still has an unstoppable fork after our block
    const b2 = st.board.slice();
    const h2 = st.heights.slice();
    const rDrop = R - 1 - h2[col];
    b2[rDrop * C + col] = st.turn;
    h2[col] += 1;
    const opp = 3 - st.turn;
    let oppStillWins = false;
    for (let c = 0; c < C; c++) {
      if (isWinDrop(b2, h2, c, opp)) { oppStillWins = true; break; }
    }
    if (oppStillWins) {
      return {
        found: true, move: col,
        label: 'Forced Block (Fork)',
        evalP1: st.turn === 1 ? -0.99 : 0.99,
        marginText: 'Opponent Fork',
      };
    }
    let evalP1 = 0.0;
    if (evalOneFn) {
      prepareRootEval();
      evalOneFn();
      const qSide = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
      evalP1 = evalFromP1(Math.max(-0.99, Math.min(0.99, qSide)), st);
    }
    return { found: true, move: col, label: 'Forced Threat Block', evalP1, marginText: 'Forced Block' };
  }

  function evalFromP1(q, st) { return st.turn === 1 ? q : -q; }
  function formatMargin(mar, qP1) {
    const pct = Math.round((qP1 + 1) * 50);
    return `${cfg.p1Label} ${pct}% · ${cfg.p2Label} ${100 - pct}%`;
  }

  function runParityTest(gpu) {
    prepareRootEval();
    W.wasm_eval_batch_cpu(1);
    const cpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const cpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const cpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), N).slice();
    prepareRootEval();
    gpu.evalBatch(1);
    const glErr = gpu.gl.getError();
    const gpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const gpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const gpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), N);
    let maxD = 0;
    for (let i = 0; i < N; i++) maxD = Math.max(maxD, Math.abs(gpuLg[i] - cpuLg[i]));
    const dV = Math.abs(gpuVal - cpuVal), dM = Math.abs(gpuMar - cpuMar);
    const pass = (glErr === 0 && dV < 1e-4 && dM < 1e-4 && maxD < 1e-3);
    return {
      pass, glErr,
      summary: `${pass ? 'PASS' : 'DIFF'} · glErr=${glErr} · max|ΔV|=${dV.toExponential(2)} · max|ΔM|=${dM.toExponential(2)} · max|ΔLogit|=${maxD.toExponential(2)}`,
    };
  }

  return {
    init, reset, getState, playMove, replayHistory, render, formatMove, clearSelection,
    prepareMctsReset, prepareRootEval, trySolver, evalFromP1, formatMargin, runParityTest,
  };
})();
