// =============================================================================
// BoardPack SDK Plugin :: Whimsical 2.5D Tak (5x5) Tabletop & Illustrated Guide
// =============================================================================
window.BoardAdapter = (() => {
  const N = 5, CELLS = 25;
  const FILES = ['a', 'b', 'c', 'd', 'e'];
  const DIRS = ['+', '>', '-', '<']; // PTN-style N, E, S, W
  const DR = [-1, 0, 1, 0], DC = [0, 1, 0, -1];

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

  let W, cfg, mountEl, cbs;
  let sqEls = [], ctxBarEl, piecesEl, footEl;
  let cachedState = null;
  let placeType = 0; // 0=Flat, 1=Wall, 2=Cap
  let dismissedWelcome = false;
  let inspectedSq = -1;

  // Interactive stack-slide builder state
  let slideSel = null; // { fr, cnt, dir (-1 until chosen), drops: [] }
  let pendingAnim = null;

  function clearSlide() { slideSel = null; }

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
    const st = cachedState;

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
      // Clicked elsewhere -> cancel slide and fall through
      clearSlide();
    }

    // 2. Empty square -> place selected piece type!
    const cell = st.cells[sq];
    if (cell.h === 0) {
      const pt = st.ply < 2 ? 0 : placeType;
      const mv = mvPlace(sq, pt);
      if (st.legalMoves.includes(mv)) {
        cbs.onHumanMove(mv);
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
      }
    }
  }

  function init(wasm, config, mount, callbacks) {
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    document.getElementById('boardCabinet')?.classList.add('tak-cabinet');

    mountEl.innerHTML =
      '<div class="tak-wrap">' +
        '<div class="tak-toolbar">' +
          '<div class="tak-pieces" id="takPieces"></div>' +
          '<div class="tak-hint-lbl">Click empty to place · stack to slide</div>' +
        '</div>' +
        '<div class="tak-ctx-bar" id="takCtxBar"></div>' +
        '<div class="tak-board-shell">' +
          '<div class="coord-row top" id="tkCT" style="grid-template-columns:repeat(5,1fr)"></div>' +
          '<div class="coord-col left" id="tkCL" style="grid-template-rows:repeat(5,1fr)"></div>' +
          '<div class="tak-well"><div class="tak-grid" id="takGrid" role="grid" aria-label="Tak 5x5 wooden board">' +
            '<div class="tak-diamond d1"></div><div class="tak-diamond d2"></div>' +
            '<div class="tak-diamond d3"></div><div class="tak-diamond d4"></div>' +
          '</div></div>' +
          '<div class="coord-col right" id="tkCR" style="grid-template-rows:repeat(5,1fr)"></div>' +
          '<div class="coord-row bottom" id="tkCB" style="grid-template-columns:repeat(5,1fr)"></div>' +
        '</div>' +
        '<div class="tak-footbar" id="takFoot"></div>' +
      '</div>';

    piecesEl = mountEl.querySelector('#takPieces');
    ctxBarEl = mountEl.querySelector('#takCtxBar');
    footEl   = mountEl.querySelector('#takFoot');

    const cT = mountEl.querySelector('#tkCT'), cB = mountEl.querySelector('#tkCB');
    const cL = mountEl.querySelector('#tkCL'), cR = mountEl.querySelector('#tkCR');
    for (let i = 0; i < N; i++) {
      const f = FILES[i].toUpperCase(), rk = String(N - i);
      for (const el of [cT, cB]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = f; el.appendChild(d); }
      for (const el of [cL, cR]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = rk; el.appendChild(d); }
    }

    const grid = mountEl.querySelector('#takGrid');
    sqEls = [];
    for (let sq = 0; sq < CELLS; sq++) {
      const r = Math.floor(sq / N), c = sq % N;
      const el = document.createElement('div');
      el.className = 'tak-sq ' + (((r + c) & 1) === 0 ? 'light' : 'dark');
      el.addEventListener('click', () => onSquareClick(sq));
      el.addEventListener('mouseenter', () => {
        if (cachedState && cachedState.cells[sq].h > 0) { inspectedSq = sq; renderFooter(cachedState); }
      });
      grid.appendChild(el);
      sqEls.push(el);
    }
    reset();
  }

  function reset() {
    W.wasm_game_reset();
    clearSlide();
    placeType = 0;
    inspectedSq = -1;
    pendingAnim = null;
  }

  function getState() {
    const s = new Int32Array(W.memory.buffer, W.wasm_game_get_state(), 440);
    const turn = s[0], ply = s[1], winner = s[2], winType = s[3], term = s[4] === 1;
    const st0 = s[5], cp0 = s[6], st1 = s[7], cp1 = s[8];
    const f0 = s[9], f1 = s[10], lastFr = s[11], lastTo = s[12];
    const underTak = s[13] === 1, nm = s[14];

    const cells = [];
    for (let sq = 0; sq < CELLS; sq++) {
      const w = s[16 + sq] >>> 0;
      const h = (w >>> 22) & 31;
      const topPt = (w >>> 20) & 3;
      const winRoad = ((w >>> 27) & 1) === 1;
      const layers = [];
      for (let i = 0; i < h; i++) layers.push((w >>> i) & 1);
      cells.push({ h, topPt, topCol: h > 0 ? layers[h - 1] : -1, layers, winRoad });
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
    const prevCells = cachedState ? cachedState.cells.map(c => ({ h: c.h, topPt: c.topPt })) : null;
    const u = mv >>> 0;
    const ok = W.wasm_game_play(u);
    if (!ok) return { ok: false };
    clearSlide();
    const post = getState();
    if (mvIsSlide(u)) {
      const fr = mvSlFr(u), dir = mvSlDir(u), drops = decodeDrops(u);
      const trail = [];
      let r = Math.floor(fr / N), c = fr % N;
      for (let i = 0; i < drops.length; i++) {
        r += DR[dir]; c += DC[dir];
        trail.push(r * N + c);
      }
      const endSq = trail.length ? trail[trail.length - 1] : -1;
      const crush = !!(prevCells && endSq >= 0 && prevCells[endSq].topPt === 1 && post.cells[endSq].topPt === 2);
      pendingAnim = { kind: 'slide', trail, crush };
      return {
        ok: true,
        notation: formatMove(u),
        soundType: 'slide',
        soundMeta: { steps: drops.length, crush, takAlert: post.underTak },
      };
    }
    const sq = mvPlaceSq(u), pt = mvPlacePt(u);
    pendingAnim = { kind: 'place', sq };
    const soundType = pt === 2 ? 'cap' : (pt === 1 ? 'wall' : 'flat');
    return { ok: true, notation: formatMove(u), soundType, soundMeta: { takAlert: post.underTak } };
  }

  function replayHistory(mvs) {
    reset();
    for (const m of mvs) W.wasm_game_play(m >>> 0);
    pendingAnim = null;
  }

  function renderFooter(st) {
    const resTxt = `Ivory: ${st.stones[0]}st ${st.caps[0]}cap · Ebony: ${st.stones[1]}st ${st.caps[1]}cap`;
    if (inspectedSq >= 0 && st.cells[inspectedSq].h > 0) {
      const c = st.cells[inspectedSq];
      const chips = c.layers.map((col, idx) => {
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
    const meIdx = st.turn - 1;
    // Ensure selected piece type is still available
    if (placeType === 2 && st.caps[meIdx] === 0) placeType = 0;
    if (placeType !== 2 && st.stones[meIdx] === 0 && st.caps[meIdx] > 0) placeType = 2;

    // 1. Piece Selector Bar
    if (st.ply < 2 && !st.terminal) {
      piecesEl.innerHTML = '<div class="tak-swap-banner">✨ Opening Swap: Place an opponent Flat Stone</div>';
    } else {
      const stCnt = st.stones[meIdx], cpCnt = st.caps[meIdx];
      piecesEl.innerHTML =
        `<button class="tak-pbtn ${placeType === 0 ? 'active' : ''}" data-pt="0" ${stCnt === 0 ? 'disabled' : ''}>◼ Flat <span class="cnt">(${stCnt})</span></button>` +
        `<button class="tak-pbtn ${placeType === 1 ? 'active' : ''}" data-pt="1" ${stCnt === 0 ? 'disabled' : ''}>▮ Wall <span class="cnt">(${stCnt})</span></button>` +
        `<button class="tak-pbtn ${placeType === 2 ? 'active' : ''}" data-pt="2" ${cpCnt === 0 ? 'disabled' : ''}>♛ Cap <span class="cnt">(${cpCnt})</span></button>`;
      piecesEl.querySelectorAll('.tak-pbtn').forEach(btn => {
        btn.addEventListener('click', () => {
          placeType = Number(btn.dataset.pt);
          clearSlide();
          cbs.requestRender();
        });
      });
    }

    // 2. Context / Stack Slide / Tak Alert / Welcome Banner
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
        slideSel.cnt = Number(b.dataset.k);
        cbs.requestRender();
      }));
      ctxBarEl.querySelector('#takDropAll')?.addEventListener('click', () => {
        slideSel.drops[slideSel.drops.length - 1] += rem;
        tryCommitExactSlide(st);
      });
      ctxBarEl.querySelector('#takCancelSl')?.addEventListener('click', () => { clearSlide(); cbs.requestRender(); });
    } else if (st.underTak && !st.terminal) {
      ctxBarEl.className = 'tak-ctx-bar visible tak-alert';
      ctxBarEl.innerHTML = '<span>⚠ <strong>TAK!</strong> Opponent threatens a winning Road on their next turn — block or win!</span>';
    } else if (st.ply === 0 && !dismissedWelcome && !st.terminal) {
      ctxBarEl.className = 'tak-ctx-bar visible welcome-tip';
      ctxBarEl.innerHTML = '<span>New to <strong>Tak</strong>? Learn Roads, Walls &amp; Capstones in 4 illustrated steps!</span>'
        + '<div style="display:flex;gap:5px;"><button class="tak-cpill active" id="takOpenGuide">Open Guide</button>'
        + '<button class="tak-cpill" id="takHideGuide">✕</button></div>';
      ctxBarEl.querySelector('#takOpenGuide')?.addEventListener('click', () => openTutorial(0));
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

    const hintSq = (ui.hintMove !== null && ui.hintMove !== undefined)
      ? (!mvIsSlide(ui.hintMove >>> 0) ? mvPlaceSq(ui.hintMove >>> 0) : mvSlFr(ui.hintMove >>> 0))
      : -1;

    // Highlight squares along active slide path & valid next step targets
    const stepTargets = (slideSel && ui.humanCanAct && !st.terminal) ? getValidStepTargets(st, slideSel) : new Map();
    const pathDrops = new Map();
    if (slideSel && slideSel.dir >= 0) {
      for (let i = 0; i < slideSel.drops.length; i++) {
        const psq = (Math.floor(slideSel.fr / N) + DR[slideSel.dir] * (i + 1)) * N + ((slideSel.fr % N) + DC[slideSel.dir] * (i + 1));
        pathDrops.set(psq, slideSel.drops[i]);
      }
    }

    // 4. Render all 25 sculpted squares & 2.5D stacks
    for (let sq = 0; sq < CELLS; sq++) {
      const r = Math.floor(sq / N), c = sq % N;
      const el = sqEls[sq];
      const cell = st.cells[sq];
      const isOwnStack = st.ply >= 2 && cell.h > 0 && cell.topCol === meIdx;
      const canPlaceHere = cell.h === 0 && (st.ply < 2 || st.stones[meIdx] > 0 || st.caps[meIdx] > 0);
      const isTarget = stepTargets.has(sq);
      const clickable = !st.terminal && ui.humanCanAct && (isTarget || (!slideSel && (canPlaceHere || isOwnStack)));

      el.className = 'tak-sq ' + (((r + c) & 1) === 0 ? 'light' : 'dark')
        + (clickable ? ' clickable' : '')
        + (slideSel && slideSel.fr === sq ? ' selected' : '')
        + (isTarget ? ' step-target' : '')
        + (pathDrops.has(sq) ? ' step-path' : '')
        + ((sq === st.lastFr || sq === st.lastTo) && st.ply > 0 ? ' last-sq' : '')
        + (sq === hintSq ? ' hint-sq' : '')
        + (cell.winRoad ? ' win-road' : '');

      let html = '';
      if (cell.h > 0) {
        html += '<div class="tak-stack-box">';
        // Show up to 7 visible stacked 2.5D wooden slabs from bottom to top
        const showN = Math.min(cell.h, 7);
        const startI = cell.h - showN;
        const stepPx = showN <= 4 ? 7 : 5;
        for (let k = 0; k < showN; k++) {
          const colCls = cell.layers[startI + k] === 0 ? 'w' : 'b';
          const isTop = (k === showN - 1);
          const botPct = 8 + k * stepPx;
          if (isTop && cell.topPt === 1) {
            html += `<div class="tak-wall ${colCls}" style="bottom:${botPct + 14}%;z-index:${k + 2}"></div>`;
          } else if (isTop && cell.topPt === 2) {
            html += `<div style="position:absolute;inset:0;transform:translateY(-${k * 5}px);z-index:${k + 2};display:flex;align-items:center;justify-content:center;">${capSvg(colCls === 'w')}</div>`;
          } else {
            html += `<div class="tak-layer ${colCls}" style="bottom:${botPct}%;z-index:${k + 1}"></div>`;
          }
        }
        html += '</div>';
        if (cell.h >= 2) html += `<div class="tak-hbadge">${cell.h}</div>`;
      }
      if (pathDrops.has(sq)) html += `<div class="tak-drop-badge">+${pathDrops.get(sq)}</div>`;
      if (ui.showMind && sqMind.has(sq)) {
        const pct = Math.round(sqMind.get(sq) * 100);
        if (pct >= 3) html += `<div class="tak-mind-tag">${pct}%</div>`;
      }
      el.innerHTML = html;
    }

    // Play crisp drop & cascading stack-spread animations
    if (anim) {
      if (anim.kind === 'place' && sqEls[anim.sq]) {
        const box = sqEls[anim.sq].querySelector('.tak-stack-box');
        if (box) {
          box.classList.add('tak-anim-drop');
          setTimeout(() => box.classList.remove('tak-anim-drop'), 280);
        }
      } else if (anim.kind === 'slide' && anim.trail.length) {
        anim.trail.forEach((tsq, idx) => {
          const el = sqEls[tsq];
          if (!el) return;
          const dly = idx * 62;
          el.style.setProperty('--step-delay', dly + 'ms');
          el.classList.add('tak-anim-step');
          const box = el.querySelector('.tak-stack-box');
          if (box) {
            box.style.setProperty('--step-delay', dly + 'ms');
            box.classList.add('tak-anim-drop');
          }
          setTimeout(() => {
            el.classList.remove('tak-anim-step');
            el.style.removeProperty('--step-delay');
            if (box) { box.classList.remove('tak-anim-drop'); box.style.removeProperty('--step-delay'); }
          }, 340 + dly);
        });
      }
    }

    renderFooter(st);
  }

  function prepareMctsReset(r) { return W.wasm_game_reset_mcts(r ? 1 : 0); }
  function prepareRootEval() { W.wasm_game_prepare_root_eval(); }

  function trySolver(mode, st) {
    if (mode <= 0 || st.terminal) return { found: false };
    const mv = W.wasm_game_try_solver(mode);
    if (mv < 0) return { found: false };
    const evalP1 = st.turn === 1 ? 0.99 : -0.99;
    return { found: true, move: mv >>> 0, label: 'Tak! Road / Forced Block', evalP1, marginText: 'Tactical Road' };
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
    init, reset, getState, playMove, replayHistory, render, formatMove,
    prepareMctsReset, prepareRootEval, trySolver, evalFromP1, formatMargin, runParityTest,
  };
})();
