// =============================================================================
// BoardPack :: Physical Chess 8x8 Board Adapter (Inlaid Walnut/Maple + Staunton)
// =============================================================================
window.BoardAdapter = (() => {
  const FILES = ['a','b','c','d','e','f','g','h'];
  const PIECE_VAL = [1, 3, 3, 5, 9, 0];
  const PROMO_CHAR = ['n','b','r','q'];
  const PROMO_PT = [1, 2, 3, 4];

  // Classic crisp Staunton SVG paths (45x45 viewBox)
  function pieceSvg(color, pt) {
    const isW = (color === 0);
    const fill = isW ? '#faf3e4' : '#1b1a1c';
    const stroke = isW ? '#2c2219' : '#d8bc88';
    const accent = isW ? '#cbb591' : '#3a3532';
    const sw = isW ? '1.6' : '1.45';
    let body = '';
    if (pt === 0) { // Pawn
      body = `<path d="M22.5 9c-2.2 0-4 1.8-4 4 0 .9.3 1.7.8 2.4-2 .9-3.3 2.9-3.3 5.1 0 2 1 3.8 2.6 4.9-3 1.1-7.1 5.6-7.1 13.1h22c0-7.5-4.1-12-7.1-13.1 1.6-1.1 2.6-2.9 2.6-4.9 0-2.2-1.3-4.2-3.3-5.1.5-.7.8-1.5.8-2.4 0-2.2-1.8-4-4-4z" fill="${fill}" stroke="${stroke}" stroke-width="${sw}" stroke-linecap="round" stroke-linejoin="round"/>`;
    } else if (pt === 1) { // Knight
      body = `<path d="M22 10c10.5 1 16.5 8 16 29H15c0-9 10-6.5 8-21" fill="${fill}" stroke="${stroke}" stroke-width="${sw}" stroke-linecap="round" stroke-linejoin="round"/>`
           + `<path d="M24 18c.38 2.91-5.55 7.37-8 9-3 2-2.82 4.34-5 4-1.04-.94 1.41-3.04 0-3-1 0 .19 1.23-1 2-1 0-4 1-4-4 0-2 6-12 6-12s1.89-1.9 2-3.5c-.73-.99-.5-2-.5-3 1-1 3 2.5 3 2.5h2s.78-1.99 2.5-3c1 0 1 3 1 3" fill="${fill}" stroke="${stroke}" stroke-width="${sw}" stroke-linecap="round" stroke-linejoin="round"/>`
           + `<circle cx="15" cy="15.5" r="1.2" fill="${stroke}"/>`
           + `<path d="M11 38.5h26" stroke="${stroke}" stroke-width="2" stroke-linecap="round"/>`;
    } else if (pt === 2) { // Bishop
      body = `<g fill="${fill}" stroke="${stroke}" stroke-width="${sw}" stroke-linecap="round" stroke-linejoin="round">`
           + `<path d="M9 36c3.39-.97 10.11.43 13.5-2 3.39 2.43 10.11 1.03 13.5 2 0 0 1.65.54 3 2-.68.97-1.65.99-3 .5-3.39-.97-10.11.46-13.5-1-3.39 1.46-10.11.03-13.5 1-1.35.49-2.32.47-3-.5 1.35-1.46 3-2 3-2z"/>`
           + `<path d="M15 32c2.5 2.5 12.5 2.5 15 0 .5-1.5 0-2 0-2 0-2.5-2.5-4-2.5-4 5.5-1.5 6-11.5-5-15.5-11 4-10.5 14-5 15.5 0 0-2.5 1.5-2.5 4 0 0-.5.5 0 2z"/>`
           + `<circle cx="22.5" cy="8" r="2.5"/>`
           + `<path d="M17.5 26h10M15 30h15M22.5 15.5v5M20 18h5" fill="none"/></g>`;
    } else if (pt === 3) { // Rook
      body = `<g fill="${fill}" stroke="${stroke}" stroke-width="${sw}" stroke-linecap="round" stroke-linejoin="round">`
           + `<path d="M9 39h27v-3H9v3zM12 36v-4h21v4H12zM11 14V9h4v2h5V9h5v2h5V9h4v5"/>`
           + `<path d="M34 14l-3 3H14l-3-3"/>`
           + `<path d="M31 17v12.5H14V17"/>`
           + `<path d="M31 29.5l1.5 2.5h-20l1.5-2.5"/>`
           + `<path d="M11 14h23" fill="none"/></g>`;
    } else if (pt === 4) { // Queen
      body = `<g fill="${fill}" stroke="${stroke}" stroke-width="${sw}" stroke-linecap="round" stroke-linejoin="round">`
           + `<circle cx="6" cy="12" r="2.3"/><circle cx="14" cy="9" r="2.3"/><circle cx="22.5" cy="8" r="2.3"/><circle cx="31" cy="9" r="2.3"/><circle cx="39" cy="12" r="2.3"/>`
           + `<path d="M9 26c8.5-1.5 21-1.5 27 0l2.5-12.5L31 25l-.3-14.1-5.2 13.6-3-14.5-3 14.5-5.2-13.6L14 25 6.5 13.5 9 26z"/>`
           + `<path d="M9 26c0 2 1.5 2 2.5 4 1 1.5 1 1 .5 3.5-1.5 1-1.5 2.5-1.5 2.5-1.5 1.5.5 2.5.5 2.5 6.5 1 16.5 1 23 0 0 0 1.5-1 0-2.5 0 0 .5-1.5-1-2.5-.5-2.5-.5-2 .5-3.5 1-2 2.5-2 2.5-4-8.5-1.5-18.5-1.5-27 0z"/>`
           + `<path d="M11.5 30c3.5-1 18.5-1 22 0M12 33.5c6-1 15-1 21 0" fill="none"/></g>`;
    } else { // King
      body = `<g fill="${fill}" stroke="${stroke}" stroke-width="${sw}" stroke-linecap="round" stroke-linejoin="round">`
           + `<path d="M22.5 11.63V6M20 8h5" fill="none" stroke-width="2"/>`
           + `<path d="M22.5 25s4.5-7.5 3-10.5c0 0-1-2.5-3-2.5s-3 2.5-3 2.5c-1.5 3 3 10.5 3 10.5"/>`
           + `<path d="M11.5 37c5.5 3.5 15.5 3.5 21 0v-7s9-4.5 6-10.5c-4-6.5-13.5-3.5-16 4V27v-3.5c-3.5-7.5-13-10.5-16-4-3 6 5 10 5 10V37z"/>`
           + `<path d="M11.5 30c5.5-3 15.5-3 21 0M11.5 33.5c5.5-3 15.5-3 21 0M11.5 37c5.5-3 15.5-3 21 0" fill="none"/></g>`;
    }
    return `<svg class="ch-piece" viewBox="0 0 45 45" aria-hidden="true">${body}</svg>`;
  }

  let W, cfg, mountEl, cbs;
  let boardEl, mindSvgEl, cT, cB, cL, cR;
  let sqEls = []; // indexed by visual slot 0..63 ({ el, pieceEl, ovEl, fxEl })
  const renderedPieces = new Int32Array(64).fill(-1);
  let fxTimers = [];
  let selectedSq = -1;
  let flipped = false;
  let cachedState = null;
  let pendingAnim = null;

  function clearFx() {
    for (const id of fxTimers) clearTimeout(id);
    fxTimers = [];
    for (let i = 0; i < sqEls.length; i++) {
      sqEls[i].fxEl.innerHTML = '';
      const p = sqEls[i].pieceEl.querySelector('.ch-piece');
      if (p) { p.style.transition = ''; p.style.transform = ''; p.style.zIndex = ''; }
    }
  }

  function sqToVisIdx(sq) {
    const rank = sq >> 3, file = sq & 7;
    const vr = flipped ? rank : (7 - rank);
    const vc = flipped ? (7 - file) : file;
    return (vr << 3) | vc;
  }

  const mvFrom = (m) => m & 63;
  const mvTo   = (m) => (m >> 6) & 63;
  const mvFl   = (m) => (m >> 12) & 15;
  const mvIsCap = (m) => (mvFl(m) & 4) !== 0;
  const mvIsPromo = (m) => (mvFl(m) & 8) !== 0;
  const sqName = (sq) => FILES[sq & 7] + String((sq >> 3) + 1);

  function formatMove(m) {
    if (typeof m !== 'number' || !Number.isInteger(m) || m <= 0 || m > 0xFFFF) return '—';
    const fl = mvFl(m);
    if (fl === 2) return 'O-O';
    if (fl === 3) return 'O-O-O';
    let s = sqName(mvFrom(m)) + (mvIsCap(m) ? '×' : '–') + sqName(mvTo(m));
    if (mvIsPromo(m)) s += '=' + PROMO_CHAR[fl & 3].toUpperCase();
    return s;
  }

  function updateCoords() {
    cT.innerHTML = ''; cB.innerHTML = ''; cL.innerHTML = ''; cR.innerHTML = '';
    for (let i = 0; i < 8; i++) {
      const f = FILES[flipped ? (7 - i) : i].toUpperCase();
      const rk = String(flipped ? (i + 1) : (8 - i));
      for (const el of [cT, cB]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = f; el.appendChild(d); }
      for (const el of [cL, cR]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = rk; el.appendChild(d); }
    }
  }

  function visToSq(visIdx) {
    const vr = visIdx >> 3, vc = visIdx & 7;
    const rank = flipped ? vr : (7 - vr);
    const file = flipped ? (7 - vc) : vc;
    return rank * 8 + file;
  }
  function sqToVisXY(sq) {
    const rank = sq >> 3, file = sq & 7;
    const vr = flipped ? rank : (7 - rank);
    const vc = flipped ? (7 - file) : file;
    return [vc * 100 + 50, vr * 100 + 50];
  }

  function hidePromoPicker() {
    const ov = document.getElementById('promoOverlay');
    if (ov) ov.classList.remove('visible');
  }
  function clearSelection() {
    selectedSq = -1;
    hidePromoPicker();
  }

  function showPromoPicker(promoMoves, color) {
    const ov = document.getElementById('promoOverlay');
    const row = document.getElementById('promoChoices');
    if (!ov || !row) return;
    row.innerHTML = '';
    // Order Q, R, B, N
    const order = [3, 2, 1, 0];
    for (const pIdx of order) {
      const mv = promoMoves.find(m => (mvFl(m) & 3) === pIdx);
      if (mv === undefined) continue;
      const btn = document.createElement('button');
      btn.className = 'promo-choice';
      btn.title = 'Promote to ' + ['Knight','Bishop','Rook','Queen'][pIdx];
      btn.innerHTML = pieceSvg(color, PROMO_PT[pIdx]);
      btn.addEventListener('click', () => {
        hidePromoPicker();
        selectedSq = -1;
        if (!cbs.isHumanTurn()) { cbs.requestRender(); return; }
        cbs.onHumanMove(mv);
      });
      row.appendChild(btn);
    }
    const cancelBtn = document.createElement('button');
    cancelBtn.className = 'promo-choice promo-cancel';
    cancelBtn.title = 'Cancel promotion (Esc)';
    cancelBtn.style.gridColumn = '1 / -1';
    cancelBtn.style.aspectRatio = 'auto';
    cancelBtn.style.padding = '7px 10px';
    cancelBtn.style.fontSize = '0.78rem';
    cancelBtn.style.fontWeight = '600';
    cancelBtn.style.color = '#d8c7a6';
    cancelBtn.textContent = '✕ Cancel (Esc)';
    cancelBtn.addEventListener('click', () => {
      hidePromoPicker();
      selectedSq = -1;
      cbs.requestRender();
    });
    row.appendChild(cancelBtn);
    ov.classList.add('visible');
  }

  function onSquareClick(visIdx) {
    if (!cbs.isHumanTurn() || !cachedState || cachedState.terminal) return;
    const sq = visToSq(visIdx);
    const mb = cachedState.mailbox;
    const stmColor = cachedState.turn === 1 ? 0 : 1;

    if (selectedSq >= 0) {
      const matching = cachedState.legalMoves.filter(m => mvFrom(m) === selectedSq && mvTo(m) === sq);
      if (matching.length === 1) {
        selectedSq = -1;
        cbs.onHumanMove(matching[0]);
        return;
      } else if (matching.length > 1) {
        showPromoPicker(matching, stmColor);
        return;
      }
    }

    // Select own piece if it has legal moves
    const pc = mb[sq];
    if (pc !== 6 && ((pc >> 3) & 1) === stmColor) {
      const hasMvs = cachedState.legalMoves.some(m => mvFrom(m) === sq);
      selectedSq = (selectedSq === sq || !hasMvs) ? -1 : sq;
      cbs.requestRender();
    } else if (selectedSq >= 0) {
      selectedSq = -1;
      cbs.requestRender();
    }
  }

  function init(wasm, config, mount, callbacks) {
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    mountEl.innerHTML =
      '<div class="grid-frame">' +
        '<div class="coord-row top" id="chCT" style="grid-template-columns:repeat(8,1fr)"></div>' +
        '<div class="coord-col left" id="chCL" style="grid-template-rows:repeat(8,1fr)"></div>' +
        '<div class="board-well"><div class="chess-board" id="chBoard" role="grid" aria-label="Chess 8x8 board">' +
          '<svg class="ch-mind-svg" id="chMindSvg" viewBox="0 0 800 800"></svg>' +
        '</div></div>' +
        '<div class="coord-col right" id="chCR" style="grid-template-rows:repeat(8,1fr)"></div>' +
        '<div class="coord-row bottom" id="chCB" style="grid-template-columns:repeat(8,1fr)"></div>' +
      '</div>';

    cT = mountEl.querySelector('#chCT'); cB = mountEl.querySelector('#chCB');
    cL = mountEl.querySelector('#chCL'); cR = mountEl.querySelector('#chCR');
    boardEl = mountEl.querySelector('#chBoard');
    mindSvgEl = mountEl.querySelector('#chMindSvg');
    sqEls = [];
    for (let i = 0; i < 64; i++) {
      const vr = i >> 3, vc = i & 7;
      const el = document.createElement('div');
      el.className = 'ch-sq ' + (((vr + vc) & 1) === 0 ? 'light' : 'dark');
      const pieceEl = document.createElement('div');
      pieceEl.style.cssText = 'position:relative;width:100%;height:100%;display:flex;align-items:center;justify-content:center;pointer-events:none;z-index:4;';
      const ovEl = document.createElement('div');
      ovEl.style.cssText = 'position:absolute;inset:0;display:flex;align-items:center;justify-content:center;pointer-events:none;z-index:6;';
      const fxEl = document.createElement('div');
      fxEl.style.cssText = 'position:absolute;inset:0;pointer-events:none;z-index:7;';
      el.appendChild(pieceEl);
      el.appendChild(ovEl);
      el.appendChild(fxEl);
      el.addEventListener('click', () => onSquareClick(i));
      boardEl.insertBefore(el, mindSvgEl);
      sqEls.push({ el, pieceEl, ovEl, fxEl });
    }
    updateCoords();
    const promoOv = document.getElementById('promoOverlay');
    if (promoOv) {
      promoOv.addEventListener('click', (e) => {
        if (e.target === promoOv) {
          hidePromoPicker();
          selectedSq = -1;
          cbs.requestRender();
        }
      });
    }
    document.addEventListener('keydown', (e) => {
      if (document.querySelector('dialog[open]')) return;
      const ov = document.getElementById('promoOverlay');
      if (e.key === 'Escape' && ov && ov.classList.contains('visible')) {
        hidePromoPicker();
        selectedSq = -1;
        cbs.requestRender();
      }
    });
    reset();
  }

  function reset() {
    W.wasm_game_reset();
    selectedSq = -1;
    pendingAnim = null;
    renderedPieces.fill(-1);
    clearFx();
    hidePromoPicker();
    getState();
  }

  function getState() {
    const ptr = W.wasm_game_get_state();
    const s = new Int32Array(W.memory.buffer, ptr, 300);
    const stm = s[0], castling = s[1], epSq = s[2], halfmove = s[3], ply = s[4], inChk = s[5], status = s[6], nm = s[7];
    const wkSq = s[8], bkSq = s[9];
    const mailbox = new Int32Array(64);
    let wMat = 0, bMat = 0;
    for (let i = 0; i < 64; i++) {
      const m = s[10 + i];
      mailbox[i] = m;
      if (m !== 6) {
        const c = (m >> 3) & 1, pt = m & 7;
        if (c === 0) wMat += PIECE_VAL[pt]; else bMat += PIECE_VAL[pt];
      }
    }
    const legalMoves = [];
    for (let i = 0; i < nm; i++) legalMoves.push(s[74 + i] >>> 0);

    const terminal = status !== 0;
    let winner = 0, goTitle = 'Draw', goScore = '½ — ½', goSub = 'Drawn by stalemate, insufficient material, repetition, or 50-move rule.';
    if (status === 1) { winner = 1; goTitle = 'White Wins'; goScore = '1 — 0'; goSub = 'Checkmate! White wins the match.'; }
    else if (status === 2) { winner = 2; goTitle = 'Black Wins'; goScore = '0 — 1'; goSub = 'Checkmate! Black wins the match.'; }

    const diff = wMat - bMat;
    const st = {
      turn: stm === 0 ? 1 : 2,
      ply, castling, epSq, halfmove, inChk: !!inChk, wkSq, bkSq, mailbox,
      p1Score: diff > 0 ? `+${diff}` : (diff === 0 ? '=' : ''),
      p2Score: diff < 0 ? `+${-diff}` : (diff === 0 ? '=' : ''),
      metaTag: `Move ${Math.floor(ply / 2) + 1}${inChk ? ' · Check!' : ''}`,
      terminal, winner,
      goTitle, goScore, goSub,
      legalMoves,
      specialBtn: null,
      statusHint: inChk && !terminal ? 'Check! ' : '',
    };
    cachedState = st;
    return st;
  }

  function playMove(mv) {
    if (typeof mv !== 'number' || !Number.isInteger(mv) || mv <= 0 || mv > 0xFFFF) return { ok: false };
    const preSt = cachedState || getState();
    const prevMb = preSt.mailbox.slice();
    const u = mv >>> 0;
    const ok = W.wasm_game_play(u);
    if (!ok) return { ok: false };
    selectedSq = -1;
    hidePromoPicker();
    const fr = mvFrom(u), to = mvTo(u), fl = mvFl(u);
    const isCap = mvIsCap(u), isPromo = mvIsPromo(u);
    const isCastle = (fl === 2 || fl === 3);
    const capSq = (fl === 5) ? ((fr & 56) | (to & 7)) : to;
    const capPiece = (isCap && prevMb) ? prevMb[capSq] : 6;
    const rookFr = isCastle ? (fl === 2 ? fr + 3 : fr - 4) : -1;
    const rookTo = isCastle ? (fl === 2 ? fr + 1 : fr - 1) : -1;
    const post = getState();
    pendingAnim = { fr, to, isCastle, isPromo, inChk: post.inChk, rookFr, rookTo, capSq: (isCap && capPiece !== 6) ? capSq : -1, capPiece };
    const soundType = isPromo ? 'promote' : (isCastle ? 'castle' : (isCap ? 'capture' : 'place'));
    return { ok: true, notation: formatMove(u), isCapture: isCap, soundType, soundMeta: { check: post.inChk }, fxHandled: true };
  }

  function replayHistory(moveIds) {
    reset();
    let applied = 0, ok = true;
    for (const mv of moveIds) {
      if (typeof mv !== 'number' || !Number.isInteger(mv) || mv <= 0 || mv > 0xFFFF || !W.wasm_game_play(mv >>> 0)) {
        ok = false; break;
      }
      applied++;
    }
    pendingAnim = null;
    getState();
    return { ok, applied };
  }

  function glidePiece(fromSq, toSq) {
    const fVis = sqToVisIdx(fromSq), tVis = sqToVisIdx(toSq);
    const fCell = sqEls[fVis], tCell = sqEls[tVis];
    const piece = tCell?.pieceEl.querySelector('.ch-piece');
    if (!piece || !fCell) return;
    const frR = fCell.el.getBoundingClientRect();
    const toR = tCell.el.getBoundingClientRect();
    let xStr, yStr;
    if (toR.width > 1 && toR.height > 1) {
      xStr = `${(frR.left - toR.left).toFixed(1)}px`;
      yStr = `${(frR.top - toR.top).toFixed(1)}px`;
    } else {
      xStr = `${(((fVis & 7) - (tVis & 7)) * (100 / 0.86)).toFixed(1)}%`;
      yStr = `${(((fVis >> 3) - (tVis >> 3)) * (100 / 0.86)).toFixed(1)}%`;
    }
    piece.style.transition = 'none';
    piece.style.transform = `translate(${xStr}, ${yStr}) scale(1.08)`;
    piece.style.zIndex = '9';
    void piece.offsetWidth;
    piece.style.transition = 'transform 0.22s cubic-bezier(0.22, 1, 0.36, 1)';
    piece.style.transform = 'translate(0px, 0px) scale(1)';
    fxTimers.push(setTimeout(() => {
      if (piece.isConnected) { piece.style.transition = ''; piece.style.transform = ''; piece.style.zIndex = ''; }
    }, 240));
  }

  function render(state, uiCtx) {
    const anim = pendingAnim;
    pendingAnim = null;
    if (!uiCtx.humanCanAct || state.terminal) {
      selectedSq = -1;
      hidePromoPicker();
    }
    const wantFlip = (typeof uiCtx.boardFlipped === 'boolean') ? uiCtx.boardFlipped : (uiCtx.gameMode === 'p2');
    let forcePieces = false;
    if (wantFlip !== flipped) {
      flipped = wantFlip;
      forcePieces = true;
      renderedPieces.fill(-1);
      clearFx();
      updateCoords();
    }

    const validMv = (m) => (typeof m === 'number' && Number.isInteger(m) && m > 0 && m <= 0xFFFF);
    const lastFr = validMv(uiCtx.lastMove) ? mvFrom(uiCtx.lastMove) : -1;
    const lastTo = validMv(uiCtx.lastMove) ? mvTo(uiCtx.lastMove) : -1;
    const hintFr = validMv(uiCtx.hintMove) ? mvFrom(uiCtx.hintMove) : -1;
    const hintTo = validMv(uiCtx.hintMove) ? mvTo(uiCtx.hintMove) : -1;
    const stmColor = state.turn === 1 ? 0 : 1;
    const chkSq = state.inChk ? (stmColor === 0 ? state.wkSq : state.bkSq) : -1;

    const targetMap = new Map();
    if (selectedSq >= 0 && uiCtx.humanCanAct && !state.terminal) {
      for (const m of state.legalMoves) {
        if (mvFrom(m) === selectedSq) targetMap.set(mvTo(m), mvIsCap(m));
      }
    }

    // Top-move destination percentages for Spinor Mind badges
    const destMind = new Map();
    const topArrows = [];
    if (uiCtx.showMind && uiCtx.mindMap && uiCtx.mindMap.size > 0) {
      const arr = [];
      uiCtx.mindMap.forEach((v, mv) => arr.push({ mv, ...v }));
      arr.sort((a, b) => b.share - a.share);
      for (let i = 0; i < Math.min(4, arr.length); i++) {
        if (arr[i].share >= 0.05 || i === 0) topArrows.push(arr[i]);
      }
      for (const item of arr) {
        if (selectedSq < 0 || mvFrom(item.mv) === selectedSq) {
          const to = mvTo(item.mv);
          if (!destMind.has(to) || item.share > destMind.get(to)) destMind.set(to, item.share);
        }
      }
    }

    for (let vis = 0; vis < 64; vis++) {
      const sq = visToSq(vis);
      const cell = sqEls[vis];
      const el = cell.el;
      const pc = state.mailbox[sq];
      const vr = vis >> 3, vc = vis & 7;
      const isLight = ((vr + vc) & 1) === 0;
      const isOwn = pc !== 6 && ((pc >> 3) & 1) === stmColor;
      const isTarget = targetMap.has(sq);

      el.className = 'ch-sq ' + (isLight ? 'light' : 'dark')
        + ((uiCtx.humanCanAct && (isOwn || isTarget)) ? ' clickable' : '')
        + (sq === selectedSq ? ' selected' : '')
        + (sq === lastFr ? ' last-fr' : '')
        + (sq === lastTo ? ' last-to' : '')
        + (sq === chkSq ? ' in-check' : '')
        + (sq === hintFr ? ' hint-fr' : '')
        + (sq === hintTo ? ' hint-to' : '');

      const isAnimDest = !!(anim && (sq === anim.to || (anim.isCastle && sq === anim.rookTo)));
      if (forcePieces || isAnimDest || renderedPieces[vis] !== pc) {
        renderedPieces[vis] = pc;
        cell.pieceEl.innerHTML = (pc !== 6) ? pieceSvg((pc >> 3) & 1, pc & 7) : '';
      }

      let ovHtml = '';
      if (isTarget) ovHtml += targetMap.get(sq) ? '<div class="ch-cap-ring"></div>' : '<div class="ch-dot"></div>';
      if (uiCtx.showMind && destMind.has(sq)) {
        const pct = Math.round(destMind.get(sq) * 100);
        if (pct >= 4) ovHtml += `<div class="ch-mind-tag">${pct}%</div>`;
      }
      cell.ovEl.innerHTML = ovHtml;
    }

    // Play crisp piece glide, castling rook slide & capture dissolve animations in non-wiped FX slots
    if (anim) {
      glidePiece(anim.fr, anim.to);
      if (anim.isCastle) glidePiece(anim.rookFr, anim.rookTo);
      if (anim.capSq >= 0 && anim.capPiece !== 6) {
        const capCell = sqEls[sqToVisIdx(anim.capSq)];
        if (capCell) {
          const ring = document.createElement('div');
          ring.className = 'ch-cap-burst';
          const ghost = document.createElement('div');
          ghost.className = 'ch-cap-ghost';
          ghost.innerHTML = pieceSvg((anim.capPiece >> 3) & 1, anim.capPiece & 7);
          capCell.fxEl.appendChild(ring);
          capCell.fxEl.appendChild(ghost);
          fxTimers.push(setTimeout(() => { ring.remove(); ghost.remove(); }, 400));
        }
      }
      if (cbs && cbs.fx) {
        const toCell = sqEls[sqToVisIdx(anim.to)];
        if (anim.isPromo && toCell) {
          cbs.fx.burstEl(toCell.el, {
            delay: 95, count: 22, colors: ['#fae09c', '#fff4d4', '#f2b84b', '#7cebb0'],
            speed: 2.35, size: 3.3, life: 680, shape: 'diamond',
            ring: { color: '#f7dc8e', radius: 38, width: 2.2 },
          });
        } else if (anim.capSq >= 0) {
          const capCell = sqEls[sqToVisIdx(anim.capSq)];
          if (capCell) {
            cbs.fx.burstEl(capCell.el, {
              delay: 85, count: 16, colors: ['#fae09c', '#ff9d66', '#fff2d0'],
              speed: 2.15, size: 3.1, life: 540, shape: 'mixed',
              ring: { color: '#f2c268', radius: 34, width: 2.0 },
            });
          }
        } else if (anim.isCastle) {
          const rkCell = sqEls[sqToVisIdx(anim.rookTo)];
          if (toCell) cbs.fx.burstEl(toCell.el, { delay: 90, count: 10, colors: ['#fae09c', '#fff4d4'], speed: 1.5, size: 2.6, life: 480, shape: 'diamond' });
          if (rkCell) cbs.fx.burstEl(rkCell.el, { delay: 120, count: 10, colors: ['#fae09c', '#fff4d4'], speed: 1.5, size: 2.6, life: 480, shape: 'diamond' });
        } else if (toCell) {
          cbs.fx.burstEl(toCell.el, { delay: 95, count: 7, colors: ['#f5e6c8', '#fae09c'], speed: 1.15, size: 2.3, life: 360, shape: 'dust' });
        }
      }
    }

    // Draw Spinor Mind arrows
    if (uiCtx.showMind && topArrows.length > 0) {
      let svg = '<defs><marker id="bpArrGold" markerWidth="5" markerHeight="5" refX="3.5" refY="2.5" orient="auto"><polygon points="0 0, 5 2.5, 0 5" fill="#f2cf88"/></marker>'
              + '<marker id="bpArrEm" markerWidth="5" markerHeight="5" refX="3.5" refY="2.5" orient="auto"><polygon points="0 0, 5 2.5, 0 5" fill="#46c884"/></marker></defs>';
      for (let i = topArrows.length - 1; i >= 0; i--) {
        const a = topArrows[i];
        const [x1, y1] = sqToVisXY(mvFrom(a.mv));
        const [x2, y2] = sqToVisXY(mvTo(a.mv));
        const dx = x2 - x1, dy = y2 - y1, len = Math.hypot(dx, dy) || 1;
        const ex = x2 - (dx / len) * 20, ey = y2 - (dy / len) * 20;
        const isBest = (i === 0);
        const col = isBest ? 'rgba(242,207,136,0.92)' : 'rgba(70,200,132,0.58)';
        const w = isBest ? 13 : Math.max(6, Math.round(11 * a.share));
        svg += `<line x1="${x1}" y1="${y1}" x2="${ex.toFixed(1)}" y2="${ey.toFixed(1)}" stroke="${col}" stroke-width="${w}" stroke-linecap="round" marker-end="url(#${isBest ? 'bpArrGold' : 'bpArrEm'})"/>`;
      }
      mindSvgEl.innerHTML = svg;
    } else {
      mindSvgEl.innerHTML = '';
    }
  }

  function prepareMctsReset(reuse) { return W.wasm_game_reset_mcts(reuse ? 1 : 0); }
  function prepareRootEval() { W.wasm_game_prepare_root_eval(); }

  function trySolver(solverMode, state) {
    if (solverMode <= 0 || state.terminal) return { found: false };
    const mv = W.wasm_game_try_solver(solverMode) >>> 0;
    if (!mv) return { found: false };
    const evalP1 = state.turn === 1 ? 0.995 : -0.995;
    return { found: true, move: mv, label: 'Forced Checkmate!', evalP1, marginText: 'Forced Mate' };
  }

  function evalFromP1(qSide, state) { return state.turn === 1 ? qSide : -qSide; }

  function formatMargin(mar) {
    return `${Math.round(Math.max(0, Math.min(1, mar)) * 100)}% Draw`;
  }

  function runParityTest(gpu) {
    prepareRootEval();
    W.wasm_eval_batch_cpu(1);
    const cpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const cpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const cpuQf  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(106), 64 * 16).slice();
    const cpuKt  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(107), 64 * 16).slice();
    const cpuBf  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(108), 64).slice();
    const cpuBt  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(109), 64).slice();
    prepareRootEval();
    gpu.evalBatch(1);
    const glErr = gpu.gl.getError();
    const gpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const gpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const gpuQf  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(106), 64 * 16);
    const gpuKt  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(107), 64 * 16);
    const gpuBf  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(108), 64);
    const gpuBt  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(109), 64);
    let maxD = 0;
    for (let i = 0; i < 64 * 16; i++) maxD = Math.max(maxD, Math.abs(gpuQf[i] - cpuQf[i]), Math.abs(gpuKt[i] - cpuKt[i]));
    for (let i = 0; i < 64; i++) maxD = Math.max(maxD, Math.abs(gpuBf[i] - cpuBf[i]), Math.abs(gpuBt[i] - cpuBt[i]));
    const dV = Math.abs(gpuVal - cpuVal), dM = Math.abs(gpuMar - cpuMar);
    const pass = (glErr === 0 && dV < 1e-4 && dM < 1e-4 && maxD < 2e-3);
    return {
      pass, glErr,
      summary: `${pass ? 'PASS' : 'DIFF'} · glErr=${glErr} · max|ΔV|=${dV.toExponential(2)} · max|ΔD|=${dM.toExponential(2)} · max|ΔPol|=${maxD.toExponential(2)}`,
    };
  }

  return {
    supportsFlip: true,
    init, reset, getState, playMove, replayHistory, render, formatMove, clearSelection,
    prepareMctsReset, prepareRootEval, trySolver, evalFromP1, formatMargin, runParityTest,
  };
})();
