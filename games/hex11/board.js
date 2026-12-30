// =============================================================================
// BoardPack :: Physical Diamond Hex 9x9 & 11x11 SVG Tabletop Board Adapter
// Player 1 = Crimson Red (North <-> South), Player 2 = Royal Cobalt (West <-> East)
// Exact scalloped outer-rail geometry: zero under-board overlap, clean brass miters!
// =============================================================================
window.BoardAdapter = (() => {
  const COLS = 'ABCDEFGHIJK';
  const HEX_SWAP = -2;
  let W, cfg, mountEl, cbs;
  let N = 9, CELLS = 81;
  let cellEls = [];
  let pendingSq = -1;
  let activeAnimSq = -1;
  let animTimer = null;
  let animGen = 0;

  function clearAnim() {
    if (animTimer) { clearTimeout(animTimer); animTimer = null; }
    animGen++;
    if (activeAnimSq >= 0 && cellEls[activeAnimSq]) {
      const stEl = cellEls[activeAnimSq].stone;
      stEl.setAttribute('class', stEl.getAttribute('class').replace(/\s*just-placed\b/g, ''));
    }
    activeAnimSq = -1;
  }

  function formatMove(mv) {
    if (mv === HEX_SWAP) return 'SWAP';
    if (typeof mv !== 'number' || !Number.isInteger(mv) || mv < 0 || mv >= CELLS) return '—';
    const r = Math.floor(mv / N), c = mv % N;
    return COLS[c] + String(r + 1);
  }

  function hexCenter(r, c, R) {
    const dx = Math.sqrt(3) * R;
    const dy = 1.5 * R;
    return [c * dx + r * (dx * 0.5), r * dy];
  }

  function hexVert(cx, cy, rad, k) {
    const ang = (Math.PI / 180) * (60 * k - 30); // k=0:UR, 1:LR, 2:B, 3:LL, 4:UL, 5:T
    return [cx + rad * Math.cos(ang), cy + rad * Math.sin(ang)];
  }

  function hexPoints(cx, cy, rad) {
    const pts = [];
    for (let k = 0; k < 6; k++) {
      const p = hexVert(cx, cy, rad, k);
      pts.push(`${p[0].toFixed(2)},${p[1].toFixed(2)}`);
    }
    return pts.join(' ');
  }

  function ptsStr(pts) {
    return pts.map(p => `${p[0].toFixed(2)},${p[1].toFixed(2)}`).join(' ');
  }

  function init(wasm, config, mount, callbacks) {
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    N = cfg.R || 9;
    CELLS = N * N;

    document.getElementById('boardCabinet')?.classList.add('hex-cabinet');

    const R = (N <= 9) ? 29 : 24;
    const dx = Math.sqrt(3) * R;
    const dy = 1.5 * R;
    // Lattice bounds (from V(0,0,4) at left to V(N-1,N-1,1) at right)
    const minLx = -dx * 0.5;
    const maxLx = (N - 1) * dx + (N - 1) * (dx * 0.5) + dx * 0.5;
    const minLy = -R;
    const maxLy = (N - 1) * dy + R;

    const s3 = Math.sqrt(3);
    const railT = R * 0.92;   // Sculpted outer rail thickness outside the hex peaks
    const sideShiftX = railT * 1.38;
    const padX = sideShiftX + (R + railT) / s3 + railT * 0.65;
    const padY = railT * 1.65;
    const ox = padX - minLx;
    const oy = padY - minLy;
    const vbW = (maxLx - minLx) + padX * 2;
    const vbH = (maxLy - minLy) + padY * 2;

    const V = (r, c, k) => {
      const [cx, cy] = hexCenter(r, c, R);
      return hexVert(ox + cx, oy + cy, R, k);
    };

    const svgNS = 'http://www.w3.org/2000/svg';
    mountEl.innerHTML = `<div class="hex-well"><svg class="hex-svg" id="hexSvg" viewBox="0 0 ${vbW.toFixed(1)} ${vbH.toFixed(1)}" aria-label="Hex ${N}x${N} game board"></svg></div>`;
    const svg = mountEl.querySelector('#hexSvg');

    const defs = document.createElementNS(svgNS, 'defs');
    defs.innerHTML = `
      <radialGradient id="hxTile" cx="34%" cy="26%" r="78%">
        <stop offset="0%" stop-color="#45372d"/>
        <stop offset="62%" stop-color="#30261f"/>
        <stop offset="100%" stop-color="#221a15"/>
      </radialGradient>
      <linearGradient id="hxRedTop" x1="0%" y1="0%" x2="0%" y2="100%">
        <stop offset="0%" stop-color="#d9444a"/>
        <stop offset="48%" stop-color="#a82027"/>
        <stop offset="100%" stop-color="#6b1116"/>
      </linearGradient>
      <linearGradient id="hxRedBot" x1="0%" y1="100%" x2="0%" y2="0%">
        <stop offset="0%" stop-color="#cf3c42"/>
        <stop offset="50%" stop-color="#9e1d24"/>
        <stop offset="100%" stop-color="#630f14"/>
      </linearGradient>
      <linearGradient id="hxBlueWest" x1="0%" y1="0%" x2="100%" y2="0%">
        <stop offset="0%" stop-color="#3c7ee8"/>
        <stop offset="50%" stop-color="#2153ae"/>
        <stop offset="100%" stop-color="#12306b"/>
      </linearGradient>
      <linearGradient id="hxBlueEast" x1="100%" y1="0%" x2="0%" y2="0%">
        <stop offset="0%" stop-color="#3c7ee8"/>
        <stop offset="50%" stop-color="#2153ae"/>
        <stop offset="100%" stop-color="#12306b"/>
      </linearGradient>
      <radialGradient id="hxRed" cx="32%" cy="26%" r="70%">
        <stop offset="0%" stop-color="#ffa3a3"/>
        <stop offset="30%" stop-color="#e33e45"/>
        <stop offset="76%" stop-color="#9c1820"/>
        <stop offset="100%" stop-color="#5a0b10"/>
      </radialGradient>
      <radialGradient id="hxBlue" cx="32%" cy="26%" r="70%">
        <stop offset="0%" stop-color="#a6d2ff"/>
        <stop offset="30%" stop-color="#3578e8"/>
        <stop offset="76%" stop-color="#184396"/>
        <stop offset="100%" stop-color="#0b2255"/>
      </radialGradient>
      <filter id="hxShadow" x="-25%" y="-25%" width="150%" height="150%">
        <feDropShadow dx="0" dy="2.2" stdDeviation="2.2" flood-color="#000" flood-opacity="0.65"/>
      </filter>
      <filter id="hxRailShadow" x="-10%" y="-10%" width="120%" height="120%">
        <feDropShadow dx="0" dy="4" stdDeviation="5" flood-color="#000" flood-opacity="0.62"/>
      </filter>
    `;
    svg.appendChild(defs);

    // -------------------------------------------------------------------------
    // Exact Scalloped 4-Rail Perimeter Geometry (ZERO overlap under cells!)
    // -------------------------------------------------------------------------
    // 1) Exact inner zigzags tracing the outer vertices of the hex lattice
    const northIn = [V(0, 0, 4)];
    for (let c = 0; c < N; c++) { northIn.push(V(0, c, 5), V(0, c, 0)); }

    const eastIn = [V(0, N - 1, 0)];
    for (let r = 0; r < N; r++) {
      if (r > 0) eastIn.push(V(r, N - 1, 0));
      eastIn.push(V(r, N - 1, 1));
    }

    const southIn = [V(N - 1, N - 1, 1)];
    for (let c = N - 1; c >= 0; c--) { southIn.push(V(N - 1, c, 2), V(N - 1, c, 3)); }

    const westIn = [V(N - 1, 0, 3)];
    for (let r = N - 1; r >= 0; r--) {
      if (r < N - 1) westIn.push(V(r, 0, 3));
      westIn.push(V(r, 0, 4));
    }

    // 2) Exact 4 outer beveled frame corners computed by intersecting the 4 outer rail lines:
    //    - Top horizontal line:    y = yTop
    //    - Bottom horizontal line: y = yBot
    //    - West slanted line:      slope dy/dx = sqrt(3) (60 deg), offset outward left from V(0,0,4)
    //    - East slanted line:      slope dy/dx = sqrt(3) (60 deg), offset outward right from V(0,N-1,0)
    const yTop = oy + minLy - railT;
    const yBot = oy + maxLy + railT;
    const cTL = V(0, 0, 4);
    const cTR = V(0, N - 1, 0);
    const cBR = V(N - 1, N - 1, 1);
    const cBL = V(N - 1, 0, 3);

    // Slanted lines anchored to row-0 cell center y=oy so rail width is 100% uniform on every row 0..N-1!
    const xWestAt = (y) => (cTL[0] - sideShiftX) + (y - oy) / s3;
    const xEastAt = (y) => (cTR[0] + sideShiftX) + (y - oy) / s3;

    const oTL = [xWestAt(yTop), yTop];
    const oTR = [xEastAt(yTop), yTop];
    const oBR = [xEastAt(yBot), yBot];
    const oBL = [xWestAt(yBot), yBot];

    // Dark recessed board bed strictly covering the outer parallelogram silhouette
    const frameG = document.createElementNS(svgNS, 'g');
    frameG.setAttribute('filter', 'url(#hxRailShadow)');
    const bed = document.createElementNS(svgNS, 'polygon');
    bed.setAttribute('points', ptsStr([oTL, oTR, oBR, oBL]));
    bed.setAttribute('fill', '#110c09');
    frameG.appendChild(bed);

    const addRail = (pts, fill, stroke) => {
      const p = document.createElementNS(svgNS, 'polygon');
      p.setAttribute('points', ptsStr(pts));
      p.setAttribute('fill', fill);
      p.setAttribute('stroke', stroke);
      p.setAttribute('stroke-width', '1.25');
      p.setAttribute('stroke-linejoin', 'round');
      frameG.appendChild(p);
    };

    // Four flush scalloped rails: each hugs the exact outer hex edges and never crosses under a cell!
    addRail([oTL, oTR, ...northIn.slice().reverse()], 'url(#hxRedTop)',   'rgba(255, 165, 168, 0.55)');
    addRail([oBR, oBL, ...southIn.slice().reverse()], 'url(#hxRedBot)',   'rgba(255, 165, 168, 0.55)');
    addRail([oBL, oTL, ...westIn.slice().reverse()],  'url(#hxBlueWest)', 'rgba(148, 198, 255, 0.58)');
    addRail([oTR, oBR, ...eastIn.slice().reverse()],  'url(#hxBlueEast)', 'rgba(148, 198, 255, 0.58)');

    // Crisp antique-brass corner miter inlays & outer hairline trim
    const addLine = (a, b, col, w) => {
      const l = document.createElementNS(svgNS, 'line');
      l.setAttribute('x1', a[0].toFixed(2)); l.setAttribute('y1', a[1].toFixed(2));
      l.setAttribute('x2', b[0].toFixed(2)); l.setAttribute('y2', b[1].toFixed(2));
      l.setAttribute('stroke', col); l.setAttribute('stroke-width', String(w));
      l.setAttribute('stroke-linecap', 'round');
      frameG.appendChild(l);
    };
    addLine(cTL, oTL, '#e4be74', 2.0);
    addLine(cTR, oTR, '#e4be74', 2.0);
    addLine(cBR, oBR, '#e4be74', 2.0);
    addLine(cBL, oBL, '#e4be74', 2.0);

    const outerRim = document.createElementNS(svgNS, 'polygon');
    outerRim.setAttribute('points', ptsStr([oTL, oTR, oBR, oBL]));
    outerRim.setAttribute('fill', 'none');
    outerRim.setAttribute('stroke', 'rgba(232, 194, 122, 0.52)');
    outerRim.setAttribute('stroke-width', '1.6');
    outerRim.setAttribute('stroke-linejoin', 'round');
    frameG.appendChild(outerRim);
    svg.appendChild(frameG);

    // Coordinate labels centered cleanly inside all 4 sculpted rails!
    const lblG = document.createElementNS(svgNS, 'g');
    const fs = (N <= 9) ? 12.5 : 10.5;
    const addLbl = (x, y, txt) => {
      const t = document.createElementNS(svgNS, 'text');
      t.setAttribute('x', x.toFixed(1));
      t.setAttribute('y', y.toFixed(1));
      t.setAttribute('text-anchor', 'middle');
      t.setAttribute('dominant-baseline', 'central');
      t.setAttribute('fill', '#fcebd0');
      t.setAttribute('font-family', 'monospace');
      t.setAttribute('font-size', String(fs));
      t.setAttribute('font-weight', '700');
      t.setAttribute('pointer-events', 'none');
      t.textContent = txt;
      lblG.appendChild(t);
    };
    for (let i = 0; i < N; i++) {
      const [tcx] = hexCenter(0, i, R);
      const [bcx] = hexCenter(N - 1, i, R);
      addLbl(ox + tcx, (oy + minLy + yTop) * 0.5 - 1, COLS[i]);
      addLbl(ox + bcx, (oy + maxLy + yBot) * 0.5 + 1, COLS[i]);

      const [lcx, lcy] = hexCenter(i, 0, R);
      const [rcx, rcy] = hexCenter(i, N - 1, R);
      const ly = oy + lcy;
      const ry = oy + rcy;
      addLbl(((ox + lcx - dx * 0.5) + xWestAt(ly)) * 0.5 - 1, ly, String(i + 1));
      addLbl(((ox + rcx + dx * 0.5) + xEastAt(ry)) * 0.5 + 1, ry, String(i + 1));
    }
    svg.appendChild(lblG);

    // Build interactive Hex tiles (recessed cleanly inside the exact inner hex lattice)
    const cellsG = document.createElementNS(svgNS, 'g');
    cellEls = [];
    for (let r = 0; r < N; r++) {
      for (let c = 0; c < N; c++) {
        const sq = r * N + c;
        const [cx0, cy0] = hexCenter(r, c, R);
        const cx = ox + cx0, cy = oy + cy0;
        const g = document.createElementNS(svgNS, 'g');
        g.setAttribute('class', 'hex-cell');

        const poly = document.createElementNS(svgNS, 'polygon');
        poly.setAttribute('class', 'hex-poly');
        poly.setAttribute('points', hexPoints(cx, cy, R * 0.93));
        poly.setAttribute('fill', 'url(#hxTile)');
        poly.setAttribute('stroke', 'rgba(218, 178, 108, 0.30)');
        poly.setAttribute('stroke-width', '1.05');

        const stone = document.createElementNS(svgNS, 'circle');
        stone.setAttribute('class', 'hex-stone');
        stone.setAttribute('cx', cx.toFixed(1));
        stone.setAttribute('cy', cy.toFixed(1));
        stone.setAttribute('r', (R * 0.67).toFixed(1));
        stone.setAttribute('visibility', 'hidden');
        stone.setAttribute('filter', 'url(#hxShadow)');

        const ring = document.createElementNS(svgNS, 'circle');
        ring.setAttribute('cx', cx.toFixed(1));
        ring.setAttribute('cy', cy.toFixed(1));
        ring.setAttribute('r', (R * 0.30).toFixed(1));
        ring.setAttribute('fill', 'none');
        ring.setAttribute('stroke', '#ffe9a8');
        ring.setAttribute('stroke-width', '2.4');
        ring.setAttribute('visibility', 'hidden');

        const mindTxt = document.createElementNS(svgNS, 'text');
        mindTxt.setAttribute('x', cx.toFixed(1));
        mindTxt.setAttribute('y', (cy + 3.5).toFixed(1));
        mindTxt.setAttribute('text-anchor', 'middle');
        mindTxt.setAttribute('fill', '#fff8e8');
        mindTxt.setAttribute('font-family', 'monospace');
        mindTxt.setAttribute('font-size', N <= 9 ? '10.5' : '9');
        mindTxt.setAttribute('font-weight', '700');
        mindTxt.setAttribute('pointer-events', 'none');

        g.appendChild(poly); g.appendChild(stone); g.appendChild(ring); g.appendChild(mindTxt);
        g.addEventListener('click', () => cbs.onHumanMove(sq));
        cellsG.appendChild(g);
        cellEls.push({ g, poly, stone, ring, mindTxt });
      }
    }
    svg.appendChild(cellsG);
    reset();
  }

  function reset() {
    W.wasm_game_reset();
    clearAnim();
    pendingSq = -1;
  }

  function getState() {
    const ptr = W.wasm_game_get_state();
    const s = new Int32Array(W.memory.buffer, ptr, 8 + 2 * CELLS);
    const turn = s[0], ply = s[1], winner = s[2], lastMove = s[3];
    const swapAvail = s[5] === 1, term = s[7] === 1;
    const board = new Int32Array(CELLS);
    const wmask = new Int32Array(CELLS);
    let nR = 0, nB = 0;
    const legalMoves = [];
    for (let i = 0; i < CELLS; i++) {
      board[i] = s[8 + i];
      wmask[i] = s[8 + CELLS + i];
      if (board[i] === 1) nR++;
      else if (board[i] === 2) nB++;
      else if (!term) legalMoves.push(i);
    }
    if (!term && swapAvail) legalMoves.push(HEX_SWAP);

    let goTitle = 'Match Complete', goScore = `${nR} — ${nB}`, goSub = '';
    if (winner === 1) { goTitle = 'Red Connects!'; goSub = `Crimson Red connected North ↔ South in ${ply} plies.`; }
    else if (winner === 2) { goTitle = 'Blue Connects!'; goSub = `Royal Cobalt connected West ↔ East in ${ply} plies.`; }

    return {
      turn, ply, winner, lastMove, swapAvail, board, wmask,
      p1Score: nR, p2Score: nB,
      metaTag: `${N}×${N} · ${CELLS - nR - nB} open`,
      terminal: term,
      goTitle, goScore, goSub,
      legalMoves,
      specialBtn: (!term && swapAvail) ? { label: 'Swap (Pie Rule)', moveId: HEX_SWAP } : null,
      statusHint: (!term && swapAvail) ? 'Pie rule available · ' : '',
    };
  }

  function playMove(mv) {
    if (mv === HEX_SWAP) {
      const ok = W.wasm_game_swap();
      if (!ok) return { ok: false };
      clearAnim();
      pendingSq = -1;
      if (cbs && cbs.fx) {
        const stNow = getState();
        const swapIdx = stNow.board.findIndex(v => v !== 0);
        const tgt = swapIdx >= 0 ? cellEls[swapIdx]?.poly : mountEl;
        if (tgt) {
          cbs.fx.burstEl(tgt, {
            count: 18, colors: ['#ff8585', '#7ec8ff', '#fae09c', '#ffffff'],
            speed: 2.1, size: 3.0, life: 600, shape: 'diamond',
            ring: { color: '#fae09c', radius: 38, width: 2.2 },
          });
        }
      }
      return { ok: true, notation: 'SWAP', soundType: 'swap', fxHandled: true };
    }
    if (typeof mv !== 'number' || !Number.isInteger(mv) || mv < 0 || mv >= CELLS) return { ok: false };
    const ok = W.wasm_game_play(mv);
    if (!ok) return { ok: false };
    pendingSq = mv;
    return { ok: true, notation: formatMove(mv), soundType: 'stone', fxHandled: true };
  }

  function replayHistory(moveIds) {
    reset();
    let applied = 0, ok = true;
    for (const mv of moveIds) {
      if (mv === HEX_SWAP) {
        if (!W.wasm_game_swap()) { ok = false; break; }
      } else if (typeof mv === 'number' && Number.isInteger(mv) && mv >= 0 && mv < CELLS) {
        if (!W.wasm_game_play(mv)) { ok = false; break; }
      } else {
        ok = false; break;
      }
      applied++;
    }
    pendingSq = -1;
    return { ok, applied };
  }

  function render(state, uiCtx) {
    const newAnimSq = pendingSq;
    pendingSq = -1;
    if (newAnimSq >= 0) {
      clearAnim();
      activeAnimSq = newAnimSq;
      if (cbs && cbs.fx && cellEls[newAnimSq]) {
        const sideV = state.board[newAnimSq];
        cbs.fx.burstEl(cellEls[newAnimSq].poly, {
          count: 11,
          colors: sideV === 1 ? ['#ff8888', '#fae09c', '#fff0d8'] : ['#7fd2ff', '#fae09c', '#eaf7ff'],
          speed: 1.65, size: 2.6, life: 450, shape: 'mixed',
          ring: { color: sideV === 1 ? '#ff9494' : '#85d6ff', radius: 26, width: 1.6, alpha: 0.52 },
        });
      }
      const myGen = animGen;
      animTimer = setTimeout(() => {
        if (myGen !== animGen) return;
        animTimer = null;
        const sqDone = activeAnimSq;
        activeAnimSq = -1;
        if (sqDone >= 0 && cellEls[sqDone]) {
          const stEl = cellEls[sqDone].stone;
          stEl.setAttribute('class', stEl.getAttribute('class').replace(/\s*just-placed\b/g, ''));
        }
      }, 270);
    }
    const legSet = new Set(state.legalMoves);
    for (let sq = 0; sq < CELLS; sq++) {
      const c = cellEls[sq];
      const v = state.board[sq];
      const isWin = state.wmask[sq] === 1;
      const isLeg = !state.terminal && uiCtx.humanCanAct && legSet.has(sq);
      c.g.setAttribute('class', 'hex-cell' + (isLeg ? ' legal' : ''));

      if (v === 1 || v === 2) {
        c.stone.setAttribute('visibility', 'visible');
        c.stone.setAttribute('fill', v === 1 ? 'url(#hxRed)' : 'url(#hxBlue)');
        c.stone.setAttribute('stroke', isWin ? '#ffe89c' : (v === 1 ? '#5e0f14' : '#0f275c'));
        c.stone.setAttribute('stroke-width', isWin ? '2.8' : '1.1');
        c.stone.setAttribute('class', 'hex-stone' + (isWin ? ' win-pulse' : '') + (activeAnimSq === sq ? ' just-placed' : ''));
        c.poly.setAttribute('fill', isWin ? 'rgba(242,207,136,0.28)' : 'url(#hxTile)');
        c.poly.setAttribute('stroke', isWin ? '#ffe596' : 'rgba(218, 178, 108, 0.30)');
        c.poly.setAttribute('stroke-width', isWin ? '2.0' : '1.05');
        c.ring.setAttribute('visibility', (uiCtx.lastMove === sq || state.lastMove === sq) ? 'visible' : 'hidden');
        c.mindTxt.textContent = '';
      } else {
        c.stone.setAttribute('visibility', 'hidden');
        c.stone.setAttribute('class', 'hex-stone');
        c.ring.setAttribute('visibility', 'hidden');
        const md = (uiCtx.showMind && uiCtx.mindMap) ? uiCtx.mindMap.get(sq) : null;
        if (uiCtx.hintMove === sq) {
          c.poly.setAttribute('fill', 'rgba(70, 200, 132, 0.38)');
          c.poly.setAttribute('stroke', '#8df0b8');
          c.poly.setAttribute('stroke-width', '2.4');
          c.mindTxt.textContent = '★';
        } else if (md && md.share >= 0.015) {
          const alpha = (0.28 + 0.60 * Math.min(1, md.share * 2.5)).toFixed(2);
          const hue = Math.round(Math.max(0, Math.min(130, 65 + md.q * 65)));
          c.poly.setAttribute('fill', `hsla(${hue}, 68%, 36%, ${alpha})`);
          c.poly.setAttribute('stroke', md.isBest ? '#f2cf88' : 'rgba(255,255,255,0.26)');
          c.poly.setAttribute('stroke-width', md.isBest ? '2.1' : '1.05');
          c.mindTxt.textContent = Math.round(md.share * 100) + '%';
        } else {
          c.poly.setAttribute('fill', 'url(#hxTile)');
          c.poly.setAttribute('stroke', 'rgba(218, 178, 108, 0.30)');
          c.poly.setAttribute('stroke-width', '1.05');
          c.mindTxt.textContent = '';
        }
      }
    }
  }

  function prepareMctsReset(reuse, wasmInst) {
    const ww = wasmInst || W;
    return ww.wasm_game_reset_mcts(reuse ? 1 : 0);
  }
  function prepareRootEval(wasmInst) {
    const ww = wasmInst || W;
    ww.wasm_game_prepare_root_eval();
  }

  function applyMoveToWasm(wasmInst, mv) {
    if (!wasmInst || typeof mv !== 'number' || !Number.isInteger(mv)) return false;
    if (mv === HEX_SWAP) return !!wasmInst.wasm_game_swap();
    if (mv < 0 || mv >= CELLS) return false;
    return !!wasmInst.wasm_game_play(mv);
  }

  function replayToWasm(wasmInst, moveIds) {
    if (!wasmInst) return false;
    wasmInst.wasm_game_reset();
    for (const mv of moveIds) {
      if (!applyMoveToWasm(wasmInst, mv)) return false;
    }
    return true;
  }

  function trySolver(solverMode, state, evalOneFn, wasmInst) {
    const ww = wasmInst || W;
    if (solverMode <= 0 || state.terminal) return { found: false };
    const raw = ww.wasm_game_try_solver(solverMode);
    if (raw < 0) return { found: false };
    const tier = Math.floor(raw / CELLS);
    const sq = raw % CELLS;
    const isBlock = (tier === 1);
    let evalP1 = state.turn === 1 ? 0.995 : -0.995;
    if (isBlock && evalOneFn) {
      prepareRootEval(ww);
      evalOneFn();
      const qSide = new Float32Array(ww.memory.buffer, ww.wasm_get_ptr(104), 1)[0];
      evalP1 = evalFromP1(Math.max(-0.99, Math.min(0.99, qSide)), state);
    }
    const labels = [
      '1-Ply Winning Connection!',
      'Forced Must-Play Block',
      '184-T H-Search Winning VC!',
      'MoveCache df-pn Exact Proof!',
    ];
    const margins = ['1-Ply Win', 'Forced Block', 'Proven VC Win', 'df-pn Proven Win'];
    return {
      found: true,
      move: sq,
      label: labels[tier] || 'Exact Proof',
      evalP1,
      marginText: margins[tier] || 'Proven',
    };
  }

  function evalFromP1(qSide, state) { return state.turn === 1 ? qSide : -qSide; }

  function formatMargin(mar, qP1) {
    const pct = Math.round((qP1 + 1) * 50);
    return `Red ${pct}% · Blue ${100 - pct}%`;
  }

  function runParityTest(gpu, wasmInst) {
    const ww = wasmInst || W;
    prepareRootEval(ww);
    ww.wasm_eval_batch_cpu(1);
    const cpuVal = new Float32Array(ww.memory.buffer, ww.wasm_get_ptr(104), 1)[0];
    const cpuMar = new Float32Array(ww.memory.buffer, ww.wasm_get_ptr(105), 1)[0];
    const cpuLg  = new Float32Array(ww.memory.buffer, ww.wasm_get_ptr(103), CELLS).slice();
    prepareRootEval(ww);
    gpu.evalBatch(1);
    const glErr = gpu.gl.getError();
    const gpuVal = new Float32Array(ww.memory.buffer, ww.wasm_get_ptr(104), 1)[0];
    const gpuMar = new Float32Array(ww.memory.buffer, ww.wasm_get_ptr(105), 1)[0];
    const gpuLg  = new Float32Array(ww.memory.buffer, ww.wasm_get_ptr(103), CELLS);
    let maxD = 0;
    for (let i = 0; i < CELLS; i++) maxD = Math.max(maxD, Math.abs(gpuLg[i] - cpuLg[i]));
    const dV = Math.abs(gpuVal - cpuVal), dM = Math.abs(gpuMar - cpuMar);
    const pass = (glErr === 0 && dV < 1e-4 && dM < 1e-4 && maxD < 1e-3);
    return {
      pass, glErr,
      summary: `${pass ? 'PASS' : 'DIFF'} · glErr=${glErr} · max|ΔV|=${dV.toExponential(2)} · max|ΔM|=${dM.toExponential(2)} · max|ΔLogit|=${maxD.toExponential(2)}`,
    };
  }

  return {
    init, reset, getState, playMove, replayHistory, render, formatMove,
    applyMoveToWasm, replayToWasm,
    prepareMctsReset, prepareRootEval, trySolver, evalFromP1, formatMargin, runParityTest,
  };
})();
