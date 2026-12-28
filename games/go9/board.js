// =============================================================================
// BoardPack :: Physical Go 9x9 Kaya Wood Goban Adapter (Chinese 7.5 Komi)
// =============================================================================
window.BoardAdapter = (() => {
  const COLS = ['A','B','C','D','E','F','G','H','J']; // Traditional Go skips 'I'
  const GO_PASS = 81;
  let W, cfg, mountEl, cbs;
  let surfaceEl = null, pts = [];
  let prevBoard = null;
  let pendingAnim = null;

  function formatMove(act) {
    if (!Number.isInteger(act) || act === GO_PASS || act < 0 || act >= 81) return 'PASS';
    const r = Math.floor(act / 9), c = act % 9;
    return COLS[c] + String(9 - r);
  }

  function init(wasm, config, mount, callbacks) {
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    mountEl.innerHTML =
      '<div class="grid-frame">' +
        '<div class="coord-row top" id="goCT" style="grid-template-columns:repeat(9,1fr)"></div>' +
        '<div class="coord-col left" id="goCL" style="grid-template-rows:repeat(9,1fr)"></div>' +
        '<div class="board-well"><div class="goban-surface" id="goSurf">' +
          '<svg class="goban-grid-svg" id="goGrid" viewBox="0 0 900 900"></svg>' +
          '<div class="goban-pts" id="goPts" role="grid" aria-label="Go 9x9 Kaya Goban"></div>' +
        '</div></div>' +
        '<div class="coord-col right" id="goCR" style="grid-template-rows:repeat(9,1fr)"></div>' +
        '<div class="coord-row bottom" id="goCB" style="grid-template-columns:repeat(9,1fr)"></div>' +
      '</div>';

    const cT = mountEl.querySelector('#goCT'), cB = mountEl.querySelector('#goCB');
    const cL = mountEl.querySelector('#goCL'), cR = mountEl.querySelector('#goCR');
    for (let i = 0; i < 9; i++) {
      const f = COLS[i], rk = String(9 - i);
      for (const el of [cT, cB]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = f; el.appendChild(d); }
      for (const el of [cL, cR]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = rk; el.appendChild(d); }
    }

    // Draw crisp 9x9 ink grid lines & 5 traditional Hoshi star points
    const grid = mountEl.querySelector('#goGrid');
    let svg = '';
    for (let i = 0; i < 9; i++) {
      const p = 50 + i * 100;
      const w = (i === 0 || i === 8) ? 3.2 : 2.1;
      svg += `<line x1="50" y1="${p}" x2="850" y2="${p}" stroke="#2b1b0a" stroke-width="${w}" stroke-linecap="square"/>`;
      svg += `<line x1="${p}" y1="50" x2="${p}" y2="850" stroke="#2b1b0a" stroke-width="${w}" stroke-linecap="square"/>`;
    }
    for (const [hr, hc] of [[2,2],[2,6],[6,2],[6,6],[4,4]]) {
      svg += `<circle cx="${50 + hc * 100}" cy="${50 + hr * 100}" r="7.5" fill="#221406"/>`;
    }
    grid.innerHTML = svg;

    surfaceEl = mountEl.querySelector('#goSurf');
    const ptsEl = mountEl.querySelector('#goPts');
    pts = [];
    for (let sq = 0; sq < 81; sq++) {
      const pt = document.createElement('div');
      pt.className = 'go-pt';
      const ghost = document.createElement('div'); ghost.className = 'go-ghost black';
      const stone = document.createElement('div'); stone.className = 'go-stone';
      const ring = document.createElement('div'); ring.className = 'go-last-ring';
      const ko = document.createElement('div'); ko.className = 'go-ko-mark';
      const mind = document.createElement('div'); mind.className = 'mind-badge';
      const mindPct = document.createElement('div'); mindPct.className = 'mind-pct';
      const mindQ = document.createElement('div'); mindQ.className = 'mind-q';
      mind.appendChild(mindPct); mind.appendChild(mindQ);
      pt.appendChild(ghost); pt.appendChild(stone); pt.appendChild(ring);
      pt.appendChild(ko); pt.appendChild(mind);
      pt.addEventListener('click', () => cbs.onHumanMove(sq));
      ptsEl.appendChild(pt);
      pts.push({ pt, ghost, mind, mindPct, mindQ });
    }
    reset();
  }

  let animTimers = [];
  let activeFxNodes = [];

  function clearAllAnims() {
    for (const id of animTimers) clearTimeout(id);
    animTimers = [];
    for (const node of activeFxNodes) node.remove();
    activeFxNodes = [];
    for (let i = 0; i < pts.length; i++) pts[i].pt.classList.remove('just-placed');
  }

  function reset() {
    W.wasm_game_reset();
    clearAllAnims();
    prevBoard = null;
    pendingAnim = null;
  }

  function getState() {
    const ptr = W.wasm_game_get_state();
    const s = new Int32Array(W.memory.buffer, ptr, 8 + 81 + 82);
    const turn = s[0], passes = s[1], koPt = s[2], ply = s[3];
    const capB = s[4], capW = s[5], scoreB10 = s[6], term = s[7];
    const scoreB = scoreB10 / 10.0;
    const board = new Int32Array(81);
    let nB = 0, nW = 0;
    for (let i = 0; i < 81; i++) {
      board[i] = s[8 + i];
      if (board[i] === 1) nB++; else if (board[i] === 2) nW++;
    }
    prevBoard = board;
    const legalMoves = [];
    if (!term) {
      for (let i = 0; i < 82; i++) if (s[8 + 81 + i]) legalMoves.push(i);
    }

    let winner = 0, goTitle = 'Game Complete', goScore = '', goSub = '';
    if (term) {
      if (scoreB > 0) {
        winner = 1; goTitle = 'Black Wins';
        goScore = `B +${scoreB.toFixed(1)}`;
        goSub = `Chinese area scoring with 7.5 Komi · Captures B ${capB} / W ${capW}.`;
      } else {
        winner = 2; goTitle = 'White Wins';
        goScore = `W +${Math.abs(scoreB).toFixed(1)}`;
        goSub = `Chinese area scoring with 7.5 Komi · Captures B ${capB} / W ${capW}.`;
      }
    }
    const scoreTag = scoreB >= 0 ? `B +${scoreB.toFixed(1)}` : `W +${Math.abs(scoreB).toFixed(1)}`;
    return {
      turn, passes, koPt, ply, capB, capW, scoreB, board,
      p1Score: capB, p2Score: capW,
      metaTag: `7.5 Komi · ${scoreTag}`,
      terminal: !!term, winner,
      goTitle, goScore, goSub,
      legalMoves,
      specialBtn: (!term) ? { label: passes ? 'Pass (End Game)' : 'Pass Turn', moveId: GO_PASS } : null,
      statusHint: passes === 1 ? 'Opponent passed · ' : '',
    };
  }

  function playMove(act) {
    if (typeof act !== 'number' || !Number.isInteger(act) || act < 0 || act > GO_PASS) return { ok: false };
    const before = prevBoard ? prevBoard.slice() : getState().board.slice();
    const ok = W.wasm_game_play(act);
    if (!ok) return { ok: false };
    const post = getState();
    const captured = [];
    if (before && act >= 0 && act < 81) {
      for (let i = 0; i < 81; i++) {
        if (before[i] !== 0 && post.board[i] === 0) captured.push({ sq: i, color: before[i] });
      }
      pendingAnim = { placedSq: act, captured };
    } else {
      pendingAnim = null;
    }
    const soundType = act === GO_PASS ? 'pass' : (captured.length > 0 ? 'capture' : 'stone');
    return { ok: true, notation: formatMove(act), soundType, soundMeta: { count: captured.length }, fxHandled: act !== GO_PASS };
  }

  function replayHistory(moveIds) {
    reset();
    let applied = 0, ok = true;
    for (const act of moveIds) {
      if (typeof act !== 'number' || !Number.isInteger(act) || act < 0 || act > GO_PASS || !W.wasm_game_play(act)) {
        ok = false; break;
      }
      applied++;
    }
    pendingAnim = null;
    getState();
    return { ok, applied };
  }

  function render(state, uiCtx) {
    const anim = pendingAnim;
    pendingAnim = null;
    surfaceEl.classList.toggle('show-mind', !!uiCtx.showMind);
    const legSet = new Set(state.legalMoves);
    const ghostCls = state.turn === 1 ? 'black' : 'white';
    for (let sq = 0; sq < 81; sq++) {
      const c = pts[sq];
      const v = state.board[sq];
      c.pt.classList.toggle('has-b', v === 1);
      c.pt.classList.toggle('has-w', v === 2);
      const isLeg = !state.terminal && uiCtx.humanCanAct && legSet.has(sq);
      c.pt.classList.toggle('legal', isLeg);
      c.pt.classList.toggle('last-move', uiCtx.lastMove === sq);
      c.pt.classList.toggle('is-ko', state.koPt === sq && v === 0);
      c.pt.classList.toggle('hint-sq', uiCtx.hintMove === sq);
      c.ghost.className = 'go-ghost ' + ghostCls;

      const md = uiCtx.mindMap ? uiCtx.mindMap.get(sq) : null;
      if (md && legSet.has(sq) && md.share >= 0.015) {
        c.mind.classList.add('has-data');
        const pct = Math.round(md.share * 100);
        c.mindPct.textContent = pct + '%';
        c.mindQ.textContent = Math.round((md.q + 1) * 50) + '%';
        const alpha = (0.34 + 0.54 * Math.min(1, md.share * 2.4)).toFixed(2);
        const hue = Math.round(Math.max(0, Math.min(130, 65 + md.q * 65)));
        c.mind.style.background = `hsla(${hue}, 68%, 30%, ${alpha})`;
        c.mind.style.border = md.isBest ? '2px solid #fff0b8' : '1px solid rgba(255,255,255,0.28)';
      } else {
        c.mind.classList.remove('has-data');
        c.mind.style.background = '';
        c.mind.style.border = '';
      }
    }

    // Play tactile stone-settle & captured-stone scoop burst animations!
    if (anim) {
      const pEl = pts[anim.placedSq]?.pt;
      if (pEl) {
        pEl.classList.remove('just-placed');
        void pEl.offsetWidth;
        pEl.classList.add('just-placed');
        animTimers.push(setTimeout(() => pEl.classList.remove('just-placed'), 260));
        if (cbs && cbs.fx) {
          const isW = state.board[anim.placedSq] === 2;
          cbs.fx.burstEl(pEl, {
            count: 8,
            colors: isW ? ['#fffaf0', '#ffe4ee', '#fae09c'] : ['#fae09c', '#ffe4ee', '#d8d0c4'],
            speed: 1.25, size: 2.3, life: 390, shape: 'mixed',
          });
        }
      }
      if (anim.captured.length > 0) {
        anim.captured.forEach((cap, idx) => {
          const cPt = pts[cap.sq]?.pt;
          if (!cPt) return;
          const g = document.createElement('div');
          g.className = 'go-cap-ghost ' + (cap.color === 1 ? 'black' : 'white');
          const dly = Math.min(idx, 8) * 32;
          g.style.setProperty('--cap-delay', dly + 'ms');
          cPt.appendChild(g);
          activeFxNodes.push(g);
          animTimers.push(setTimeout(() => g.remove(), 520 + dly));
          if (cbs && cbs.fx) {
            cbs.fx.burstEl(cPt, {
              delay: dly + 45,
              count: 8,
              colors: ['#ffe0eb', '#f5a8c4', '#9bf0c2', '#fff4d4'],
              speed: 1.35, gravity: -0.04, vyBias: -1.05, size: 2.8, life: 680, shape: 'petal',
            });
          }
        });
        if (pEl) {
          const pop = document.createElement('div');
          pop.className = 'go-cap-pop';
          if (anim.placedSq < 9) pop.style.top = '62%';
          pop.textContent = `+${anim.captured.length}`;
          pEl.appendChild(pop);
          activeFxNodes.push(pop);
          animTimers.push(setTimeout(() => pop.remove(), 900));
        }
      }
    }
  }

  function prepareMctsReset(reuse) { return W.wasm_game_reset_mcts(reuse ? 1 : 0); }
  function prepareRootEval() { W.wasm_game_prepare_root_eval(); }

  function trySolver(solverMode, state, evalOneFn) {
    if (solverMode <= 0 || state.terminal) return { found: false };
    const act = W.wasm_game_try_solver(solverMode);
    if (act < 0) return { found: false };
    const marginText = state.scoreB >= 0 ? `B +${state.scoreB.toFixed(1)}` : `W +${Math.abs(state.scoreB).toFixed(1)}`;
    if (state.passes >= 1) {
      const evalP1 = state.scoreB > 0 ? 0.99 : -0.99;
      return { found: true, move: act, label: 'Auto-Pass (Wins Now)', evalP1, marginText };
    }
    let evalP1 = state.scoreB > 0 ? 0.5 : -0.5;
    if (evalOneFn) {
      prepareRootEval();
      evalOneFn();
      const qSide = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
      evalP1 = evalFromP1(Math.max(-0.99, Math.min(0.99, qSide)), state);
    }
    return { found: true, move: act, label: 'Auto-Pass (Eyes Only)', evalP1, marginText };
  }

  function evalFromP1(qSide, state) { return state.turn === 1 ? qSide : -qSide; }

  function formatMargin(mar, qP1, state) {
    const pct = Math.round((qP1 + 1) * 50);
    const sc = state.scoreB >= 0 ? `B+${state.scoreB.toFixed(1)}` : `W+${Math.abs(state.scoreB).toFixed(1)}`;
    return `B ${pct}% · ${sc}`;
  }

  function runParityTest(gpu) {
    prepareRootEval();
    W.wasm_eval_batch_cpu(1);
    const cpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const cpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const cpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), 82).slice();
    prepareRootEval();
    gpu.evalBatch(1);
    const glErr = gpu.gl.getError();
    const gpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const gpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const gpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), 82);
    let maxD = 0;
    for (let i = 0; i < 82; i++) maxD = Math.max(maxD, Math.abs(gpuLg[i] - cpuLg[i]));
    const dV = Math.abs(gpuVal - cpuVal), dM = Math.abs(gpuMar - cpuMar);
    const pass = (glErr === 0 && dV < 1e-4 && dM < 1e-4 && maxD < 1e-3);
    return {
      pass, glErr,
      summary: `${pass ? 'PASS' : 'DIFF'} · glErr=${glErr} · max|ΔV|=${dV.toExponential(2)} · max|ΔM|=${dM.toExponential(2)} · max|ΔLogit|=${maxD.toExponential(2)}`,
    };
  }

  return {
    init, reset, getState, playMove, replayHistory, render, formatMove,
    prepareMctsReset, prepareRootEval, trySolver, evalFromP1, formatMargin, runParityTest,
  };
})();
