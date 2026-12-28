// =============================================================================
// BoardPack SDK Plugin :: Whimsical 2.5D Tak (5x5) Tabletop & Illustrated Guide
// =============================================================================
window.BoardAdapter = (() => {
  const N = 5, CELLS = 25;
  const FILES = ['a', 'b', 'c', 'd', 'e'];
  const DIRS = ['+', '>', '-', '<']; // PTN-style N, E, S, W
  const DIR_NAMES = ['North (↑)', 'East (→)', 'South (↓)', 'West (←)'];
  const DR = [-1, 0, 1, 0], DC = [0, 1, 0, -1];
  const PT_NAMES = ['Flat', 'Wall ▮', 'Capstone ♛'];
  const COL_NAMES = ['Ivory', 'Ebony'];

  const mvIsSlide = (m) => ((m >>> 24) & 1) === 1;
  const mvPlace   = (sq, pt) => ((sq & 31) | ((pt & 3) << 16)) >>> 0;
  const mvPlaceSq = (m) => m & 31;
  const mvPlacePt = (m) => (m >>> 16) & 3;
  const mvSlFr    = (m) => m & 31;
  const mvSlDir   = (m) => (m >>> 5) & 3;
  const mvSlCnt   = (m) => (m >>> 7) & 7;
  const mvSlDmask = (m) => (m >>> 10) & 0xFFF;

  const sqName = (sq) => FILES[sq % N] + String(N - Math.floor(sq / N));

  function decodeDrops(m) {
    const cnt = mvSlCnt(m), dm = mvSlDmask(m);
    const arr = [];
    let rem = cnt;
    for (let i = 0; i < 4 && rem > 0; i++) {
      const d = (dm >>> (i * 3)) & 7;
      arr.push(d);
      rem -= d;
    }
    return arr;
  }

  function formatMove(m) {
    if (m === null || m === undefined) return '—';
    const u = m >>> 0;
    if (!mvIsSlide(u)) {
      const pt = mvPlacePt(u);
      const pfx = pt === 1 ? 'S' : (pt === 2 ? 'C' : '');
      return pfx + sqName(mvPlaceSq(u));
    }
    const cnt = mvSlCnt(u), fr = mvSlFr(u), dir = mvSlDir(u);
    const drops = decodeDrops(u);
    const dStr = drops.length > 1 ? drops.join('') : '';
    return `${cnt > 1 ? cnt : ''}${sqName(fr)}${DIRS[dir]}${dStr}`;
  }

  function capSvg(isWhite) {
    const fill = isWhite ? '#f8eed9' : '#2a2422';
    const shade = isWhite ? '#c9ad7f' : '#120f0e';
    const stroke = isWhite ? '#6f512c' : '#e0b86b';
    const crown = isWhite ? '#d49d3a' : '#f2cf88';
    return `<svg class="tak-cap" viewBox="0 0 48 48" aria-hidden="true">
      <ellipse cx="24" cy="40" rx="15" ry="5.5" fill="${shade}" stroke="${stroke}" stroke-width="1.6"/>
      <path d="M12 37 C13 24, 16 17, 24 11 C32 17, 35 24, 36 37 Z" fill="${fill}" stroke="${stroke}" stroke-width="1.7"/>
      <ellipse cx="24" cy="24" rx="8.5" ry="2.6" fill="none" stroke="${crown}" stroke-width="1.8"/>
      <circle cx="24" cy="9.5" r="4.2" fill="${crown}" stroke="${stroke}" stroke-width="1.3"/>
      <circle cx="22.6" cy="8.2" r="1.2" fill="#fff8e0"/>
    </svg>`;
  }

  function formatHint(m, st) {
    if (m === null || m === undefined) return '—';
    const u = m >>> 0;
    const turn = st ? st.turn : 1;
    const meIdx = turn - 1;
    if (!mvIsSlide(u)) {
      const sq = mvPlaceSq(u), pt = mvPlacePt(u);
      if (st && st.ply < 2) {
        const oppName = COL_NAMES[1 - meIdx];
        return `Place opponent's ${oppName} flat on ${sqName(sq)} (Opening Swap)`;
      }
      if (pt === 1) return `Select Wall ▮ & place on ${sqName(sq)}`;
      if (pt === 2) return `Select Capstone ♛ & place on ${sqName(sq)}`;
      return `Place ${COL_NAMES[meIdx]} Flat on ${sqName(sq)}`;
    }
    const cnt = mvSlCnt(u), fr = mvSlFr(u), dir = mvSlDir(u);
    const drops = decodeDrops(u);
    const parts = [];
    let r = Math.floor(fr / N), c = fr % N;
    for (let i = 0; i < drops.length; i++) {
      r += DR[dir]; c += DC[dir];
      parts.push(`${drops[i]} on ${sqName(r * N + c)}`);
    }
    if (drops.length === 1 && cnt === 1) {
      return `Slide ${sqName(fr)} ${DIR_NAMES[dir]} to ${sqName(r * N + c)}`;
    }
    return `Click ${sqName(fr)}, carry ${cnt} ${DIR_NAMES[dir]}: drop ${parts.join(', ')}`;
  }

  function renderStackLayersHtml(layers, topPt, maxVis = 7) {
    const showN = Math.min(layers.length, maxVis);
    const startI = layers.length - showN;
    const stepPx = showN <= 4 ? 7 : 5;
    let html = '';
    for (let k = 0; k < showN; k++) {
      const colCls = layers[startI + k] === 0 ? 'w' : 'b';
      const isTop = (k === showN - 1);
      const botPct = 8 + k * stepPx;
      if (isTop && topPt === 1) {
        html += `<div class="tak-wall ${colCls}" style="bottom:${botPct + 14}%;z-index:${k + 2}"></div>`;
      } else if (isTop && topPt === 2) {
        html += `<div style="position:absolute;inset:0;transform:translateY(-${Math.min(k * 5.5, 28)}%);z-index:${k + 2};display:flex;align-items:center;justify-content:center;">${capSvg(colCls === 'w')}</div>`;
      } else {
        html += `<div class="tak-layer ${colCls}" style="bottom:${botPct}%;z-index:${k + 1}"></div>`;
      }
    }
    return html;
  }

  function sqCenterSvg(sq) {
    return [(sq % N) * 100 + 50, Math.floor(sq / N) * 100 + 50];
  }

  function buildArrowSvg(frSq, toSq, color, markerId, width, opacity, dashed) {
    const [x1, y1] = sqCenterSvg(frSq);
    const [x2, y2] = sqCenterSvg(toSq);
    const dx = x2 - x1, dy = y2 - y1, len = Math.hypot(dx, dy) || 1;
    const sx = x1 + (dx / len) * 20, sy = y1 + (dy / len) * 20;
    const ex = x2 - (dx / len) * 24, ey = y2 - (dy / len) * 24;
    const dashAttr = dashed ? ' stroke-dasharray="10 7"' : '';
    return `<line x1="${sx.toFixed(1)}" y1="${sy.toFixed(1)}" x2="${ex.toFixed(1)}" y2="${ey.toFixed(1)}" stroke="${color}" stroke-width="${width}" stroke-linecap="round" opacity="${opacity}"${dashAttr} marker-end="url(#${markerId})"/>`;
  }

  let W, cfg, mountEl, cbs;
  let sqEls = [], ctxBarEl, piecesEl, hintLblEl, footEl, fxLayerEl, wakeGEl, hintGEl;
  let cachedState = null;
  let placeType = 0; // 0=Flat, 1=Wall, 2=Cap
  let dismissedWelcome = false;
  let inspectedSq = -1;

  // Interactive stack-slide builder state
  let slideSel = null; // { fr, cnt, dir (-1 until chosen), drops: [] }
  let pendingAnim = null;
  let animTimers = [];

  function clearAnims() {
    for (const id of animTimers) clearTimeout(id);
    animTimers = [];
    if (fxLayerEl) fxLayerEl.innerHTML = '';
    if (wakeGEl) wakeGEl.innerHTML = '';
    for (let sq = 0; sq < sqEls.length; sq++) {
      const el = sqEls[sq];
      if (!el) continue;
      el.classList.remove('tak-anim-step');
      el.style.removeProperty('--step-delay');
    }
  }

  function clearSlide() { slideSel = null; }
  function clearSelection() { clearSlide(); }

  function openTutorial(page = 0) {
    dismissedWelcome = true;
    cbs.requestRender();
    if (cbs.openHowToPlay) cbs.openHowToPlay(page);
  }

  // Filter WASM's exact legal moves matching the current partial slide state!
  function matchingSlideMoves(state, sel) {
    if (!sel) return [];
    const prefix = sel.drops;
    return state.legalMoves.filter(m => {
      if (!mvIsSlide(m)) return false;
      if (mvSlFr(m) !== sel.fr || mvSlCnt(m) !== sel.cnt) return false;
      if (sel.dir >= 0 && mvSlDir(m) !== sel.dir) return false;
      const d = decodeDrops(m);
      if (d.length < prefix.length) return false;
      for (let i = 0; i < prefix.length; i++) {
        if (i < prefix.length - 1 && d[i] !== prefix[i]) return false;
        if (i === prefix.length - 1 && d[i] < prefix[i]) return false;
      }
      return true;
    });
  }

  function getValidStepTargets(state, sel) {
    const targets = new Map(); // sq -> { action: 'step'|'add'|'direct', dir, mv? }
    if (!sel) return targets;
    const matches = matchingSlideMoves(state, sel);
    const droppedSoFar = sel.drops.reduce((a, b) => a + b, 0);
    const rem = sel.cnt - droppedSoFar;
    const stepIdx = sel.drops.length; // 0 = haven't stepped yet

    if (stepIdx === 0) {
      // Can step 1 square in any direction that has legal slide moves!
      for (let d = 0; d < 4; d++) {
        const dirMvs = matches.filter(m => mvSlDir(m) === d);
        if (dirMvs.length === 0) continue;
        const r = Math.floor(sel.fr / N) + DR[d], c = (sel.fr % N) + DC[d];
        const sq = r * N + c;
        // If only 1 possible move in this direction (e.g. cnt===1 or blocked beyond), commit directly!
        if (dirMvs.length === 1) targets.set(sq, { action: 'direct', dir: d, mv: dirMvs[0] });
        else targets.set(sq, { action: 'step', dir: d });
      }
    } else {
      const d = sel.dir;
      const curR = Math.floor(sel.fr / N) + DR[d] * stepIdx;
      const curC = (sel.fr % N) + DC[d] * stepIdx;
      const curSq = curR * N + curC;
      // Option 1: Drop 1 more onto current square (if any legal move has drops[stepIdx-1] > sel.drops[stepIdx-1])
      if (rem > 0 && matches.some(m => decodeDrops(m)[stepIdx - 1] > sel.drops[stepIdx - 1])) {
        targets.set(curSq, { action: 'add', dir: d });
      }
      // Option 2: Advance 1 square further in direction `d` (if any legal move has length > stepIdx with exact current prefix)
      const advMvs = matches.filter(m => {
        const dr = decodeDrops(m);
        return dr.length > stepIdx && dr[stepIdx - 1] === sel.drops[stepIdx - 1];
      });
      if (rem > 0 && advMvs.length > 0) {
        const nr = curR + DR[d], nc = curC + DC[d];
        const nsq = nr * N + nc;
        if (advMvs.length === 1) targets.set(nsq, { action: 'direct', dir: d, mv: advMvs[0] });
        else targets.set(nsq, { action: 'step', dir: d });
      }
    }
    return targets;
  }

  function tryCommitExactSlide(state) {
    if (!slideSel) return false;
    const dropped = slideSel.drops.reduce((a, b) => a + b, 0);
    if (dropped !== slideSel.cnt) return false;
    let dm = 0;
    for (let i = 0; i < slideSel.drops.length; i++) dm |= (slideSel.drops[i] << (i * 3));
    const mv = ((1 << 24) | (slideSel.fr & 31) | ((slideSel.dir & 3) << 5) | ((slideSel.cnt & 7) << 7) | ((dm & 0xFFF) << 10)) >>> 0;
    if (state.legalMoves.includes(mv)) {
      clearSlide();
      cbs.onHumanMove(mv);
      return true;
    }
    return false;
  }

  function onSquareClick(sq) {
    if (!cbs.isHumanTurn() || !cachedState || cachedState.terminal) return;
    if (!Number.isInteger(sq) || sq < 0 || sq >= CELLS) return;
    const st = cachedState;
    const hadSlide = !!slideSel;

    // 1. If currently sliding a stack: handle step / drop / cancel!
    if (slideSel) {
      if (sq === slideSel.fr && slideSel.drops.length === 0) {
        clearSlide();
        cbs.requestRender();
        return;
      }
      const targets = getValidStepTargets(st, slideSel);
      const t = targets.get(sq);
      if (t) {
        if (t.action === 'direct') {
          clearSlide();
          cbs.onHumanMove(t.mv);
          return;
        } else if (t.action === 'step') {
          slideSel.dir = t.dir;
          slideSel.drops.push(1);
          if (!tryCommitExactSlide(st)) cbs.requestRender();
          return;
        } else if (t.action === 'add') {
          slideSel.drops[slideSel.drops.length - 1] += 1;
          if (!tryCommitExactSlide(st)) cbs.requestRender();
          return;
        }
      }
      // Clicked elsewhere -> cancel slide without accidentally committing a stone placement
      clearSlide();
      cbs.requestRender();
      return;
    }

    // 2. Empty square -> place selected piece type!
    const cell = st.cells[sq];
    if (cell.h === 0) {
      const pt = st.ply < 2 ? 0 : placeType;
      const mv = mvPlace(sq, pt);
      if (st.legalMoves.includes(mv)) {
        cbs.onHumanMove(mv);
      } else if (hadSlide) {
        cbs.requestRender();
      }
      return;
    }

    // 3. Controlled stack (after ply 1) -> start stack slide!
    const myCol = st.turn - 1;
    if (st.ply >= 2 && cell.topCol === myCol) {
      const maxC = Math.min(cell.h, 5);
      // Verify at least 1 slide move exists from this square
      const hasAny = st.legalMoves.some(m => mvIsSlide(m) && mvSlFr(m) === sq);
      if (hasAny) {
        // Default carry count: pick largest legal carry up to maxC (or 1 if height 1)
        let defCnt = maxC;
        while (defCnt > 1 && !st.legalMoves.some(m => mvIsSlide(m) && mvSlFr(m) === sq && mvSlCnt(m) === defCnt)) defCnt--;
        slideSel = { fr: sq, cnt: defCnt, dir: -1, drops: [] };
        inspectedSq = sq;
        cbs.requestRender();
        return;
      }
    }
    if (hadSlide) cbs.requestRender();
  }

  function init(wasm, config, mount, callbacks) {
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    document.getElementById('boardCabinet')?.classList.add('tak-cabinet');

    mountEl.innerHTML =
      '<div class="tak-wrap">' +
        '<div class="tak-toolbar">' +
          '<div class="tak-pieces" id="takPieces"></div>' +
          '<div class="tak-hint-lbl" id="takHintLbl">Empty = place · Stack = slide</div>' +
        '</div>' +
        '<div class="tak-ctx-bar" id="takCtxBar"></div>' +
        '<div class="tak-board-shell">' +
          '<div class="coord-row top" id="tkCT" style="grid-template-columns:repeat(5,1fr)"></div>' +
          '<div class="coord-col left" id="tkCL" style="grid-template-rows:repeat(5,1fr)"></div>' +
          '<div class="tak-well"><div class="tak-grid" id="takGrid" role="grid" aria-label="Tak 5x5 wooden board">' +
            '<div class="tak-diamond d1"></div><div class="tak-diamond d2"></div>' +
            '<div class="tak-diamond d3"></div><div class="tak-diamond d4"></div>' +
            '<svg class="tak-arrow-svg" id="takArrowSvg" viewBox="0 0 500 500" aria-hidden="true">' +
              '<defs>' +
                '<marker id="takArrGold" markerWidth="6" markerHeight="6" refX="4.2" refY="3" orient="auto"><polygon points="0 0, 6 3, 0 6" fill="#f7da8c"/></marker>' +
                '<marker id="takArrHint" markerWidth="6" markerHeight="6" refX="4.2" refY="3" orient="auto"><polygon points="0 0, 6 3, 0 6" fill="#67f0a6"/></marker>' +
              '</defs>' +
              '<g id="takWakeG"></g><g id="takHintG"></g>' +
            '</svg>' +
            '<div class="tak-fx-layer" id="takFxLayer" aria-hidden="true"></div>' +
          '</div></div>' +
          '<div class="coord-col right" id="tkCR" style="grid-template-rows:repeat(5,1fr)"></div>' +
          '<div class="coord-row bottom" id="tkCB" style="grid-template-columns:repeat(5,1fr)"></div>' +
        '</div>' +
        '<div class="tak-footbar" id="takFoot"></div>' +
      '</div>';

    piecesEl  = mountEl.querySelector('#takPieces');
    hintLblEl = mountEl.querySelector('#takHintLbl');
    ctxBarEl  = mountEl.querySelector('#takCtxBar');
    footEl    = mountEl.querySelector('#takFoot');
    fxLayerEl = mountEl.querySelector('#takFxLayer');
    wakeGEl   = mountEl.querySelector('#takWakeG');
    hintGEl   = mountEl.querySelector('#takHintG');

    const cT = mountEl.querySelector('#tkCT'), cB = mountEl.querySelector('#tkCB');
    const cL = mountEl.querySelector('#tkCL'), cR = mountEl.querySelector('#tkCR');
    for (let i = 0; i < N; i++) {
      const f = FILES[i].toUpperCase(), rk = String(N - i);
      for (const el of [cT, cB]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = f; el.appendChild(d); }
      for (const el of [cL, cR]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = rk; el.appendChild(d); }
    }

    const grid = mountEl.querySelector('#takGrid');
    const arrowSvg = mountEl.querySelector('#takArrowSvg');
    sqEls = [];
    for (let sq = 0; sq < CELLS; sq++) {
      const r = Math.floor(sq / N), c = sq % N;
      const el = document.createElement('div');
      el.className = 'tak-sq ' + (((r + c) & 1) === 0 ? 'light' : 'dark');
      el.addEventListener('click', () => onSquareClick(sq));
      el.addEventListener('mouseenter', () => {
        if (cachedState && cachedState.cells[sq].h > 0) { inspectedSq = sq; renderFooter(cachedState); }
      });
      grid.insertBefore(el, arrowSvg);
      sqEls.push(el);
    }
    reset();
  }

  function reset() {
    W.wasm_game_reset();
    clearSlide();
    clearAnims();
    placeType = 0;
    inspectedSq = -1;
    pendingAnim = null;
    getState();
  }

  function getState() {
    const s = new Int32Array(W.memory.buffer, W.wasm_game_get_state(), 704);
    const turn = s[0], ply = s[1], winner = s[2], winType = s[3], term = s[4] === 1;
    const st0 = s[5], cp0 = s[6], st1 = s[7], cp1 = s[8];
    const f0 = s[9], f1 = s[10], lastFr = s[11], lastTo = s[12];
    const underTak = s[13] === 1, nm = s[14];

    const cells = [];
    for (let sq = 0; sq < CELLS; sq++) {
      const w = s[16 + sq] >>> 0;
      const h = (w >>> 22) & 63;
      const showH = Math.min(h, 20);
      const topPt = (w >>> 20) & 3;
      const winRoad = ((w >>> 28) & 1) === 1;
      const layers = [];
      for (let i = 0; i < showH; i++) layers.push((w >>> i) & 1);
      cells.push({ h, topPt, topCol: layers.length > 0 ? layers[layers.length - 1] : -1, layers, winRoad });
    }
    const legalMoves = [];
    for (let i = 0; i < nm; i++) legalMoves.push(s[41 + i] >>> 0);

    let goTitle = 'Draw Game', goScore = `${f0} — ${f1} Flats`, goSub = 'Both players tied on Flat Stones.';
    if (winner === 1) {
      goTitle = winType === 1 ? 'Ivory Completes a Road!' : 'Ivory Wins on Flats!';
      goSub = winType === 1 ? `Connected opposite edges in ${ply} plies.` : `Led ${f0} to ${f1} visible Flat Stones.`;
    } else if (winner === 2) {
      goTitle = winType === 1 ? 'Ebony Completes a Road!' : 'Ebony Wins on Flats!';
      goSub = winType === 1 ? `Connected opposite edges in ${ply} plies.` : `Led ${f1} to ${f0} visible Flat Stones.`;
    }

    cachedState = {
      turn, ply, winner, winType, terminal: term,
      stones: [st0, st1], caps: [cp0, cp1], flats: [f0, f1],
      lastFr, lastTo, underTak, cells, legalMoves,
      p1Score: f0, p2Score: f1,
      metaTag: ply < 2 ? 'Opening Swap' : `Ply ${ply} · ${st0}/${st1} left`,
      goTitle, goScore, goSub,
      specialBtn: null,
      statusHint: ply < 2 ? 'Opening swap (place opponent flat) · ' : (underTak ? '⚠ TAK! ' : ''),
    };
    return cachedState;
  }

  function playMove(mv) {
    if (typeof mv !== 'number' || !Number.isInteger(mv) || mv < 0 || mv > 0xFFFFFFFF) return { ok: false };
    const preSt = cachedState || getState();
    const prevCells = preSt.cells.map(c => ({ h: c.h, topPt: c.topPt, layers: c.layers.slice() }));
    const u = mv >>> 0;
    const ok = W.wasm_game_play(u);
    if (!ok) return { ok: false };
    clearSlide();
    const post = getState();
    if (mvIsSlide(u)) {
      const fr = mvSlFr(u), dir = mvSlDir(u), cnt = mvSlCnt(u), drops = decodeDrops(u);
      const trail = [];
      let r = Math.floor(fr / N), c = fr % N;
      for (let i = 0; i < drops.length; i++) {
        r += DR[dir]; c += DC[dir];
        trail.push(r * N + c);
      }
      const endSq = trail.length ? trail[trail.length - 1] : -1;
      const crush = !!(prevCells && endSq >= 0 && prevCells[endSq].topPt === 1 && post.cells[endSq].topPt === 2);
      const srcCell = prevCells[fr];
      const carriedLayers = srcCell ? srcCell.layers.slice(Math.max(0, srcCell.layers.length - cnt)) : [];
      const carriedTopPt = srcCell ? srcCell.topPt : 0;
      pendingAnim = { kind: 'slide', fr, dir, cnt, drops, trail, carriedLayers, carriedTopPt, crush };
      return {
        ok: true,
        notation: formatMove(u),
        soundType: 'slide',
        soundMeta: { steps: drops.length, crush, takAlert: post.underTak },
        fxHandled: true,
      };
    }
    const sq = mvPlaceSq(u), pt = mvPlacePt(u);
    const isSwap = preSt.ply < 2;
    const placedCol = isSwap ? (1 - (preSt.turn - 1)) : (preSt.turn - 1);
    pendingAnim = { kind: 'place', sq, pt, isSwap, placedCol };
    const soundType = pt === 2 ? 'cap' : (pt === 1 ? 'wall' : 'flat');
    return { ok: true, notation: formatMove(u), soundType, soundMeta: { takAlert: post.underTak }, fxHandled: true };
  }

  function replayHistory(mvs) {
    reset();
    let applied = 0, ok = true;
    for (const m of mvs) {
      if (typeof m !== 'number' || !Number.isInteger(m) || m < 0 || m > 0xFFFFFFFF || !W.wasm_game_play(m >>> 0)) {
        ok = false; break;
      }
      applied++;
    }
    pendingAnim = null;
    getState();
    return { ok, applied };
  }

  function renderFooter(st) {
    const resTxt = `Ivory: ${st.stones[0]}st ${st.caps[0]}cap · Ebony: ${st.stones[1]}st ${st.caps[1]}cap`;
    if (inspectedSq >= 0 && st.cells[inspectedSq].h > 0) {
      const c = st.cells[inspectedSq];
      const prefix = c.h > c.layers.length ? `<span class="tak-chip" style="opacity:0.78">+${c.h - c.layers.length}…</span>` : '';
      const chips = prefix + c.layers.map((col, idx) => {
        const isTop = idx === c.layers.length - 1;
        const sym = isTop ? (c.topPt === 1 ? '▮' : c.topPt === 2 ? '♛' : '◼') : '◼';
        return `<span class="tak-chip ${col === 0 ? 'w' : 'b'}">${sym}</span>`;
      }).join('');
      footEl.innerHTML = `<span>${sqName(inspectedSq)} (${c.h}): <span class="tak-chips">${chips}</span></span><span>${resTxt}</span>`;
    } else {
      footEl.innerHTML = `<span>Hover any stack to inspect layers</span><span>${resTxt}</span>`;
    }
  }

  function render(st, ui) {
    const anim = pendingAnim;
    pendingAnim = null;
    if (slideSel && (!ui.humanCanAct || st.terminal || matchingSlideMoves(st, slideSel).length === 0)) {
      clearSlide();
    }
    const meIdx = st.turn - 1;
    // Ensure selected piece type is still available
    if (placeType === 2 && st.caps[meIdx] === 0) placeType = 0;
    if (placeType !== 2 && st.stones[meIdx] === 0 && st.caps[meIdx] > 0) placeType = 2;

    // Decode active Hint move (if any) for toolbar highlight, context guide, and on-board badges/arrows
    let hintInfo = null;
    if (ui.hintMove !== null && ui.hintMove !== undefined && !st.terminal) {
      const hu = ui.hintMove >>> 0;
      if (!mvIsSlide(hu)) {
        hintInfo = {
          isSlide: false, mv: hu, sq: mvPlaceSq(hu), pt: mvPlacePt(hu), isSwap: st.ply < 2,
          sqs: new Set([mvPlaceSq(hu)]), dropsMap: new Map(),
        };
      } else {
        const fr = mvSlFr(hu), dir = mvSlDir(hu), cnt = mvSlCnt(hu), drops = decodeDrops(hu);
        const sqs = new Set([fr]);
        const dropsMap = new Map();
        let hr = Math.floor(fr / N), hc = fr % N, endSq = fr;
        for (let i = 0; i < drops.length; i++) {
          hr += DR[dir]; hc += DC[dir];
          if (hr >= 0 && hr < N && hc >= 0 && hc < N) {
            endSq = hr * N + hc;
            sqs.add(endSq);
            dropsMap.set(endSq, drops[i]);
          }
        }
        hintInfo = { isSlide: true, mv: hu, fr, dir, cnt, drops, endSq, sqs, dropsMap };
      }
    }

    // 1. Piece Selector Bar (shows opponent's stone swatch unmistakably on Turn 1 Opening Swap!)
    const oppIdx = 1 - meIdx;
    if (st.ply < 2 && !st.terminal) {
      const oppCls = oppIdx === 0 ? 'w' : 'b';
      const oppName = COL_NAMES[oppIdx];
      piecesEl.innerHTML =
        `<div class="tak-swap-banner">` +
          `<span>🔄 Turn 1 Swap (${st.ply + 1}/2): Placing</span>` +
          `<span class="tak-swatch ${oppCls}" aria-hidden="true"></span>` +
          `<strong>${oppName}'s Flat (Opponent)</strong>` +
        `</div>`;
      if (hintLblEl) hintLblEl.textContent = 'Tip: tuck opponent in a corner!';
    } else {
      const stCnt = st.stones[meIdx], cpCnt = st.caps[meIdx];
      const dis = (!ui.humanCanAct || st.terminal);
      const hPt = (hintInfo && !hintInfo.isSlide && ui.humanCanAct) ? hintInfo.pt : -1;
      piecesEl.innerHTML =
        `<button class="tak-pbtn ${placeType === 0 ? 'active' : ''}${hPt === 0 ? ' hint-pbtn' : ''}" data-pt="0" ${(dis || stCnt === 0) ? 'disabled' : ''}>◼ Flat <span class="cnt">(${stCnt})</span></button>` +
        `<button class="tak-pbtn ${placeType === 1 ? 'active' : ''}${hPt === 1 ? ' hint-pbtn' : ''}" data-pt="1" ${(dis || stCnt === 0) ? 'disabled' : ''}>▮ Wall <span class="cnt">(${stCnt})</span></button>` +
        `<button class="tak-pbtn ${placeType === 2 ? 'active' : ''}${hPt === 2 ? ' hint-pbtn' : ''}" data-pt="2" ${(dis || cpCnt === 0) ? 'disabled' : ''}>♛ Cap <span class="cnt">(${cpCnt})</span></button>`;
      piecesEl.querySelectorAll('.tak-pbtn').forEach(btn => {
        btn.addEventListener('click', () => {
          if (!cbs.isHumanTurn()) return;
          placeType = Number(btn.dataset.pt);
          clearSlide();
          cbs.requestRender();
        });
      });
      if (hintLblEl) hintLblEl.textContent = 'Empty = place · Stack = slide';
    }

    // 2. Context / Stack Slide / Hint Guide / Opening Swap / Tak Alert / Welcome Banner
    if (slideSel && ui.humanCanAct && !st.terminal) {
      const cell = st.cells[slideSel.fr];
      const maxC = Math.min(cell.h, 5);
      const dropped = slideSel.drops.reduce((a, b) => a + b, 0);
      const rem = slideSel.cnt - dropped;
      let pills = '';
      if (slideSel.drops.length === 0 && maxC > 1) {
        pills = '<div class="tak-carry-pills"><span>Carry:</span>';
        for (let k = 1; k <= maxC; k++) {
          const okK = st.legalMoves.some(m => mvIsSlide(m) && mvSlFr(m) === slideSel.fr && mvSlCnt(m) === k);
          if (!okK) continue;
          pills += `<button class="tak-cpill ${slideSel.cnt === k ? 'active' : ''}" data-k="${k}">${k}</button>`;
        }
        pills += '</div>';
      }
      const stepMsg = slideSel.drops.length === 0
        ? `Stack ${sqName(slideSel.fr)} · Pick ${slideSel.cnt}, click a green square to slide`
        : `${sqName(slideSel.fr)} (${rem} left) · Click green square to drop or continue`;
      const canDropAll = slideSel.drops.length > 0 && rem > 0 && matchingSlideMoves(st, slideSel).some(m => {
        const d = decodeDrops(m);
        return d.length === slideSel.drops.length && d[d.length - 1] === slideSel.drops[slideSel.drops.length - 1] + rem;
      });
      ctxBarEl.className = 'tak-ctx-bar visible';
      ctxBarEl.innerHTML = `<span>${stepMsg}</span><div style="display:flex;gap:5px;align-items:center;">${pills}`
        + (canDropAll ? '<button class="tak-cpill active" id="takDropAll">Drop All</button>' : '')
        + '<button class="tak-cpill" id="takCancelSl">Cancel</button></div>';
      ctxBarEl.querySelectorAll('.tak-cpill[data-k]').forEach(b => b.addEventListener('click', () => {
        if (!slideSel || !cbs.isHumanTurn()) return;
        slideSel.cnt = Number(b.dataset.k);
        cbs.requestRender();
      }));
      ctxBarEl.querySelector('#takDropAll')?.addEventListener('click', () => {
        if (!slideSel || !cbs.isHumanTurn()) return;
        slideSel.drops[slideSel.drops.length - 1] += rem;
        tryCommitExactSlide(st);
      });
      ctxBarEl.querySelector('#takCancelSl')?.addEventListener('click', () => { clearSlide(); cbs.requestRender(); });
    } else if (hintInfo && ui.humanCanAct) {
      let actionBtn = '';
      if (!hintInfo.isSlide && !hintInfo.isSwap && placeType !== hintInfo.pt) {
        actionBtn = `<button class="tak-cpill active" id="takHintPickPt">Select ${PT_NAMES[hintInfo.pt]}</button>`;
      } else if (hintInfo.isSlide) {
        actionBtn = `<button class="tak-cpill active" id="takHintStartSlide">Pick ${sqName(hintInfo.fr)} (${hintInfo.cnt})</button>`;
      }
      ctxBarEl.className = 'tak-ctx-bar visible hint-tip';
      ctxBarEl.innerHTML = `<span>💡 <strong>Hint:</strong> ${formatHint(hintInfo.mv, st)}</span>`
        + (actionBtn ? `<div style="display:flex;gap:5px;">${actionBtn}</div>` : '');
      ctxBarEl.querySelector('#takHintPickPt')?.addEventListener('click', () => {
        if (!cbs.isHumanTurn()) return;
        placeType = hintInfo.pt;
        cbs.requestRender();
      });
      ctxBarEl.querySelector('#takHintStartSlide')?.addEventListener('click', () => {
        if (!cbs.isHumanTurn()) return;
        slideSel = { fr: hintInfo.fr, cnt: hintInfo.cnt, dir: -1, drops: [] };
        inspectedSq = hintInfo.fr;
        cbs.requestRender();
      });
    } else if (st.underTak && !st.terminal) {
      ctxBarEl.className = 'tak-ctx-bar visible tak-alert';
      ctxBarEl.innerHTML = '<span>⚠ <strong>TAK!</strong> Opponent threatens a winning Road on their next turn — block or win!</span>';
    } else if (st.ply < 2 && ui.humanCanAct && !st.terminal) {
      const oppName = COL_NAMES[oppIdx];
      const msg = st.ply === 0
        ? `🔄 <strong>Opening Swap (1/2):</strong> You place <strong>${oppName}'s (your opponent's)</strong> flat stone first! Normal play starts on Turn 2.`
        : `🔄 <strong>Opening Swap (2/2):</strong> Place <strong>${oppName}'s (opponent's)</strong> flat stone — Walls &amp; Capstones unlock right after!`;
      const guideBtns = !dismissedWelcome
        ? '<div style="display:flex;gap:5px;"><button class="tak-cpill active" id="takOpenGuide">How to Play</button><button class="tak-cpill" id="takHideGuide">✕</button></div>'
        : '';
      ctxBarEl.className = 'tak-ctx-bar visible swap-tip';
      ctxBarEl.innerHTML = `<span>${msg}</span>${guideBtns}`;
      ctxBarEl.querySelector('#takOpenGuide')?.addEventListener('click', () => openTutorial(3));
      ctxBarEl.querySelector('#takHideGuide')?.addEventListener('click', () => { dismissedWelcome = true; cbs.requestRender(); });
    } else {
      ctxBarEl.className = 'tak-ctx-bar';
      ctxBarEl.innerHTML = '';
    }

    // 3. Aggregate Spinor Mind probability per destination square
    const sqMind = new Map();
    if (ui.showMind && ui.mindMap && ui.mindMap.size > 0) {
      ui.mindMap.forEach((v, mv) => {
        const u = mv >>> 0;
        let sq;
        if (!mvIsSlide(u)) sq = mvPlaceSq(u);
        else {
          const fr = mvSlFr(u), dir = mvSlDir(u), steps = decodeDrops(u).length;
          sq = (Math.floor(fr / N) + DR[dir] * steps) * N + ((fr % N) + DC[dir] * steps);
        }
        sqMind.set(sq, (sqMind.get(sq) || 0) + v.share);
      });
    }

    const hintSqs = hintInfo ? hintInfo.sqs : new Set();

    // Draw Hint directional arrow on #takHintG for slide hints!
    if (hintGEl) {
      if (hintInfo && hintInfo.isSlide && hintInfo.endSq !== hintInfo.fr) {
        const op = slideSel ? '0.45' : '0.92';
        hintGEl.innerHTML = buildArrowSvg(hintInfo.fr, hintInfo.endSq, '#67f0a6', 'takArrHint', 12, op, true);
      } else {
        hintGEl.innerHTML = '';
      }
    }

    // Highlight squares along active slide path & valid next step targets
    const stepTargets = (slideSel && ui.humanCanAct && !st.terminal) ? getValidStepTargets(st, slideSel) : new Map();
    const pathDrops = new Map();
    if (slideSel && slideSel.dir >= 0) {
      for (let i = 0; i < slideSel.drops.length; i++) {
        const psq = (Math.floor(slideSel.fr / N) + DR[slideSel.dir] * (i + 1)) * N + ((slideSel.fr % N) + DC[slideSel.dir] * (i + 1));
        pathDrops.set(psq, slideSel.drops[i]);
      }
    }

    // Effective piece color & type for hover ghost preview on empty squares
    const ghostColCls = (st.ply < 2 ? oppIdx : meIdx) === 0 ? 'w' : 'b';
    const ghostPt = st.ply < 2 ? 0 : placeType;

    // 4. Render all 25 sculpted squares, hover previews & 2.5D stacks
    const slideOrigins = new Set();
    for (const m of st.legalMoves) {
      if (mvIsSlide(m)) slideOrigins.add(mvSlFr(m));
    }
    for (let sq = 0; sq < CELLS; sq++) {
      const r = Math.floor(sq / N), c = sq % N;
      const el = sqEls[sq];
      const cell = st.cells[sq];
      const isOwnStack = st.ply >= 2 && cell.h > 0 && cell.topCol === meIdx && slideOrigins.has(sq);
      const canPlaceHere = cell.h === 0 && (st.ply < 2 || st.stones[meIdx] > 0 || st.caps[meIdx] > 0);
      const isTarget = stepTargets.has(sq);
      const clickable = !st.terminal && ui.humanCanAct && (isTarget || (!slideSel && (canPlaceHere || isOwnStack)));

      el.className = 'tak-sq ' + (((r + c) & 1) === 0 ? 'light' : 'dark')
        + (clickable ? ' clickable' : '')
        + (slideSel && slideSel.fr === sq ? ' selected' : '')
        + (isTarget ? ' step-target' : '')
        + (pathDrops.has(sq) ? ' step-path' : '')
        + ((sq === st.lastFr || sq === st.lastTo) && st.ply > 0 ? ' last-sq' : '')
        + (hintSqs.has(sq) ? ' hint-sq' : '')
        + (cell.winRoad ? ' win-road' : '');

      let html = '';
      if (cell.h > 0 && cell.layers.length > 0) {
        html += `<div class="tak-stack-box">${renderStackLayersHtml(cell.layers, cell.topPt, 7)}</div>`;
        if (cell.h >= 2) html += `<div class="tak-hbadge">${cell.h}</div>`;
      } else if (clickable && canPlaceHere && !slideSel) {
        // Live translucent hover ghost preview (shows OPPONENT's flat color on Turn 1 Swap,
        // and immediately reveals the hinted piece type on the hinted square!)
        const isHintPlace = !!(hintInfo && !hintInfo.isSlide && hintInfo.sq === sq);
        const effPt = isHintPlace ? hintInfo.pt : ghostPt;
        let gInner = '';
        if (effPt === 1) gInner = `<div class="tak-wall ${ghostColCls}" style="bottom:22%"></div>`;
        else if (effPt === 2) gInner = `<div style="position:absolute;inset:0;display:flex;align-items:center;justify-content:center;">${capSvg(ghostColCls === 'w')}</div>`;
        else gInner = `<div class="tak-layer ${ghostColCls}" style="bottom:8%"></div>`;
        const oppTag = st.ply < 2 ? '<div class="tak-ghost-opp">OPP</div>' : '';
        html += `<div class="tak-ghost${isHintPlace ? ' hinted' : ''}">${gInner}${oppTag}</div>`;
      }

      if (pathDrops.has(sq)) html += `<div class="tak-drop-badge">+${pathDrops.get(sq)}</div>`;
      // Explicit on-board Hint pills (PICK N / +d / SWAP OPP / FLAT / WALL / CAP)
      if (hintInfo && !slideSel) {
        if (!hintInfo.isSlide && hintInfo.sq === sq) {
          const lbl = hintInfo.isSwap
            ? `<span class="tak-swatch sm ${oppIdx === 0 ? 'w' : 'b'}"></span>SWAP`
            : (hintInfo.pt === 1 ? 'WALL ▮' : (hintInfo.pt === 2 ? 'CAP ♛' : 'FLAT'));
          html += `<div class="tak-hint-pill">${lbl}</div>`;
        } else if (hintInfo.isSlide) {
          if (hintInfo.fr === sq) html += `<div class="tak-hint-pill origin">PICK ${hintInfo.cnt}</div>`;
          else if (hintInfo.dropsMap.has(sq)) html += `<div class="tak-hint-pill drop">+${hintInfo.dropsMap.get(sq)}</div>`;
        }
      }
      if (ui.showMind && sqMind.has(sq)) {
        const pct = Math.round(sqMind.get(sq) * 100);
        if (pct >= 3) html += `<div class="tak-mind-tag">${pct}%</div>`;
      }
      el.innerHTML = html;
    }

    // 5. Real Gliding Stack-Slide & Stone-Drop Animations (only cleared on new move / reset, never killed by mid-search renders!)
    if (anim) {
      clearAnims();
      if (anim.kind === 'place' && sqEls[anim.sq]) {
        const el = sqEls[anim.sq];
        const box = el.querySelector('.tak-stack-box');
        if (box) {
          box.classList.add('tak-anim-drop');
          animTimers.push(setTimeout(() => box.classList.remove('tak-anim-drop'), 300));
        }
        el.classList.add('tak-anim-step');
        animTimers.push(setTimeout(() => el.classList.remove('tak-anim-step'), 400));
        if (anim.isSwap && fxLayerEl) {
          const pop = document.createElement('div');
          pop.className = 'tak-fx-pop swap';
          pop.style.left = `${(anim.sq % N) * 20 + 10}%`;
          pop.style.top = `${Math.floor(anim.sq / N) * 20 + 4}%`;
          pop.textContent = `Swap (${COL_NAMES[anim.placedCol]})`;
          fxLayerEl.appendChild(pop);
          animTimers.push(setTimeout(() => pop.remove(), 950));
        }
        if (cbs && cbs.fx) {
          if (anim.pt === 2) {
            cbs.fx.burstEl(el, {
              count: 18, colors: ['#fae09c', '#fff4d4', '#f0b848', '#7cebb0'],
              speed: 2.15, size: 3.2, life: 600, shape: 'diamond',
              ring: { color: '#f7dc8e', radius: 38, width: 2.2 },
            });
          } else if (anim.isSwap) {
            cbs.fx.burstEl(el, {
              count: 15, colors: ['#f7dc8e', '#ffbe68', '#fff4d4'],
              speed: 1.85, size: 2.9, life: 540, shape: 'mixed',
              ring: { color: '#f4c96b', radius: 34, width: 1.9 },
            });
          } else {
            cbs.fx.burstEl(el, {
              count: 9,
              colors: anim.placedCol === 0 ? ['#fff8e8', '#fae09c', '#e6cf9e'] : ['#fae09c', '#d8a65a', '#c9baa6'],
              speed: 1.35, size: 2.4, life: 400, shape: 'dust',
            });
          }
        }
      } else if (anim.kind === 'slide' && anim.trail.length) {
        const stepMs = 155;
        const endSq = anim.trail[anim.trail.length - 1];
        // Fading golden motion-wake arrow showing the exact slide path
        if (wakeGEl && endSq !== anim.fr) {
          wakeGEl.innerHTML = buildArrowSvg(anim.fr, endSq, '#f7da8c', 'takArrGold', 10, '0.82', false);
          wakeGEl.classList.remove('fading');
          void wakeGEl.getBoundingClientRect();
          wakeGEl.classList.add('fading');
          animTimers.push(setTimeout(() => { if (wakeGEl) { wakeGEl.innerHTML = ''; wakeGEl.classList.remove('fading'); } }, stepMs * anim.trail.length + 520));
        }

        // Gliding 2.5D carried stack moving step-by-step from fr along trail, shedding dropped stones bottom-first!
        if (fxLayerEl && anim.carriedLayers.length > 0) {
          const glider = document.createElement('div');
          glider.className = 'tak-glider';
          glider.style.left = `${(anim.fr % N) * 20}%`;
          glider.style.top = `${Math.floor(anim.fr / N) * 20}%`;
          glider.innerHTML = `<div class="tak-stack-box">${renderStackLayersHtml(anim.carriedLayers, anim.carriedTopPt, 5)}</div>`;
          fxLayerEl.appendChild(glider);
          void glider.offsetWidth;
          glider.classList.add('lifted');

          let remLayers = anim.carriedLayers.slice();
          anim.trail.forEach((tsq, idx) => {
            const dly = idx * stepMs;
            const droppedCnt = anim.drops[idx] || 1;
            animTimers.push(setTimeout(() => {
              glider.style.left = `${(tsq % N) * 20}%`;
              glider.style.top = `${Math.floor(tsq / N) * 20}%`;
            }, dly + 16));

            animTimers.push(setTimeout(() => {
              // Drop ripple + floating "+d" pop right as the glider arrives at tsq!
              const el = sqEls[tsq];
              if (el) {
                el.classList.remove('tak-anim-step');
                void el.offsetWidth;
                el.classList.add('tak-anim-step');
                const box = el.querySelector('.tak-stack-box');
                if (box) {
                  box.classList.remove('tak-anim-drop');
                  void box.offsetWidth;
                  box.classList.add('tak-anim-drop');
                }
                animTimers.push(setTimeout(() => {
                  el.classList.remove('tak-anim-step');
                  if (box) box.classList.remove('tak-anim-drop');
                }, 380));
              }
              if (fxLayerEl) {
                const pop = document.createElement('div');
                const isCrushStep = anim.crush && idx === anim.trail.length - 1;
                pop.className = 'tak-fx-pop' + (isCrushStep ? ' crush' : '');
                pop.style.left = `${(tsq % N) * 20 + 10}%`;
                pop.style.top = `${Math.floor(tsq / N) * 20 + 6}%`;
                pop.textContent = isCrushStep ? '⚡ CRUSH!' : `+${droppedCnt}`;
                fxLayerEl.appendChild(pop);
                animTimers.push(setTimeout(() => pop.remove(), isCrushStep ? 850 : 620));
              }
              if (cbs && cbs.fx && sqEls[tsq]) {
                const isCrushStep = anim.crush && idx === anim.trail.length - 1;
                if (isCrushStep) {
                  cbs.fx.burstEl(sqEls[tsq], {
                    count: 24, colors: ['#ffcf68', '#ff823a', '#fff4c8', '#fae09c'],
                    speed: 2.55, size: 3.4, life: 660, shape: 'mixed',
                    ring: { color: '#ffbe58', radius: 44, width: 2.4 },
                  });
                } else {
                  cbs.fx.burstEl(sqEls[tsq], {
                    count: 6, colors: ['#fae09c', '#ebd2a4'], speed: 1.15, size: 2.1, life: 340, shape: 'dust',
                  });
                }
              }
              // Shed the bottom `droppedCnt` stones from the glider as it continues
              remLayers = remLayers.slice(droppedCnt);
              if (remLayers.length > 0) {
                glider.innerHTML = `<div class="tak-stack-box">${renderStackLayersHtml(remLayers, anim.carriedTopPt, 5)}</div>`;
              } else {
                glider.classList.add('done');
              }
            }, dly + stepMs - 18));
          });

          animTimers.push(setTimeout(() => glider.remove(), anim.trail.length * stepMs + 220));
        }
      }
    }

    renderFooter(st);
  }

  function prepareMctsReset(r) { return W.wasm_game_reset_mcts(r ? 1 : 0); }
  function prepareRootEval() { W.wasm_game_prepare_root_eval(); }

  function trySolver(mode, st, evalOneFn) {
    if (mode <= 0 || st.terminal) return { found: false };
    const raw = W.wasm_game_try_solver(mode);
    if (raw < 0) return { found: false };
    const isBlock = (raw & 0x20000000) !== 0;
    const mv = (raw & ~0x20000000) >>> 0;
    let evalP1 = st.turn === 1 ? 0.99 : -0.99;
    if (isBlock && evalOneFn) {
      prepareRootEval();
      evalOneFn();
      const qSide = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
      evalP1 = evalFromP1(Math.max(-0.99, Math.min(0.99, qSide)), st);
    }
    return {
      found: true,
      move: mv,
      label: isBlock ? 'Forced Tak Block' : 'Tak! Road Win!',
      evalP1,
      marginText: isBlock ? 'Forced Block' : '1-Ply Road Win',
    };
  }

  function evalFromP1(q, st) { return st.turn === 1 ? q : -q; }
  function formatMargin(mar, qP1, st) {
    const df = st.flats[0] - st.flats[1];
    return `${df === 0 ? 'Flats Even' : (df > 0 ? `Ivory +${df}` : `Ebony +${-df}`)} (${Math.round((qP1 + 1) * 50)}%)`;
  }

  function runParityTest(gpu) {
    prepareRootEval();
    W.wasm_eval_batch_cpu(1);
    const cpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const cpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const cpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), CELLS).slice();
    prepareRootEval();
    gpu.evalBatch(1);
    const glErr = gpu.gl.getError();
    const gpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const gpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const gpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), CELLS);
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
    init, reset, getState, playMove, replayHistory, render, formatMove, formatHint, clearSelection,
    prepareMctsReset, prepareRootEval, trySolver, evalFromP1, formatMargin, runParityTest,
  };
})();
