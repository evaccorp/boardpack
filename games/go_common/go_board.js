// =============================================================================
// BoardPack :: Unified Kaya Wood Goban Adapter (Go 9x9, 13x13, 19x19)
// Supports:
//   - Live-switchable Chinese (Area, 7.5 Komi) & Japanese (Territory + Prisoners, 6.5 Komi)
//   - Fast WASM Monte-Carlo Territory & Ownership Estimator overlay
//   - Auto & click-to-toggle Dead Stone scoring review at Game Over
//   - Subtle Atari (1-liberty) warning halos & hovered group liberty inspector
// =============================================================================
window.BoardAdapter = (() => {
  const ALL_COLS = ['A','B','C','D','E','F','G','H','J','K','L','M','N','O','P','Q','R','S','T']; // skips 'I'
  let W, cfg, mountEl, cbs;
  let N = 9, PTS = 81, GO_PASS = 81, ACTIONS = 82;
  let surfaceEl = null, pts = [];
  let elRuleCn = null, elRuleJp = null, elBtnTerr = null, elTerrPill = null;
  let elFooter = null, elReviewBar = null;
  let prevBoard = null;
  let pendingAnim = null;
  let ruleMode = 0;   // 0 = Chinese (7.5), 1 = Japanese (6.5)
  let showTerr = false;
  let onlineLiveLock = false;
  let fairPlayLock = false;
  let lastEst = null;
  let lastEstKey = '';
  let hoveredSq = -1;
  let lastStateRef = null;

  function hoshiCoords(sz) {
    if (sz === 9) return [[2,2],[2,6],[6,2],[6,6],[4,4]];
    if (sz === 13) return [[3,3],[3,9],[9,3],[9,9],[6,6],[3,6],[6,3],[6,9],[9,6]];
    return [[3,3],[3,9],[3,15],[9,3],[9,9],[9,15],[15,3],[15,9],[15,15]];
  }

  function formatMove(act) {
    if (!Number.isInteger(act) || act === GO_PASS || act < 0 || act >= PTS) return 'PASS';
    const r = Math.floor(act / N), c = act % N;
    return ALL_COLS[c] + String(N - r);
  }

  function fmtLead(diff10) {
    const v = diff10 / 10.0;
    return v >= 0 ? `B +${v.toFixed(1)}` : `W +${Math.abs(v).toFixed(1)}`;
  }

  function playoutsForSize() {
    return N <= 9 ? 128 : (N <= 13 ? 88 : 56);
  }

  function runEstimate(force) {
    if (!W || !W.wasm_game_estimate_territory) return null;
    const st = lastStateRef;
    const key = st ? `${st.ply}:${st.toMove}:${st.passes}:${st.capB}:${st.capW}:${ruleMode}:${st.deadB}:${st.deadW}` : '';
    if (!force && lastEst && lastEstKey === key) return lastEst;
    const ptr = W.wasm_game_estimate_territory(playoutsForSize());
    const arr = new Int32Array(W.memory.buffer, ptr, 16 + PTS);
    const own = new Int32Array(PTS);
    for (let i = 0; i < PTS; i++) own[i] = arr[16 + i];
    lastEst = {
      cnB10: arr[0], cnW10: arr[1], jpB10: arr[2], jpW10: arr[3],
      terrB: arr[4], terrW: arr[5], deadB: arr[6], deadW: arr[7],
      playouts: arr[8], ruleMode: arr[9], komi10: arr[10],
      liveB: arr[11], liveW: arr[12], capB: arr[13], capW: arr[14],
      isNeural: arr[15] === 1,
      own,
    };
    lastEstKey = key;
    return lastEst;
  }

  function getRuleMode() {
    return ruleMode === 1 ? 'japanese' : 'chinese';
  }

  function setRuleMode(mode, opts = {}) {
    if (onlineLiveLock && !opts.force) return;
    const next = (mode === 1 || mode === 'japanese' || mode === 'jp') ? 1 : 0;
    const changed = (ruleMode !== next);
    ruleMode = next;
    if (W && W.wasm_game_set_rules) W.wasm_game_set_rules(ruleMode, ruleMode === 1 ? 65 : 75);
    lastEstKey = '';
    if (elRuleCn) elRuleCn.classList.toggle('active', ruleMode === 0);
    if (elRuleJp) elRuleJp.classList.toggle('active', ruleMode === 1);
    if (!changed || opts.silent) return;
    if (cbs && cbs.playSound) cbs.playSound('ui_click');
    if (cbs && cbs.onRulesChanged) cbs.onRulesChanged();
    else if (cbs && cbs.requestRender) cbs.requestRender();
  }

  function updateFooterText(state) {
    if (!elFooter || !state) return;
    if (hoveredSq >= 0 && hoveredSq < PTS && state.board[hoveredSq] !== 0) {
      const colName = state.board[hoveredSq] === 1 ? 'Black' : 'White';
      const info = state.groupInfo[hoveredSq];
      const libs = info & 0xFFFF;
      const sz = (info >>> 16) & 0xFFFF;
      const isDead = !!(state.terrMap[hoveredSq] & 4);
      const tag = isDead ? ' · Marked DEAD (click to revive)' : (libs === 1 ? ' · ATARI! (1 liberty)' : '');
      elFooter.innerHTML =
        `<span class="go-ft-key">${formatMove(hoveredSq)}</span> ` +
        `<span>${colName} group · <strong>${sz}</strong> ${sz === 1 ? 'stone' : 'stones'} · ` +
        `<strong class="${libs === 1 ? 'go-ft-atari' : ''}">${libs} ${libs === 1 ? 'liberty' : 'liberties'}</strong>${tag}</span>`;
      return;
    }
    if (state.terminal || !showTerr || fairPlayLock) {
      if (state.ruleMode === 0) {
        elFooter.innerHTML =
          `<span class="go-ft-key">Chinese</span> ` +
          `<span>B ${(state.cnB10 / 10).toFixed(1)} (${state.liveB} st + ${state.terrB} tr) · ` +
          `W ${(state.cnW10 / 10).toFixed(1)} (${state.liveW} st + ${state.terrW} tr + ${(state.komi10 / 10).toFixed(1)})</span>`;
      } else {
        elFooter.innerHTML =
          `<span class="go-ft-key">Japanese</span> ` +
          `<span>B ${(state.jpB10 / 10).toFixed(1)} (${state.terrB} tr + ${state.capB + state.deadW} pr) · ` +
          `W ${(state.jpW10 / 10).toFixed(1)} (${state.terrW} tr + ${state.capW + state.deadB} pr + ${(state.komi10 / 10).toFixed(1)})</span>`;
      }
      return;
    }
    const est = lastEst;
    if (est) {
      const estTag = est.isNeural ? 'Neural Own.' : `MC Est. (${est.playouts}p)`;
      if (state.ruleMode === 0) {
        const diff = est.cnB10 - est.cnW10;
        elFooter.innerHTML =
          `<span class="go-ft-key">${estTag}</span> ` +
          `<span>Chinese <strong>${fmtLead(diff)}</strong> · B ${(est.cnB10 / 10).toFixed(1)} vs W ${(est.cnW10 / 10).toFixed(1)} (dead ${est.deadB}B/${est.deadW}W)</span>`;
      } else {
        const diff = est.jpB10 - est.jpW10;
        elFooter.innerHTML =
          `<span class="go-ft-key">${estTag}</span> ` +
          `<span>Japanese <strong>${fmtLead(diff)}</strong> · B ${(est.jpB10 / 10).toFixed(1)} vs W ${(est.jpW10 / 10).toFixed(1)} (dead ${est.deadB}B/${est.deadW}W)</span>`;
      }
    }
  }

  function init(wasm, config, mount, callbacks) {
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    N = (cfg && cfg.R) ? cfg.R : 9;
    PTS = N * N;
    GO_PASS = PTS;
    ACTIONS = PTS + 1;

    const cab = mountEl.closest('.board-cabinet');
    if (cab) cab.classList.add('go-cabinet', 'go-cabinet-' + N);
    const appShell = mountEl.closest('.app-shell');
    if (appShell && N >= 13) appShell.classList.add('go-wide-' + N);

    mountEl.innerHTML =
      `<div class="go-shell go-sz-${N}">` +
        '<div class="go-toolbar">' +
          '<div class="go-rule-seg" role="group" aria-label="Go Scoring System">' +
            '<button class="go-rule-btn active" id="goRuleCn" title="Chinese Area Scoring (Stones + Territory, 7.5 Komi)">Chinese · 7.5</button>' +
            '<button class="go-rule-btn" id="goRuleJp" title="Japanese Territory Scoring (Territory + Captures + Dead Stones, 6.5 Komi)">Japanese · 6.5</button>' +
          '</div>' +
          '<div class="go-tool-right">' +
            '<span class="go-est-pill" id="goTerrPill" title="Live estimated score"></span>' +
            '<button class="go-terr-btn" id="goBtnTerr" title="Toggle live Monte-Carlo territory & ownership estimator">▦ Territory</button>' +
          '</div>' +
        '</div>' +
        '<div class="go-review-bar" id="goReviewBar">' +
          '<span class="go-rev-hint">Scoring: click any group to mark Dead / Alive</span>' +
          '<div class="go-rev-btns">' +
            '<button class="go-rev-btn" id="goRevAuto">Auto</button>' +
            '<button class="go-rev-btn" id="goRevClear">Clear</button>' +
            '<button class="go-rev-btn primary" id="goRevShow">Show Result</button>' +
          '</div>' +
        '</div>' +
        '<div class="go-goban-wrap">' +
          '<div class="grid-frame">' +
            `<div class="coord-row top" id="goCT" style="grid-template-columns:repeat(${N},1fr)"></div>` +
            `<div class="coord-col left" id="goCL" style="grid-template-rows:repeat(${N},1fr)"></div>` +
            '<div class="board-well"><div class="goban-surface" id="goSurf">' +
              `<svg class="goban-grid-svg" id="goGrid" viewBox="0 0 ${N * 100} ${N * 100}"></svg>` +
              `<div class="goban-pts" id="goPts" style="grid-template-columns:repeat(${N},1fr);grid-template-rows:repeat(${N},1fr)" role="grid" aria-label="Go ${N}x${N} Kaya Goban"></div>` +
            '</div></div>' +
            `<div class="coord-col right" id="goCR" style="grid-template-rows:repeat(${N},1fr)"></div>` +
            `<div class="coord-row bottom" id="goCB" style="grid-template-columns:repeat(${N},1fr)"></div>` +
          '</div>' +
        '</div>' +
        '<div class="go-footer" id="goFooter"></div>' +
      '</div>';

    elRuleCn = mountEl.querySelector('#goRuleCn');
    elRuleJp = mountEl.querySelector('#goRuleJp');
    elBtnTerr = mountEl.querySelector('#goBtnTerr');
    elTerrPill = mountEl.querySelector('#goTerrPill');
    elFooter = mountEl.querySelector('#goFooter');
    elReviewBar = mountEl.querySelector('#goReviewBar');

    elRuleCn.addEventListener('click', () => setRuleMode(0));
    elRuleJp.addEventListener('click', () => setRuleMode(1));
    elBtnTerr.addEventListener('click', () => {
      if (fairPlayLock) return;
      showTerr = !showTerr;
      elBtnTerr.classList.toggle('active', showTerr);
      if (showTerr) lastEstKey = '';
      if (cbs && cbs.playSound) cbs.playSound('ui_click');
      if (cbs && cbs.requestRender) cbs.requestRender();
    });
    mountEl.querySelector('#goRevAuto').addEventListener('click', () => {
      if (onlineLiveLock) return;
      if (W && W.wasm_game_auto_mark_dead) W.wasm_game_auto_mark_dead(playoutsForSize());
      lastEstKey = '';
      if (cbs && cbs.playSound) cbs.playSound('ui_click');
      if (cbs && cbs.onRulesChanged) cbs.onRulesChanged();
    });
    mountEl.querySelector('#goRevClear').addEventListener('click', () => {
      if (onlineLiveLock) return;
      if (W && W.wasm_game_clear_dead) W.wasm_game_clear_dead();
      lastEstKey = '';
      if (cbs && cbs.playSound) cbs.playSound('ui_click');
      if (cbs && cbs.onRulesChanged) cbs.onRulesChanged();
    });
    mountEl.querySelector('#goRevShow').addEventListener('click', () => {
      if (cbs && cbs.showGameOver) cbs.showGameOver();
    });

    const cT = mountEl.querySelector('#goCT'), cB = mountEl.querySelector('#goCB');
    const cL = mountEl.querySelector('#goCL'), cR = mountEl.querySelector('#goCR');
    for (let i = 0; i < N; i++) {
      const f = ALL_COLS[i], rk = String(N - i);
      for (const el of [cT, cB]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = f; el.appendChild(d); }
      for (const el of [cL, cR]) { const d = document.createElement('div'); d.className = 'coord-lbl'; d.textContent = rk; el.appendChild(d); }
    }

    // Crisp ink grid lines & traditional Hoshi star points
    const grid = mountEl.querySelector('#goGrid');
    const edgeMax = 50 + (N - 1) * 100;
    const edgeW = N >= 19 ? 4.4 : (N >= 13 ? 3.8 : 3.2);
    const innerW = N >= 19 ? 2.8 : (N >= 13 ? 2.4 : 2.1);
    const hoshiR = N >= 19 ? 11.5 : (N >= 13 ? 9.5 : 7.5);
    let svg = '';
    for (let i = 0; i < N; i++) {
      const p = 50 + i * 100;
      const w = (i === 0 || i === N - 1) ? edgeW : innerW;
      svg += `<line x1="50" y1="${p}" x2="${edgeMax}" y2="${p}" stroke="#2b1b0a" stroke-width="${w}" stroke-linecap="square"/>`;
      svg += `<line x1="${p}" y1="50" x2="${p}" y2="${edgeMax}" stroke="#2b1b0a" stroke-width="${w}" stroke-linecap="square"/>`;
    }
    for (const [hr, hc] of hoshiCoords(N)) {
      svg += `<circle cx="${50 + hc * 100}" cy="${50 + hr * 100}" r="${hoshiR}" fill="#221406"/>`;
    }
    grid.innerHTML = svg;

    surfaceEl = mountEl.querySelector('#goSurf');
    const ptsEl = mountEl.querySelector('#goPts');
    pts = [];
    for (let sq = 0; sq < PTS; sq++) {
      const pt = document.createElement('div');
      pt.className = 'go-pt';
      const ghost = document.createElement('div'); ghost.className = 'go-ghost black';
      const stone = document.createElement('div'); stone.className = 'go-stone';
      const terr = document.createElement('div'); terr.className = 'go-terr';
      const deadX = document.createElement('div'); deadX.className = 'go-dead-x';
      const ring = document.createElement('div'); ring.className = 'go-last-ring';
      const ko = document.createElement('div'); ko.className = 'go-ko-mark';
      const mind = document.createElement('div'); mind.className = 'mind-badge';
      const mindPct = document.createElement('div'); mindPct.className = 'mind-pct';
      const mindQ = document.createElement('div'); mindQ.className = 'mind-q';
      mind.appendChild(mindPct); mind.appendChild(mindQ);
      pt.appendChild(ghost); pt.appendChild(stone); pt.appendChild(terr);
      pt.appendChild(deadX); pt.appendChild(ring); pt.appendChild(ko); pt.appendChild(mind);
      pt.addEventListener('click', () => {
        const cur = lastStateRef || getState();
        if (cur.terminal) {
          if (onlineLiveLock) return;
          if (cur.board[sq] !== 0 && W && W.wasm_game_toggle_dead && W.wasm_game_toggle_dead(sq)) {
            lastEstKey = '';
            if (cbs && cbs.playSound) cbs.playSound('ui_click');
            if (cbs && cbs.onRulesChanged) cbs.onRulesChanged();
          }
          return;
        }
        cbs.onHumanMove(sq);
      });
      pt.addEventListener('mouseenter', () => {
        hoveredSq = sq;
        if (lastStateRef) updateFooterText(lastStateRef);
      });
      ptsEl.appendChild(pt);
      pts.push({ pt, ghost, terr, mind, mindPct, mindQ });
    }
    ptsEl.addEventListener('mouseleave', () => {
      hoveredSq = -1;
      if (lastStateRef) updateFooterText(lastStateRef);
    });

    if (W && W.wasm_game_set_rules) W.wasm_game_set_rules(ruleMode, ruleMode === 1 ? 65 : 75);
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
    if (W.wasm_game_set_rules) W.wasm_game_set_rules(ruleMode, ruleMode === 1 ? 65 : 75);
    clearAllAnims();
    prevBoard = null;
    pendingAnim = null;
    lastEst = null;
    lastEstKey = '';
    hoveredSq = -1;
  }

  function onTerminal() {
    if (W && W.wasm_game_auto_mark_dead) {
      W.wasm_game_auto_mark_dead(playoutsForSize());
      lastEstKey = '';
    }
  }

  function getState() {
    const ptr = W.wasm_game_get_state();
    const extOff = 8 + PTS + ACTIONS;
    const totInts = extOff + 12 + 2 * PTS;
    const s = new Int32Array(W.memory.buffer, ptr, totInts);
    const turn = s[0], passes = s[1], koPt = s[2], ply = s[3];
    const capB = s[4], capW = s[5], scoreB10 = s[6], term = s[7];
    const scoreB = scoreB10 / 10.0;
    const board = new Int32Array(PTS);
    for (let i = 0; i < PTS; i++) board[i] = s[8 + i];
    prevBoard = board;
    const legalMoves = [];
    if (!term) {
      for (let i = 0; i < ACTIONS; i++) if (s[8 + PTS + i]) legalMoves.push(i);
    }

    const rMode = s[extOff + 0], komi10 = s[extOff + 1];
    const liveB = s[extOff + 2], liveW = s[extOff + 3];
    const terrB = s[extOff + 4], terrW = s[extOff + 5];
    const deadB = s[extOff + 6], deadW = s[extOff + 7];
    const cnB10 = s[extOff + 8], cnW10 = s[extOff + 9];
    const jpB10 = s[extOff + 10], jpW10 = s[extOff + 11];
    const terrMap = new Int32Array(PTS);
    const groupInfo = new Int32Array(PTS);
    for (let i = 0; i < PTS; i++) {
      terrMap[i] = s[extOff + 12 + i];
      groupInfo[i] = s[extOff + 12 + PTS + i];
    }

    const ruleLabel = rMode === 1 ? 'Japanese' : 'Chinese';
    const komiStr = (komi10 / 10).toFixed(1);
    const scoreTag = scoreB >= 0 ? `B +${scoreB.toFixed(1)}` : `W +${Math.abs(scoreB).toFixed(1)}`;
    let winner = 0, goTitle = 'Game Complete', goScore = '', goSub = '';
    if (term) {
      winner = scoreB > 0 ? 1 : 2;
      goTitle = scoreB > 0 ? 'Black Wins' : 'White Wins';
      goScore = scoreTag;
      if (rMode === 0) {
        goSub = `Chinese Area (${komiStr} Komi): B ${(cnB10/10).toFixed(1)} (${liveB} stones + ${terrB} terr) vs W ${(cnW10/10).toFixed(1)} (${liveW} + ${terrW} + ${komiStr}). Dismiss to adjust dead stones.`;
      } else {
        goSub = `Japanese Territory (${komiStr} Komi): B ${(jpB10/10).toFixed(1)} (${terrB} terr + ${capB+deadW} pris) vs W ${(jpW10/10).toFixed(1)} (${terrW} terr + ${capW+deadB} pris + ${komiStr}). Dismiss to adjust dead stones.`;
      }
    }

    const stateObj = {
      turn, passes, koPt, ply, capB, capW, scoreB, board,
      ruleMode: rMode, komi10, liveB, liveW, terrB, terrW, deadB, deadW,
      cnB10, cnW10, jpB10, jpW10, terrMap, groupInfo,
      p1Score: capB + deadW, p2Score: capW + deadB,
      metaTag: `${ruleLabel} ${komiStr} · ${scoreTag}`,
      terminal: !!term, winner,
      goTitle, goScore, goSub,
      legalMoves,
      specialBtn: (!term) ? { label: passes ? 'Pass (End Game)' : 'Pass Turn', moveId: GO_PASS } : null,
      statusHint: passes === 1 ? 'Opponent passed · ' : '',
    };
    lastStateRef = stateObj;
    return stateObj;
  }

  function playMove(act) {
    if (typeof act !== 'number' || !Number.isInteger(act) || act < 0 || act > GO_PASS) return { ok: false };
    const before = prevBoard ? prevBoard.slice() : getState().board.slice();
    const ok = W.wasm_game_play(act);
    if (!ok) return { ok: false };
    lastEstKey = '';
    const post = getState();
    const captured = [];
    if (before && act >= 0 && act < PTS) {
      for (let i = 0; i < PTS; i++) {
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
    lastEstKey = '';
    getState();
    return { ok, applied };
  }

  function render(state, uiCtx) {
    const anim = pendingAnim;
    pendingAnim = null;
    lastStateRef = state;

    onlineLiveLock = !!(uiCtx && uiCtx.onlineLive);
    fairPlayLock = !!(uiCtx && uiCtx.fairLocked);

    if (elRuleCn) {
      elRuleCn.classList.toggle('active', state.ruleMode === 0);
      elRuleCn.disabled = onlineLiveLock;
      elRuleCn.title = onlineLiveLock
        ? 'Scoring rules are synced for this live online match'
        : 'Chinese Area Scoring (Stones + Territory, 7.5 Komi)';
    }
    if (elRuleJp) {
      elRuleJp.classList.toggle('active', state.ruleMode === 1);
      elRuleJp.disabled = onlineLiveLock;
      elRuleJp.title = onlineLiveLock
        ? 'Scoring rules are synced for this live online match'
        : 'Japanese Territory Scoring (Territory + Captures + Dead Stones, 6.5 Komi)';
    }
    if (elBtnTerr) {
      elBtnTerr.disabled = fairPlayLock;
      elBtnTerr.classList.toggle('active', showTerr && !fairPlayLock);
      elBtnTerr.title = fairPlayLock
        ? 'Territory estimator locked by Fair Play during live online match'
        : 'Toggle live territory & ownership estimator';
    }
    if (elReviewBar) elReviewBar.classList.toggle('visible', !!state.terminal);

    const useLiveEst = (!state.terminal && showTerr && !fairPlayLock);
    const est = useLiveEst ? runEstimate(false) : null;
    if (elTerrPill) {
      if (state.terminal) {
        elTerrPill.textContent = `Final ${fmtLead(Math.round(state.scoreB * 10))}`;
        elTerrPill.classList.add('visible');
      } else if (est) {
        const diff = state.ruleMode === 0 ? (est.cnB10 - est.cnW10) : (est.jpB10 - est.jpW10);
        elTerrPill.textContent = `Est. ${fmtLead(diff)}`;
        elTerrPill.classList.add('visible');
      } else {
        elTerrPill.textContent = '';
        elTerrPill.classList.remove('visible');
      }
    }

    surfaceEl.classList.toggle('show-mind', !!uiCtx.showMind);
    surfaceEl.classList.toggle('scoring-review', !!state.terminal);
    const legSet = new Set(state.legalMoves);
    const ghostCls = state.turn === 1 ? 'black' : 'white';
    const minMind = N >= 19 ? 0.03 : (N >= 13 ? 0.02 : 0.015);

    for (let sq = 0; sq < PTS; sq++) {
      const c = pts[sq];
      const v = state.board[sq];
      const tm = state.terrMap[sq];
      const libs = state.groupInfo[sq] & 0xFFFF;
      const isDead = state.terminal ? !!(tm & 4) : false;

      c.pt.classList.toggle('has-b', v === 1);
      c.pt.classList.toggle('has-w', v === 2);
      const isLeg = !state.terminal && uiCtx.humanCanAct && legSet.has(sq);
      c.pt.classList.toggle('legal', isLeg);
      c.pt.classList.toggle('last-move', uiCtx.lastMove === sq);
      c.pt.classList.toggle('is-ko', state.koPt === sq && v === 0);
      c.pt.classList.toggle('hint-sq', uiCtx.hintMove === sq);
      c.pt.classList.toggle('in-atari', !state.terminal && v !== 0 && libs === 1);
      c.pt.classList.toggle('is-dead', isDead);
      c.ghost.className = 'go-ghost ' + ghostCls;

      // Territory / Ownership square overlay
      c.terr.className = 'go-terr';
      c.terr.style.opacity = '';
      if (state.terminal) {
        const owner = tm & 3;
        if (owner === 1 && (v === 0 || isDead)) { c.terr.classList.add('terr-b'); c.terr.style.opacity = '0.92'; }
        else if (owner === 2 && (v === 0 || isDead)) { c.terr.classList.add('terr-w'); c.terr.style.opacity = '0.95'; }
      } else if (est) {
        const ow = est.own[sq];
        if (v === 0) {
          if (ow >= 220) {
            c.terr.classList.add('terr-b');
            c.terr.style.opacity = String((0.28 + 0.64 * Math.min(1, ow / 1000)).toFixed(2));
          } else if (ow <= -220) {
            c.terr.classList.add('terr-w');
            c.terr.style.opacity = String((0.32 + 0.64 * Math.min(1, -ow / 1000)).toFixed(2));
          }
        } else if ((v === 1 && ow <= -260) || (v === 2 && ow >= 260)) {
          // Likely dead stone preview while live territory estimator is active
          c.terr.classList.add(v === 1 ? 'terr-w' : 'terr-b', 'est-dead-dot');
          c.terr.style.opacity = '0.88';
        }
      }

      const md = uiCtx.mindMap ? uiCtx.mindMap.get(sq) : null;
      if (md && legSet.has(sq) && md.share >= minMind) {
        c.mind.classList.add('has-data');
        const pct = Math.round(md.share * 100);
        c.mindPct.textContent = N >= 19 ? String(pct) : (pct + '%');
        c.mindQ.textContent = N >= 19 ? '' : (Math.round((md.q + 1) * 50) + '%');
        const alpha = (0.36 + 0.54 * Math.min(1, md.share * 2.4)).toFixed(2);
        const hue = Math.round(Math.max(0, Math.min(130, 65 + md.q * 65)));
        c.mind.style.background = `hsla(${hue}, 68%, 30%, ${alpha})`;
        c.mind.style.border = md.isBest ? '2px solid #fff0b8' : '1px solid rgba(255,255,255,0.28)';
      } else {
        c.mind.classList.remove('has-data');
        c.mind.style.background = '';
        c.mind.style.border = '';
      }
    }

    updateFooterText(state);

    // Tactile stone-settle & captured-stone scoop burst animations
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
            count: N >= 19 ? 6 : 8,
            colors: isW ? ['#fffaf0', '#ffe4ee', '#fae09c'] : ['#fae09c', '#ffe4ee', '#d8d0c4'],
            speed: 1.2, size: N >= 19 ? 1.9 : 2.3, life: 360, shape: 'mixed',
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
          if (cbs && cbs.fx && idx < 6) {
            cbs.fx.burstEl(cPt, {
              delay: dly + 45,
              count: 7,
              colors: ['#ffe0eb', '#f5a8c4', '#9bf0c2', '#fff4d4'],
              speed: 1.3, gravity: -0.04, vyBias: -1.0, size: 2.5, life: 640, shape: 'petal',
            });
          }
        });
        if (pEl) {
          const pop = document.createElement('div');
          pop.className = 'go-cap-pop';
          if (anim.placedSq < N) pop.style.top = '62%';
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
    const cpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), ACTIONS).slice();
    prepareRootEval();
    gpu.evalBatch(1);
    const glErr = gpu.gl.getError();
    const gpuVal = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const gpuMar = new Float32Array(W.memory.buffer, W.wasm_get_ptr(105), 1)[0];
    const gpuLg  = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), ACTIONS);
    let maxD = 0;
    for (let i = 0; i < ACTIONS; i++) maxD = Math.max(maxD, Math.abs(gpuLg[i] - cpuLg[i]));
    const dV = Math.abs(gpuVal - cpuVal), dM = Math.abs(gpuMar - cpuMar);
    const pass = (glErr === 0 && dV < 1e-4 && dM < 1e-4 && maxD < 1e-3);
    return {
      pass, glErr,
      summary: `${pass ? 'PASS' : 'DIFF'} · glErr=${glErr} · max|ΔV|=${dV.toExponential(2)} · max|ΔM|=${dM.toExponential(2)} · max|ΔLogit|=${maxD.toExponential(2)}`,
    };
  }

  return {
    init, reset, onTerminal, getRuleMode, setRuleMode, getState, playMove, replayHistory, render, formatMove,
    prepareMctsReset, prepareRootEval, trySolver, evalFromP1, formatMargin, runParityTest,
  };
})();
