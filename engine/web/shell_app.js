// =============================================================================
// BoardPack :: Unified Tabletop Controller (WebGL2 + WASM MCTS + Calibration)
// Boots from window.__BP_BOOT = { cfg, wasmBytes, weightsBytes }
// Works seamlessly across Othello, Chess, Go 9x9, Hex 9x9, and Hex 11x11!
// =============================================================================
(async () => {
  const BOOT = window.__BP_BOOT;
  if (!BOOT) throw new Error('Missing __BP_BOOT payload');
  const CFG = BOOT.cfg;
  const BOARD = window.BoardAdapter;

  // --- Multi-Engine Registry (Single-Engine Games transparently run with length 1) ---
  const RAW_ENGINE_SPECS = (Array.isArray(CFG.engines) && CFG.engines.length > 0)
    ? CFG.engines
    : [{
        id: CFG.format || 'default',
        label: CFG.modelDisplay,
        format: CFG.format,
        arch: CFG.arch,
        subtitle: CFG.subtitle,
        solverLabel: CFG.solverLabel || 'Tactical Solver',
        marginStatLabel: CFG.marginStatLabel || 'Est. Margin',
        mctsMaxLegal: CFG.mctsMaxLegal,
        gpuBatch: CFG.gpuBatch,
        defaultSpeed: CFG.defaultSpeed,
        cPuct: CFG.cPuct,
        fpuRed: CFG.fpuRed,
        calibration: CFG.calibration,
        aboutParagraphs: CFG.aboutParagraphs,
        fusion: CFG.fusion,
      }];

  const ENGINES = RAW_ENGINE_SPECS.map((spec, idx) => {
    const cal = spec.calibration || CFG.calibration;
    const defPr = cal.presets.find(p => p.id === cal.defaultPreset) || cal.presets[4] || cal.presets[0];
    return {
      idx,
      id: String(spec.id || `eng${idx}`),
      label: String(spec.label || CFG.modelDisplay),
      cfg: spec,
      cal,
      W: null,
      gpu: null,
      useGpu: false,
      gpuContextLost: false,
      ready: false,
      initPromise: null,
      targetSims: defPr.sims,
      solverMode: defPr.solver,
      measuredSimsPerSec: spec.defaultSpeed || CFG.defaultSpeed || 6000,
      mctsTreeDirty: true,
      syncedMoves: [],
    };
  });
  const HAS_MULTI_ENGINES = ENGINES.length > 1;
  function getEngineById(id) {
    if (id) {
      const hit = ENGINES.find(e => e.id === id);
      if (hit) return hit;
    }
    return ENGINES[0];
  }
  let uiEngineId = ENGINES[0].id;
  let singleBotId = ENGINES[0].id;
  const dualBotIds = { 1: ENGINES[0].id, 2: ENGINES[0].id };
  let uiAiSide = 1; // 1 | 2 — active player seat edited in Difficulty card during offline AI vs AI
  const dualBotDiffs = { 1: Object.create(null), 2: Object.create(null) };
  let onlineBotId = ENGINES[0].id;
  let preferGpu = true;
  function getUiEngine() { return getEngineById(uiEngineId); }
  function getEngineForSide(side, overrideId = null) {
    if (overrideId) return getEngineById(overrideId);
    if (onlineState.active) return getEngineById(onlineBotId);
    if (gameMode === 'aivsai') return getEngineById(dualBotIds[side]);
    return getEngineById(singleBotId);
  }

  // --- DOM Handles ---
  const $ = (id) => document.getElementById(id);
  const elHwDot = $('hwDot'), elHwLabel = $('hwLabel'), elGpuShort = $('gpuShort');
  const elBtnHowToPlay = $('btnHowToPlay');
  const elTutBack = $('bpTutBackdrop'), elTutEye = $('bpTutEye'), elTutTitle = $('bpTutTitle');
  const elTutStepper = $('bpTutStepper'), elTutPanel = $('bpTutPanel'), elTutDiag = $('bpTutDiag'), elTutCap = $('bpTutCap');
  const elTutCopy = $('bpTutCopy'), elTutCount = $('bpTutCount');
  const elTutPrev = $('bpTutPrev'), elTutNext = $('bpTutNext'), elTutClose = $('bpTutClose');
  const elBtnBackend = $('btnBackend'), elBtnMind = $('btnMind'), elBtnAmbience = $('btnAmbience'), elBtnSound = $('btnSound');
  const elAmbIcon = $('ambienceIcon'), elAmbLabel = $('ambienceLabel');
  const elAmbCanvas = $('bpAmbienceCanvas'), elBurstCanvas = $('bpBurstCanvas');
  const elBadgeP1 = $('badgeP1'), elBadgeP2 = $('badgeP2');
  const elNameP1 = $('nameP1'), elNameP2 = $('nameP2');
  const elRoleP1 = $('roleP1'), elRoleP2 = $('roleP2');
  const elScoreP1 = $('scoreP1'), elScoreP2 = $('scoreP2');
  const elEvalBarP1 = $('evalBarP1'), elEvalLabel = $('evalLabel'), elEvalSource = $('evalSource');
  const elStatusDot = $('statusDot'), elStatusMsg = $('statusMsg'), elThinkProg = $('thinkProgress');
  const elBtnSpecial = $('btnSpecial'), elBtnPlayNow = $('btnPlayNow'), elBtnPlayAi = $('btnPlayAi'), elBtnPauseAi = $('btnPauseAi');
  const elMetaTag = $('boardMetaTag'), elBtnUndo = $('btnUndo'), elBtnHint = $('btnHint');
  const elPresetGrid = $('presetGrid'), elPresetTag = $('presetTag');
  const elProjEg = $('projEg'), elProjDesc = $('projDesc'), elProjElo = $('projElo'), elProjEta = $('projEta');
  const elSimsSlider = $('simsSlider'), elSimsReadout = $('simsReadout'), elScalingSvg = $('scalingSvg');
  const elSolverPills = $('solverPills');
  const elStatSpeed = $('statSpeed'), elStatMargin = $('statMargin'), elStatTree = $('statTree'), elStatSolver = $('statSolver');
  const elPvStrip = $('pvStrip'), elFusionStrip = $('fusionStrip'), elParityOut = $('parityOut');
  const elMovesList = $('movesList'), elPlyCount = $('plyCount');
  const elGoOverlay = $('gameoverOverlay'), elGoFx = $('goFx'), elGoEyebrow = $('goEyebrow');
  const elGoTitle = $('goTitle'), elGoScore = $('goScore'), elGoSub = $('goSub');
  const elReplayBar = $('replayBar'), elBtnRpStart = $('btnRpStart'), elBtnRpPrev = $('btnRpPrev');
  const elBtnRpPlay = $('btnRpPlay'), elBtnRpNext = $('btnRpNext'), elBtnRpEnd = $('btnRpEnd');
  const elBtnRpSpeed = $('btnRpSpeed'), elReplaySlider = $('replaySlider'), elReplayPlyLabel = $('replayPlyLabel');
  const elBtnResumeHere = $('btnResumeHere'), elBtnRpImport = $('btnRpImport'), elBtnImportMoves = $('btnImportMoves');
  const elBtnGoReplay = $('btnGoReplay');
  const elImportDialog = $('bpImportDialog'), elImportClose = $('bpImportClose');
  const elImportInput = $('bpImportInput'), elImportHint = $('bpImportHint'), elImportErr = $('bpImportErr');
  const elBtnImportLoadEnd = $('btnImportLoadEnd'), elBtnImportLoadPlay = $('btnImportLoadPlay');
  const elBtnOnline = $('btnOnline'), elBtnFlip = $('btnFlip');
  const elClockP1 = $('clockP1'), elClockP2 = $('clockP2');
  const elSpectatorPill = $('spectatorPill');
  const elSeatBadgeP1 = $('seatBadgeP1'), elSeatBadgeP2 = $('seatBadgeP2');
  const elEvalCenter = $('evalCenter'), elTabEngine = $('tab-engine'), elEngineFairPlayMask = $('engineFairPlayMask');
  const elOnlineMatchBar = $('onlineMatchBar'), elOnlineBarInfo = $('onlineBarInfo');
  const elBtnOnlineChat = $('btnOnlineChat'), elOnlineChatUnreadBadge = $('onlineChatUnreadBadge');
  const elBtnOnlineInvite = $('btnOnlineInvite'), elBtnOnlineTakeback = $('btnOnlineTakeback');
  const elBtnOnlineDraw = $('btnOnlineDraw'), elBtnOnlineResign = $('btnOnlineResign'), elBtnOnlineLeave = $('btnOnlineLeave');
  const elOnlineOfferBanner = $('onlineOfferBanner');
  const elReplayLiveHint = $('replayLiveHint');
  const elTabBtnChat = $('tabBtnChat'), elChatUnreadBadge = $('chatUnreadBadge'), elTabChat = $('tab-chat');
  const elChatModeNote = $('chatModeNote');
  const elChatChanBar = $('chatChanBar'), elBtnChatMute = $('btnChatMute');
  const elChatMessages = $('chatMessages'), elChatForm = $('chatForm'), elChatInput = $('chatInput'), elBtnChatSend = $('btnChatSend');
  const elSidebar = document.querySelector('.sidebar');
  const elAppShell = document.querySelector('.app-shell');
  const elModalMount = $('bpOnlineModalMount');
  const elModeGroup = $('modeGroup'), elBtnNew = $('btnNew'), elBtnRematch = $('btnRematch');
  const elGoRematchStatus = $('goRematchStatus'), elGoPrimaryActions = $('goPrimaryActions');
  const elGoRematchCombo = $('goRematchCombo'), elBtnRematchSwap = $('btnRematchSwap');
  const elBtnRematchAlt = $('btnRematchAlt'), elBtnRematchDecline = $('btnRematchDecline');
  const elBotPickerSingle = $('botPickerSingle'), elBotSingleGroup = $('botSingleGroup');
  const elBotPickerDual = $('botPickerDual'), elLblBotP1 = $('lblBotP1'), elLblBotP2 = $('lblBotP2');
  const elSelBotP1 = $('selBotP1'), elSelBotP2 = $('selBotP2');
  const elDiffEngineBar = $('diffEngineBar');
  const elDiffSideBar = $('diffSideBar'), elBtnDiffSide1 = $('btnDiffSide1'), elBtnDiffSide2 = $('btnDiffSide2');
  const elDiffSideDot1 = $('diffSideDot1'), elDiffSideDot2 = $('diffSideDot2');

  function setElVisible(el, visible, displayVal = '') {
    if (!el) return;
    el.removeAttribute('hidden');
    el.style.display = visible ? displayVal : 'none';
  }
  function bindHiddenStyleCompat(el) {
    if (!el) return;
    Object.defineProperty(el, 'hidden', {
      configurable: true,
      get() { return el.hasAttribute('hidden') || el.style.display === 'none'; },
      set(v) {
        if (v) {
          el.setAttribute('hidden', '');
          el.style.display = 'none';
        } else {
          el.removeAttribute('hidden');
          if (el.style.display === 'none') el.style.display = '';
        }
      },
    });
  }
  for (const optEl of [
    elBtnFlip, elClockP1, elClockP2, elSpectatorPill, elSeatBadgeP1, elSeatBadgeP2,
    elOnlineMatchBar, elOnlineOfferBanner, elTabBtnChat, elChatUnreadBadge, elOnlineChatUnreadBadge, elChatChanBar,
  ]) {
    bindHiddenStyleCompat(optEl);
  }
  if (BOARD && BOARD.supportsFlip === true) {
    setElVisible(elBtnFlip, true, 'inline-flex');
  }

  // --- Apply Dynamic Game Theme & Metadata ---
  const markEl = $('brandMark');
  if (CFG.brandMarkClass) markEl.classList.add(CFG.brandMarkClass);
  if (CFG.brandGlyph) markEl.textContent = CFG.brandGlyph;
  const brandModelText = HAS_MULTI_ENGINES ? ENGINES.map(e => e.label).join(' + ') : CFG.modelDisplay;
  $('brandTitle').innerHTML = `${brandModelText} <span>· ${CFG.gameDisplay}</span>`;
  $('brandSub').textContent = CFG.subtitle;
  $('discP1').className = 'mini-disc ' + CFG.p1Color;
  $('discP2').className = 'mini-disc ' + CFG.p2Color;
  if (elDiffSideDot1) elDiffSideDot1.className = 'mini-disc diff-side-dot ' + CFG.p1Color;
  if (elDiffSideDot2) elDiffSideDot2.className = 'mini-disc diff-side-dot ' + CFG.p2Color;
  if (CFG.evalBarClass) $('evalBarTrack').classList.add(CFG.evalBarClass);
  elRoleP1.textContent = CFG.p1Role;
  elRoleP2.textContent = CFG.p2Role;
  $('btnModeP1').textContent = `Play ${CFG.p1Label}`;
  $('btnModeP2').textContent = `Play ${CFG.p2Label}`;
  if (elLblBotP1) elLblBotP1.textContent = `${CFG.p1Label} (P1)`;
  if (elLblBotP2) elLblBotP2.textContent = `${CFG.p2Label} (P2)`;

  function rebuildSolverPills(cal) {
    elSolverPills.innerHTML = '';
    for (const sp of cal.solverPills) {
      const b = document.createElement('button');
      b.className = 'solver-pill';
      b.dataset.solver = String(sp.val);
      b.textContent = sp.label;
      elSolverPills.appendChild(b);
    }
  }

  function applyEngineHeaderUI(eng) {
    $('brandSub').textContent = eng.cfg.subtitle || CFG.subtitle;
    $('diffTitle').textContent = `${eng.label} Difficulty`;
    $('chartTitle').textContent = eng.cal.chartTitle;
    $('solverLbl').textContent = eng.cfg.solverLabel || CFG.solverLabel || 'Tactical Solver';
    $('statMarginKey').textContent = eng.cfg.marginStatLabel || CFG.marginStatLabel || 'Est. Margin';
    $('aboutCopy').innerHTML = (eng.cfg.aboutParagraphs || CFG.aboutParagraphs || []).map(p => `<p>${p}</p>`).join('');
    if (elFusionStrip) {
      if (eng.cfg.fusion && eng.cfg.fusion.summaryBadge) {
        elFusionStrip.style.display = 'block';
        elFusionStrip.innerHTML = `<span>Compiler (${eng.label}):</span> ${eng.cfg.fusion.summaryBadge}`;
      } else {
        elFusionStrip.style.display = 'none';
      }
    }
    rebuildSolverPills(eng.cal);
  }

  function syncHwBadge(eng) {
    const e = eng || getUiEngine();
    if (!e || !e.ready) {
      elHwDot.classList.remove('gpu');
      elHwLabel.textContent = 'Ready (On Demand)';
      elBtnBackend.title = 'Click to toggle between WebGL2 GPU and WASM SIMD CPU neural evaluation';
      return;
    }
    const gpuCapable = isGpuCapable(e, true);
    const gpuActive = !!(e.useGpu && gpuCapable);
    elHwDot.classList.toggle('gpu', gpuActive);
    const fusedTag = e.cfg.fusion ? 'WebGL2 Fused GPU' : 'WebGL2 GPU';
    elHwLabel.textContent = gpuActive ? fusedTag : 'WASM SIMD CPU';
    elBtnBackend.title = gpuCapable
      ? 'Click to toggle between WebGL2 GPU and WASM SIMD CPU neural evaluation'
      : (e.gpuContextLost
          ? 'WebGL2 context was lost by the browser — automatically switched to WASM SIMD CPU (reload tab to re-enable GPU)'
          : 'WebGL2 unavailable — running on WASM SIMD CPU');
    elGpuShort.textContent = gpuActive
      ? (e.gpu.rendererInfo || 'WebGL2')
          .replace(/^ANGLE \((?:[^,]+,\s*)?/, '')
          .replace(/\s*\(0x[0-9a-fA-F]+.*/, '')
          .replace(/\s*Direct3D.*/i, '')
          .trim()
          .slice(0, 26)
      : 'CPU SIMD128';
  }

  applyEngineHeaderUI(ENGINES[0]);

  // --- Runtime State ---
  let W = null; // Primary canonical WASM instance (ENGINES[0].W — rules & wasm_game_hash authority)
  let gameMode = 'p1'; // 'p1' | 'p2' | 'aivsai'
  let showMind = false;
  let soundOn = true;
  let aiPaused = false;
  let aiAwaitingStart = false;
  function isOfflineAiHalted() {
    return !onlineState.active && gameMode === 'aivsai' && (aiAwaitingStart || aiPaused);
  }

  let moveHistory = []; // array of { moveId, side, notation }
  let replayPly = null; // null = live head, integer 0..moveHistory.length = replay mode
  let replayPlaying = false;
  let replayTimer = null;
  const REPLAY_SPEEDS = [
    { label: '1×', ms: 680 },
    { label: '2×', ms: 320 },
    { label: '0.5×', ms: 1200 },
  ];
  let replaySpeedIdx = 0;
  let lastMoveId = null;
  let hintMoveId = null;
  let mindMap = new Map();
  let lastEvalP1 = 0.0;
  let lastEvalSource = '';
  let lastEvalTitle = '';
  let lastEvalOutcome = null;
  let searchActive = false;
  let activeSearchEng = null;
  let searchCancel = false;
  let searchForceCommit = false;
  let searchSeq = 0;
  let turnTimerId = null;
  let autoPassTimerId = null;
  let turnEpoch = 0;
  const elBtnParity = $('btnParity');
  let manualFlip = false;
  let gameOverSoundPlayed = false;
  let matchEndPresented = false;
  let onlineCtrl = null;
  let onlineLoadPromise = null;

  // --- Unified SeatController & Online Match State ---
  function makeSeat(kind, opts = {}) {
    const k = kind || 'human';
    const isAi = (k === 'builtin_ai' || k === 'worker_bot' || k === 'bridge_bot' || !!opts.isAi);
    const isLocal = (opts.isLocal !== undefined) ? !!opts.isLocal : (k !== 'remote');
    const defaultLabel = k === 'builtin_ai'
      ? CFG.modelDisplay
      : (k === 'worker_bot' ? 'Custom Bot' : (k === 'bridge_bot' ? 'External Bridge Bot' : (k === 'remote' ? 'Opponent' : 'You')));
    const defaultBadge = k === 'builtin_ai'
      ? '🤖 BoardPack AI'
      : (k === 'worker_bot' ? '⚙ Worker Bot' : (k === 'bridge_bot' ? '⚡ Bridge Bot' : ''));
    return {
      kind: k,
      isLocal,
      isAi,
      label: (opts.label !== undefined && opts.label !== '') ? String(opts.label) : defaultLabel,
      badge: (opts.badge !== undefined) ? String(opts.badge) : defaultBadge,
    };
  }

  const seats = {
    1: makeSeat('human', { label: 'You', badge: '' }),
    2: makeSeat('builtin_ai', { label: CFG.modelDisplay, badge: '' }),
  };

  function syncSeatsFromOfflineMode(mode) {
    if (mode === 'p1') {
      seats[1] = makeSeat('human', { label: 'You', badge: '' });
      seats[2] = makeSeat('builtin_ai', { label: getEngineById(singleBotId).label, badge: '' });
    } else if (mode === 'p2') {
      seats[1] = makeSeat('builtin_ai', { label: getEngineById(singleBotId).label, badge: '' });
      seats[2] = makeSeat('human', { label: 'You', badge: '' });
    } else {
      seats[1] = makeSeat('builtin_ai', { label: getEngineById(dualBotIds[1]).label, badge: '' });
      seats[2] = makeSeat('builtin_ai', { label: getEngineById(dualBotIds[2]).label, badge: '' });
    }
  }

  function createDefaultOnlineState() {
    return {
      active: false,
      role: 'offline', // 'offline' | 'player' | 'spectator'
      mySeat: 0,       // 1 | 2 | 0
      isHost: false,
      policy: 'fair',  // 'fair' | 'open'
      allowSpectators: true,
      spectatorCount: 0,
      hasExplicitSpectatorCount: false,
      hasExplicitSeats: false,
      matchEnded: false,
      endInfo: null,
      canAct: true,
      roomId: '',
      matchId: 0,
      goRules: null,
      stateEpoch: 0,
      timed: false,
      clocks: null,
      rematch: null,
    };
  }
  let onlineState = createDefaultOnlineState();

  function isOfflineAiVsAi() {
    return !onlineState.active && gameMode === 'aivsai';
  }
  function getSeatDiff(side, engOverride = null) {
    const s = (side === 2) ? 2 : 1;
    const eng = engOverride || getEngineById(dualBotIds[s]);
    let cfg = dualBotDiffs[s][eng.id];
    if (!cfg) {
      cfg = { targetSims: eng.targetSims, solverMode: eng.solverMode };
      dualBotDiffs[s][eng.id] = cfg;
    }
    return cfg;
  }
  function getUiDiffConfig(engOverride = null) {
    const eng = engOverride || getUiEngine();
    if (isOfflineAiVsAi()) return getSeatDiff(uiAiSide, eng);
    return eng;
  }
  function getSearchDiffConfig(side, eng, analyzeOnly = false) {
    if (!analyzeOnly && isOfflineAiVsAi()) return getSeatDiff(side, eng);
    return eng;
  }

  function normalizeOnlineSeat(side, raw) {
    const isMineDefault = (onlineState.role === 'player' && onlineState.mySeat === side);
    if (!raw || typeof raw !== 'object') {
      return makeSeat(isMineDefault ? 'human' : 'remote', {
        isLocal: isMineDefault,
        label: isMineDefault ? 'You' : `Player ${side}`,
        badge: '',
      });
    }
    const rawKind = String(raw.kind || raw.seatType || raw.type || '');
    const isMine = (raw.isLocal !== undefined) ? !!raw.isLocal : isMineDefault;
    let kind = 'human';
    if (!isMine) {
      kind = 'remote';
    } else if (rawKind === 'builtin_ai' || rawKind === 'ai') {
      kind = 'builtin_ai';
    } else if (rawKind === 'worker_bot' || rawKind === 'bot') {
      kind = 'worker_bot';
    } else if (rawKind === 'bridge_bot' || rawKind === 'native_bot') {
      kind = 'bridge_bot';
    }
    const remoteIsAi = (rawKind === 'builtin_ai' || rawKind === 'worker_bot' || rawKind === 'bridge_bot' || rawKind === 'native_bot' || !!raw.isAi);
    const autoBadge = rawKind === 'builtin_ai'
      ? '🤖 BoardPack AI'
      : (rawKind === 'worker_bot' ? '⚙ Worker Bot' : (rawKind === 'bridge_bot' ? '⚡ Bridge Bot' : (rawKind === 'native_bot' ? '⚡ Native Bot' : '')));
    const badge = (raw.badge !== undefined) ? String(raw.badge || '') : autoBadge;
    const fallbackLbl = isMine ? 'You' : (raw.connected === false ? 'Waiting…' : `Player ${side}`);
    const label = String(raw.label || raw.name || fallbackLbl);
    return {
      kind,
      isLocal: isMine,
      isAi: (kind === 'builtin_ai' || kind === 'worker_bot' || kind === 'bridge_bot' || remoteIsAi),
      label,
      badge,
    };
  }

  function applySeatsPayload(rawSeats) {
    if (!rawSeats || typeof rawSeats !== 'object') {
      seats[1] = normalizeOnlineSeat(1, null);
      seats[2] = normalizeOnlineSeat(2, null);
      return;
    }
    let s1 = rawSeats[1] || rawSeats['1'] || rawSeats.p1 || null;
    let s2 = rawSeats[2] || rawSeats['2'] || rawSeats.p2 || null;
    if (Array.isArray(rawSeats)) {
      const bySeat1 = rawSeats.find(x => x && (x.seat === 1 || x.side === 1));
      const bySeat2 = rawSeats.find(x => x && (x.seat === 2 || x.side === 2));
      s1 = bySeat1 || rawSeats[0] || s1;
      s2 = bySeat2 || rawSeats[1] || s2;
    }
    seats[1] = normalizeOnlineSeat(1, s1);
    seats[2] = normalizeOnlineSeat(2, s2);
    onlineState.hasExplicitSeats = true;
  }

  function isOnlineLive() {
    return !!(onlineState.active && !onlineState.matchEnded);
  }
  function isMatchOver(st) {
    return !!((st && st.terminal) || (onlineState.active && onlineState.matchEnded));
  }
  function isFairPlayLocked() {
    return !!(
      isOnlineLive() &&
      onlineState.policy === 'fair' &&
      onlineState.role === 'player' &&
      seats[onlineState.mySeat]?.kind === 'human'
    );
  }
  function shouldHideBuiltinEngineUI() {
    if (!onlineState.active) return false;
    if (onlineState.role === 'spectator') return true;
    if (onlineState.role === 'player' && seats[onlineState.mySeat]?.kind === 'bridge_bot') return true;
    return false;
  }
  function shouldHideDifficultyCardUI() {
    if (!onlineState.active) return false;
    if (shouldHideBuiltinEngineUI()) return true;
    if (onlineState.role === 'player' && seats[onlineState.mySeat]?.kind === 'human') return true;
    return false;
  }
  function getEffectiveShowMind() {
    return !!(showMind && !isFairPlayLocked());
  }
  function shouldAutoRefreshEval() {
    if (isFairPlayLocked()) return false;
    if (showMind) return true;
    return Boolean(onlineState.active);
  }
  function fmtCompactSims(n) {
    const v = Math.max(0, Math.round(n || 0));
    if (v <= 1) return '0-ply';
    if (v >= 10000) return `${Math.round(v / 1000)}k sims`;
    if (v >= 1000) return `${(v / 1000).toFixed(1).replace(/\.0$/, '')}k sims`;
    return `${v} sims`;
  }
  function getCanonicalStateHash() {
    if (BOARD && typeof BOARD.getStateHash === 'function') {
      const h = BOARD.getStateHash();
      if (typeof h === 'string' && /^[0-9a-f]{16}$/i.test(h)) return h.toLowerCase();
    }
    if (W && typeof W.wasm_game_hash === 'function') {
      const ptr = W.wasm_game_hash();
      const u = new Uint32Array(W.memory.buffer, ptr, 2);
      const lo = u[0] >>> 0;
      const hi = u[1] >>> 0;
      return hi.toString(16).padStart(8, '0') + lo.toString(16).padStart(8, '0');
    }
    return '0000000000000000';
  }

  function clearPendingTimers() {
    turnEpoch++;
    if (turnTimerId !== null) { clearTimeout(turnTimerId); turnTimerId = null; }
    if (autoPassTimerId !== null) { clearTimeout(autoPassTimerId); autoPassTimerId = null; }
  }

  // --- Preloaded Zero-Latency Procedural Acoustic Sound Engine ---
  // Pre-renders all game-specific physical-modeling PCM Float32Arrays at page boot
  // (no blocked pre-gesture AudioContext!), then materializes AudioBuffers on the
  // very first user gesture so every click & move plays crisply with zero drops.
  const GAME_ID = CFG.game || 'othello';
  const PCM_SR = 44100;
  let audioCtx = null;
  let audioPrimed = false;
  const pcmBank = new Map();
  const soundBank = new Map();

  function makeNoisePrng(seed) {
    let s = (seed >>> 0) || 1337;
    return () => {
      s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
      return (s / 2147483648.0) - 1.0;
    };
  }

  function synthPcmSamples(durSec, seed, sampleFn) {
    const len = Math.max(64, Math.ceil(PCM_SR * durSec));
    const ch = new Float32Array(len);
    const rng = makeNoisePrng(seed);
    let lp = 0, hp = 0, prevN = 0;
    for (let i = 0; i < len; i++) {
      const t = i / PCM_SR;
      const n = rng();
      lp += 0.22 * (n - lp);
      hp = 0.84 * (hp + n - prevN);
      prevN = n;
      const raw = sampleFn(t, n, lp, hp, durSec);
      // Soft acoustic limiter + 2ms fade-out tail to guarantee zero clicks
      const tail = (len - i < 88) ? ((len - i) / 88) : 1.0;
      ch[i] = Math.tanh(raw * 1.25) * 0.96 * tail;
    }
    return ch;
  }

  function buildPcmBank() {
    if (pcmBank.size > 0) return;
    const S = (name, dur, seed, fn) => pcmBank.set(name, synthPcmSamples(dur, seed, fn));
    const PI2 = Math.PI * 2;

    // 1. Othello Bakelite-on-Felt Disc Snap + Flip Clack
    S('othello_place', 0.095, 101, (t, n, lp, hp) => {
      const snap = hp * Math.exp(-t * 360) * 0.65;
      const clack = Math.sin(PI2 * (1720 - 520 * Math.min(1, t * 40)) * t) * Math.exp(-t * 175) * 0.34
                  + Math.sin(PI2 * 2940 * t) * Math.exp(-t * 280) * 0.16;
      const felt = Math.sin(PI2 * (152 - 58 * Math.min(1, t * 22)) * t) * Math.exp(-t * 58) * 0.56
                 + lp * Math.exp(-t * 95) * 0.24;
      return snap + clack + felt;
    });
    S('othello_flip', 0.068, 102, (t, n, lp, hp) => {
      const flick = hp * Math.exp(-t * 420) * 0.45;
      const body = Math.sin(PI2 * 1380 * t) * Math.exp(-t * 160) * 0.32
                 + Math.sin(PI2 * 2380 * t) * Math.exp(-t * 220) * 0.20
                 + Math.sin(PI2 * 410 * t) * Math.exp(-t * 95) * 0.28;
      return flick + body;
    });

    // 2. Chess Weighted Boxwood Staunton Thock + Capture + Check Chime
    S('chess_place', 0.11, 201, (t, n, lp, hp) => {
      const tap = hp * Math.exp(-t * 380) * 0.42;
      const wood = Math.sin(PI2 * (225 - 65 * Math.min(1, t * 30)) * t) * Math.exp(-t * 52) * 0.58
                 + Math.sin(PI2 * 510 * t) * Math.exp(-t * 92) * 0.34
                 + Math.sin(PI2 * 1060 * t) * Math.exp(-t * 155) * 0.16;
      const baize = Math.sin(PI2 * 112 * t) * Math.exp(-t * 42) * 0.32 + lp * Math.exp(-t * 85) * 0.18;
      return tap + wood + baize;
    });
    S('chess_capture', 0.145, 202, (t, n, lp, hp) => {
      const slide = (t < 0.024) ? (hp * (t / 0.024) * 0.22) : 0;
      const t1 = Math.max(0, t - 0.014);
      const hit1 = (t >= 0.014) ? (
        hp * Math.exp(-t1 * 320) * 0.65
        + Math.sin(PI2 * (260 - 95 * Math.min(1, t1 * 28)) * t1) * Math.exp(-t1 * 44) * 0.68
        + Math.sin(PI2 * 640 * t1) * Math.exp(-t1 * 90) * 0.40
        + Math.sin(PI2 * 1340 * t1) * Math.exp(-t1 * 165) * 0.22
      ) : 0;
      const t2 = Math.max(0, t - 0.048);
      const hit2 = (t >= 0.048) ? (
        Math.sin(PI2 * 170 * t2) * Math.exp(-t2 * 60) * 0.34 + lp * Math.exp(-t2 * 95) * 0.22
      ) : 0;
      return slide + hit1 + hit2;
    });
    S('chess_check', 0.42, 203, (t) => {
      const env = Math.min(1, t / 0.006);
      return env * (
        Math.sin(PI2 * 659.25 * t) * Math.exp(-t * 8.5) * 0.26
        + Math.sin(PI2 * 1318.5 * t) * Math.exp(-t * 12.0) * 0.14
        + Math.sin(PI2 * 1978.0 * t) * Math.exp(-t * 18.0) * 0.07
      );
    });
    S('chess_promote', 0.48, 204, (t) => {
      const notes = [523.25, 659.25, 783.99, 1046.5];
      let v = 0;
      for (let k = 0; k < notes.length; k++) {
        const dt = t - k * 0.055;
        if (dt > 0) {
          v += (Math.sin(PI2 * notes[k] * dt) * 0.20 + Math.sin(PI2 * notes[k] * 2 * dt) * 0.06)
             * Math.min(1, dt / 0.005) * Math.exp(-dt * 8.0);
        }
      }
      return v;
    });

    // 3. Go 9x9/13x13/19x19 Authentic Slate & Clamshell "Pachi!" on Kaya Goban + Pebble Capture Clink
    S('go_stone', 0.155, 301, (t, n, lp, hp) => {
      const crack = hp * Math.exp(-t * 280) * 1.05
                  + Math.sin(PI2 * 3480 * t) * Math.exp(-t * 210) * 0.42
                  + Math.sin(PI2 * 2180 * t) * Math.exp(-t * 150) * 0.40;
      const kaya = Math.sin(PI2 * 315 * t) * Math.exp(-t * 32) * 0.78
                 + Math.sin(PI2 * 640 * t) * Math.exp(-t * 54) * 0.46
                 + Math.sin(PI2 * 1120 * t) * Math.exp(-t * 95) * 0.24;
      return crack + kaya;
    });
    S('go_clink', 0.105, 302, (t, n, lp, hp) => {
      return hp * Math.exp(-t * 360) * 0.45
           + Math.sin(PI2 * 2680 * t) * Math.exp(-t * 95) * 0.40
           + Math.sin(PI2 * 3890 * t) * Math.exp(-t * 125) * 0.32
           + Math.sin(PI2 * 5120 * t) * Math.exp(-t * 185) * 0.16;
    });

    // 4. Hex Glossy Ceramic Tile Click + Pie Swap Chime
    S('hex_stone', 0.095, 401, (t, n, lp, hp) => {
      const click = hp * Math.exp(-t * 440) * 0.48
                  + Math.sin(PI2 * 1680 * t) * Math.exp(-t * 145) * 0.30
                  + Math.sin(PI2 * 960 * t) * Math.exp(-t * 95) * 0.32;
      const socket = Math.sin(PI2 * 270 * t) * Math.exp(-t * 62) * 0.42;
      return click + socket;
    });
    S('hex_swap', 0.24, 402, (t) => {
      const f = 380 + 440 * Math.min(1, t / 0.16);
      return Math.sin(PI2 * f * t) * Math.min(1, t / 0.01) * Math.exp(-t * 12) * 0.28
           + Math.sin(PI2 * 760 * Math.max(0, t - 0.08)) * (t > 0.08 ? Math.exp(-(t - 0.08) * 16) * 0.22 : 0);
    });

    // 5. Connect Four Gravity Tick + Hollow Bakelite Clack
    S('c4_tick', 0.028, 501, (t, n, lp, hp) => {
      return hp * Math.exp(-t * 500) * 0.24 + Math.sin(PI2 * 1420 * t) * Math.exp(-t * 260) * 0.16;
    });
    S('c4_clack', 0.105, 502, (t, n, lp, hp) => {
      return hp * Math.exp(-t * 360) * 0.55
           + Math.sin(PI2 * (740 - 180 * Math.min(1, t * 35)) * t) * Math.exp(-t * 105) * 0.45
           + Math.sin(PI2 * 1460 * t) * Math.exp(-t * 175) * 0.26
           + Math.sin(PI2 * 285 * t) * Math.exp(-t * 55) * 0.42;
    });

    // 6. Tak Carved Maple Flat / Upright Wall / Brass-Inlaid Capstone
    S('tak_flat', 0.095, 601, (t, n, lp, hp) => {
      return hp * Math.exp(-t * 400) * 0.44
           + Math.sin(PI2 * 395 * t) * Math.exp(-t * 62) * 0.48
           + Math.sin(PI2 * 870 * t) * Math.exp(-t * 115) * 0.28
           + Math.sin(PI2 * 1620 * t) * Math.exp(-t * 190) * 0.14;
    });
    S('tak_wall', 0.095, 602, (t, n, lp, hp) => {
      return hp * Math.exp(-t * 460) * 0.62
           + Math.sin(PI2 * 640 * t) * Math.exp(-t * 95) * 0.42
           + Math.sin(PI2 * 1490 * t) * Math.exp(-t * 145) * 0.32;
    });
    S('tak_cap', 0.24, 603, (t, n, lp, hp) => {
      const thud = Math.sin(PI2 * (155 - 40 * Math.min(1, t * 25)) * t) * Math.exp(-t * 36) * 0.58
                 + lp * Math.exp(-t * 75) * 0.26;
      const brass = (Math.sin(PI2 * 1175 * t) * 0.18 + Math.sin(PI2 * 2355 * t) * 0.09)
                  * Math.min(1, t / 0.004) * Math.exp(-t * 14);
      return thud + brass;
    });
    S('tak_alert', 0.34, 604, (t) => {
      return (Math.sin(PI2 * 440 * t) * 0.24 + Math.sin(PI2 * 660 * t) * 0.14)
           * Math.min(1, t / 0.008) * Math.exp(-t * 9.5);
    });

    // 7. Santorini Marble Builder Step + Cycladic Limestone Block + Aegean Cobalt Dome
    S('san_step', 0.085, 701, (t, n, lp, hp) => {
      return hp * Math.exp(-t * 450) * 0.42
           + Math.sin(PI2 * 1240 * t) * Math.exp(-t * 140) * 0.28
           + Math.sin(PI2 * 520 * t) * Math.exp(-t * 85) * 0.34;
    });
    S('san_block', 0.135, 702, (t, n, lp, hp) => {
      const thunk = Math.sin(PI2 * (195 - 55 * Math.min(1, t * 25)) * t) * Math.exp(-t * 38) * 0.62
                  + lp * Math.exp(-t * 70) * 0.30;
      const stone = Math.sin(PI2 * 780 * t) * Math.exp(-t * 115) * 0.26
                  + Math.sin(PI2 * 1920 * t) * Math.exp(-t * 210) * 0.18
                  + hp * Math.exp(-t * 340) * 0.40;
      return thunk + stone;
    });
    S('san_dome', 0.26, 703, (t, n, lp, hp) => {
      const seat = Math.sin(PI2 * 165 * t) * Math.exp(-t * 42) * 0.42 + hp * Math.exp(-t * 360) * 0.32;
      const glaze = (Math.sin(PI2 * 440 * t) * 0.26 + Math.sin(PI2 * 880 * t) * 0.15 + Math.sin(PI2 * 1320 * t) * 0.08)
                  * Math.min(1, t / 0.005) * Math.exp(-t * 13);
      return seat + glaze;
    });

    // 8. Shared Cozy Tactile UI & Outcome Cues
    S('pass', 0.16, 801, (t, n, lp) => {
      const b1 = Math.sin(PI2 * 360 * t) * Math.exp(-t * 58) * 0.30;
      const t2 = Math.max(0, t - 0.065);
      const b2 = (t >= 0.065) ? Math.sin(PI2 * 290 * t2) * Math.exp(-t2 * 64) * 0.24 : 0;
      return b1 + b2 + lp * Math.exp(-t * 90) * 0.08;
    });
    S('undo', 0.09, 802, (t, n, lp, hp) => {
      const f = 520 - 240 * Math.min(1, t / 0.075);
      return Math.sin(PI2 * f * t) * Math.exp(-t * 48) * 0.26 + hp * Math.exp(-t * 280) * 0.16;
    });
    S('hint', 0.36, 803, (t) => {
      const n1 = Math.sin(PI2 * 987.77 * t) * Math.min(1, t / 0.005) * Math.exp(-t * 11) * 0.20;
      const t2 = Math.max(0, t - 0.07);
      const n2 = (t >= 0.07) ? Math.sin(PI2 * 1318.5 * t2) * Math.min(1, t2 / 0.005) * Math.exp(-t2 * 9.5) * 0.20 : 0;
      return n1 + n2;
    });
    S('ui_click', 0.045, 804, (t, n, lp, hp) => {
      return hp * Math.exp(-t * 480) * 0.22 + Math.sin(PI2 * 820 * t) * Math.exp(-t * 160) * 0.22;
    });
    S('win', 0.92, 805, (t) => {
      const notes = [523.25, 659.25, 783.99, 987.77, 1046.5];
      let v = 0;
      for (let k = 0; k < notes.length; k++) {
        const dt = t - k * 0.072;
        if (dt > 0) {
          const env = Math.min(1, dt / 0.006) * Math.exp(-dt * (k === 4 ? 4.2 : 6.2));
          v += (Math.sin(PI2 * notes[k] * dt) * 0.22 + Math.sin(PI2 * notes[k] * 2 * dt) * 0.06) * env;
        }
      }
      return v;
    });
    S('loss', 0.72, 806, (t) => {
      const notes = [440.0, 392.0, 329.63, 293.66];
      let v = 0;
      for (let k = 0; k < notes.length; k++) {
        const dt = t - k * 0.095;
        if (dt > 0) {
          const env = Math.min(1, dt / 0.008) * Math.exp(-dt * (k === 3 ? 4.6 : 7.0));
          v += (Math.sin(PI2 * notes[k] * dt) * 0.20 + Math.sin(PI2 * notes[k] * 0.5 * dt) * 0.08) * env;
        }
      }
      return v;
    });
    S('draw', 0.62, 807, (t) => {
      const env = Math.min(1, t / 0.008) * Math.exp(-t * 5.2);
      return (Math.sin(PI2 * 440 * t) * 0.18 + Math.sin(PI2 * 659.25 * t) * 0.16) * env;
    });
  }

  function uploadSoundBank(ctx) {
    if (!ctx || soundBank.size > 0) return;
    buildPcmBank();
    for (const [name, pcm] of pcmBank.entries()) {
      const buf = ctx.createBuffer(1, pcm.length, PCM_SR);
      buf.getChannelData(0).set(pcm);
      soundBank.set(name, buf);
    }
  }

  function ensureAudioReady() {
    try {
      if (!audioCtx || audioCtx.state === 'closed') {
        const AC = window.AudioContext || window.webkitAudioContext;
        if (!AC) return null;
        audioCtx = new AC();
        soundBank.clear();
      }
      if (soundBank.size === 0) uploadSoundBank(audioCtx);
      return audioCtx;
    } catch (_) {
      return null;
    }
  }

  function primeAudioOnGesture() {
    const ctx = ensureAudioReady();
    if (!ctx) return;
    const warmOnce = () => {
      if (audioPrimed || ctx.state !== 'running') return;
      audioPrimed = true;
      try {
        const b = ctx.createBuffer(1, 1, PCM_SR);
        const s = ctx.createBufferSource();
        s.buffer = b;
        s.connect(ctx.destination);
        s.start(0);
      } catch (_) {}
    };
    if (ctx.state !== 'running') {
      try { ctx.resume().then(warmOnce).catch(() => {}); } catch (_) {}
    } else {
      warmOnce();
    }
  }

  // Pre-synthesize raw PCM waveforms eagerly at boot (no blocked AudioContext!),
  // then create & unlock the AudioContext on the very first user gesture.
  buildPcmBank();
  for (const ev of ['pointerdown', 'pointerup', 'mousedown', 'click', 'touchstart', 'keydown']) {
    window.addEventListener(ev, primeAudioOnGesture, { capture: true, passive: true });
  }

  function fireBuf(key, delaySec = 0, gainVal = 0.68, rate = 1.0) {
    if (!soundOn) return;
    const ctx = ensureAudioReady();
    if (!ctx) return;
    const buf = soundBank.get(key);
    if (!buf) return;
    const reqAt = performance.now();
    const playNow = () => {
      if (!soundOn || ctx.state !== 'running') return;
      try {
        const src = ctx.createBufferSource();
        const g = ctx.createGain();
        src.buffer = buf;
        src.playbackRate.value = Math.max(0.5, Math.min(2.0, rate));
        const t0 = ctx.currentTime + Math.max(0, delaySec);
        g.gain.setValueAtTime(Math.min(1.0, gainVal), t0);
        src.connect(g);
        g.connect(ctx.destination);
        src.start(t0);
      } catch (_) {}
    };
    if (ctx.state !== 'running') {
      try {
        ctx.resume().then(() => {
          if (performance.now() - reqAt < 450) playNow();
        }).catch(() => {});
      } catch (_) {}
      return;
    }
    playNow();
  }

  const jitter = (amt = 0.035) => 1.0 + (Math.random() * 2 - 1) * amt;

  function playSound(kind, meta = {}) {
    if (!soundOn) return;
    const m = meta || {};
    if (kind === 'win' || kind === 'loss' || kind === 'draw' || kind === 'pass' || kind === 'undo' || kind === 'hint' || kind === 'ui_click') {
      fireBuf(kind, m.delay || 0, kind === 'ui_click' ? 0.44 : 0.65, 1.0);
      return;
    }
    if (kind === 'gameover') {
      fireBuf('win', 0.18, 0.62, 1.0);
      return;
    }

    if (GAME_ID === 'othello') {
      fireBuf('othello_place', 0, 0.72, jitter(0.03));
      const delays = Array.isArray(m.flipDelays) ? m.flipDelays : [];
      const maxClacks = Math.min(delays.length, 7);
      for (let i = 0; i < maxClacks; i++) {
        fireBuf('othello_flip', delays[i] / 1000, 0.44 + 0.04 * Math.min(i, 4), 0.94 + i * 0.042 + (Math.random() - 0.5) * 0.02);
      }
      return;
    }

    if (GAME_ID === 'chess') {
      if (kind === 'castle') {
        fireBuf('chess_place', 0, 0.72, 0.96);
        fireBuf('chess_place', 0.115, 0.64, 1.08);
      } else if (kind === 'promote') {
        fireBuf('chess_place', 0, 0.68, 1.02);
        fireBuf('chess_promote', 0.045, 0.58, 1.0);
      } else if (kind === 'capture') {
        fireBuf('chess_capture', 0, 0.78, jitter(0.03));
      } else {
        fireBuf('chess_place', 0, 0.72, jitter(0.035));
      }
      if (m.check) fireBuf('chess_check', 0.055, 0.56, 1.0);
      return;
    }

    if (GAME_ID === 'go9' || GAME_ID === 'go13' || GAME_ID === 'go19') {
      fireBuf('go_stone', 0, 0.88, jitter(0.04));
      if (kind === 'capture' && (m.count || 0) > 0) {
        const n = Math.min(m.count, 6);
        for (let i = 0; i < n; i++) {
          fireBuf('go_clink', 0.085 + i * 0.045, 0.56, 0.92 + i * 0.055 + (Math.random() - 0.5) * 0.04);
        }
      }
      return;
    }

    if (GAME_ID === 'hex9' || GAME_ID === 'hex11' || GAME_ID === 'hexode') {
      if (kind === 'swap') {
        fireBuf('hex_swap', 0, 0.46, 1.0);
      } else {
        const base = (m.side === 2) ? 1.05 : 0.96;
        fireBuf('hex_stone', 0, 0.52, base * jitter(0.025));
      }
      return;
    }

    if (GAME_ID === 'connect4') {
      const rows = Math.max(1, Math.min(6, m.rows || 4));
      const dropDur = 0.13 + (rows - 1) * 0.038;
      for (let i = 0; i < Math.min(rows - 1, 4); i++) {
        fireBuf('c4_tick', 0.022 + i * (dropDur / Math.max(2, rows)), 0.16, 0.92 + i * 0.05);
      }
      fireBuf('c4_clack', dropDur, 0.62, jitter(0.025));
      fireBuf('c4_clack', dropDur + 0.068, 0.23, 1.14 * jitter(0.02));
      return;
    }

    if (GAME_ID === 'tak') {
      if (kind === 'slide') {
        const steps = Math.max(1, Math.min(5, m.steps || 1));
        for (let i = 0; i < steps; i++) {
          fireBuf(m.crush && i === steps - 1 ? 'tak_cap' : 'tak_flat', i * 0.062, 0.48, 0.94 + i * 0.045);
        }
      } else if (kind === 'cap') {
        fireBuf('tak_cap', 0, 0.60, jitter(0.02));
      } else if (kind === 'wall') {
        fireBuf('tak_wall', 0, 0.54, jitter(0.03));
      } else {
        fireBuf('tak_flat', 0, 0.54, jitter(0.035));
      }
      if (m.takAlert) fireBuf('tak_alert', 0.12, 0.36, 1.0);
      return;
    }

    if (GAME_ID === 'santorini') {
      if (kind === 'step') {
        fireBuf('san_step', 0, 0.46, jitter(0.04));
        if (!m.isWin) {
          if (m.isDome || m.buildLv === 4) {
            fireBuf('san_dome', 0.155, 0.54, jitter(0.02));
          } else {
            const lvPitch = 0.92 + Math.max(0, Math.min(3, (m.buildLv || 1) - 1)) * 0.085;
            fireBuf('san_block', 0.155, 0.56, lvPitch * jitter(0.025));
          }
        }
      } else {
        fireBuf('san_step', 0, 0.50, jitter(0.035));
      }
      return;
    }

    // Fallback for any custom SDK game plugin
    fireBuf(kind === 'capture' ? 'chess_capture' : (kind === 'stone' ? 'go_stone' : 'tak_flat'), 0, 0.52, jitter(0.03));
  }

  // --- Cozy Bespoke Ambient Backdrop & Tactile Burst Particle Engine (BP_FX) ---
  // Runs on lightweight 2D canvases (zero WebGL contention, auto-pauses when tab is hidden,
  // burst loop sleeps at 0% CPU when idle, respects prefers-reduced-motion).
  const ATMO_PRESETS = {
    parlor_snow: {
      id: 'parlor_snow', icon: '❄', label: 'Snow', title: 'Candlelit Parlor Snow',
      mode: 'snow', count: 76, wind: 0.20, speed: 0.70,
      cols: ['#fff9ee', '#e8f3ff', '#daf7e6'], embers: 10, emberCols: ['#f4c96d', '#ffe7aa'],
    },
    fireside_snow: {
      id: 'fireside_snow', icon: '❄', label: 'Snow', title: 'Fireside Study Snowfall',
      mode: 'snow', count: 78, wind: 0.16, speed: 0.66,
      cols: ['#fff8ec', '#e9f1ff', '#f7e6c4'], embers: 14, emberCols: ['#ffb95c', '#ffe39f'],
    },
    tavern_snow: {
      id: 'tavern_snow', icon: '❄', label: 'Snow', title: 'Waystone Tavern Snow & Hearth Embers',
      mode: 'snow', count: 72, wind: 0.26, speed: 0.72,
      cols: ['#fff7e8', '#e6effa', '#f6e0b8'], embers: 20, emberCols: ['#ffaa44', '#ffd87a', '#ff8034'],
    },
    hearth_snow: {
      id: 'hearth_snow', icon: '❄', label: 'Snow', title: 'Holiday Parlor Snow & Hearth Sparks',
      mode: 'snow', count: 74, wind: 0.19, speed: 0.70,
      cols: ['#fff9ee', '#ffeed8', '#e8f3ff'], embers: 16, emberCols: ['#ff9c54', '#ffd872', '#f26a6a'],
    },
    aurora_snow: {
      id: 'aurora_snow', icon: '❄', label: 'Aurora', title: 'Northern Aurora Snowfall',
      mode: 'snow', count: 80, wind: 0.24, speed: 0.65,
      cols: ['#f0fbff', '#beefff', '#e4dcff', '#fff4d2'], embers: 14, emberCols: ['#7ee8d2', '#b9a2ff', '#ffe299'],
    },
    sakura: {
      id: 'sakura', icon: '🌸', label: 'Sakura', title: 'Kyoto Sakura Petals & Lantern Motes',
      mode: 'sakura', count: 40, wind: 0.44, speed: 0.62,
      petalCols: [['#ffe5ee', '#f2a4be'], ['#ffd7e5', '#e88fad'], ['#fff1f6', '#f7c1d4']],
      embers: 24, emberCols: ['#ffe19c', '#f5c26b', '#fff5d8'],
    },
    aegean: {
      id: 'aegean', icon: '✦', label: 'Aegean', title: 'Aegean Twilight Breeze, Sunlit Motes & Bougainvillea',
      mode: 'aegean', count: 48, wind: 0.34, speed: 0.56,
      cols: ['#ffe6a6', '#a8deff', '#ffffff', '#ffd284'],
      petalCols: [['#ff8eb4', '#d84a7c'], ['#ffa8c6', '#e46490']], petals: 16,
    },
    fireflies: {
      id: 'fireflies', icon: '✦', label: 'Fireflies', title: 'Twilight Courtyard Fireflies',
      mode: 'fireflies', count: 56,
      cols: ['#ffdc7a', '#ffbe54', '#7edaff', '#fff1c2'],
    },
  };
  const GAME_ATMO_MAP = {
    othello: 'parlor_snow',
    chess: 'fireside_snow',
    tak: 'tavern_snow',
    connect4: 'hearth_snow',
    hex11: 'aurora_snow',
    hexode: 'aurora_snow',
    go9: 'sakura',
    go13: 'sakura',
    go19: 'sakura',
    santorini: 'aegean',
    hex9: 'fireflies',
  };
  const defaultThemeKey = GAME_ATMO_MAP[GAME_ID] || 'fireside_snow';
  const defaultIsSnow = ATMO_PRESETS[defaultThemeKey]?.mode === 'snow' && defaultThemeKey !== 'aurora_snow';
  const themeCycleOrder = [
    defaultThemeKey,
    ...(defaultIsSnow ? [] : ['tavern_snow']),
    'sakura', 'aegean', 'fireflies', 'aurora_snow',
  ].filter((v, i, a) => a.indexOf(v) === i);
  let themeCycleIdx = 0;

  if (document.body) document.body.classList.add('atmo-' + GAME_ID);

  const BP_FX = (() => {
    const reducedMotion = !!(window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches);
    let enabled = !reducedMotion;
    let activeTheme = ATMO_PRESETS[defaultThemeKey] || ATMO_PRESETS.fireside_snow;

    const aCtx = elAmbCanvas ? elAmbCanvas.getContext('2d', { alpha: true }) : null;
    const bCtx = elBurstCanvas ? elBurstCanvas.getContext('2d', { alpha: true }) : null;
    let vw = window.innerWidth || 1280, vh = window.innerHeight || 800, dpr = 1;
    let ambParticles = [], emberParticles = [];
    let bursts = [], rings = [];
    let ambRaf = 0, burstRaf = 0;
    let lastAmbT = 0, lastBurstT = 0;
    const stampCache = new Map();

    function getGlowStamp(hex) {
      let c = stampCache.get(hex);
      if (c) return c;
      c = document.createElement('canvas');
      c.width = c.height = 40;
      const g = c.getContext('2d');
      const r = g.createRadialGradient(20, 20, 0.5, 20, 20, 19);
      r.addColorStop(0, '#ffffff');
      r.addColorStop(0.28, hex);
      r.addColorStop(0.62, hex + '55');
      r.addColorStop(1, hex + '00');
      g.fillStyle = r;
      g.fillRect(0, 0, 40, 40);
      stampCache.set(hex, c);
      return c;
    }

    function resize() {
      vw = Math.max(320, window.innerWidth || 1280);
      vh = Math.max(320, window.innerHeight || 800);
      dpr = Math.min(window.devicePixelRatio || 1, 1.5);
      for (const cv of [elAmbCanvas, elBurstCanvas]) {
        if (!cv) continue;
        cv.width = Math.round(vw * dpr);
        cv.height = Math.round(vh * dpr);
      }
      if (aCtx) aCtx.setTransform(dpr, 0, 0, dpr, 0, 0);
      if (bCtx) bCtx.setTransform(dpr, 0, 0, dpr, 0, 0);
    }

    function spawnAmbParticle(theme, randomY) {
      const z = 0.34 + Math.random() * 0.66; // depth 0.34 (far) .. 1.0 (near)
      if (theme.mode === 'snow') {
        const col = theme.cols[Math.floor(Math.random() * theme.cols.length)];
        const isCrystal = z > 0.58 && Math.random() < 0.28;
        const r = isCrystal ? (4.2 + z * 4.4) : (2.6 + z * 5.8);
        return {
          kind: isCrystal ? 'crystal' : 'flake',
          x: Math.random() * vw,
          y: randomY ? Math.random() * vh : (-r * 2 - Math.random() * 40),
          z, r, col,
          vy: (18 + z * 34) * (theme.speed || 0.7),
          vx: (theme.wind || 0.2) * (12 + z * 22) + (Math.random() - 0.42) * 10,
          phase: Math.random() * Math.PI * 2,
          swayAmp: 10 + z * 22,
          swayFreq: 0.45 + Math.random() * 0.75,
          rot: Math.random() * Math.PI * 2,
          vrot: (Math.random() - 0.5) * 0.85,
          alpha: isCrystal ? (0.34 + z * 0.34) : (0.24 + z * 0.44),
          twinkle: Math.random() * Math.PI * 2,
        };
      }
      if (theme.mode === 'sakura') {
        const pair = theme.petalCols[Math.floor(Math.random() * theme.petalCols.length)];
        return {
          kind: 'petal',
          x: randomY ? Math.random() * vw : (Math.random() * (vw + 160) - 120),
          y: randomY ? Math.random() * vh : (-18 - Math.random() * 60),
          z, r: 4.5 + z * 4.8, c1: pair[0], c2: pair[1],
          vy: (18 + z * 24) * (theme.speed || 0.62),
          vx: (theme.wind || 0.4) * (20 + z * 24) + (Math.random() - 0.3) * 12,
          phase: Math.random() * Math.PI * 2,
          swayAmp: 18 + z * 28,
          swayFreq: 0.65 + Math.random() * 0.75,
          rot: Math.random() * Math.PI * 2,
          vrot: (Math.random() - 0.5) * 1.4,
          flip: Math.random() * Math.PI * 2,
          vflip: 1.1 + Math.random() * 1.8,
          alpha: 0.42 + z * 0.38,
        };
      }
      if (theme.mode === 'aegean') {
        const isPetal = Math.random() < ((theme.petals || 14) / Math.max(1, theme.count));
        if (isPetal) {
          const pair = theme.petalCols[Math.floor(Math.random() * theme.petalCols.length)];
          return {
            kind: 'petal',
            x: randomY ? Math.random() * vw : (-24 - Math.random() * 60),
            y: randomY ? Math.random() * vh : (Math.random() * vh * 0.72),
            z, r: 4.4 + z * 4.0, c1: pair[0], c2: pair[1],
            vy: 8 + z * 15,
            vx: 22 + z * 30,
            phase: Math.random() * Math.PI * 2,
            swayAmp: 14 + z * 20,
            swayFreq: 0.8 + Math.random() * 0.8,
            rot: Math.random() * Math.PI * 2,
            vrot: (Math.random() - 0.5) * 1.6,
            flip: Math.random() * Math.PI * 2,
            vflip: 1.4 + Math.random() * 1.6,
            alpha: 0.42 + z * 0.34,
          };
        }
        const col = theme.cols[Math.floor(Math.random() * theme.cols.length)];
        return {
          kind: 'mote',
          x: Math.random() * vw,
          y: randomY ? Math.random() * vh : (vh + 16 + Math.random() * 30),
          z, r: 3.4 + z * 6.8, col,
          vy: -(6 + z * 13),
          vx: 10 + z * 16,
          phase: Math.random() * Math.PI * 2,
          swayAmp: 12 + z * 18,
          swayFreq: 0.45 + Math.random() * 0.65,
          alpha: 0.20 + z * 0.38,
          twinkle: Math.random() * Math.PI * 2,
          twSpeed: 0.9 + Math.random() * 1.4,
        };
      }
      // Fireflies
      const col = theme.cols[Math.floor(Math.random() * theme.cols.length)];
      return {
        kind: 'firefly',
        x: Math.random() * vw,
        y: Math.random() * vh,
        z, r: 5.5 + z * 8.0, col,
        vx: (Math.random() - 0.5) * 18,
        vy: (Math.random() - 0.5) * 14,
        phase: Math.random() * Math.PI * 2,
        phaseY: Math.random() * Math.PI * 2,
        freqX: 0.35 + Math.random() * 0.55,
        freqY: 0.28 + Math.random() * 0.50,
        pulse: Math.random() * Math.PI * 2,
        pulseSpeed: 1.1 + Math.random() * 1.7,
        alpha: 0.34 + z * 0.46,
      };
    }

    function spawnEmber(theme, randomY) {
      const cols = theme.emberCols || ['#ffbe64', '#ffe29c'];
      const col = cols[Math.floor(Math.random() * cols.length)];
      const z = 0.4 + Math.random() * 0.6;
      return {
        x: Math.random() * vw,
        y: randomY ? (vh * (0.35 + Math.random() * 0.65)) : (vh + 12 + Math.random() * 30),
        z, r: 3.2 + z * 5.6, col,
        vy: -(12 + z * 22),
        vx: (Math.random() - 0.5) * 10,
        phase: Math.random() * Math.PI * 2,
        swayAmp: 12 + z * 18,
        swayFreq: 0.65 + Math.random() * 0.8,
        alpha: 0.22 + z * 0.36,
        twinkle: Math.random() * Math.PI * 2,
      };
    }

    function rebuildParticles() {
      ambParticles = [];
      emberParticles = [];
      const scale = Math.max(0.55, Math.min(1.15, (vw * vh) / (1280 * 800)));
      const nMain = Math.round((activeTheme.count || 60) * scale);
      for (let i = 0; i < nMain; i++) ambParticles.push(spawnAmbParticle(activeTheme, true));
      const nEmb = Math.round((activeTheme.embers || 0) * scale);
      for (let i = 0; i < nEmb; i++) emberParticles.push(spawnEmber(activeTheme, true));
    }

    function drawCrystal(ctx, x, y, r, rot, col, alpha) {
      ctx.save();
      ctx.translate(x, y);
      ctx.rotate(rot);
      ctx.globalAlpha = alpha;
      ctx.strokeStyle = col;
      ctx.lineWidth = Math.max(0.75, r * 0.13);
      ctx.lineCap = 'round';
      ctx.beginPath();
      for (let k = 0; k < 6; k++) {
        const a = (k * Math.PI) / 3;
        const ca = Math.cos(a), sa = Math.sin(a);
        ctx.moveTo(0, 0);
        ctx.lineTo(ca * r, sa * r);
        const bx = ca * r * 0.58, by = sa * r * 0.58;
        const a1 = a + 0.55, a2 = a - 0.55;
        ctx.moveTo(bx, by);
        ctx.lineTo(bx + Math.cos(a1) * r * 0.34, by + Math.sin(a1) * r * 0.34);
        ctx.moveTo(bx, by);
        ctx.lineTo(bx + Math.cos(a2) * r * 0.34, by + Math.sin(a2) * r * 0.34);
      }
      ctx.stroke();
      ctx.restore();
    }

    function drawPetal(ctx, x, y, r, rot, flip, c1, c2, alpha) {
      const sy = 0.32 + 0.68 * Math.abs(Math.cos(flip));
      ctx.save();
      ctx.translate(x, y);
      ctx.rotate(rot);
      ctx.scale(1, sy);
      ctx.globalAlpha = alpha;
      const gr = ctx.createLinearGradient(-r, -r, r, r);
      gr.addColorStop(0, c1);
      gr.addColorStop(1, c2);
      ctx.fillStyle = gr;
      ctx.beginPath();
      ctx.moveTo(0, r * 0.85);
      ctx.bezierCurveTo(-r * 0.95, r * 0.3, -r * 0.9, -r * 0.72, -r * 0.22, -r * 0.82);
      ctx.lineTo(0, -r * 0.52);
      ctx.lineTo(r * 0.22, -r * 0.82);
      ctx.bezierCurveTo(r * 0.9, -r * 0.72, r * 0.95, r * 0.3, 0, r * 0.85);
      ctx.fill();
      ctx.restore();
    }

    function stepAmbience(now) {
      ambRaf = 0;
      if (!enabled || !aCtx || document.hidden) return;
      const dt = Math.min(0.04, Math.max(0.004, lastAmbT ? (now - lastAmbT) / 1000 : 0.016));
      lastAmbT = now;
      const tSec = now * 0.001;
      aCtx.clearRect(0, 0, vw, vh);

      // Rising warm hearth embers / lantern motes
      for (let i = 0; i < emberParticles.length; i++) {
        const e = emberParticles[i];
        e.y += e.vy * dt;
        e.x += (e.vx + Math.sin(tSec * e.swayFreq + e.phase) * e.swayAmp * 0.45) * dt;
        const hFrac = Math.max(0, Math.min(1, e.y / vh));
        const fade = Math.sin(hFrac * Math.PI);
        const tw = 0.65 + 0.35 * Math.sin(tSec * 2.4 + e.twinkle);
        const al = e.alpha * fade * tw;
        if (al > 0.015) {
          aCtx.globalAlpha = al;
          const st = getGlowStamp(e.col);
          aCtx.drawImage(st, e.x - e.r, e.y - e.r, e.r * 2, e.r * 2);
        }
        if (e.y < vh * 0.16 || e.x < -30 || e.x > vw + 30) {
          emberParticles[i] = spawnEmber(activeTheme, false);
        }
      }

      // Main atmosphere layer (snow, sakura, aegean, or fireflies)
      for (let i = 0; i < ambParticles.length; i++) {
        const p = ambParticles[i];
        if (p.kind === 'firefly') {
          p.x += (p.vx + Math.sin(tSec * p.freqX + p.phase) * 14) * dt;
          p.y += (p.vy + Math.cos(tSec * p.freqY + p.phaseY) * 11) * dt;
          if (p.x < -24) p.x = vw + 24;
          else if (p.x > vw + 24) p.x = -24;
          if (p.y < -24) p.y = vh + 24;
          else if (p.y > vh + 24) p.y = -24;
          const pulse = 0.16 + 0.84 * Math.pow(0.5 + 0.5 * Math.sin(tSec * p.pulseSpeed + p.pulse), 1.6);
          aCtx.globalAlpha = p.alpha * pulse;
          const st = getGlowStamp(p.col);
          aCtx.drawImage(st, p.x - p.r, p.y - p.r, p.r * 2, p.r * 2);
          continue;
        }
        if (p.kind === 'mote') {
          p.y += p.vy * dt;
          p.x += (p.vx + Math.sin(tSec * p.swayFreq + p.phase) * p.swayAmp * 0.45) * dt;
          if (p.y < -20) { p.y = vh + 18; p.x = Math.random() * vw; }
          if (p.x > vw + 20) p.x = -18;
          else if (p.x < -20) p.x = vw + 18;
          const tw = 0.45 + 0.55 * Math.sin(tSec * p.twSpeed + p.twinkle);
          aCtx.globalAlpha = p.alpha * tw;
          const st = getGlowStamp(p.col);
          aCtx.drawImage(st, p.x - p.r, p.y - p.r, p.r * 2, p.r * 2);
          continue;
        }
        if (p.kind === 'petal') {
          p.y += p.vy * dt;
          p.x += (p.vx + Math.sin(tSec * p.swayFreq + p.phase) * p.swayAmp) * dt;
          p.rot += p.vrot * dt;
          p.flip += p.vflip * dt;
          drawPetal(aCtx, p.x, p.y, p.r, p.rot, p.flip, p.c1, p.c2, p.alpha);
          if (p.y > vh + 26 || p.x > vw + 44) {
            ambParticles[i] = spawnAmbParticle(activeTheme, false);
          }
          continue;
        }
        // Snow (soft bokeh flake or rotating 6-point frost crystal)
        p.y += p.vy * dt;
        p.x += (p.vx + Math.sin(tSec * p.swayFreq + p.phase) * p.swayAmp) * dt;
        if (p.x > vw + 26) p.x = -24;
        else if (p.x < -26) p.x = vw + 24;
        if (p.y > vh + 26) {
          ambParticles[i] = spawnAmbParticle(activeTheme, false);
          continue;
        }
        const tw = 0.78 + 0.22 * Math.sin(tSec * 1.9 + p.twinkle);
        if (p.kind === 'crystal') {
          p.rot += p.vrot * dt;
          const st = getGlowStamp(p.col);
          aCtx.globalAlpha = p.alpha * 0.42 * tw;
          aCtx.drawImage(st, p.x - p.r * 1.5, p.y - p.r * 1.5, p.r * 3, p.r * 3);
          drawCrystal(aCtx, p.x, p.y, p.r, p.rot, p.col, p.alpha * tw);
        } else {
          aCtx.globalAlpha = p.alpha * tw;
          const st = getGlowStamp(p.col);
          aCtx.drawImage(st, p.x - p.r, p.y - p.r, p.r * 2, p.r * 2);
        }
      }
      aCtx.globalAlpha = 1;
      ambRaf = requestAnimationFrame(stepAmbience);
    }

    function ensureBurstLoop() {
      if (burstRaf || !bCtx || !enabled || document.hidden) return;
      lastBurstT = performance.now();
      burstRaf = requestAnimationFrame(stepBursts);
    }

    function stepBursts(now) {
      burstRaf = 0;
      if (!bCtx) return;
      if (!enabled || document.hidden) {
        bursts.length = 0;
        rings.length = 0;
        bCtx.clearRect(0, 0, vw, vh);
        return;
      }
      const dt = Math.min(0.04, Math.max(0.004, lastBurstT ? (now - lastBurstT) / 1000 : 0.016));
      lastBurstT = now;
      bCtx.clearRect(0, 0, vw, vh);

      for (let i = rings.length - 1; i >= 0; i--) {
        const rg = rings[i];
        rg.age += dt;
        if (rg.age >= rg.life) { rings.splice(i, 1); continue; }
        const t = rg.age / rg.life;
        const ease = 1 - Math.pow(1 - t, 3);
        const rad = rg.r0 + (rg.r1 - rg.r0) * ease;
        bCtx.save();
        bCtx.globalAlpha = (1 - t) * rg.alpha;
        bCtx.strokeStyle = rg.color;
        bCtx.lineWidth = Math.max(0.8, rg.width * (1 - t * 0.65));
        bCtx.beginPath();
        bCtx.arc(rg.x, rg.y, rad, 0, Math.PI * 2);
        bCtx.stroke();
        bCtx.restore();
      }

      for (let i = bursts.length - 1; i >= 0; i--) {
        const p = bursts[i];
        p.age += dt;
        if (p.age >= p.life) { bursts.splice(i, 1); continue; }
        const t = p.age / p.life;
        const dragPow = Math.pow(p.drag, dt * 60);
        p.vx *= dragPow;
        p.vy = p.vy * dragPow + p.gravity * (dt * 60);
        p.x += p.vx * (dt * 60);
        p.y += p.vy * (dt * 60);
        p.rot += p.vrot * dt;
        const fade = t < 0.14 ? (t / 0.14) : Math.pow(1 - (t - 0.14) / 0.86, 1.45);
        const sz = p.size * (1 - t * 0.48);
        const al = p.alpha * fade;
        if (al <= 0.01 || sz <= 0.2) continue;

        if (p.shape === 'diamond') {
          bCtx.save();
          bCtx.translate(p.x, p.y);
          bCtx.rotate(p.rot);
          bCtx.globalAlpha = al;
          bCtx.fillStyle = p.color;
          bCtx.beginPath();
          bCtx.moveTo(0, -sz * 1.45);
          bCtx.quadraticCurveTo(sz * 0.18, -sz * 0.18, sz * 1.1, 0);
          bCtx.quadraticCurveTo(sz * 0.18, sz * 0.18, 0, sz * 1.45);
          bCtx.quadraticCurveTo(-sz * 0.18, sz * 0.18, -sz * 1.1, 0);
          bCtx.quadraticCurveTo(-sz * 0.18, -sz * 0.18, 0, -sz * 1.45);
          bCtx.fill();
          bCtx.restore();
        } else if (p.shape === 'petal') {
          drawPetal(bCtx, p.x, p.y, sz * 1.3, p.rot, p.age * 5.2, p.color, p.color2 || p.color, al);
        } else {
          bCtx.globalAlpha = al;
          const st = getGlowStamp(p.color);
          const rr = sz * (p.shape === 'dust' ? 2.6 : 2.1);
          bCtx.drawImage(st, p.x - rr, p.y - rr, rr * 2, rr * 2);
        }
      }
      bCtx.globalAlpha = 1;
      if (bursts.length > 0 || rings.length > 0) {
        burstRaf = requestAnimationFrame(stepBursts);
      }
    }

    function emitNow(x, y, opts = {}) {
      if (!enabled || !bCtx || !Number.isFinite(x) || !Number.isFinite(y)) return;
      const count = Math.max(0, Math.min(48, opts.count ?? 12));
      const cols = opts.colors && opts.colors.length ? opts.colors : ['#fae09c', '#f2c268', '#fff4d4'];
      const baseSpd = opts.speed ?? 1.85;
      const gravity = opts.gravity ?? 0.04;
      const drag = opts.drag ?? 0.93;
      const baseSz = opts.size ?? 3.1;
      const baseLife = (opts.life ?? 540) / 1000;
      const spread = opts.spread ?? Math.PI * 2;
      const baseAng = opts.angle ?? 0;
      const shape = opts.shape || 'mixed';
      const jitterR = opts.jitter ?? 4;

      if (opts.ring) {
        rings.push({
          x, y,
          r0: opts.ring.r0 ?? 6,
          r1: opts.ring.radius ?? 32,
          color: opts.ring.color || cols[0],
          width: opts.ring.width ?? 2.0,
          alpha: opts.ring.alpha ?? 0.65,
          age: 0,
          life: (opts.ring.life ?? 420) / 1000,
        });
      }

      for (let i = 0; i < count; i++) {
        const ang = (spread >= Math.PI * 2 - 0.01)
          ? ((i / Math.max(1, count)) * Math.PI * 2 + (Math.random() - 0.5) * 0.55)
          : (baseAng + (Math.random() - 0.5) * spread);
        const spd = baseSpd * (0.42 + Math.random() * 0.95);
        const sh = shape === 'mixed' ? (i % 3 === 0 ? 'diamond' : 'spark') : shape;
        bursts.push({
          x: x + (Math.random() - 0.5) * jitterR * 2,
          y: y + (Math.random() - 0.5) * jitterR * 2,
          vx: Math.cos(ang) * spd,
          vy: Math.sin(ang) * spd + (opts.vyBias ?? -0.35),
          gravity, drag,
          size: baseSz * (0.65 + Math.random() * 0.65),
          color: cols[i % cols.length],
          color2: cols[(i + 1) % cols.length],
          shape: sh,
          alpha: opts.alpha ?? 0.92,
          rot: Math.random() * Math.PI * 2,
          vrot: (Math.random() - 0.5) * 5.2,
          age: 0,
          life: baseLife * (0.72 + Math.random() * 0.52),
        });
      }
      if (bursts.length > 260) bursts.splice(0, bursts.length - 260);
      ensureBurstLoop();
    }

    function burst(x, y, opts = {}) {
      if (!enabled) return;
      if (opts.delay && opts.delay > 0) {
        setTimeout(() => emitNow(x, y, opts), opts.delay);
      } else {
        emitNow(x, y, opts);
      }
    }

    function burstEl(el, opts = {}) {
      if (!enabled || !el || !el.getBoundingClientRect) return;
      const fire = () => {
        const r = el.getBoundingClientRect();
        if (!r.width && !r.height) return;
        emitNow(r.left + r.width * 0.5, r.top + r.height * 0.5, opts);
      };
      if (opts.delay && opts.delay > 0) setTimeout(fire, opts.delay);
      else fire();
    }

    function celebrate(cardEl, isHumanWin) {
      if (!enabled) return;
      const r = cardEl ? cardEl.getBoundingClientRect() : { left: vw * 0.35, top: vh * 0.35, width: vw * 0.3, height: vh * 0.25 };
      const cx = r.left + r.width * 0.5, cy = r.top + r.height * 0.5;
      const cols = ['#fae09c', '#f2c268', '#fff5d8', '#7cebb0', '#e5b158'];
      const n = isHumanWin ? 28 : 14;
      emitNow(cx, cy, {
        count: n, colors: cols, speed: 3.1, gravity: 0.032, drag: 0.955,
        size: 4.0, life: 1350, shape: 'mixed', jitter: Math.min(80, r.width * 0.25),
        vyBias: -1.1, ring: { color: '#f4d382', r0: 28, radius: Math.max(r.width * 0.62, 130), width: 2.2, life: 680, alpha: 0.45 },
      });
      if (isHumanWin) {
        setTimeout(() => {
          emitNow(r.left + r.width * 0.18, r.top + r.height * 0.22, {
            count: 12, colors: cols, speed: 2.1, gravity: 0.028, drag: 0.96, size: 3.4, life: 1150, shape: 'diamond', vyBias: -0.9,
          });
          emitNow(r.left + r.width * 0.82, r.top + r.height * 0.22, {
            count: 12, colors: cols, speed: 2.1, gravity: 0.028, drag: 0.96, size: 3.4, life: 1150, shape: 'diamond', vyBias: -0.9,
          });
        }, 210);
      }
    }

    function syncButton() {
      if (!elBtnAmbience) return;
      elBtnAmbience.classList.toggle('active', enabled);
      if (elAmbIcon) elAmbIcon.textContent = activeTheme.icon;
      if (elAmbLabel) elAmbLabel.textContent = activeTheme.label;
      elBtnAmbience.title = `${activeTheme.title} — click to ${enabled ? 'pause' : 'enable'} (Shift+click to cycle theme)`;
      if (elAmbCanvas) elAmbCanvas.classList.toggle('off', !enabled);
    }

    function start() {
      if (!enabled || !aCtx || document.hidden || ambRaf) return;
      lastAmbT = performance.now();
      ambRaf = requestAnimationFrame(stepAmbience);
    }

    function stop() {
      if (ambRaf) { cancelAnimationFrame(ambRaf); ambRaf = 0; }
      if (burstRaf) { cancelAnimationFrame(burstRaf); burstRaf = 0; }
      bursts.length = 0;
      rings.length = 0;
      if (aCtx) aCtx.clearRect(0, 0, vw, vh);
      if (bCtx) bCtx.clearRect(0, 0, vw, vh);
    }

    function setEnabled(v) {
      enabled = !!v;
      syncButton();
      if (enabled) {
        if (!ambParticles.length) rebuildParticles();
        start();
      } else {
        stop();
      }
    }

    function setTheme(key) {
      if (!ATMO_PRESETS[key]) return;
      activeTheme = ATMO_PRESETS[key];
      rebuildParticles();
      syncButton();
      if (enabled) start();
    }

    function cycleTheme() {
      themeCycleIdx = (themeCycleIdx + 1) % themeCycleOrder.length;
      if (!enabled) enabled = true;
      setTheme(themeCycleOrder[themeCycleIdx]);
    }

    resize();
    rebuildParticles();
    syncButton();
    if (enabled) start();

    window.addEventListener('resize', () => { resize(); rebuildParticles(); }, { passive: true });
    document.addEventListener('visibilitychange', () => {
      if (document.hidden) {
        if (ambRaf) { cancelAnimationFrame(ambRaf); ambRaf = 0; }
        if (burstRaf) { cancelAnimationFrame(burstRaf); burstRaf = 0; }
      } else if (enabled) {
        start();
        if (bursts.length > 0 || rings.length > 0) ensureBurstLoop();
      }
    });

    return {
      burst, burstEl, celebrate,
      isOn: () => enabled,
      setEnabled, setTheme, cycleTheme,
      getTheme: () => activeTheme.id,
      getActiveCount: () => ambParticles.length + emberParticles.length,
    };
  })();
  window.BP_FX = BP_FX;

  // --- Empirical Calibration Math ---
  function interpLogX(x, knots) {
    const lx = Math.log10(Math.max(1, x));
    if (lx <= Math.log10(knots[0][0])) return knots[0][1];
    for (let i = 1; i < knots.length; i++) {
      const x0 = Math.log10(knots[i - 1][0]), x1 = Math.log10(knots[i][0]);
      if (lx <= x1) {
        const t = (lx - x0) / (x1 - x0);
        return knots[i - 1][1] + t * (knots[i][1] - knots[i - 1][1]);
      }
    }
    const last = knots[knots.length - 1], prev = knots[knots.length - 2];
    const slope = (last[1] - prev[1]) / (Math.log10(last[0]) - Math.log10(prev[0]));
    return last[1] + slope * (lx - Math.log10(last[0]));
  }
  function interpLin(x, knots) {
    if (x <= knots[0][0]) return knots[0][1];
    for (let i = 1; i < knots.length; i++) {
      if (x <= knots[i][0]) {
        const t = (x - knots[i - 1][0]) / (knots[i][0] - knots[i - 1][0]);
        return knots[i - 1][1] + t * (knots[i][1] - knots[i - 1][1]);
      }
    }
    return knots[knots.length - 1][1];
  }
  function goRankFromElo(elo) {
    if (elo < 2100) {
      const k = Math.max(1, Math.min(15, Math.round((2100 - elo) / 80) + 1));
      return `${k} kyu`;
    }
    const d = Math.max(1, Math.min(9, Math.floor((elo - 2100) / 80) + 1));
    return `${d} dan`;
  }
  function projectStrength(sims, solv, calObj = null) {
    const cal = calObj || getUiEngine().cal;
    const pureElo = interpLogX(sims, cal.pureEloKnots);
    const bonus = (cal.solverBonus && cal.solverBonus[String(solv)]) || 0;
    const elo = Math.round(pureElo + bonus);
    const yVal = interpLin(elo, cal.oppAnchors);
    let badgeText, shortText;
    if (cal.rankMode === 'go') {
      const rk = goRankFromElo(elo);
      badgeText = `≈ ${rk} (${elo} ${cal.oppName || 'CGOS'})`;
      shortText = `${elo}`;
    } else if (cal.rankMode === 'elo_only') {
      badgeText = `≈ ${elo.toLocaleString()} ${cal.oppName}`;
      shortText = `${elo}`;
    } else {
      badgeText = `≈ ${cal.oppName} ${cal.oppPrefix}${yVal.toFixed(1)}`;
      shortText = `${cal.oppPrefix}${yVal.toFixed(1)}`;
    }
    return { elo, yVal, badgeText, shortText };
  }

  function getMaxSims(eng = null) {
    const e = eng || getUiEngine();
    return e.cal.maxSliderSims || 32000;
  }
  function sliderToSims(v, eng = null) {
    const maxS = getMaxSims(eng);
    const t = v / 1000;
    const raw = Math.pow(maxS, t);
    if (raw < 10) return Math.max(1, Math.round(raw));
    if (raw < 100) return Math.round(raw / 2) * 2;
    if (raw < 1000) return Math.round(raw / 10) * 10;
    if (raw < 10000) return Math.round(raw / 100) * 100;
    return Math.round(raw / 500) * 500;
  }
  function simsToSlider(s, eng = null) {
    const maxS = getMaxSims(eng);
    return Math.round(1000 * Math.log(Math.max(1, Math.min(maxS, s))) / Math.log(maxS));
  }
  function fmtSims(s) { return s <= 1 ? '1 eval (0-ply)' : `${s.toLocaleString()} sims`; }
  function fmtEta(sims, eng = null) {
    const e = eng || getUiEngine();
    const sec = sims / Math.max(20, e.measuredSimsPerSec);
    if (sec < 0.05) return 'instant';
    if (sec < 1.0) return `~${Math.round(sec * 1000)} ms / move`;
    return `~${sec.toFixed(1)} s / move`;
  }

  function renderScalingChart() {
    const eng = getUiEngine();
    const diff = getUiDiffConfig(eng);
    const cal = eng.cal;
    const maxS = getMaxSims(eng);
    const Wv = 340, Hv = 106;
    const padL = 32, padR = 10, padT = 10, padB = 20;
    const pw = Wv - padL - padR, ph = Hv - padT - padB;
    const logMax = Math.log10(maxS);
    const yMin = cal.yMin, yMax = cal.yMax;
    const xOf = (s) => padL + (Math.log10(Math.max(1, s)) / logMax) * pw;
    const yOf = (y) => padT + (1 - (Math.max(yMin, Math.min(yMax, y)) - yMin) / (yMax - yMin)) * ph;

    let parts = [];
    for (const yt of cal.yTicks) {
      const yy = yOf(yt).toFixed(1);
      const lbl = (cal.rankMode === 'go' || cal.rankMode === 'elo_only') ? String(yt) : (cal.oppPrefix + yt);
      parts.push(`<line x1="${padL}" y1="${yy}" x2="${Wv - padR}" y2="${yy}" stroke="rgba(214,174,104,0.12)" stroke-width="1"/>`);
      parts.push(`<text x="${padL - 4}" y="${(+yy + 3).toFixed(1)}" text-anchor="end" fill="#8b7d6b" font-size="8" font-family="monospace">${lbl}</text>`);
    }
    const xTicks = [1, 10, 100, 1000, 10000].filter(v => v <= maxS);
    for (const xt of xTicks) {
      const xx = xOf(xt).toFixed(1);
      const lbl = xt >= 1000 ? (xt / 1000) + 'K' : String(xt);
      parts.push(`<line x1="${xx}" y1="${padT}" x2="${xx}" y2="${Hv - padB}" stroke="rgba(214,174,104,0.09)" stroke-width="1"/>`);
      parts.push(`<text x="${xx}" y="${Hv - 6}" text-anchor="middle" fill="#8b7d6b" font-size="8" font-family="monospace">${lbl}</text>`);
    }

    const pts = [];
    for (let i = 0; i <= 48; i++) {
      const s = Math.pow(maxS, i / 48);
      const p = projectStrength(s, diff.solverMode, cal);
      pts.push(`${xOf(s).toFixed(1)},${yOf(p.yVal).toFixed(1)}`);
    }
    const areaPts = `${xOf(1).toFixed(1)},${(Hv - padB).toFixed(1)} ${pts.join(' ')} ${xOf(maxS).toFixed(1)},${(Hv - padB).toFixed(1)}`;
    parts.push(`<defs><linearGradient id="cg" x1="0" y1="0" x2="0" y2="1"><stop offset="0%" stop-color="#dfb66b" stop-opacity="0.34"/><stop offset="100%" stop-color="#dfb66b" stop-opacity="0.02"/></linearGradient></defs>`);
    parts.push(`<polygon points="${areaPts}" fill="url(#cg)"/>`);
    parts.push(`<polyline points="${pts.join(' ')}" fill="none" stroke="#e5bd72" stroke-width="2" stroke-linecap="round"/>`);

    for (const pin of cal.benchmarkPins) {
      if (pin.sims > maxS) continue;
      const px = xOf(pin.sims), py = yOf(pin.y);
      parts.push(`<polygon points="${px.toFixed(1)},${(py - 3.6).toFixed(1)} ${(px + 3.6).toFixed(1)},${py.toFixed(1)} ${px.toFixed(1)},${(py + 3.6).toFixed(1)} ${(px - 3.6).toFixed(1)},${py.toFixed(1)}" fill="#46c884" stroke="#13100d" stroke-width="0.8"/>`);
    }

    const cur = projectStrength(diff.targetSims, diff.solverMode, cal);
    const cx = xOf(diff.targetSims), cy = yOf(cur.yVal);
    parts.push(`<line x1="${cx.toFixed(1)}" y1="${padT}" x2="${cx.toFixed(1)}" y2="${Hv - padB}" stroke="rgba(242,207,136,0.55)" stroke-dasharray="3 2" stroke-width="1"/>`);
    parts.push(`<circle cx="${cx.toFixed(1)}" cy="${cy.toFixed(1)}" r="5" fill="#f2cf88" stroke="#1a120a" stroke-width="1.6"/>`);
    elScalingSvg.innerHTML = parts.join('');
  }

  function buildPresets() {
    const eng = getUiEngine();
    const cal = eng.cal;
    elPresetGrid.innerHTML = '';
    for (const pr of cal.presets) {
      const st = projectStrength(pr.sims, pr.solver, cal);
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'preset-btn';
      btn.dataset.pid = pr.id;
      btn.title = `${pr.desc} (${fmtSims(pr.sims)})`;
      btn.innerHTML = `<div class="preset-name">${pr.name}</div><div class="preset-lv">${st.shortText}</div>`;
      btn.addEventListener('click', () => {
        const curEng = getUiEngine();
        const diff = getUiDiffConfig(curEng);
        diff.targetSims = pr.sims;
        diff.solverMode = pr.solver;
        syncDifficultyUI();
      });
      elPresetGrid.appendChild(btn);
    }
  }

  function syncAiSideSummaryUI() {
    const inAi = isOfflineAiVsAi();
    if (elDiffSideBar) {
      elDiffSideBar.style.display = inAi ? 'grid' : 'none';
    }
    if (elDiffEngineBar) {
      elDiffEngineBar.style.display = (HAS_MULTI_ENGINES && !inAi) ? 'grid' : 'none';
    }
    if (inAi) {
      for (const s of [1, 2]) {
        const engS = getEngineById(dualBotIds[s]);
        const diffS = getSeatDiff(s, engS);
        const projS = projectStrength(diffS.targetSims, diffS.solverMode, engS.cal);
        const sideLbl = s === 1 ? CFG.p1Label : CFG.p2Label;
        const eloStr = `~${projS.elo.toLocaleString()}`;
        const btn = s === 1 ? elBtnDiffSide1 : elBtnDiffSide2;
        if (btn) {
          const isAct = (uiAiSide === s);
          btn.classList.toggle('active', isAct);
          btn.setAttribute('aria-pressed', isAct ? 'true' : 'false');
          const lblEl = btn.querySelector('.diff-side-lbl');
          const eloEl = btn.querySelector('.diff-side-elo');
          if (lblEl) lblEl.textContent = sideLbl;
          if (eloEl) eloEl.textContent = eloStr;
          btn.title = `Configure ${sideLbl} (${engS.label} · ${eloStr} Elo · ${fmtSims(diffS.targetSims)})`;
        }
        const roleEl = s === 1 ? elRoleP1 : elRoleP2;
        const badgeEl = s === 1 ? elBadgeP1 : elBadgeP2;
        if (roleEl) roleEl.textContent = `${sideLbl} · ${eloStr} Elo`;
        if (badgeEl) badgeEl.title = `${engS.label} (${sideLbl}) · ${eloStr} Elo · ${fmtSims(diffS.targetSims)}`;
      }
    } else {
      if (elRoleP1) elRoleP1.textContent = CFG.p1Role;
      if (elRoleP2) elRoleP2.textContent = CFG.p2Role;
      if (elBadgeP1) elBadgeP1.removeAttribute('title');
      if (elBadgeP2) elBadgeP2.removeAttribute('title');
    }
  }

  function syncDifficultyUI() {
    const eng = getUiEngine();
    const diff = getUiDiffConfig(eng);
    const cal = eng.cal;
    const proj = projectStrength(diff.targetSims, diff.solverMode, cal);
    if (isOfflineAiVsAi()) {
      const sideLabel = uiAiSide === 1 ? CFG.p1Label : CFG.p2Label;
      $('diffTitle').textContent = HAS_MULTI_ENGINES
        ? `${sideLabel} · ${eng.label}`
        : `${sideLabel} Bot Difficulty`;
    } else {
      $('diffTitle').textContent = `${eng.label} Difficulty`;
    }
    elSimsSlider.value = String(simsToSlider(diff.targetSims, eng));
    elSimsReadout.textContent = fmtSims(diff.targetSims);
    elProjEg.textContent = proj.badgeText;
    elProjElo.textContent = `~${proj.elo.toLocaleString()} Elo`;
    elProjEta.textContent = fmtEta(diff.targetSims, eng);

    let matched = null;
    for (const pr of cal.presets) {
      if (pr.sims === diff.targetSims && pr.solver === diff.solverMode) matched = pr;
    }
    elPresetTag.textContent = matched ? matched.name : 'Custom';
    elProjDesc.textContent = matched ? matched.desc : `Empirical projection · ${cal.scaleName}`;
    elPresetGrid.querySelectorAll('.preset-btn').forEach(b => b.classList.toggle('active', !!matched && b.dataset.pid === matched.id));
    elSolverPills.querySelectorAll('.solver-pill').forEach(b => b.classList.toggle('active', Number(b.dataset.solver) === diff.solverMode));
    if (elDiffEngineBar) {
      elDiffEngineBar.querySelectorAll('.seg-btn').forEach(b => b.classList.toggle('active', b.dataset.eid === eng.id));
    }
    syncAiSideSummaryUI();
    renderScalingChart();
    if (onlineState.active && onlineCtrl && typeof onlineCtrl.onDifficultyChanged === 'function') {
      onlineCtrl.onDifficultyChanged();
    }
  }

  function selectUiEngine(engId) {
    const eng = getEngineById(engId);
    if (uiEngineId !== eng.id) {
      uiEngineId = eng.id;
      applyEngineHeaderUI(eng);
      buildPresets();
    }
    syncDifficultyUI();
    syncHwBadge(eng);
    if (elParityOut) {
      elParityOut.className = 'parity-out';
      elParityOut.textContent = '';
    }
  }

  function selectUiAiSide(side) {
    uiAiSide = (side === 2) ? 2 : 1;
    const eng = getEngineById(dualBotIds[uiAiSide]);
    selectUiEngine(eng.id);
    ensureEngineReady(eng).then(() => {
      if (uiEngineId === eng.id) {
        syncHwBadge(eng);
        if (!searchActive && shouldAutoRefreshEval()) refreshMindRoot();
      }
    }).catch(() => {});
  }

  function syncBotPickerUI() {
    syncAiSideSummaryUI();
    if (!HAS_MULTI_ENGINES) return;
    const showOffline = !onlineState.active;
    if (elBotPickerSingle) elBotPickerSingle.style.display = (showOffline && gameMode !== 'aivsai') ? 'flex' : 'none';
    if (elBotPickerDual) elBotPickerDual.style.display = (showOffline && gameMode === 'aivsai') ? 'grid' : 'none';
    if (elBotSingleGroup) {
      elBotSingleGroup.querySelectorAll('.seg-btn').forEach(b => b.classList.toggle('active', b.dataset.eid === singleBotId));
    }
    if (elSelBotP1) elSelBotP1.value = dualBotIds[1];
    if (elSelBotP2) elSelBotP2.value = dualBotIds[2];
  }

  for (const [sideNum, btn] of [[1, elBtnDiffSide1], [2, elBtnDiffSide2]]) {
    if (!btn) continue;
    btn.addEventListener('click', () => {
      if (!isOfflineAiVsAi() || uiAiSide === sideNum) return;
      playSound('ui_click');
      selectUiAiSide(sideNum);
    });
  }

  if (HAS_MULTI_ENGINES) {
    if (elBotSingleGroup) {
      elBotSingleGroup.innerHTML = '';
      for (const eng of ENGINES) {
        const b = document.createElement('button');
        b.type = 'button';
        b.className = 'seg-btn';
        b.dataset.eid = eng.id;
        b.textContent = eng.label;
        b.addEventListener('click', () => {
          if (onlineState.active || singleBotId === eng.id) return;
          singleBotId = eng.id;
          selectUiEngine(eng.id);
          syncSeatsFromOfflineMode(gameMode);
          syncBotPickerUI();
          playSound('ui_click');
          cancelSearch();
          ensureEngineReady(eng).then(() => { if (uiEngineId === eng.id) syncHwBadge(eng); }).catch(() => {});
          renderAll();
          if (replayPly === null && !isMatchOver(BOARD.getState())) advanceTurn();
        });
        elBotSingleGroup.appendChild(b);
      }
    }
    for (const [sideNum, sel] of [[1, elSelBotP1], [2, elSelBotP2]]) {
      if (!sel) continue;
      sel.innerHTML = '';
      for (const eng of ENGINES) {
        const o = document.createElement('option');
        o.value = eng.id;
        o.textContent = eng.label;
        sel.appendChild(o);
      }
      sel.addEventListener('change', () => {
        if (onlineState.active) return;
        const chosen = getEngineById(sel.value);
        dualBotIds[sideNum] = chosen.id;
        uiAiSide = sideNum;
        selectUiEngine(chosen.id);
        syncSeatsFromOfflineMode('aivsai');
        syncBotPickerUI();
        playSound('ui_click');
        ensureEngineReady(chosen).then(() => { if (uiEngineId === chosen.id) syncHwBadge(chosen); }).catch(() => {});
        const stNow = BOARD.getState();
        if (gameMode === 'aivsai' && stNow.turn === sideNum) {
          cancelSearch();
        }
        renderAll();
        if (gameMode === 'aivsai' && replayPly === null && !isMatchOver(stNow) && !searchActive) {
          advanceTurn();
        }
      });
    }
    if (elDiffEngineBar) {
      elDiffEngineBar.innerHTML = '';
      for (const eng of ENGINES) {
        const b = document.createElement('button');
        b.type = 'button';
        b.className = 'seg-btn';
        b.dataset.eid = eng.id;
        b.textContent = eng.label;
        b.addEventListener('click', () => {
          selectUiEngine(eng.id);
          playSound('ui_click');
          ensureEngineReady(eng).then(() => {
            if (uiEngineId === eng.id) {
              syncHwBadge(eng);
              if (!searchActive && shouldAutoRefreshEval()) refreshMindRoot();
            }
          }).catch(() => {});
        });
        elDiffEngineBar.appendChild(b);
      }
    }
  }

  // --- Turn Ownership & Perspective Helpers ---
  function getViewPly() {
    return replayPly === null ? moveHistory.length : replayPly;
  }
  function isSideAi(side) {
    return !!(seats[side] && seats[side].isAi);
  }
  function isLocalBuiltinAi(side) {
    return !!(seats[side] && seats[side].isLocal && seats[side].kind === 'builtin_ai');
  }
  function isLocalHumanSeat(side) {
    return !!(seats[side] && seats[side].isLocal && seats[side].kind === 'human');
  }
  function getLocalPerspectiveSeat() {
    if (onlineState.active) {
      return (onlineState.role === 'player' && onlineState.mySeat === 2) ? 2 : 1;
    }
    return (gameMode === 'p2') ? 2 : 1;
  }
  function isBoardFlipped() {
    const defaultFlip = (getLocalPerspectiveSeat() === 2);
    return Boolean(defaultFlip !== manualFlip);
  }
  function isHumanTurn() {
    const st = BOARD.getState();
    if (isMatchOver(st) || st.autoPass || searchActive || replayPlaying) return false;
    if (onlineState.active && onlineState.canAct === false) return false;
    return isLocalHumanSeat(st.turn);
  }

  function renderEvalBarDisplay() {
    if (isFairPlayLocked()) {
      elEvalBarP1.style.width = '50%';
      elEvalLabel.textContent = '⚖ Fair Play';
      if (elEvalSource) {
        elEvalSource.textContent = '';
        elEvalSource.style.display = 'none';
      }
      if (elEvalCenter) {
        elEvalCenter.title = 'Fair Play mode active — neural evaluation unlocks at game over';
      }
      return;
    }
    const pct = Math.round((lastEvalP1 + 1) * 50);
    const barPct = lastEvalOutcome
      ? (lastEvalOutcome.winner === 1 ? 100 : (lastEvalOutcome.winner === 2 ? 0 : 50))
      : Math.max(4, Math.min(96, pct));
    elEvalBarP1.style.width = `${barPct}%`;
    let who;
    if (lastEvalOutcome) {
      who = lastEvalOutcome.winner === 1
        ? `${CFG.p1Label} Wins`
        : (lastEvalOutcome.winner === 2 ? `${CFG.p2Label} Wins` : 'Draw');
    } else {
      who = Math.abs(lastEvalP1) < 0.04 ? 'Even' : (lastEvalP1 > 0 ? `${CFG.p1Label} +` : `${CFG.p2Label} +`);
    }
    elEvalLabel.textContent = `${pct}% · ${who}`;
    if (elEvalSource) {
      if (lastEvalSource) {
        elEvalSource.textContent = lastEvalSource;
        elEvalSource.style.display = 'block';
      } else {
        elEvalSource.textContent = '';
        elEvalSource.style.display = 'none';
      }
    }
    if (elEvalCenter) {
      elEvalCenter.title = lastEvalTitle || 'Neural engine winning probability & positional evaluation';
    }
  }

  function updateEvalBar(qP1, meta = null) {
    lastEvalP1 = Math.max(-1, Math.min(1, qP1));
    if (meta && typeof meta === 'object') {
      if (meta.source !== undefined) lastEvalSource = meta.source || '';
      if (meta.title !== undefined) lastEvalTitle = meta.title || '';
      lastEvalOutcome = meta.outcome || null;
    } else if (meta === null) {
      lastEvalSource = '';
      lastEvalTitle = '';
      lastEvalOutcome = null;
    }
    renderEvalBarDisplay();
  }

  function snapEvalForTerminalState(st) {
    if (!st || !st.terminal) return false;
    const w = (st.winner === 1 || st.winner === 2) ? st.winner : 0;
    const qP1 = w === 1 ? 1.0 : (w === 2 ? -1.0 : 0.0);
    const resDesc = w === 1 ? `${CFG.p1Label} won` : (w === 2 ? `${CFG.p2Label} won` : 'Draw');
    updateEvalBar(qP1, {
      source: 'Final',
      title: `Final board result — ${resDesc}`,
      outcome: { winner: w },
    });
    return true;
  }

  function renderTranscript() {
    const total = moveHistory.length;
    const curPly = getViewPly();
    const liveLocked = isOnlineLive();
    elPlyCount.textContent = (replayPly !== null && curPly < total) ? `Ply ${curPly} / ${total}` : `Ply ${total}`;
    if (total === 0) {
      elMovesList.innerHTML = `<div style="color:var(--cream-faint);font-style:italic;">Opening position — ${CFG.p1Label} to move.</div>`;
      return;
    }
    const mkBtn = (m, plyNum, cls) => {
      if (!m) return '<span></span>';
      const isAct = (curPly === plyNum);
      const isFut = (plyNum > curPly);
      const lockCls = liveLocked ? ' mv-live-locked' : '';
      const c = `${cls} mv-btn${isAct ? ' active-ply' : ''}${isFut ? ' future-ply' : ''}${lockCls}`;
      const curAttr = isAct ? ' aria-current="step"' : '';
      const disAttr = liveLocked ? ' disabled tabindex="-1"' : '';
      return `<button type="button" class="${c}" data-ply="${plyNum}"${curAttr}${disAttr}>${m.notation}</button>`;
    };
    let html = '';
    for (let i = 0; i < total; i += 2) {
      const m1 = moveHistory[i], m2 = moveHistory[i + 1];
      html += `<div class="mv-row"><span class="mv-num">${(i >> 1) + 1}.</span>${mkBtn(m1, i + 1, 'mv-b')}${mkBtn(m2, i + 2, 'mv-w')}</div>`;
    }
    elMovesList.innerHTML = html;
    const activeBtn = elMovesList.querySelector('.mv-btn.active-ply');
    if (activeBtn) activeBtn.scrollIntoView({ block: 'nearest' });
    else elMovesList.scrollTop = curPly === 0 ? 0 : elMovesList.scrollHeight;
  }

  function syncReplayUI(st) {
    if (!elReplayBar) return;
    const total = moveHistory.length;
    const cur = getViewPly();
    const inReplay = replayPly !== null;
    const liveLocked = isOnlineLive();

    elReplayBar.classList.toggle('live-locked', liveLocked);
    elReplayBar.classList.toggle('replaying', !liveLocked && (inReplay || replayPlaying));
    setElVisible(elReplayLiveHint, liveLocked, 'inline-flex');

    elBtnRpStart.disabled = liveLocked || (total === 0 || cur === 0);
    elBtnRpPrev.disabled = liveLocked || (total === 0 || cur === 0);
    elBtnRpPlay.disabled = liveLocked || (total === 0);
    elBtnRpPlay.classList.toggle('playing', !liveLocked && replayPlaying);
    elBtnRpPlay.textContent = (!liveLocked && replayPlaying) ? '❚❚' : '▶\uFE0E';
    elBtnRpPlay.setAttribute('aria-label', (!liveLocked && replayPlaying) ? 'Pause replay' : 'Play replay');
    elBtnRpNext.disabled = liveLocked || (total === 0 || cur >= total);
    elBtnRpEnd.disabled = liveLocked || (total === 0 || (!inReplay && cur >= total) || (cur >= total && !replayPlaying));
    elBtnRpSpeed.disabled = liveLocked;
    elBtnRpSpeed.textContent = REPLAY_SPEEDS[replaySpeedIdx].label;
    elReplaySlider.max = String(total);
    elReplaySlider.value = String(cur);
    elReplaySlider.disabled = liveLocked || (total === 0);
    elReplayPlyLabel.textContent = `${cur}/${total}`;
    if (elBtnRpImport) elBtnRpImport.disabled = liveLocked;
    if (elBtnImportMoves) elBtnImportMoves.disabled = liveLocked;

    if (liveLocked) {
      elBtnResumeHere.style.display = 'none';
    } else if (onlineState.active && onlineState.matchEnded) {
      const showAnalyze = !replayPlaying && !st.terminal;
      elBtnResumeHere.textContent = 'Analyze Locally';
      elBtnResumeHere.title = 'Leave the online room and continue local analysis from this position';
      elBtnResumeHere.style.display = showAnalyze ? 'inline-flex' : 'none';
    } else {
      const showResume = !replayPlaying && !st.terminal && inReplay && (cur < total || isSideAi(st.turn) || st.autoPass);
      elBtnResumeHere.textContent = 'Play Here';
      elBtnResumeHere.title = 'Branch and resume playing from this turn';
      elBtnResumeHere.style.display = showResume ? 'inline-flex' : 'none';
    }
  }

  function setStatus(msg, thinking = false) {
    elStatusMsg.textContent = msg;
    elStatusDot.classList.toggle('thinking', thinking);
  }

  function syncGameOverRematchUI() {
    if (!elBtnRematch) return;
    if (!onlineState.active) {
      setElVisible(elGoRematchStatus, false);
      setElVisible(elGoPrimaryActions, true, 'flex');
      setElVisible(elGoRematchCombo, true, 'inline-flex');
      if (elGoRematchCombo) elGoRematchCombo.classList.remove('is-split');
      elBtnRematch.className = 'btn primary';
      elBtnRematch.disabled = false;
      elBtnRematch.style.display = '';
      elBtnRematch.textContent = 'Play Again';
      elBtnRematch.removeAttribute('title');
      setElVisible(elBtnRematchSwap, false);
      setElVisible(elBtnRematchAlt, false);
      setElVisible(elBtnRematchDecline, false);
      return;
    }

    if (onlineState.role === 'spectator') {
      setElVisible(elGoRematchStatus, false);
      setElVisible(elGoPrimaryActions, false);
      setElVisible(elGoRematchCombo, false);
      setElVisible(elBtnRematchSwap, false);
      setElVisible(elBtnRematchAlt, false);
      setElVisible(elBtnRematchDecline, false);
      return;
    }

    const oppSeat = onlineState.mySeat === 1 ? 2 : 1;
    const rm = onlineState.rematch || {
      state: 'idle',
      swapSides: false,
      superseded: false,
      opponentName: seats[oppSeat]?.label || 'Opponent',
    };
    const opp = rm.opponentName || seats[oppSeat]?.label || 'Opponent';
    const sideTxt = rm.swapSides ? 'Swap Sides' : 'Same Sides';

    setElVisible(elGoPrimaryActions, true, 'flex');
    setElVisible(elGoRematchCombo, true, 'inline-flex');
    elBtnRematch.disabled = false;

    if (rm.state === 'opponent_left') {
      if (elGoRematchStatus) {
        elGoRematchStatus.className = 'gameover-rematch-status declined';
        elGoRematchStatus.textContent = rm.message || `${opp} left the room — rematch unavailable.`;
        setElVisible(elGoRematchStatus, true, 'flex');
      }
      if (elGoRematchCombo) elGoRematchCombo.classList.remove('is-split');
      elBtnRematch.className = 'btn';
      elBtnRematch.style.display = '';
      elBtnRematch.textContent = 'Leave Room';
      elBtnRematch.title = 'Leave this room and return to offline play';
      setElVisible(elBtnRematchSwap, false);
      setElVisible(elBtnRematchAlt, false);
      setElVisible(elBtnRematchDecline, false);
    } else if (rm.state === 'opponent_disconnected') {
      if (elGoRematchStatus) {
        elGoRematchStatus.className = 'gameover-rematch-status pending';
        elGoRematchStatus.textContent = rm.message || `${opp} disconnected — waiting for reconnect…`;
        setElVisible(elGoRematchStatus, true, 'flex');
      }
      if (elGoRematchCombo) elGoRematchCombo.classList.remove('is-split');
      elBtnRematch.className = 'btn';
      elBtnRematch.disabled = true;
      elBtnRematch.style.display = '';
      elBtnRematch.textContent = 'Waiting for Reconnect…';
      elBtnRematch.title = 'Rematch is unavailable while opponent is disconnected';
      setElVisible(elBtnRematchSwap, false);
      setElVisible(elBtnRematchAlt, false);
      setElVisible(elBtnRematchDecline, false);
    } else if (rm.state === 'outgoing') {
      if (elGoRematchStatus) {
        elGoRematchStatus.className = 'gameover-rematch-status pending';
        elGoRematchStatus.textContent = `Rematch requested (${sideTxt}) — waiting for ${opp}…`;
        setElVisible(elGoRematchStatus, true, 'flex');
      }
      if (elGoRematchCombo) elGoRematchCombo.classList.remove('is-split');
      elBtnRematch.className = 'btn';
      elBtnRematch.style.display = '';
      elBtnRematch.textContent = 'Cancel Request';
      elBtnRematch.title = `Withdraw your rematch request (${sideTxt})`;
      setElVisible(elBtnRematchSwap, false);
      if (elBtnRematchAlt) {
        elBtnRematchAlt.textContent = rm.swapSides ? 'Switch to Same' : '⇄ Switch to Swap';
        elBtnRematchAlt.title = rm.swapSides
          ? 'Update your pending rematch offer to keep the same sides'
          : 'Update your pending rematch offer to swap sides';
        setElVisible(elBtnRematchAlt, true, 'inline-flex');
      }
      setElVisible(elBtnRematchDecline, false);
    } else if (rm.state === 'incoming') {
      if (elGoRematchStatus) {
        elGoRematchStatus.className = 'gameover-rematch-status incoming';
        elGoRematchStatus.textContent = rm.superseded
          ? `Different sides requested — ${opp}'s Rematch (${sideTxt}) is active.`
          : `${opp} offered a Rematch (${sideTxt}).`;
        setElVisible(elGoRematchStatus, true, 'flex');
      }
      if (elGoRematchCombo) elGoRematchCombo.classList.remove('is-split');
      elBtnRematch.className = 'btn primary';
      elBtnRematch.style.display = '';
      elBtnRematch.textContent = `Accept (${sideTxt})`;
      elBtnRematch.title = `Accept ${opp}'s rematch offer (${sideTxt})`;
      setElVisible(elBtnRematchSwap, false);
      if (elBtnRematchAlt) {
        elBtnRematchAlt.textContent = rm.swapSides ? 'Same Instead' : '⇄ Swap Instead';
        elBtnRematchAlt.title = rm.swapSides
          ? 'Counter-offer rematch with the same sides'
          : 'Counter-offer rematch with swapped sides';
        setElVisible(elBtnRematchAlt, true, 'inline-flex');
      }
      if (elBtnRematchDecline) {
        elBtnRematchDecline.textContent = 'Decline';
        elBtnRematchDecline.title = `Decline ${opp}'s rematch offer`;
        setElVisible(elBtnRematchDecline, true, 'inline-flex');
      }
    } else {
      if (elGoRematchStatus) {
        if (rm.state === 'declined' || rm.state === 'cancelled') {
          elGoRematchStatus.className = 'gameover-rematch-status declined';
          elGoRematchStatus.textContent = rm.message || (
            rm.state === 'declined' ? `${opp} declined the rematch offer.` : `${opp} cancelled the rematch request.`
          );
          setElVisible(elGoRematchStatus, true, 'flex');
        } else {
          setElVisible(elGoRematchStatus, false);
        }
      }
      if (elGoRematchCombo) elGoRematchCombo.classList.add('is-split');
      elBtnRematch.className = 'btn primary';
      elBtnRematch.style.display = '';
      elBtnRematch.textContent = 'Rematch';
      elBtnRematch.title = 'Offer rematch with the same sides';
      if (elBtnRematchSwap) {
        elBtnRematchSwap.className = 'btn primary rematch-swap-btn';
        elBtnRematchSwap.textContent = '⇄ Swap';
        elBtnRematchSwap.title = 'Offer rematch and swap sides';
        setElVisible(elBtnRematchSwap, true, 'inline-flex');
      }
      setElVisible(elBtnRematchAlt, false);
      setElVisible(elBtnRematchDecline, false);
    }
  }

  function renderAll() {
    const st = BOARD.getState();
    const matchOver = isMatchOver(st);
    const fairLocked = isFairPlayLocked();
    const effShowMind = getEffectiveShowMind();

    elNameP1.textContent = seats[1].label;
    elNameP1.title = seats[1].label;
    elNameP2.textContent = seats[2].label;
    elNameP2.title = seats[2].label;
    elScoreP1.textContent = String(st.p1Score);
    elScoreP2.textContent = String(st.p2Score);
    elMetaTag.textContent = st.metaTag;
    elBadgeP1.classList.toggle('active-turn', !matchOver && st.turn === 1);
    elBadgeP2.classList.toggle('active-turn', !matchOver && st.turn === 2);

    if (onlineState.active) {
      if (onlineState.hasExplicitSeats) {
        if (elSeatBadgeP1) {
          elSeatBadgeP1.textContent = seats[1].badge || '';
          elSeatBadgeP1.title = seats[1].badge || '';
          setElVisible(elSeatBadgeP1, !!seats[1].badge, 'inline-block');
        }
        if (elSeatBadgeP2) {
          elSeatBadgeP2.textContent = seats[2].badge || '';
          elSeatBadgeP2.title = seats[2].badge || '';
          setElVisible(elSeatBadgeP2, !!seats[2].badge, 'inline-block');
        }
      }
      if (onlineState.hasExplicitSpectatorCount && elSpectatorPill) {
        elSpectatorPill.textContent = `👁 ${onlineState.spectatorCount}`;
        setElVisible(elSpectatorPill, onlineState.allowSpectators !== false || onlineState.spectatorCount > 0, 'inline-flex');
      }
      if (elBtnOnline) elBtnOnline.classList.add('live');
      if (elSidebar) elSidebar.classList.add('online-active');
    } else {
      setElVisible(elSeatBadgeP1, false);
      setElVisible(elSeatBadgeP2, false);
      setElVisible(elSpectatorPill, false);
      if (elBtnOnline) elBtnOnline.classList.remove('live');
      if (elSidebar) elSidebar.classList.remove('online-active');
    }
    const hideBuiltinEngine = shouldHideBuiltinEngineUI();
    const hideDifficultyCard = shouldHideDifficultyCardUI();
    if (elAppShell) {
      elAppShell.classList.toggle('online-hide-builtin-engine', hideBuiltinEngine);
      elAppShell.classList.toggle('online-hide-difficulty', hideDifficultyCard);
    }
    if (hideBuiltinEngine && elTabEngine && elTabEngine.classList.contains('active')) {
      const chatTabVisible = Boolean(elTabBtnChat && elTabBtnChat.style.display !== 'none');
      activateSidebarTab(chatTabVisible ? 'chat' : 'moves');
    }
    syncGameOverRematchUI();

    if (elBtnFlip && BOARD.supportsFlip === true) {
      setElVisible(elBtnFlip, true, 'inline-flex');
      elBtnFlip.classList.toggle('active', manualFlip);
    }

    // Fair Play UI masking (Eval Bar, Engine tab, Spinor Mind, Hint, Parity)
    if (elEvalCenter) elEvalCenter.classList.toggle('fair-locked', fairLocked);
    if (elTabEngine) elTabEngine.classList.toggle('fair-locked', fairLocked);
    setElVisible(elEngineFairPlayMask, fairLocked, 'block');
    renderEvalBarDisplay();
    elBtnMind.disabled = fairLocked;
    elBtnMind.classList.toggle('active', effShowMind);

    const humanCanAct = !matchOver && !st.autoPass && !searchActive && !replayPlaying &&
      (!onlineState.active || onlineState.canAct !== false) && isLocalHumanSeat(st.turn);

    const liveOnline = isOnlineLive();
    if (elModeGroup) {
      elModeGroup.classList.toggle('online-locked', liveOnline);
      elModeGroup.querySelectorAll('.seg-btn').forEach(b => {
        b.disabled = liveOnline;
        if (liveOnline) {
          b.title = 'Unavailable during a live online match — use Leave to return to offline play';
        } else {
          b.removeAttribute('title');
        }
      });
    }
    if (elBtnNew) {
      elBtnNew.disabled = liveOnline;
      if (liveOnline) {
        elBtnNew.title = 'Unavailable during a live online match — use Leave to return to offline play';
      } else {
        elBtnNew.removeAttribute('title');
      }
    }

    if (onlineState.active) {
      elBtnUndo.disabled = true;
      const canAnalyzeOnline = !fairLocked && !st.terminal && !st.autoPass && !searchActive && !replayPlaying;
      elBtnHint.disabled = !canAnalyzeOnline;
    } else {
      const humanSide = gameMode === 'p1' ? 1 : (gameMode === 'p2' ? 2 : 0);
      const canUndo = moveHistory.length > 0 && (
        gameMode === 'aivsai' || moveHistory.some(h => h.side === humanSide && h.moveId !== -1)
      );
      elBtnUndo.disabled = (!canUndo || searchActive || replayPlaying || replayPly !== null);
      elBtnHint.disabled = (!humanCanAct);
    }
    if (elBtnParity) elBtnParity.disabled = !!(searchActive || fairLocked);

    // Contextual game action button (Go Pass / Hex Swap), gated against Fair Play % leaks
    if (st.specialBtn && humanCanAct) {
      elBtnSpecial.style.display = 'inline-flex';
      const mdSpec = (effShowMind && mindMap) ? mindMap.get(st.specialBtn.moveId) : null;
      const pctStr = (!fairLocked && mdSpec && mdSpec.share >= 0.01) ? ` (${Math.round(mdSpec.share * 100)}%)` : '';
      elBtnSpecial.textContent = st.specialBtn.label + pctStr;
      elBtnSpecial.classList.toggle('hint-btn', !fairLocked && hintMoveId === st.specialBtn.moveId);
      elBtnSpecial.dataset.moveId = String(st.specialBtn.moveId);
    } else {
      elBtnSpecial.style.display = 'none';
      elBtnSpecial.classList.remove('hint-btn');
      delete elBtnSpecial.dataset.moveId;
    }

    const showOfflineAiCtrl = (!onlineState.active && gameMode === 'aivsai' && !matchOver && replayPly === null);
    if (elBtnPlayAi) {
      elBtnPlayAi.style.display = (showOfflineAiCtrl && aiAwaitingStart) ? 'inline-flex' : 'none';
    }
    elBtnPauseAi.style.display = (showOfflineAiCtrl && !aiAwaitingStart) ? 'inline-flex' : 'none';
    elBtnPauseAi.textContent = aiPaused ? 'Resume' : 'Pause';

    BOARD.render(st, {
      showMind: effShowMind,
      mindMap: fairLocked ? new Map() : mindMap,
      humanCanAct,
      gameMode,
      boardFlipped: isBoardFlipped(),
      lastMove: lastMoveId,
      hintMove: fairLocked ? null : hintMoveId,
      fairLocked,
      onlineLive: isOnlineLive(),
      onlineGoRules: onlineState.goRules,
    });
    renderTranscript();
    syncReplayUI(st);
    syncBotPickerUI();
  }

  // --- Multi-Engine Lifecycle & Zero-Drift Secondary WASM Sync ---
  function getCurrentBoardMoveIds() {
    const slice = replayPly === null ? moveHistory : moveHistory.slice(0, replayPly);
    return slice.map(h => h.moveId);
  }

  function markAllTreesDirty() {
    for (const eng of ENGINES) eng.mctsTreeDirty = true;
  }

  function clearAllMctsCaches() {
    for (const eng of ENGINES) {
      eng.mctsTreeDirty = true;
      if (eng.ready && eng.W && eng.W.wasm_mcts_clear_cache) {
        eng.W.wasm_mcts_clear_cache();
      }
    }
  }

  function syncEngineToBoard(eng) {
    if (!eng || eng.idx === 0 || !eng.ready || !eng.W) return;
    const target = getCurrentBoardMoveIds();
    const cur = eng.syncedMoves;
    if (cur.length === target.length) {
      let same = true;
      for (let i = 0; i < target.length; i++) {
        if (cur[i] !== target[i]) { same = false; break; }
      }
      if (same) return;
    }
    if (target.length > cur.length) {
      let pref = true;
      for (let i = 0; i < cur.length; i++) {
        if (cur[i] !== target[i]) { pref = false; break; }
      }
      if (pref) {
        let okAll = true;
        const applied = [];
        for (let i = cur.length; i < target.length; i++) {
          const mv = target[i];
          const ok = BOARD.applyMoveToWasm
            ? BOARD.applyMoveToWasm(eng.W, mv)
            : !!eng.W.wasm_game_play(mv);
          if (!ok) { okAll = false; break; }
          applied.push(mv);
        }
        if (okAll) {
          for (const mv of applied) cur.push(mv);
          return;
        }
      }
    }
    if (BOARD.replayToWasm) {
      BOARD.replayToWasm(eng.W, target);
    } else {
      eng.W.wasm_game_reset();
      for (const mv of target) eng.W.wasm_game_play(mv);
    }
    eng.mctsTreeDirty = true;
    eng.syncedMoves = target.slice();
  }

  // --- WebGL2 Context-Loss Guard & Transparent WASM SIMD CPU Fallback ---
  function handleGpuContextLost(eng, opts = {}) {
    if (!eng) return;
    const alreadyHandled = !!(eng.gpuContextLost && !eng.useGpu && (!eng.gpu || !eng.gpu.ready));
    eng.gpuContextLost = true;
    eng.useGpu = false;
    if (eng.gpu) eng.gpu.ready = false;
    if (alreadyHandled) return;
    eng.measuredSimsPerSec = Math.max(80, Math.round((eng.cfg.defaultSpeed || 8000) * 0.08));
    eng.mctsTreeDirty = true;
    if (uiEngineId === eng.id) {
      syncHwBadge(eng);
      syncDifficultyUI();
    }
    if (!opts.skipRefresh && !searchActive && uiEngineId === eng.id && shouldAutoRefreshEval()) {
      queueMicrotask(() => {
        if (!searchActive && uiEngineId === eng.id && shouldAutoRefreshEval()) refreshMindRoot();
      });
    }
  }

  function isGpuCapable(eng, skipRefresh = false) {
    if (!eng || !eng.gpu || !eng.gpu.ready) return false;
    const gl = eng.gpu.gl;
    if (gl && typeof gl.isContextLost === 'function' && gl.isContextLost()) {
      handleGpuContextLost(eng, { skipRefresh });
      return false;
    }
    return true;
  }

  function isGpuHealthy(eng, skipRefresh = false) {
    return !!(eng && eng.useGpu && isGpuCapable(eng, skipRefresh));
  }

  function attachGpuContextLossWatcher(eng) {
    if (!eng || !eng.gpu) return;
    const gl = eng.gpu.gl;
    const canvas = eng.gpu.canvas || (gl && gl.canvas) || null;
    if (canvas && !canvas.__bpCtxLossBound) {
      canvas.__bpCtxLossBound = true;
      canvas.addEventListener('webglcontextlost', (e) => {
        e.preventDefault();
        handleGpuContextLost(eng);
      });
    }
    if (gl && typeof gl.isContextLost === 'function' && gl.isContextLost()) {
      handleGpuContextLost(eng, { skipRefresh: true });
    }
  }

  function ensureEngineReady(eng) {
    if (!eng) return Promise.resolve(null);
    if (eng.ready) return Promise.resolve(eng);
    if (eng.initPromise) return eng.initPromise;
    eng.initPromise = (async () => {
      const blob = eng.idx === 0
        ? { wasmBytes: BOOT.wasmBytes, weightsBytes: BOOT.weightsBytes }
        : (BOOT.extraBlobs && BOOT.extraBlobs[eng.idx - 1]);
      if (!blob) throw new Error(`Missing WASM/weights blob for engine ${eng.id}`);
      const { instance } = await WebAssembly.instantiate(blob.wasmBytes, {});
      const ew = instance.exports;
      const fmt = eng.cfg.format;
      const w = blob.weightsBytes;
      let egpu = null;
      if (fmt === 'mars') {
        const n = w.length >>> 2;
        const out = new Uint32Array(ew.memory.buffer, ew.wasm_get_params_ptr(), n);
        for (let i = 0; i < n; i++) {
          const rot = (w[i] | (w[n + i] << 8) | (w[2 * n + i] << 16) | (w[3 * n + i] << 24)) >>> 0;
          out[i] = ((rot >>> 1) | (rot << 31)) >>> 0;
        }
        ew.wasm_init();
        try { egpu = new MarsV4WebGL(ew); } catch (e) { egpu = null; }
      } else if (fmt === 'hexode') {
        new Uint8Array(ew.memory.buffer, ew.wasm_get_wire_ptr(), w.length).set(w);
        const np = ew.wasm_init_hexode(w.length);
        if (np < 0) throw new Error('wasm_init_hexode failed: ' + np);
        try { egpu = new HexODEWebGL(ew, w); } catch (e) { egpu = null; }
      } else {
        new Uint8Array(ew.memory.buffer, ew.wasm_get_wire_ptr(), w.length).set(w);
        const np = ew.wasm_init_ctrl1(w.length);
        if (np < 0) throw new Error('wasm_init_ctrl1 failed: ' + np);
        try { egpu = new Ctrl1WebGL(ew); } catch (e) { egpu = null; }
      }
      eng.W = ew;
      eng.gpu = egpu;
      eng.gpuContextLost = false;
      attachGpuContextLossWatcher(eng);
      eng.useGpu = !!(preferGpu && isGpuCapable(eng, true));
      eng.ready = true;
      if (eng.idx > 0) {
        if (eng.W.wasm_game_reset) eng.W.wasm_game_reset();
        eng.syncedMoves = [];
        syncEngineToBoard(eng);
      }
      return eng;
    })().catch((err) => {
      eng.initPromise = null;
      throw err;
    });
    return eng.initPromise;
  }

  // --- Neural Evaluation Helpers ---
  function evalBatchAuto(eng, B) {
    if (isGpuHealthy(eng, true)) {
      let ok = true;
      try {
        eng.gpu.evalBatch(B);
        if (eng.gpu.gl && typeof eng.gpu.gl.isContextLost === 'function' && eng.gpu.gl.isContextLost()) {
          ok = false;
        }
      } catch (_) {
        ok = false;
      }
      if (ok) return;
      handleGpuContextLost(eng, { skipRefresh: true });
    }
    eng.W.wasm_eval_batch_cpu(B);
  }

  function readMctsResult(eng, useLcb, ptrOverride = 0) {
    const ew = eng.W;
    const ptr = ptrOverride || ew.wasm_mcts_get_result(useLcb ? 1 : 0);
    const M = (typeof ew.wasm_mcts_get_max_legal === 'function') ? ew.wasm_mcts_get_max_legal() : (eng.cfg.mctsMaxLegal || CFG.mctsMaxLegal);
    const i32 = new Int32Array(ew.memory.buffer, ptr, 18 + 4 * M);
    const u32 = new Uint32Array(ew.memory.buffer, ptr, 18 + 4 * M);
    const f32 = new Float32Array(ew.memory.buffer, ptr, 18 + 4 * M);
    const nm = Math.max(0, Math.min(M, i32[17]));
    const pvLen = Math.max(0, Math.min(8, i32[6]));
    const pv = [];
    for (let i = 0; i < pvLen; i++) pv.push(CFG.unsignedMoves ? u32[7 + i] : i32[7 + i]);
    const moves = [];
    let totN = 0;
    for (let k = 0; k < nm; k++) {
      const n = i32[18 + M + k];
      totN += n;
      moves.push({
        moveId: CFG.unsignedMoves ? u32[18 + k] : i32[18 + k],
        n,
        q: f32[18 + 2 * M + k],
        prior: f32[18 + 3 * M + k],
      });
    }
    return {
      bestMove: nm > 0 ? (CFG.unsignedMoves ? u32[0] : i32[0]) : null,
      hasBestMove: nm > 0,
      totalSims: i32[1], cacheHits: i32[2], neuralEvals: i32[3],
      nodes: i32[4], rootDone: i32[5],
      rootQ: f32[15], rootMar: f32[16],
      pv, moves, totN,
    };
  }

  function populateMindFromResult(res) {
    mindMap = new Map();
    const useVisits = res.totN > 0;
    for (const m of res.moves) {
      const share = useVisits ? (m.n / res.totN) : m.prior;
      mindMap.set(m.moveId, { share, q: m.q, n: m.n, isBest: m.moveId === res.bestMove });
    }
  }

  function updateTelemetry(res, state, sps, solverLabel, engOverride = null) {
    if (sps > 0) elStatSpeed.textContent = `${Math.round(sps).toLocaleString()} sims/s`;
    const qP1 = BOARD.evalFromP1(res.rootQ, state);
    const eng = engOverride || activeSearchEng || getUiEngine();
    const simsCount = Math.max(res.totalSims || 0, res.totN || 0);
    const depthTag = fmtCompactSims(simsCount);
    updateEvalBar(qP1, {
      source: `${eng.label} · ${depthTag}`,
      title: simsCount <= 1
        ? `Local 0-ply root eval by ${eng.label}`
        : `Local MCTS search by ${eng.label} (${simsCount.toLocaleString()} sims)`,
      outcome: null,
    });
    elStatMargin.textContent = BOARD.formatMargin(res.rootMar, qP1, state);
    const hitPct = res.totalSims > 0 ? Math.round((res.cacheHits / res.totalSims) * 100) : 0;
    elStatTree.textContent = `${res.nodes.toLocaleString()} nds · ${hitPct}% TT`;
    elStatSolver.textContent = solverLabel || 'PUCT MCTS';
    elPvStrip.innerHTML = `<span>PV:</span> ${res.pv.map(m => BOARD.formatMove(m)).join(' → ') || '—'}`;
  }

  function resetTelemetry() {
    updateEvalBar(0.0, null);
    elStatMargin.textContent = '—';
    elStatTree.textContent = '—';
    elStatSolver.textContent = 'Standby';
    elPvStrip.innerHTML = '<span>PV:</span> —';
  }

  // Zero-clamp FIFO event-loop yield (avoids Chrome's 4ms nested setTimeout clamp & handles overlapping callers)
  const yieldTick = (() => {
    if (typeof MessageChannel !== 'undefined') {
      const ch = new MessageChannel();
      const q = [];
      ch.port1.onmessage = () => { const r = q.shift(); if (r) r(); };
      return () => new Promise(r => { q.push(r); ch.port2.postMessage(0); });
    }
    return () => new Promise(r => setTimeout(r, 0));
  })();

  let activeWaveQueue = [];

  function selectBatchSlot(eng, slot, B, goal) {
    const cPuct = eng.cfg.cPuct || CFG.cPuct || 1.5;
    const fpu = eng.cfg.fpuRed || CFG.fpuRed || 0.25;
    if (eng.W.wasm_mcts_select_batch_slot) return eng.W.wasm_mcts_select_batch_slot(slot, B, goal, cPuct, 1.0, fpu, 1.0);
    return eng.W.wasm_mcts_select_batch(B, goal, cPuct, 1.0, fpu, 1.0);
  }
  function backpropSlot(eng, slot, bn) {
    if (eng.W.wasm_mcts_expand_backprop_slot) eng.W.wasm_mcts_expand_backprop_slot(slot, bn, 1.0);
    else eng.W.wasm_mcts_expand_backprop(bn, 1.0);
  }

  // --- Strictly Read-Only Root Mind Refresh (never mutates MCTS tree or TT!) ---
  function refreshMindRoot() {
    if (!W || isFairPlayLocked()) return;
    const st = BOARD.getState();
    if (st.terminal) {
      snapEvalForTerminalState(st);
      renderAll();
      return;
    }
    if (st.autoPass || searchActive) return;
    const eng = getUiEngine();
    if (!eng.ready) {
      ensureEngineReady(eng).then(() => { if (!searchActive && shouldAutoRefreshEval()) refreshMindRoot(); }).catch(() => {});
      return;
    }
    syncEngineToBoard(eng);
    let ptr = 0;
    let fromPeek = false;
    if (!eng.mctsTreeDirty) {
      if (typeof BOARD.peekMcts === 'function') ptr = BOARD.peekMcts(false, eng.W);
      else if (typeof eng.W.wasm_game_peek_mcts === 'function') ptr = eng.W.wasm_game_peek_mcts(0);
      if (ptr) fromPeek = true;
    }
    if (!ptr) {
      const hasReadOnlyPriors = (typeof BOARD.evalRootPriors === 'function') ||
        (typeof eng.W.wasm_game_eval_root_priors === 'function');
      if (hasReadOnlyPriors && typeof BOARD.prepareRootEval === 'function') {
        BOARD.prepareRootEval(eng.W);
        evalBatchAuto(eng, 1);
        ptr = (typeof BOARD.evalRootPriors === 'function')
          ? BOARD.evalRootPriors(eng.W)
          : eng.W.wasm_game_eval_root_priors();
      } else {
        BOARD.prepareMctsReset(!eng.mctsTreeDirty, eng.W);
        eng.mctsTreeDirty = false;
        const bn = selectBatchSlot(eng, 0, 1, 1);
        if (bn > 0) {
          evalBatchAuto(eng, bn);
          backpropSlot(eng, 0, bn);
        }
      }
    }
    const res = readMctsResult(eng, false, ptr);
    populateMindFromResult(res);
    const qP1 = BOARD.evalFromP1(res.rootQ, st);
    const simsCount = fromPeek ? Math.max(res.totalSims || 0, res.totN || 0) : (res.totalSims || 0);
    const depthTag = fmtCompactSims(simsCount);
    updateEvalBar(qP1, {
      source: `${eng.label} · ${depthTag}`,
      title: simsCount <= 1
        ? `Local 0-ply root eval by ${eng.label} (switch engine in Difficulty or click Hint for MCTS)`
        : `Local cached MCTS eval by ${eng.label} (${simsCount.toLocaleString()} sims)`,
      outcome: null,
    });
    elStatMargin.textContent = BOARD.formatMargin(res.rootMar, qP1, st);
    renderAll();
  }

  // --- Async Non-Blocking MCTS + Solver Engine Search (Time-Bounded & Spectator-Safe) ---
  async function runSearch(isHint = false, opts = {}) {
    const analyzeOnly = !!(isHint || opts.analyzeOnly);
    const returnMove = !!opts.returnMove;
    const maxThinkMs = (Number.isFinite(opts.maxThinkMs) && opts.maxThinkMs > 0) ? Number(opts.maxThinkMs) : Infinity;

    if (!W) return null;
    if (searchActive) {
      if (returnMove) cancelSearch();
      else return null;
    }
    if (analyzeOnly && isFairPlayLocked()) return null;

    const st = BOARD.getState();
    if (analyzeOnly) {
      if (st.terminal || st.autoPass) return null;
      if (!opts.analyzeOnly && !onlineState.active && !isHumanTurn()) return null;
    } else {
      if (isMatchOver(st) || st.autoPass) return null;
      if (!returnMove && (!isLocalBuiltinAi(st.turn) || isOfflineAiHalted())) return null;
    }

    clearPendingTimers();
    const eng = analyzeOnly ? getUiEngine() : getEngineForSide(st.turn, opts.engineId);
    const tSearchStart = performance.now();
    const hardDeadline = Number.isFinite(maxThinkMs)
      ? (tSearchStart + Math.max(25, maxThinkMs - 45))
      : Infinity;
    const mySeq = ++searchSeq;
    searchActive = true;
    activeSearchEng = eng;
    searchCancel = false;
    searchForceCommit = false;
    hintMoveId = null;
    elBtnPlayNow.style.display = (analyzeOnly || returnMove) ? 'none' : 'inline-flex';
    elThinkProg.style.width = '0%';
    renderAll();

    const sideLabel = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
    if (!eng.ready) {
      setStatus(`Initializing ${eng.label}…`, true);
      try {
        await ensureEngineReady(eng);
      } catch (e) {
        if (mySeq === searchSeq) {
          elBtnPlayNow.style.display = 'none';
          searchActive = false;
          activeSearchEng = null;
          setStatus(`Failed to initialize ${eng.label}: ${e?.message || e}`, false);
          renderAll();
        }
        return null;
      }
      if (searchCancel || mySeq !== searchSeq) return null;
      if (uiEngineId === eng.id) syncHwBadge(eng);
    }
    syncEngineToBoard(eng);
    setStatus(analyzeOnly ? `Analyzing best move (${eng.label}) for ${sideLabel}…` : `${eng.label} (${sideLabel}) thinking…`, true);

    const isLegalMove = (stateObj, mv) => {
      if (mv === null || mv === undefined) return false;
      if (stateObj.specialBtn && mv === stateObj.specialBtn.moveId) return true;
      return Array.isArray(stateObj.legalMoves) && stateObj.legalMoves.includes(mv);
    };

    // 1. Check tactical/endgame solver first (skip Othello 25M sync endgame solver below 4000ms remaining!)
    const diffCfg = getSearchDiffConfig(st.turn, eng, analyzeOnly);
    const skipSyncOthelloSolver = (GAME_ID === 'othello' && maxThinkMs < 4000);
    if (diffCfg.solverMode > 0 && !skipSyncOthelloSolver) {
      const solv = BOARD.trySolver(diffCfg.solverMode, st, () => evalBatchAuto(eng, 1), eng.W);
      if (solv && solv.found && isLegalMove(st, solv.move)) {
        if (!isFairPlayLocked()) {
          elStatSolver.textContent = solv.label;
          if (solv.marginText) elStatMargin.textContent = solv.marginText;
          elStatTree.textContent = HAS_MULTI_ENGINES ? `${eng.label} · Solver` : 'Solver';
          elPvStrip.innerHTML = `<span>PV:</span> ${BOARD.formatMove(solv.move)} (Solved)`;
          updateEvalBar(solv.evalP1, {
            source: `${eng.label} · Solver`,
            title: `Local solver (${eng.label}): ${solv.label}`,
            outcome: null,
          });
        }
        elThinkProg.style.width = '100%';
        if (analyzeOnly) {
          elBtnPlayNow.style.display = 'none';
          elThinkProg.style.width = '0%';
          searchActive = false;
          activeSearchEng = null;
          hintMoveId = solv.move;
          playSound('hint');
          const hintDesc = BOARD.formatHint ? BOARD.formatHint(solv.move, st) : BOARD.formatMove(solv.move);
          setStatus(`Hint (${eng.label}): ${hintDesc} (${solv.label})`, false);
          renderAll();
          return solv.move;
        }
        if (maxThinkMs >= 1500 && gameMode !== 'aivsai') {
          await new Promise(r => setTimeout(r, 140));
          if (searchCancel || mySeq !== searchSeq) return null;
        }
        elBtnPlayNow.style.display = 'none';
        elThinkProg.style.width = '0%';
        searchActive = false;
        activeSearchEng = null;
        if (returnMove) {
          renderAll();
          return solv.move;
        }
        if (isOfflineAiHalted()) { renderAll(); return null; }
        const cur = BOARD.getState();
        if (isMatchOver(cur) || cur.autoPass || !isLocalBuiltinAi(cur.turn)) { renderAll(); return null; }
        if (!commitMove(solv.move, 'local_ai')) {
          if (cur.legalMoves && cur.legalMoves.length > 0) commitMove(cur.legalMoves[0], 'local_ai');
          else renderAll();
        }
        return solv.move;
      }
    }

    // 2. Chunked 3-Wave Pipelined PUCT MCTS loop (Triple-Buffered Async PBO CPU<->GPU overlap!)
    // Avoid leaking search visits between P1 and P2 when both offline AI seats share one WASM engine.
    const sharedAiEngine = (!analyzeOnly && isOfflineAiVsAi() && dualBotIds[1] === dualBotIds[2]);
    BOARD.prepareMctsReset(!eng.mctsTreeDirty && !sharedAiEngine, eng.W);
    eng.mctsTreeDirty = false;
    const goal = analyzeOnly ? Math.min(Math.max(400, diffCfg.targetSims), 4000) : Math.max(1, diffCfg.targetSims);
    let usePipe = !!(isGpuHealthy(eng, true) && eng.gpu.supportsAsync && eng.W.wasm_mcts_select_batch_slot && goal > 8);
    const maxWaves = (usePipe && eng.gpu.waveSlots >= 2) ? eng.gpu.waveSlots : 2;
    let batchSz = isGpuHealthy(eng, true) ? Math.min(eng.cfg.gpuBatch || CFG.gpuBatch || 256, eng.gpu.maxB || 256) : 8;
    const tStart = performance.now();
    let res = readMctsResult(eng, goal >= 64);

    // Ensure root is expanded at least once so even tight time cutoffs have neural priors
    if (res.rootDone === 0 && res.totalSims < goal) {
      const bn0 = selectBatchSlot(eng, 0, 1, goal);
      if (bn0 > 0) {
        evalBatchAuto(eng, bn0);
        backpropSlot(eng, 0, bn0);
      }
      res = readMctsResult(eng, goal >= 64);
    }

    if (usePipe && !isGpuHealthy(eng, true)) {
      usePipe = false;
      batchSz = 8;
    }

    activeWaveQueue = [];
    let nextSlot = 0;
    const getSims = () => (eng.W.wasm_mcts_get_total_sims ? eng.W.wasm_mcts_get_total_sims() : readMctsResult(eng, false).totalSims);
    let totalSimsNow = res.totalSims;
    let loopIters = 0;
    const fallbackPipeToCpu = () => {
      handleGpuContextLost(eng, { skipRefresh: true });
      activeWaveQueue.length = 0;
      usePipe = false;
      batchSz = 8;
      // Reset MCTS tree cleanly so no orphaned virtual losses or stale GPU waves remain
      BOARD.prepareMctsReset(false, eng.W);
      eng.mctsTreeDirty = false;
      const bn0Cpu = selectBatchSlot(eng, 0, 1, goal);
      if (bn0Cpu > 0) {
        evalBatchAuto(eng, bn0Cpu);
        backpropSlot(eng, 0, bn0Cpu);
      }
      totalSimsNow = getSims();
    };
    while (!searchCancel && mySeq === searchSeq && !searchForceCommit && totalSimsNow < goal && performance.now() < hardDeadline) {
      loopIters++;
      const chunkStart = performance.now();
      let stuck = false;
      if (usePipe) {
        while (
          !searchCancel && mySeq === searchSeq && totalSimsNow < goal &&
          (performance.now() - chunkStart) < 42 && performance.now() < hardDeadline
        ) {
          if (!isGpuHealthy(eng, true)) {
            fallbackPipeToCpu();
            break;
          }
          let submitted = false;
          const prevSims = totalSimsNow;
          if (activeWaveQueue.length < maxWaves) {
            const slot = nextSlot;
            const bn = selectBatchSlot(eng, slot, batchSz, goal);
            if (bn > 0) {
              let gpuOk = true;
              try {
                eng.gpu.submitAsync(slot, bn);
                if (eng.gpu.gl && typeof eng.gpu.gl.isContextLost === 'function' && eng.gpu.gl.isContextLost()) {
                  gpuOk = false;
                }
              } catch (_) {
                gpuOk = false;
              }
              if (!gpuOk) {
                fallbackPipeToCpu();
                break;
              }
              activeWaveQueue.push({ slot, bn });
              nextSlot = (nextSlot + 1) % maxWaves;
              submitted = true;
            }
          }
          if (activeWaveQueue.length >= maxWaves || (!submitted && activeWaveQueue.length > 0)) {
            const done = activeWaveQueue.shift();
            let gpuOk = isGpuHealthy(eng, true);
            if (gpuOk) {
              try {
                eng.gpu.finishAsync(done.slot, done.bn);
                if (eng.gpu.gl && typeof eng.gpu.gl.isContextLost === 'function' && eng.gpu.gl.isContextLost()) {
                  gpuOk = false;
                }
              } catch (_) {
                gpuOk = false;
              }
            }
            if (!gpuOk) {
              fallbackPipeToCpu();
              break;
            }
            backpropSlot(eng, done.slot, done.bn);
            totalSimsNow = getSims();
          } else if (!submitted && activeWaveQueue.length === 0) {
            totalSimsNow = getSims();
            if (totalSimsNow === prevSims) { stuck = true; break; }
          }
        }
        const timeUp = performance.now() >= hardDeadline;
        if (usePipe && activeWaveQueue.length > 0 && (totalSimsNow >= goal || timeUp || searchCancel || mySeq !== searchSeq || searchForceCommit || stuck)) {
          const alive = (!searchCancel && mySeq === searchSeq);
          if (alive) {
            while (activeWaveQueue.length > 0) {
              const done = activeWaveQueue.shift();
              let gpuOk = isGpuHealthy(eng, true);
              if (gpuOk) {
                try {
                  eng.gpu.finishAsync(done.slot, done.bn);
                  if (eng.gpu.gl && typeof eng.gpu.gl.isContextLost === 'function' && eng.gpu.gl.isContextLost()) {
                    gpuOk = false;
                  }
                } catch (_) {
                  gpuOk = false;
                }
              }
              if (!gpuOk) {
                fallbackPipeToCpu();
                break;
              }
              backpropSlot(eng, done.slot, done.bn);
            }
            totalSimsNow = getSims();
          } else {
            activeWaveQueue.length = 0;
          }
        }
      } else {
        while (
          !searchCancel && mySeq === searchSeq && totalSimsNow < goal &&
          (performance.now() - chunkStart) < 38 && performance.now() < hardDeadline
        ) {
          const prevSims = totalSimsNow;
          const curBatch = isGpuHealthy(eng, true) ? batchSz : 8;
          const bn = selectBatchSlot(eng, 0, curBatch, goal);
          if (bn > 0) {
            evalBatchAuto(eng, bn);
            backpropSlot(eng, 0, bn);
          }
          totalSimsNow = getSims();
          if (bn === 0 && totalSimsNow === prevSims) { stuck = true; break; }
        }
      }
      if (searchCancel || mySeq !== searchSeq) break;
      res = readMctsResult(eng, goal >= 64);
      totalSimsNow = res.totalSims;
      const now = performance.now();
      const elapsed = Math.max(1, now - tStart);
      const sps = (res.totalSims * 1000) / elapsed;
      if (res.totalSims >= 40) eng.measuredSimsPerSec = eng.measuredSimsPerSec * 0.6 + sps * 0.4;

      elThinkProg.style.width = `${Math.min(100, (res.totalSims / goal) * 100).toFixed(1)}%`;
      if (!isFairPlayLocked()) {
        populateMindFromResult(res);
        updateTelemetry(res, st, sps, goal <= 1 ? '0-Ply Policy' : (usePipe ? `PUCT · ${maxWaves}-Wave PBO` : 'PUCT MCTS'), eng);
      }
      const searchTag = analyzeOnly
        ? `Hint (${eng.label})`
        : (isOfflineAiVsAi() ? `${eng.label} (${sideLabel})` : eng.label);
      setStatus(
        `${searchTag} · ${res.totalSims.toLocaleString()} / ${goal.toLocaleString()} sims (${Math.round(sps).toLocaleString()}/s)`,
        true
      );
      if (getEffectiveShowMind()) renderAll();
      if (stuck || res.totalSims >= goal || performance.now() >= hardDeadline) break;
      if (getEffectiveShowMind() && typeof requestAnimationFrame === 'function') {
        await new Promise(r => requestAnimationFrame(r));
      } else {
        await yieldTick();
      }
    }

    if (searchCancel || mySeq !== searchSeq) {
      // Never call gpu.finishAsync() on a stale/cancelled wave — doing so would clobber WASM's shared readback buffer!
      if (mySeq === searchSeq) {
        activeWaveQueue.length = 0;
        elBtnPlayNow.style.display = 'none';
        elThinkProg.style.width = '0%';
        searchActive = false;
        activeSearchEng = null;
        renderAll();
      }
      return null;
    }

    let drainedExtra = false;
    while (activeWaveQueue.length > 0) {
      const done = activeWaveQueue.shift();
      let gpuOk = isGpuHealthy(eng, true);
      if (gpuOk) {
        try {
          eng.gpu.finishAsync(done.slot, done.bn);
          if (eng.gpu.gl && typeof eng.gpu.gl.isContextLost === 'function' && eng.gpu.gl.isContextLost()) {
            gpuOk = false;
          }
        } catch (_) {
          gpuOk = false;
        }
      }
      if (!gpuOk) {
        fallbackPipeToCpu();
        drainedExtra = true;
        break;
      }
      backpropSlot(eng, done.slot, done.bn);
      drainedExtra = true;
    }

    res = readMctsResult(eng, goal >= 64);
    if (!isFairPlayLocked()) {
      populateMindFromResult(res);
      if (drainedExtra || loopIters === 0) {
        const elapsedEnd = Math.max(1, performance.now() - tStart);
        const spsEnd = res.totalSims > 0 ? (res.totalSims * 1000) / elapsedEnd : 0;
        updateTelemetry(res, st, spsEnd, goal <= 1 ? '0-Ply Policy' : (usePipe ? `PUCT · ${maxWaves}-Wave PBO` : 'PUCT MCTS'), eng);
      }
    }
    const curForChoice = BOARD.getState();
    let chosen = res.bestMove;
    if (!isLegalMove(curForChoice, chosen)) {
      chosen = (curForChoice.legalMoves && curForChoice.legalMoves.length > 0)
        ? curForChoice.legalMoves[0]
        : (curForChoice.specialBtn ? curForChoice.specialBtn.moveId : null);
    }

    if (analyzeOnly) {
      elBtnPlayNow.style.display = 'none';
      elThinkProg.style.width = '0%';
      searchActive = false;
      activeSearchEng = null;
      syncDifficultyUI();
      if (chosen !== null) {
        hintMoveId = chosen;
        playSound('hint');
        const hintDesc = BOARD.formatHint ? BOARD.formatHint(chosen, curForChoice) : BOARD.formatMove(chosen);
        setStatus(`Hint: ${hintDesc} (Q ${(res.rootQ >= 0 ? '+' : '') + res.rootQ.toFixed(2)})`, false);
      } else {
        setStatus('No legal move available.', false);
      }
      renderAll();
      return chosen;
    }

    // Small human-comfortable breath for super-fast moves (skipped below 1500ms remaining clock!)
    const dt = performance.now() - tStart;
    if (dt < 130 && maxThinkMs >= 1500 && gameMode !== 'aivsai') {
      await new Promise(r => setTimeout(r, 130 - dt));
      if (searchCancel || mySeq !== searchSeq) return null;
    }

    elBtnPlayNow.style.display = 'none';
    elThinkProg.style.width = '0%';
    searchActive = false;
    activeSearchEng = null;
    syncDifficultyUI();
    if (returnMove) {
      renderAll();
      return chosen;
    }
    if (isOfflineAiHalted()) { renderAll(); return null; }
    const curAfter = BOARD.getState();
    if (isMatchOver(curAfter) || curAfter.autoPass || !isLocalBuiltinAi(curAfter.turn)) { renderAll(); return null; }
    if (chosen === null || !commitMove(chosen, 'local_ai')) {
      if (curAfter.legalMoves && curAfter.legalMoves.length > 0) {
        const fb = curAfter.legalMoves[0];
        commitMove(fb, 'local_ai');
        return fb;
      }
      renderAll();
      return null;
    }
    return chosen;
  }

  // --- Commit Move & Advance Game Loop ---
  function commitMove(moveId, source = 'human', meta = null) {
    if (source === true) source = 'local_ai';
    else if (source === false || !source) source = 'human';
    if (!Number.isInteger(moveId)) return false;

    // On authoritative remote move or online autoPass, abort any in-flight Spectator/Open-mode MCTS PBO search FIRST!
    if (source === 'remote' || (onlineState.active && source === 'autopass')) {
      cancelSearch();
      BOARD.clearSelection?.();
      if (replayPly !== null || replayPlaying) {
        stopReplayPlayback();
        replayPly = null;
        markAllTreesDirty();
        BOARD.replayHistory(moveHistory.map(h => h.moveId));
      }
    }

    const pre = BOARD.getState();
    if (isMatchOver(pre)) return false;

    // Route local human & local built-in AI moves through online controller while match is live
    if (onlineState.active && !onlineState.matchEnded && (source === 'human' || source === 'local_ai')) {
      if (source === 'human' && (searchActive || pre.autoPass || onlineState.canAct === false || !isLocalHumanSeat(pre.turn))) {
        return false;
      }
      if (source === 'local_ai' && (pre.autoPass || !isLocalBuiltinAi(pre.turn))) {
        return false;
      }
      const isSpecialOnline = !!(pre.specialBtn && moveId === pre.specialBtn.moveId);
      if (!isSpecialOnline && Array.isArray(pre.legalMoves) && !pre.legalMoves.includes(moveId)) return false;
      BOARD.clearSelection?.();
      if (onlineCtrl && typeof onlineCtrl.onLocalMove === 'function') {
        const r = onlineCtrl.onLocalMove(moveId);
        return r !== false;
      }
      return false;
    }

    if (!onlineState.active) {
      if (source === 'human' && (searchActive || pre.autoPass || !isLocalHumanSeat(pre.turn))) return false;
      if (source === 'local_ai' && !isLocalBuiltinAi(pre.turn)) return false;
      if (source === 'autopass' && !(pre.autoPass && moveId === -1)) return false;
    }

    const isAutoPass = !!(pre.autoPass && moveId === -1);
    const isSpecial = !!(pre.specialBtn && moveId === pre.specialBtn.moveId);
    if (!isAutoPass && !isSpecial && Array.isArray(pre.legalMoves) && !pre.legalMoves.includes(moveId)) return false;

    clearPendingTimers();
    BOARD.clearSelection?.();
    const res = BOARD.playMove(moveId);
    if (!res || !res.ok) return false;

    const notation = (meta && typeof meta.notation === 'string' && meta.notation) ? meta.notation : res.notation;
    moveHistory.push({ moveId, side: pre.turn, notation });
    lastMoveId = moveId;
    hintMoveId = null;
    mindMap = new Map();
    if (meta && meta.clocks !== undefined) onlineState.clocks = meta.clocks;
    if (meta && meta.stateEpoch !== undefined) onlineState.stateEpoch = meta.stateEpoch;

    const silent = !!(meta && meta.silent);
    if (!silent) {
      const sm = Object.assign({ side: pre.turn, fromAi: source !== 'human' }, res.soundMeta || {});
      playSound(res.soundType || 'place', sm);
    }
    renderAll();
    if (!silent && !res.fxHandled && res.soundType !== 'pass') {
      const mount = $('boardMount');
      const targetEl = mount && mount.querySelector('.last-to, .last-move, .last-sq');
      if (targetEl) {
        const isSpec = res.soundType === 'capture' || res.soundType === 'promote' || res.soundType === 'castle' || res.soundType === 'swap';
        BP_FX.burstEl(targetEl, {
          count: isSpec ? 16 : 9,
          colors: pre.turn === 1 ? ['#fae09c', '#f2cf88', '#fff4d4'] : ['#dbeeff', '#f5e8cc', '#fae09c'],
          speed: isSpec ? 2.2 : 1.35,
          size: isSpec ? 3.2 : 2.6,
          life: isSpec ? 560 : 420,
          ring: isSpec ? { color: '#f4d382', radius: 34, width: 1.8 } : null,
        });
      }
    }
    advanceTurn();
    return true;
  }

  function clearGameOverFlourish() {
    elGoOverlay.classList.remove('visible', 'outcome-win', 'outcome-draw', 'outcome-loss');
    if (elGoFx) elGoFx.innerHTML = '';
  }

  function triggerGameOverFlourish(outcome, humanSide) {
    elGoOverlay.classList.remove('outcome-win', 'outcome-draw', 'outcome-loss');
    elGoOverlay.classList.add('outcome-' + outcome);
    if (elGoEyebrow) {
      elGoEyebrow.textContent = outcome === 'win'
        ? (humanSide > 0 ? '✦ Victory ✦' : '✦ Match Complete ✦')
        : (outcome === 'draw' ? 'Match Drawn' : 'Match Complete');
    }
    if (!elGoFx) return;
    elGoFx.innerHTML = '';
    if (outcome !== 'win') return;
    const cols = ['#fae09c', '#f2c268', '#fff4d4', '#7cebb0', '#e5b158'];
    const count = humanSide > 0 ? 18 : 10;
    const frag = document.createDocumentFragment();
    for (let i = 0; i < count; i++) {
      const sp = document.createElement('span');
      sp.className = 'go-spark';
      const ang = (i / count) * Math.PI * 2 + (i % 3) * 0.14;
      const dist = 108 + (i % 4) * 34;
      const dx = Math.cos(ang) * dist;
      const dy = Math.sin(ang) * dist - 14;
      const sz = 4.5 + (i % 3) * 1.8;
      sp.style.setProperty('--dx', `${dx.toFixed(1)}px`);
      sp.style.setProperty('--dy', `${dy.toFixed(1)}px`);
      sp.style.setProperty('--sz', `${sz.toFixed(1)}px`);
      sp.style.setProperty('--rad', (i % 2 === 0) ? '1.5px' : '50%');
      sp.style.setProperty('--col', cols[i % cols.length]);
      sp.style.setProperty('--rot', `${((i % 2 ? 1 : -1) * (110 + (i % 4) * 35))}deg`);
      sp.style.setProperty('--dur', `${(1.15 + (i % 4) * 0.18).toFixed(2)}s`);
      sp.style.setProperty('--dly', `${(i * 28)}ms`);
      frag.appendChild(sp);
    }
    elGoFx.appendChild(frag);
    BP_FX.celebrate(elGoOverlay.querySelector('.gameover-card'), humanSide > 0);
  }

  function formatMatchOverSummary(st) {
    if (onlineState.active && onlineState.endInfo) {
      const t = onlineState.endInfo.title || (st && st.terminal ? st.goTitle : 'Match Complete');
      const sc = onlineState.endInfo.scoreText || (st && st.terminal ? st.goScore : '');
      return sc ? `${t} · ${sc}` : t;
    }
    if (st && st.terminal) return `${st.goTitle} · ${st.goScore}`;
    return 'Match complete';
  }

  function syncOnlineTurnStatus(stInput) {
    const st = stInput || BOARD.getState();
    if (isMatchOver(st)) {
      setStatus(formatMatchOverSummary(st), false);
      return;
    }
    if (st.autoPass) {
      const who = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
      setStatus(`${who} has no legal moves — automatic pass…`, false);
      return;
    }
    const side = st.turn;
    const sideLabel = side === 1 ? CFG.p1Label : CFG.p2Label;
    const seat = seats[side];
    if (onlineState.role === 'spectator') {
      setStatus(`Spectating · ${seat.label} (${sideLabel}) to move.`, false);
    } else if (isLocalHumanSeat(side)) {
      if (onlineState.canAct === false) {
        setStatus(`Waiting for opponent to join (${sideLabel} to move)…`, false);
      } else {
        setStatus(`${st.statusHint}Your turn (${sideLabel}).`, false);
      }
    } else if (seat.isLocal && seat.isAi) {
      setStatus(`${seat.label} (${sideLabel}) thinking…`, true);
    } else {
      setStatus(`Waiting for ${seat.label} (${sideLabel})…`, false);
    }
  }

  function advanceTurn() {
    clearPendingTimers();
    let st = BOARD.getState();

    if (onlineState.active) {
      if (st.terminal) {
        if (!onlineState.matchEnded && BOARD.onTerminal) {
          BOARD.onTerminal();
          st = BOARD.getState();
        }
        onlineState.matchEnded = true;
        setStatus(`${st.goTitle} · ${st.goScore}`, false);
        elGoTitle.textContent = st.goTitle;
        elGoScore.textContent = st.goScore;
        elGoSub.textContent = st.goSub;
        const mySide = (onlineState.role === 'player') ? onlineState.mySeat : 0;
        const isDraw = (st.winner === 0 || st.winner === 3);
        const outcomeSound = isDraw ? 'draw' : ((mySide === 0 || st.winner === mySide) ? 'win' : 'loss');
        if (!gameOverSoundPlayed) {
          gameOverSoundPlayed = true;
          triggerGameOverFlourish(outcomeSound, mySide);
          elGoOverlay.classList.add('visible');
          playSound(outcomeSound, { delay: 0.24 });
        }
        snapEvalForTerminalState(st);
        renderAll();
        return;
      }
      if (onlineState.matchEnded) {
        renderAll();
        return;
      }
      // Online Othello autoPass is driven deterministically by Host (no local 620ms autoPassTimerId!)
      syncOnlineTurnStatus(st);
      renderAll();
      if (!st.autoPass && shouldAutoRefreshEval()) refreshMindRoot();
      return;
    }

    if (st.terminal) {
      if (BOARD.onTerminal) {
        BOARD.onTerminal();
        st = BOARD.getState();
      }
      setStatus(`${st.goTitle} · ${st.goScore}`, false);
      elGoTitle.textContent = st.goTitle;
      elGoScore.textContent = st.goScore;
      elGoSub.textContent = st.goSub;
      const humanSide = gameMode === 'p1' ? 1 : (gameMode === 'p2' ? 2 : 0);
      const isDraw = (st.winner === 0 || st.winner === 3);
      const outcomeSound = isDraw ? 'draw' : ((humanSide === 0 || st.winner === humanSide) ? 'win' : 'loss');
      gameOverSoundPlayed = true;
      triggerGameOverFlourish(outcomeSound, humanSide);
      elGoOverlay.classList.add('visible');
      playSound(outcomeSound, { delay: 0.24 });
      snapEvalForTerminalState(st);
      renderAll();
      return;
    }

    // Othello forced auto-pass when a player has zero legal moves (offline only)
    if (st.autoPass) {
      const who = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
      if (isOfflineAiHalted()) {
        setStatus(
          aiAwaitingStart
            ? `AI vs AI ready — configure each bot, then press Play (${who} forced pass).`
            : `AI vs AI paused — ${who} forced pass.`,
          false
        );
        renderAll();
        return;
      }
      setStatus(`${who} has no legal moves — automatic pass.`, false);
      const ep = turnEpoch;
      autoPassTimerId = setTimeout(() => {
        autoPassTimerId = null;
        if (ep !== turnEpoch || searchActive || onlineState.active) return;
        if (isOfflineAiHalted()) return;
        const cur = BOARD.getState();
        if (!isMatchOver(cur) && cur.autoPass) commitMove(-1, 'autopass');
      }, 620);
      return;
    }

    const sideLabel = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
    if (isSideAi(st.turn)) {
      const nextEng = getEngineForSide(st.turn);
      if (isOfflineAiHalted()) {
        setStatus(
          aiAwaitingStart
            ? `AI vs AI ready — configure each bot, then press Play (${nextEng.label} · ${sideLabel} to move).`
            : `AI vs AI paused — ${nextEng.label} (${sideLabel}) to move.`,
          false
        );
        renderAll();
        if (aiAwaitingStart && getEffectiveShowMind()) refreshMindRoot();
      } else {
        setStatus(`${nextEng.label} (${sideLabel}) preparing next move…`, false);
        const ep = turnEpoch;
        turnTimerId = setTimeout(() => {
          turnTimerId = null;
          if (ep !== turnEpoch || searchActive || onlineState.active) return;
          if (isOfflineAiHalted()) return;
          const cur = BOARD.getState();
          if (!isMatchOver(cur) && !cur.autoPass && isLocalBuiltinAi(cur.turn)) runSearch(false);
        }, gameMode === 'aivsai' ? 160 : 50);
      }
    } else {
      setStatus(`${st.statusHint}Your turn (${sideLabel}).`, false);
      if (getEffectiveShowMind()) refreshMindRoot();
    }
  }

  function cancelSearch() {
    clearPendingTimers();
    searchCancel = true;
    searchSeq++;
    if (searchActive || activeWaveQueue.length > 0) {
      if (activeSearchEng) activeSearchEng.mctsTreeDirty = true;
      else markAllTreesDirty();
    }
    activeWaveQueue.length = 0;
    searchActive = false;
    activeSearchEng = null;
    elBtnPlayNow.style.display = 'none';
    elThinkProg.style.width = '0%';
  }

  function startNewGame() {
    if (!W) return;
    stopReplayPlayback();
    replayPly = null;
    cancelSearch();
    clearGameOverFlourish();
    gameOverSoundPlayed = false;
    matchEndPresented = false;
    BOARD.clearSelection?.();
    BOARD.reset();
    clearAllMctsCaches();
    moveHistory = [];
    lastMoveId = null;
    hintMoveId = null;
    mindMap = new Map();
    aiPaused = false;
    aiAwaitingStart = (!onlineState.active && gameMode === 'aivsai');
    resetTelemetry();
    renderAll();
    advanceTurn();
  }

  function undoMove() {
    if (!W || onlineState.active || searchActive || replayPlaying || replayPly !== null || moveHistory.length === 0) return;
    const humanSideCheck = gameMode === 'p1' ? 1 : (gameMode === 'p2' ? 2 : 0);
    if (gameMode !== 'aivsai' && !moveHistory.some(h => h.side === humanSideCheck && h.moveId !== -1)) return;
    cancelSearch();
    clearGameOverFlourish();
    gameOverSoundPlayed = false;
    BOARD.clearSelection?.();
    const replaySafe = () => {
      const r = BOARD.replayHistory(moveHistory.map(h => h.moveId));
      if (r && typeof r === 'object' && r.ok === false && typeof r.applied === 'number') {
        moveHistory.length = r.applied;
      }
    };
    if (gameMode === 'aivsai') {
      moveHistory.pop();
      replaySafe();
    } else {
      const humanSide = gameMode === 'p1' ? 1 : 2;
      moveHistory.pop();
      replaySafe();
      while (moveHistory.length > 0 && (BOARD.getState().turn !== humanSide || BOARD.getState().autoPass)) {
        moveHistory.pop();
        replaySafe();
      }
    }
    lastMoveId = moveHistory.length ? moveHistory[moveHistory.length - 1].moveId : null;
    hintMoveId = null;
    mindMap = new Map();
    clearAllMctsCaches();
    resetTelemetry();
    playSound('undo');
    renderAll();
    advanceTurn();
  }

  // --- Board Replay Engine (1-Turn Stepping, Playback, Branching & Transcript Import) ---
  function stopReplayPlayback() {
    if (replayTimer !== null) {
      clearTimeout(replayTimer);
      replayTimer = null;
    }
    replayPlaying = false;
  }

  function finishReplayPlayback() {
    const st = BOARD.getState();
    const total = moveHistory.length;
    if (isMatchOver(st)) {
      replayPly = null;
      setStatus(formatMatchOverSummary(st), false);
    } else if (!st.autoPass && isLocalHumanSeat(st.turn)) {
      replayPly = null;
      const sideLabel = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
      setStatus(`Replay complete · Your turn (${sideLabel}).`, false);
    } else {
      replayPly = total;
      const sideLabel = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
      setStatus(`Replay complete · Ply ${total} / ${total} (${sideLabel} to move — click Play Here to continue).`, false);
    }
    renderAll();
    if (st.terminal) snapEvalForTerminalState(st);
    else if (!st.autoPass && !isFairPlayLocked()) refreshMindRoot();
  }

  function goToReplayPly(targetPly, opts = {}) {
    if (!W || isOnlineLive()) return;
    const animate = !!opts.animate;
    const keepPlayback = !!opts.keepPlayback;
    if (!keepPlayback) stopReplayPlayback();
    const total = moveHistory.length;
    if (total === 0) return;

    cancelSearch();
    if (!onlineState.active && gameMode === 'aivsai' && !aiAwaitingStart) aiPaused = true;
    clearGameOverFlourish();
    BOARD.clearSelection?.();
    hintMoveId = null;
    mindMap = new Map();
    markAllTreesDirty();
    resetTelemetry();

    const prev = getViewPly();
    const clamped = Math.max(0, Math.min(total, targetPly));
    replayPly = clamped;

    if (animate && clamped === prev + 1 && prev >= 0 && prev < total) {
      const entry = moveHistory[prev];
      const res = BOARD.playMove(entry.moveId);
      if (res && res.ok) {
        const sm = Object.assign({ side: entry.side, fromAi: true }, res.soundMeta || {});
        playSound(res.soundType || 'place', sm);
      } else {
        BOARD.replayHistory(moveHistory.slice(0, clamped).map(h => h.moveId));
      }
    } else {
      BOARD.replayHistory(moveHistory.slice(0, clamped).map(h => h.moveId));
    }

    lastMoveId = clamped > 0 ? moveHistory[clamped - 1].moveId : null;
    const stNow = BOARD.getState();
    const matchOverNow = isMatchOver(stNow);
    if (!replayPlaying && clamped === total && (matchOverNow || (!stNow.autoPass && isLocalHumanSeat(stNow.turn)))) {
      replayPly = null;
    }
    renderAll();

    const stepNote = clamped > 0 ? moveHistory[clamped - 1].notation : 'Start';
    if (replayPly === null) {
      if (matchOverNow) setStatus(formatMatchOverSummary(stNow), false);
      else setStatus(`${stNow.statusHint}Your turn (${stNow.turn === 1 ? CFG.p1Label : CFG.p2Label}).`, false);
    } else {
      const prefix = replayPlaying ? 'Replaying' : 'Replay';
      setStatus(`${prefix} · Ply ${clamped} / ${total} (${stepNote})`, false);
    }
    if (stNow.terminal) snapEvalForTerminalState(stNow);
    else if (!replayPlaying && !stNow.autoPass && !isFairPlayLocked()) refreshMindRoot();
  }

  function jumpToLatest() {
    if (!W || isOnlineLive()) return;
    stopReplayPlayback();
    const total = moveHistory.length;
    if (total === 0) return;
    cancelSearch();
    clearGameOverFlourish();
    BOARD.clearSelection?.();
    hintMoveId = null;
    mindMap = new Map();
    markAllTreesDirty();
    resetTelemetry();
    BOARD.replayHistory(moveHistory.map(h => h.moveId));
    lastMoveId = moveHistory[total - 1].moveId;
    finishReplayPlayback();
  }

  function scheduleNextReplayStep(customDelay) {
    if (!replayPlaying || isOnlineLive()) return;
    const delay = (customDelay !== undefined) ? customDelay : REPLAY_SPEEDS[replaySpeedIdx].ms;
    replayTimer = setTimeout(() => {
      replayTimer = null;
      if (!replayPlaying || isOnlineLive()) return;
      const cur = getViewPly();
      if (cur >= moveHistory.length) {
        stopReplayPlayback();
        finishReplayPlayback();
        return;
      }
      goToReplayPly(cur + 1, { animate: true, keepPlayback: true });
      if (getViewPly() >= moveHistory.length) {
        stopReplayPlayback();
        finishReplayPlayback();
      } else {
        scheduleNextReplayStep();
      }
    }, delay);
  }

  function startReplayPlayback(fromStart = false) {
    if (!W || isOnlineLive() || moveHistory.length === 0) return;
    stopReplayPlayback();
    cancelSearch();
    if (!onlineState.active && gameMode === 'aivsai' && !aiAwaitingStart) aiPaused = true;
    clearGameOverFlourish();
    BOARD.clearSelection?.();
    replayPlaying = true;
    const startAtZero = fromStart || getViewPly() >= moveHistory.length;
    if (startAtZero) {
      goToReplayPly(0, { animate: false, keepPlayback: true });
      scheduleNextReplayStep(Math.min(420, REPLAY_SPEEDS[replaySpeedIdx].ms));
    } else {
      scheduleNextReplayStep(80);
    }
  }

  function toggleReplayPlayback() {
    if (!W || isOnlineLive() || moveHistory.length === 0) return;
    if (replayPlaying) {
      stopReplayPlayback();
      renderAll();
      setStatus(`Replay paused · Ply ${getViewPly()} / ${moveHistory.length}`, false);
      const st = BOARD.getState();
      if (st.terminal) snapEvalForTerminalState(st);
      else if (!st.autoPass && !isFairPlayLocked()) refreshMindRoot();
    } else {
      startReplayPlayback(false);
    }
  }

  const DETACH_REASON_LABELS = {
    mode: 'Switching offline mode',
    new_game: 'Starting a new local game',
    analyze: 'Analyzing locally',
    import: 'Loading a transcript',
    branch: 'Branching into local analysis',
  };

  async function ensureDetachedForLocalAction(reason = 'branch') {
    if (!onlineState.active) return true;
    const label = DETACH_REASON_LABELS[reason] || reason;
    if (onlineCtrl && typeof onlineCtrl.confirmDetachIfOnline === 'function') {
      const ok = await onlineCtrl.confirmDetachIfOnline(label);
      if (!ok) return false;
      if (onlineState.active) {
        if (typeof onlineCtrl.leaveRoom === 'function') {
          try { await onlineCtrl.leaveRoom(); } catch (_) {}
        }
        if (onlineState.active) detachToOffline();
      }
      return true;
    }
    const ok = window.confirm('Switch to local offline mode and leave the online room?');
    if (!ok) return false;
    detachToOffline();
    return true;
  }

  async function resumeFromReplay() {
    if (!W || isOnlineLive()) return;
    if (onlineState.active && !(await ensureDetachedForLocalAction('analyze'))) return;
    stopReplayPlayback();
    cancelSearch();
    clearGameOverFlourish();
    gameOverSoundPlayed = false;
    BOARD.clearSelection?.();
    const cur = getViewPly();
    if (cur < moveHistory.length) {
      moveHistory = moveHistory.slice(0, cur);
    }
    replayPly = null;
    hintMoveId = null;
    mindMap = new Map();
    aiPaused = false;
    aiAwaitingStart = false;
    lastMoveId = moveHistory.length ? moveHistory[moveHistory.length - 1].moveId : null;
    clearAllMctsCaches();
    resetTelemetry();
    renderAll();
    advanceTurn();
  }

  function normMoveToken(s) {
    let t = String(s || '').trim().toLowerCase();
    t = t.replace(/_/g, ' ').replace(/\s+/g, ' ');
    t = t.replace(/[\u2013\u2014\u2212]/g, '-').replace(/\u00d7/g, 'x').replace(/\u2192/g, '->').replace(/\u2605/g, '*');
    if (t === '0-0') t = 'o-o';
    else if (t === '0-0-0') t = 'o-o-o';
    if (GAME_ID === 'chess') t = t.replace(/[+#!?]+$/g, '');
    return t;
  }

  function matchTokenToLegalMove(rawTok, st) {
    const cands = st.legalMoves.slice();
    if (st.specialBtn && !cands.includes(st.specialBtn.moveId)) cands.push(st.specialBtn.moveId);
    const nt = normMoveToken(rawTok);
    const formatted = cands.map(mv => ({ mv, nf: normMoveToken(BOARD.formatMove(mv)) }));

    for (const c of formatted) {
      if (c.nf === nt) return { ok: true, moveId: c.mv };
    }
    if (GAME_ID === 'connect4') {
      const mDigit = nt.match(/^(?:col\s*)?([1-7])$/);
      if (mDigit) {
        const want = 'col ' + mDigit[1];
        const hit = formatted.find(c => c.nf === want);
        if (hit) return { ok: true, moveId: hit.mv };
      }
    } else if (GAME_ID === 'chess') {
      const compact = nt.replace(/[-x=]/g, '');
      if (compact === 'e1g1' || compact === 'e8g8') {
        const hit = formatted.find(c => c.nf === 'o-o');
        if (hit) return { ok: true, moveId: hit.mv };
      }
      if (compact === 'e1c1' || compact === 'e8c8') {
        const hit = formatted.find(c => c.nf === 'o-o-o');
        if (hit) return { ok: true, moveId: hit.mv };
      }
      const hit = formatted.find(c => c.nf.replace(/[-x=]/g, '') === compact);
      if (hit) return { ok: true, moveId: hit.mv };
    } else if (GAME_ID === 'santorini') {
      if (st.ply < 4 && !nt.startsWith('@')) {
        const hit = formatted.find(c => c.nf === '@' + nt);
        if (hit) return { ok: true, moveId: hit.mv };
      }
      const dashTok = nt.replace('->', '-');
      const hit = formatted.find(c => c.nf.replace('->', '-') === dashTok);
      if (hit) return { ok: true, moveId: hit.mv };
    } else if (GAME_ID === 'hex9' || GAME_ID === 'hex11') {
      if (nt === 'pie') {
        const hit = formatted.find(c => c.nf === 'swap');
        if (hit) return { ok: true, moveId: hit.mv };
      }
    } else if (GAME_ID === 'go9' || GAME_ID === 'go13' || GAME_ID === 'go19' || GAME_ID === 'othello') {
      if (nt === '--') {
        const hit = formatted.find(c => c.nf === 'pass');
        if (hit) return { ok: true, moveId: hit.mv };
      }
    }
    return { ok: false };
  }

  function tokenizeTranscript(rawText) {
    let cleaned = String(rawText || '');
    cleaned = cleaned.replace(/\{[^}]*\}/g, ' ').replace(/\[[^\]]*\]/g, ' ');
    cleaned = cleaned.replace(/[,;]+/g, ' ');
    cleaned = cleaned.replace(/\bcol\s+([1-7])\b/gi, 'Col_$1');
    const rawTokens = cleaned.trim().split(/\s+/).filter(Boolean);
    const results = new Set(['1-0', '0-1', '1/2-1/2', '½-½', '½—½', '½-½', '*']);
    const out = [];
    for (const rt of rawTokens) {
      if (/^\d+\.+$/.test(rt)) continue;
      if (results.has(rt.toLowerCase())) continue;
      const stripped = rt.replace(/^\d+\.+/, '');
      if (stripped) out.push(stripped);
    }
    return out;
  }

  function loadTranscriptText(rawText, autoPlay) {
    if (!W) return { ok: false, error: 'Engine is still loading…' };
    if (isOnlineLive()) return { ok: false, error: 'Replay transcript loading is locked during a live online match.' };
    if (onlineState.active) detachToOffline();
    const tokens = tokenizeTranscript(rawText);
    if (tokens.length === 0) {
      return { ok: false, error: 'Paste at least one move to load a replay.' };
    }

    const savedHistory = moveHistory.slice();
    const savedPly = replayPly;
    stopReplayPlayback();
    cancelSearch();
    BOARD.clearSelection?.();

    const parsed = [];
    BOARD.reset();
    for (let i = 0; i < tokens.length; i++) {
      const st = BOARD.getState();
      if (st.terminal) {
        restoreSavedBoard(savedHistory, savedPly);
        return { ok: false, error: `Game already ended before move #${i + 1} (${tokens[i]}).` };
      }
      const match = matchTokenToLegalMove(tokens[i], st);
      if (!match.ok) {
        restoreSavedBoard(savedHistory, savedPly);
        return { ok: false, error: `Illegal or unrecognized move at ply ${i + 1}: ${tokens[i]}` };
      }
      const res = BOARD.playMove(match.moveId);
      if (!res || !res.ok) {
        restoreSavedBoard(savedHistory, savedPly);
        return { ok: false, error: `Failed to apply move at ply ${i + 1}: ${tokens[i]}` };
      }
      parsed.push({ moveId: match.moveId, side: st.turn, notation: res.notation });
    }

    moveHistory = parsed;
    clearAllMctsCaches();
    resetTelemetry();
    if (gameMode === 'aivsai' && !aiAwaitingStart) aiPaused = true;
    clearGameOverFlourish();
    hintMoveId = null;
    mindMap = new Map();

    if (autoPlay) {
      startReplayPlayback(true);
    } else {
      replayPly = parsed.length;
      lastMoveId = parsed[parsed.length - 1].moveId;
      BOARD.replayHistory(parsed.map(h => h.moveId));
      finishReplayPlayback();
    }
    return { ok: true, count: parsed.length };
  }

  function restoreSavedBoard(savedHistory, savedPly) {
    moveHistory = savedHistory;
    replayPly = savedPly;
    const ply = savedPly === null ? savedHistory.length : savedPly;
    BOARD.replayHistory(savedHistory.slice(0, ply).map(h => h.moveId));
    lastMoveId = ply > 0 ? savedHistory[ply - 1].moveId : null;
    renderAll();
  }

  function transcriptExampleHint() {
    const ex = {
      othello: '1. D3 C3 2. C4 E3',
      chess: '1. e2–e4 e7–e5 2. g1–f3 b8–c6',
      go9: '1. E5 C3 2. G7 PASS',
      hex9: '1. E5 SWAP 2. F5 D6',
      hex11: '1. F6 SWAP 2. G6 E7',
      connect4: '1. Col 4 Col 3 2. Col 4 Col 5',
      tak: '1. a5 e1 2. c3 Sd3',
      santorini: '1. @c3 @b4 2. @d3 @d2 3. c3→c4+c3',
    }[GAME_ID] || '1. A1 B2 2. C3';
    return `Paste moves from Copy Transcript (e.g. ${ex}).`;
  }

  async function openImportDialog() {
    if (!W || !elImportDialog || isOnlineLive()) return;
    if (onlineState.active && !(await ensureDetachedForLocalAction('import'))) return;
    stopReplayPlayback();
    elImportHint.textContent = transcriptExampleHint();
    elImportErr.textContent = '';
    elImportInput.removeAttribute('aria-invalid');
    if (moveHistory.length > 0 && !elImportInput.value.trim()) {
      elImportInput.placeholder = moveHistory.map((m, i) => (i % 2 === 0 ? `${(i >> 1) + 1}. ` : '') + m.notation).join(' ');
    }
    if (!elImportDialog.open) elImportDialog.showModal();
    elImportInput.focus();
  }

  // --- Unified Illustrated "How to Play" Modal Controller ---
  const TUT = CFG.howToPlay || null;
  let tutPage = 0;
  let tutVisited = new Set([0]);
  let tutOpen = false;
  let tutStepBtns = [];
  let tutReturnFocus = null;
  const bgSiblings = [document.querySelector('.topbar'), document.querySelector('.main-grid')].filter(Boolean);

  function setBackgroundInert(flag) {
    for (const el of bgSiblings) {
      if ('inert' in el) el.inert = flag;
      el.setAttribute('aria-hidden', flag ? 'true' : 'false');
    }
  }

  function initHowToPlayTabs() {
    if (!TUT || !TUT.pages || !TUT.pages.length) return;
    elTutStepper.innerHTML = '';
    elTutStepper.style.setProperty('--tut-cols', String(Math.min(4, TUT.pages.length)));
    tutStepBtns = TUT.pages.map((pg, idx) => {
      const b = document.createElement('button');
      b.id = `bpTutTab-${idx}`;
      b.className = 'bp-tut-step';
      b.setAttribute('role', 'tab');
      b.setAttribute('aria-controls', 'bpTutPanel');
      b.textContent = `${idx + 1}. ${pg.tab || ('Step ' + (idx + 1))}`;
      b.addEventListener('click', () => { tutPage = idx; renderHowToPlay(); });
      elTutStepper.appendChild(b);
      return b;
    });
  }

  function renderHowToPlay() {
    if (!TUT || !TUT.pages || !TUT.pages.length) return;
    const pages = TUT.pages;
    const p = pages[tutPage];
    tutVisited.add(tutPage);
    elTutEye.textContent = p.eyebrow || `How to Play ${CFG.gameDisplay} · Step ${tutPage + 1} of ${pages.length}`;
    elTutTitle.textContent = p.title;
    elTutDiag.innerHTML = p.diagram || '';
    elTutCap.textContent = p.caption || '';
    elTutCap.style.display = p.caption ? 'block' : 'none';

    let copyHtml = '';
    if (p.lead) copyHtml += `<p class="bp-tut-lead">${p.lead}</p>`;
    if (p.bullets && p.bullets.length) {
      copyHtml += '<ul class="bp-tut-list">' + p.bullets.map(b => `<li>${b}</li>`).join('') + '</ul>';
    }
    if (p.tip) {
      const tipCls = p.tipKind === 'warn' ? 'bp-tut-tip warn' : 'bp-tut-tip';
      const tipLbl = p.tipLabel || (p.tipKind === 'warn' ? '⚠ Watch Out:' : '💡 Key Tip:');
      copyHtml += `<div class="${tipCls}"><strong>${tipLbl}</strong> ${p.tip}</div>`;
    }
    elTutCopy.innerHTML = copyHtml;
    if (elTutPanel) {
      elTutPanel.setAttribute('aria-labelledby', `bpTutTab-${tutPage}`);
      elTutPanel.scrollTop = 0;
    }

    tutStepBtns.forEach((b, idx) => {
      b.className = 'bp-tut-step' + (idx === tutPage ? ' active' : (tutVisited.has(idx) ? ' visited' : ''));
      b.setAttribute('aria-selected', idx === tutPage ? 'true' : 'false');
    });

    elTutCount.textContent = `Step ${tutPage + 1} of ${pages.length}`;
    const wasPrevFocused = (document.activeElement === elTutPrev);
    elTutPrev.disabled = (tutPage === 0);
    if (elTutPrev.disabled && wasPrevFocused) elTutNext.focus();
    elTutNext.textContent = (tutPage === pages.length - 1) ? 'Start Playing!' : 'Next →';
  }

  function openHowToPlay(page = 0) {
    if (!TUT || !TUT.pages || !TUT.pages.length) return;
    tutReturnFocus = document.activeElement;
    tutPage = Math.max(0, Math.min(TUT.pages.length - 1, page));
    tutOpen = true;
    renderHowToPlay();
    setBackgroundInert(true);
    elTutBack.classList.add('open');
    elTutBack.setAttribute('aria-hidden', 'false');
    elTutClose.focus();
  }

  function closeHowToPlay() {
    if (!tutOpen) return;
    tutOpen = false;
    elTutBack.classList.remove('open');
    elTutBack.setAttribute('aria-hidden', 'true');
    setBackgroundInert(false);
    if (tutReturnFocus && tutReturnFocus !== document.body && document.contains(tutReturnFocus) && typeof tutReturnFocus.focus === 'function') {
      tutReturnFocus.focus();
    } else {
      elBtnHowToPlay.focus();
    }
  }

  if (TUT && TUT.pages && TUT.pages.length) {
    initHowToPlayTabs();
    elBtnHowToPlay.addEventListener('click', () => openHowToPlay(0));
    elTutClose.addEventListener('click', closeHowToPlay);
    elTutBack.addEventListener('click', (e) => { if (e.target === elTutBack) closeHowToPlay(); });
    elTutPrev.addEventListener('click', () => {
      if (tutPage > 0) { tutPage--; renderHowToPlay(); }
    });
    elTutNext.addEventListener('click', () => {
      if (tutPage < TUT.pages.length - 1) { tutPage++; renderHowToPlay(); }
      else closeHowToPlay();
    });
    document.addEventListener('keydown', (e) => {
      if (document.querySelector('dialog[open]')) return;
      if (tutOpen) {
        const inTabs = elTutStepper.contains(document.activeElement);
        if (e.key === 'Escape') { e.preventDefault(); e.stopImmediatePropagation(); closeHowToPlay(); }
        else if (e.key === 'ArrowRight' && tutPage < TUT.pages.length - 1) {
          e.preventDefault(); e.stopImmediatePropagation(); tutPage++; renderHowToPlay();
          if (inTabs && tutStepBtns[tutPage]) tutStepBtns[tutPage].focus();
        } else if (e.key === 'ArrowLeft' && tutPage > 0) {
          e.preventDefault(); e.stopImmediatePropagation(); tutPage--; renderHowToPlay();
          if (inTabs && tutStepBtns[tutPage]) tutStepBtns[tutPage].focus();
        } else if (e.key === 'Tab') {
          const modal = elTutBack.querySelector('.bp-tut-modal');
          const focusables = Array.from(modal.querySelectorAll('button:not(:disabled), [tabindex]:not([tabindex="-1"])'));
          if (focusables.length > 0) {
            const first = focusables[0], last = focusables[focusables.length - 1];
            if (!modal.contains(document.activeElement)) { e.preventDefault(); (e.shiftKey ? last : first).focus(); }
            else if (e.shiftKey && document.activeElement === first) { e.preventDefault(); last.focus(); }
            else if (!e.shiftKey && document.activeElement === last) { e.preventDefault(); first.focus(); }
          }
        }
      } else if (e.key === '?' && !/INPUT|TEXTAREA|SELECT/.test((document.activeElement?.tagName) || '')) {
        e.preventDefault();
        openHowToPlay(0);
      }
    });
  } else {
    elBtnHowToPlay.style.display = 'none';
  }

  // Global keyboard shortcuts for 1-turn board replay navigation
  document.addEventListener('keydown', (e) => {
    if (isOnlineLive()) return;
    if (tutOpen || document.querySelector('dialog[open]')) return;
    if (/INPUT|TEXTAREA|SELECT/.test((document.activeElement?.tagName) || '')) return;
    if (moveHistory.length === 0) return;
    if (e.key === 'ArrowLeft' && getViewPly() > 0) {
      e.preventDefault();
      goToReplayPly(getViewPly() - 1);
    } else if (e.key === 'ArrowRight' && getViewPly() < moveHistory.length) {
      e.preventDefault();
      goToReplayPly(getViewPly() + 1, { animate: true });
    } else if (e.key === 'Home' && getViewPly() > 0) {
      e.preventDefault();
      goToReplayPly(0);
    } else if (e.key === 'End' && (replayPly !== null || getViewPly() < moveHistory.length)) {
      e.preventDefault();
      jumpToLatest();
    }
  });

  function activateSidebarTab(tabName) {
    let targetTab = tabName;
    if (targetTab === 'engine' && shouldHideBuiltinEngineUI()) {
      const chatTabVisible = Boolean(elTabBtnChat && elTabBtnChat.style.display !== 'none');
      targetTab = chatTabVisible ? 'chat' : 'moves';
    }
    const btn = document.querySelector(`.tab-btn[data-tab="${targetTab}"]`);
    const pane = $('tab-' + targetTab);
    if (!btn || !pane) return;
    document.querySelectorAll('.tab-btn').forEach(b => b.classList.remove('active'));
    document.querySelectorAll('.tab-pane').forEach(p => p.classList.remove('active'));
    btn.classList.add('active');
    pane.classList.add('active');
  }

  // --- Wire UI Events ---
  elBtnBackend.addEventListener('click', () => {
    const uiEng = getUiEngine();
    if (!uiEng.ready || !isGpuCapable(uiEng)) return;
    preferGpu = !uiEng.useGpu;
    for (const eng of ENGINES) {
      if (eng.ready) {
        eng.useGpu = !!(preferGpu && isGpuCapable(eng, true));
        eng.measuredSimsPerSec = eng.useGpu
          ? (eng.cfg.defaultSpeed || 8000)
          : Math.max(80, Math.round((eng.cfg.defaultSpeed || 8000) * 0.08));
      }
    }
    syncHwBadge(uiEng);
    syncDifficultyUI();
  });

  elBtnMind.addEventListener('click', () => {
    if (!W || isFairPlayLocked()) return;
    showMind = !showMind;
    elBtnMind.classList.toggle('active', getEffectiveShowMind());
    if (getEffectiveShowMind() && mindMap.size === 0) refreshMindRoot();
    else renderAll();
  });

  if (elBtnFlip) {
    elBtnFlip.addEventListener('click', () => {
      if (!BOARD.supportsFlip) return;
      manualFlip = !manualFlip;
      playSound('ui_click');
      renderAll();
    });
  }

  if (elBtnAmbience) {
    elBtnAmbience.addEventListener('click', (e) => {
      if (e.shiftKey) {
        BP_FX.cycleTheme();
      } else {
        BP_FX.setEnabled(!BP_FX.isOn());
      }
      playSound('ui_click');
    });
  }

  elBtnSound.addEventListener('click', () => {
    soundOn = !soundOn;
    elBtnSound.classList.toggle('active', soundOn);
    if (soundOn) {
      primeAudioOnGesture();
      playSound('ui_click');
    }
  });

  $('modeGroup').querySelectorAll('.seg-btn').forEach(btn => {
    btn.addEventListener('click', async () => {
      if (!W || isOnlineLive()) return;
      if (onlineState.active) {
        if (!(await ensureDetachedForLocalAction('mode'))) return;
      } else if (btn.dataset.mode === gameMode) {
        return;
      }
      $('modeGroup').querySelectorAll('.seg-btn').forEach(b => b.classList.remove('active'));
      btn.classList.add('active');
      gameMode = btn.dataset.mode;
      manualFlip = false;
      syncSeatsFromOfflineMode(gameMode);
      aiPaused = false;
      aiAwaitingStart = (gameMode === 'aivsai');
      if (gameMode === 'aivsai') {
        getSeatDiff(1);
        getSeatDiff(2);
        uiAiSide = 1;
        selectUiEngine(dualBotIds[uiAiSide]);
      } else {
        selectUiEngine(singleBotId);
      }
      stopReplayPlayback();
      cancelSearch();
      BOARD.clearSelection?.();
      if (isMatchOver(BOARD.getState())) {
        renderAll();
        return;
      }
      renderAll();
      if (replayPly === null) advanceTurn();
    });
  });

  elBtnNew.addEventListener('click', async () => {
    if (!W || isOnlineLive()) return;
    if (onlineState.active && !(await ensureDetachedForLocalAction('new_game'))) return;
    startNewGame();
  });
  elBtnRematch.addEventListener('click', () => {
    if (!W) return;
    if (onlineState.active) {
      if (onlineState.role === 'spectator' || !onlineCtrl) return;
      const st = onlineState.rematch?.state || 'idle';
      if (st === 'opponent_disconnected') return;
      if (st === 'opponent_left') {
        clearGameOverFlourish();
        onlineCtrl.leaveRoom?.({ toOffline: true });
      } else if (st === 'outgoing') {
        onlineCtrl.cancelOutgoingRematch?.();
      } else if (st === 'incoming') {
        onlineCtrl.acceptIncomingRematch?.();
      } else {
        onlineCtrl.offerOrAcceptRematch?.(false);
      }
      return;
    }
    startNewGame();
  });
  if (elBtnRematchSwap) {
    elBtnRematchSwap.addEventListener('click', () => {
      if (!W || !onlineState.active || onlineState.role === 'spectator' || !onlineCtrl) return;
      onlineCtrl.offerOrAcceptRematch?.(true);
    });
  }
  if (elBtnRematchAlt) {
    elBtnRematchAlt.addEventListener('click', () => {
      if (!W || !onlineState.active || onlineState.role === 'spectator' || !onlineCtrl) return;
      const curSwap = Boolean(onlineState.rematch?.swapSides);
      onlineCtrl.offerOrAcceptRematch?.(!curSwap);
    });
  }
  if (elBtnRematchDecline) {
    elBtnRematchDecline.addEventListener('click', () => {
      if (!W || !onlineState.active || onlineState.role === 'spectator' || !onlineCtrl) return;
      onlineCtrl.declineIncomingRematch?.();
    });
  }
  if (elBtnGoReplay) elBtnGoReplay.addEventListener('click', () => {
    if (isOnlineLive()) return;
    startReplayPlayback(true);
  });
  $('btnDismissGo').addEventListener('click', clearGameOverFlourish);
  elBtnUndo.addEventListener('click', undoMove);
  elBtnHint.addEventListener('click', () => {
    if (!W || isFairPlayLocked()) return;
    runSearch(true, { analyzeOnly: onlineState.active || !isHumanTurn() });
  });
  elBtnPlayNow.addEventListener('click', () => { searchForceCommit = true; });
  if (elBtnPlayAi) {
    elBtnPlayAi.addEventListener('click', () => {
      if (!W || onlineState.active || gameMode !== 'aivsai' || !aiAwaitingStart) return;
      const wasFocused = (document.activeElement === elBtnPlayAi);
      aiAwaitingStart = false;
      aiPaused = false;
      playSound('ui_click');
      renderAll();
      if (wasFocused && elBtnPauseAi && elBtnPauseAi.style.display !== 'none') {
        elBtnPauseAi.focus();
      }
      advanceTurn();
    });
  }
  elBtnPauseAi.addEventListener('click', () => {
    if (!W || onlineState.active || aiAwaitingStart) return;
    aiPaused = !aiPaused;
    if (aiPaused) {
      cancelSearch();
      advanceTurn();
    } else if (!searchActive) {
      advanceTurn();
    } else {
      renderAll();
    }
  });
  elBtnSpecial.addEventListener('click', async () => {
    if (!W || !isHumanTurn()) return;
    const st = BOARD.getState();
    if (!st.specialBtn) return;
    if (onlineState.active && onlineState.matchEnded) {
      if (!(await ensureDetachedForLocalAction('branch'))) return;
    }
    const prevHist = moveHistory;
    const prevReplayPly = replayPly;
    if (replayPly !== null && !isOnlineLive()) {
      stopReplayPlayback();
      if (replayPly < moveHistory.length) moveHistory = moveHistory.slice(0, replayPly);
      replayPly = null;
      clearAllMctsCaches();
    }
    if (!commitMove(st.specialBtn.moveId, 'human') && prevReplayPly !== null) {
      moveHistory = prevHist;
      replayPly = prevReplayPly;
    }
  });

  // --- Wire Board Replay & Transcript Import Controls ---
  if (elBtnRpStart) elBtnRpStart.addEventListener('click', () => goToReplayPly(0));
  if (elBtnRpPrev) elBtnRpPrev.addEventListener('click', () => goToReplayPly(getViewPly() - 1));
  if (elBtnRpPlay) elBtnRpPlay.addEventListener('click', toggleReplayPlayback);
  if (elBtnRpNext) elBtnRpNext.addEventListener('click', () => goToReplayPly(getViewPly() + 1, { animate: true }));
  if (elBtnRpEnd) elBtnRpEnd.addEventListener('click', jumpToLatest);
  if (elBtnRpSpeed) elBtnRpSpeed.addEventListener('click', () => {
    if (isOnlineLive()) return;
    replaySpeedIdx = (replaySpeedIdx + 1) % REPLAY_SPEEDS.length;
    elBtnRpSpeed.textContent = REPLAY_SPEEDS[replaySpeedIdx].label;
  });
  if (elReplaySlider) elReplaySlider.addEventListener('input', () => {
    if (isOnlineLive()) return;
    goToReplayPly(Number(elReplaySlider.value));
  });
  if (elBtnResumeHere) elBtnResumeHere.addEventListener('click', () => { resumeFromReplay(); });
  if (elBtnRpImport) elBtnRpImport.addEventListener('click', () => { openImportDialog(); });
  if (elBtnImportMoves) elBtnImportMoves.addEventListener('click', () => { openImportDialog(); });
  elMovesList.addEventListener('click', (e) => {
    if (isOnlineLive()) return;
    const btn = e.target.closest('.mv-btn[data-ply]');
    if (!btn) return;
    goToReplayPly(Number(btn.dataset.ply));
  });

  if (elImportDialog) {
    elImportClose.addEventListener('click', () => elImportDialog.close());
    elImportDialog.addEventListener('close', () => { elImportDialog.returnValue = ''; });
    const runImport = async (autoPlay) => {
      if (isOnlineLive()) return;
      if (onlineState.active && !(await ensureDetachedForLocalAction('import'))) return;
      const res = loadTranscriptText(elImportInput.value, autoPlay);
      if (!res.ok) {
        elImportErr.textContent = res.error;
        elImportInput.setAttribute('aria-invalid', 'true');
        elImportInput.focus();
      } else {
        elImportErr.textContent = '';
        elImportInput.removeAttribute('aria-invalid');
        elImportDialog.close();
      }
    };
    elBtnImportLoadPlay.addEventListener('click', () => { runImport(true); });
    elBtnImportLoadEnd.addEventListener('click', () => { runImport(false); });
    if (!('closedBy' in HTMLDialogElement.prototype)) {
      const outside = (e) => {
        const r = elImportDialog.getBoundingClientRect();
        return e.clientX < r.left || e.clientX > r.right || e.clientY < r.top || e.clientY > r.bottom;
      };
      let pressedOutside = false;
      elImportDialog.addEventListener('pointerdown', (e) => { pressedOutside = outside(e); });
      elImportDialog.addEventListener('pointerup', (e) => { if (pressedOutside && outside(e)) elImportDialog.close(); });
    }
  }

  elSimsSlider.addEventListener('input', () => {
    const eng = getUiEngine();
    getUiDiffConfig(eng).targetSims = sliderToSims(Number(elSimsSlider.value), eng);
    syncDifficultyUI();
  });

  elScalingSvg.addEventListener('click', (e) => {
    const eng = getUiEngine();
    const rect = elScalingSvg.getBoundingClientRect();
    const xRel = (e.clientX - rect.left) / rect.width;
    const padL = 32 / 340, padR = 10 / 340;
    const t = Math.max(0, Math.min(1, (xRel - padL) / (1 - padL - padR)));
    getUiDiffConfig(eng).targetSims = sliderToSims(t * 1000, eng);
    syncDifficultyUI();
  });

  elSolverPills.addEventListener('click', (e) => {
    const btn = e.target.closest('.solver-pill');
    if (!btn) return;
    getUiDiffConfig().solverMode = Number(btn.dataset.solver);
    syncDifficultyUI();
  });

  document.querySelectorAll('.tab-btn').forEach(btn => {
    btn.addEventListener('click', () => {
      activateSidebarTab(btn.dataset.tab);
    });
  });

  if (elChatForm) {
    // Prevent native form navigation even before boardpack_online.js attaches its handler
    elChatForm.addEventListener('submit', (e) => { e.preventDefault(); });
  }

  $('btnCopyMoves').addEventListener('click', async () => {
    if (moveHistory.length === 0) {
      setStatus('No moves to copy yet.', searchActive);
      return;
    }
    const txt = moveHistory.map((m, i) => (i % 2 === 0 ? `${(i >> 1) + 1}. ` : '') + m.notation).join(' ');
    let copied = false;
    if (navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
      try { await navigator.clipboard.writeText(txt); copied = true; } catch (_) {}
    }
    if (!copied) {
      try {
        const ta = document.createElement('textarea');
        ta.value = txt;
        ta.setAttribute('readonly', '');
        ta.style.cssText = 'position:fixed;top:-9999px;left:-9999px;opacity:0;';
        document.body.appendChild(ta);
        ta.select();
        copied = document.execCommand('copy');
        ta.remove();
      } catch (_) {}
    }
    setStatus(copied ? 'Move transcript copied to clipboard.' : 'Clipboard blocked — copy directly from the Moves list.', searchActive);
  });

  $('btnParity').addEventListener('click', async () => {
    if (!W || searchActive || isFairPlayLocked()) return;
    const eng = getUiEngine();
    if (!eng.ready) {
      elParityOut.textContent = `Initializing ${eng.label}…`;
      elParityOut.className = 'parity-out visible';
      try {
        await ensureEngineReady(eng);
        if (uiEngineId === eng.id) syncHwBadge(eng);
      } catch (e) {
        elParityOut.textContent = `Init error (${eng.label}): ${e?.message || e}`;
        elParityOut.className = 'parity-out visible warn';
        return;
      }
    }
    if (!isGpuCapable(eng)) {
      elParityOut.textContent = eng.gpuContextLost
        ? `${eng.label}: WebGL2 context lost by browser — running on WASM SIMD CPU.`
        : `${eng.label}: WebGL2 unavailable — running on WASM SIMD CPU.`;
      elParityOut.className = 'parity-out visible warn';
      return;
    }
    syncEngineToBoard(eng);
    const res = BOARD.runParityTest(eng.gpu, eng.W);
    if (eng.gpu && eng.gpu.gl && typeof eng.gpu.gl.isContextLost === 'function' && eng.gpu.gl.isContextLost()) {
      handleGpuContextLost(eng);
      elParityOut.textContent = `${eng.label}: WebGL2 context lost by browser — switched to WASM SIMD CPU.`;
      elParityOut.className = 'parity-out visible warn';
      return;
    }
    elParityOut.textContent = (HAS_MULTI_ENGINES ? `[${eng.label}] ` : '') + res.summary;
    elParityOut.className = 'parity-out visible' + (res.pass ? '' : ' warn');
  });

  // --- Boot Primary WASM + Unpack Weights + Init WebGL2 (Extra engines boot lazily on demand!) ---
  await ensureEngineReady(ENGINES[0]);
  W = ENGINES[0].W;
  syncHwBadge(ENGINES[0]);
  buildPresets();
  syncDifficultyUI();
  syncBotPickerUI();

  // Init physical board adapter (always bound to primary canonical WASM W for rules & stateHash!)
  BOARD.init(W, CFG, $('boardMount'), {
    isHumanTurn,
    onHumanMove: async (mv) => {
      if (!W || !isHumanTurn()) return;
      if (onlineState.active && onlineState.matchEnded) {
        if (!(await ensureDetachedForLocalAction('branch'))) return;
      }
      const prevHist = moveHistory;
      const prevReplayPly = replayPly;
      if (replayPly !== null && !isOnlineLive()) {
        stopReplayPlayback();
        if (replayPly < moveHistory.length) moveHistory = moveHistory.slice(0, replayPly);
        replayPly = null;
        clearAllMctsCaches();
      }
      if (!commitMove(mv, 'human') && prevReplayPly !== null) {
        moveHistory = prevHist;
        replayPly = prevReplayPly;
      }
    },
    requestRender: renderAll,
    onRulesChanged: () => {
      if (!W || isOnlineLive()) return;
      if (searchActive) cancelSearch();
      clearAllMctsCaches();
      const stNow = BOARD.getState();
      if (stNow.terminal) {
        elGoTitle.textContent = stNow.goTitle;
        elGoScore.textContent = stNow.goScore;
        elGoSub.textContent = stNow.goSub;
        setStatus(`${stNow.goTitle} · ${stNow.goScore}`, false);
      }
      renderAll();
    },
    showGameOver: () => {
      const stNow = BOARD.getState();
      if (!stNow.terminal) return;
      elGoTitle.textContent = stNow.goTitle;
      elGoScore.textContent = stNow.goScore;
      elGoSub.textContent = stNow.goSub;
      setStatus(`${stNow.goTitle} · ${stNow.goScore}`, false);
      elGoOverlay.classList.add('visible');
    },
    openHowToPlay,
    playSound,
    fx: BP_FX,
  });

  // --- Online Multiplayer Host API & Lazy-Loading Bridge (./boardpack_online.js) ---
  function applyOnlineState(patch = {}) {
    if (!patch || typeof patch !== 'object') return;
    const prevSeat = onlineState.mySeat;
    const prevMatchId = onlineState.matchId;
    const wasActive = onlineState.active;

    if (patch.active !== undefined) onlineState.active = !!patch.active;
    if (patch.role !== undefined) onlineState.role = patch.role;
    if (patch.assignedSeat !== undefined) onlineState.mySeat = Number(patch.assignedSeat) || 0;
    if (patch.mySeat !== undefined) onlineState.mySeat = Number(patch.mySeat) || 0;
    if (patch.isHost !== undefined) onlineState.isHost = !!patch.isHost;
    if (patch.policy !== undefined) onlineState.policy = patch.policy === 'open' ? 'open' : 'fair';
    if (patch.allowSpectators !== undefined) onlineState.allowSpectators = !!patch.allowSpectators;
    if (patch.spectatorCount !== undefined) {
      onlineState.spectatorCount = Math.max(0, Number(patch.spectatorCount) || 0);
      onlineState.hasExplicitSpectatorCount = true;
    }
    if (patch.matchEnded !== undefined) onlineState.matchEnded = !!patch.matchEnded;
    if (patch.endInfo !== undefined) onlineState.endInfo = patch.endInfo;
    if (patch.canAct !== undefined) onlineState.canAct = !!patch.canAct;
    if (patch.roomId !== undefined) onlineState.roomId = String(patch.roomId || '');
    if (patch.matchId !== undefined) onlineState.matchId = patch.matchId;
    if (patch.stateEpoch !== undefined) onlineState.stateEpoch = patch.stateEpoch;
    if (patch.timed !== undefined) onlineState.timed = !!patch.timed;
    if (patch.clocks !== undefined) onlineState.clocks = patch.clocks;
    if (patch.rematch !== undefined) onlineState.rematch = patch.rematch;
    if (patch.goRules !== undefined) {
      onlineState.goRules = patch.goRules || null;
      if (onlineState.goRules && typeof BOARD.setRuleMode === 'function') {
        BOARD.setRuleMode(onlineState.goRules, { silent: true, force: true });
      }
    }

    if (onlineState.active) {
      if (patch.seats !== undefined) {
        applySeatsPayload(patch.seats);
      } else if (!wasActive || prevSeat !== onlineState.mySeat) {
        if (!onlineState.hasExplicitSeats) applySeatsPayload(null);
      }
      setElVisible(elOnlineMatchBar, true, 'flex');
      setElVisible(elTabBtnChat, true, 'inline-flex');
      if (!wasActive || prevSeat !== onlineState.mySeat) {
        manualFlip = false;
      }
      if (!onlineState.matchEnded) {
        if (elImportDialog && elImportDialog.open) elImportDialog.close();
        if (replayPlaying || replayPly !== null) {
          stopReplayPlayback();
          replayPly = null;
          BOARD.replayHistory(moveHistory.map(h => h.moveId));
          lastMoveId = moveHistory.length ? moveHistory[moveHistory.length - 1].moveId : null;
        }
      }
      if (isFairPlayLocked()) {
        if (searchActive) cancelSearch();
        hintMoveId = null;
        mindMap = new Map();
      }
    } else if (wasActive) {
      detachToOffline();
      return;
    }
    if (!wasActive && onlineState.active) {
      selectUiEngine(onlineBotId);
      activateSidebarTab('chat');
    }
    renderAll();
    if (wasActive && onlineState.active && !onlineState.matchEnded &&
        (prevMatchId !== onlineState.matchId || prevSeat !== onlineState.mySeat)) {
      syncOnlineTurnStatus(BOARD.getState());
    }
  }

  function applyOnlineSnapshot(snap = {}) {
    if (!W || !snap || typeof snap !== 'object') {
      return { ok: false, ply: moveHistory.length, stateHash: getCanonicalStateHash() };
    }
    stopReplayPlayback();
    replayPly = null;
    cancelSearch();
    if (elImportDialog && elImportDialog.open) elImportDialog.close();
    clearGameOverFlourish();
    gameOverSoundPlayed = false;
    matchEndPresented = false;
    BOARD.clearSelection?.();

    const assignedSeat = (snap.assignedSeat !== undefined)
      ? (Number(snap.assignedSeat) || 0)
      : ((snap.mySeat !== undefined) ? (Number(snap.mySeat) || 0) : onlineState.mySeat);
    const role = snap.role || (assignedSeat === 0 ? 'spectator' : 'player');

    applyOnlineState({
      active: snap.active !== undefined ? !!snap.active : true,
      role,
      mySeat: assignedSeat,
      isHost: snap.isHost !== undefined ? !!snap.isHost : onlineState.isHost,
      policy: snap.policy !== undefined ? snap.policy : onlineState.policy,
      allowSpectators: snap.allowSpectators !== undefined ? snap.allowSpectators : onlineState.allowSpectators,
      spectatorCount: snap.spectatorCount,
      roomId: snap.roomId !== undefined ? snap.roomId : onlineState.roomId,
      matchId: snap.matchId !== undefined ? snap.matchId : onlineState.matchId,
      stateEpoch: snap.stateEpoch !== undefined ? snap.stateEpoch : onlineState.stateEpoch,
      canAct: snap.canAct !== undefined ? !!snap.canAct : true,
      clocks: snap.clocks !== undefined ? snap.clocks : onlineState.clocks,
      timed: snap.timed !== undefined ? !!snap.timed : !!(snap.clockCfg && snap.clockCfg.baseMs > 0),
      matchEnded: !!(snap.matchEnded || snap.matchEnd || snap.endInfo),
      endInfo: snap.endInfo || snap.matchEnd || null,
      goRules: snap.goRules !== undefined ? snap.goRules : onlineState.goRules,
      seats: snap.seats,
    });

    if (onlineState.goRules && typeof BOARD.setRuleMode === 'function') {
      BOARD.setRuleMode(onlineState.goRules, { silent: true, force: true });
    }

    const rawHist = Array.isArray(snap.moveHistory)
      ? snap.moveHistory
      : (Array.isArray(snap.moves) ? snap.moves : []);
    const rebuilt = [];
    BOARD.reset();
    for (let i = 0; i < rawHist.length; i++) {
      const item = rawHist[i];
      const mv = (typeof item === 'number') ? item : (item && item.moveId);
      if (!Number.isInteger(mv)) break;
      const stBefore = BOARD.getState();
      const res = BOARD.playMove(mv);
      if (!res || !res.ok) break;
      const notation = (item && typeof item === 'object' && typeof item.notation === 'string' && item.notation)
        ? item.notation
        : res.notation;
      rebuilt.push({ moveId: mv, side: stBefore.turn, notation });
    }
    // Replay cleanly via replayHistory so adapters snap without queued multi-ply animations
    BOARD.replayHistory(rebuilt.map(h => h.moveId));
    moveHistory = rebuilt;
    lastMoveId = moveHistory.length > 0 ? moveHistory[moveHistory.length - 1].moveId : null;
    hintMoveId = null;
    mindMap = new Map();
    clearAllMctsCaches();
    resetTelemetry();

    let stAfter = BOARD.getState();
    if (stAfter.terminal) {
      if (BOARD.onTerminal) {
        BOARD.onTerminal();
        stAfter = BOARD.getState();
      }
      onlineState.matchEnded = true;
      snapEvalForTerminalState(stAfter);
    }
    renderAll();
    syncOnlineTurnStatus(stAfter);
    if (!isMatchOver(stAfter) && !stAfter.autoPass && shouldAutoRefreshEval()) {
      refreshMindRoot();
    }
    return {
      ok: true,
      ply: moveHistory.length,
      stateHash: getCanonicalStateHash(),
      state: stAfter,
    };
  }

  function applyRemoteMove(mv, meta = {}) {
    if (!W || !Number.isInteger(mv)) {
      return { ok: false, reason: 'invalid_move_id', ply: moveHistory.length, stateHash: getCanonicalStateHash() };
    }
    const pre = BOARD.getState();
    const src = (pre.autoPass && mv === -1) ? 'autopass' : 'remote';
    const side = pre.turn;
    const ok = commitMove(mv, src, meta);
    const post = BOARD.getState();
    const lastEntry = moveHistory.length > 0 ? moveHistory[moveHistory.length - 1] : null;
    return {
      ok,
      moveId: mv,
      side,
      notation: ok && lastEntry ? lastEntry.notation : '',
      ply: moveHistory.length,
      turn: post.turn,
      terminal: post.terminal,
      winner: post.winner,
      stateHash: getCanonicalStateHash(),
      state: post,
    };
  }

  function applyTakeback(targetPly) {
    if (!W) return { ok: false, ply: moveHistory.length, stateHash: getCanonicalStateHash() };
    const clamped = Math.max(0, Math.min(moveHistory.length, Number.isInteger(targetPly) ? targetPly : (Number(targetPly) || 0)));
    stopReplayPlayback();
    replayPly = null;
    cancelSearch();
    clearGameOverFlourish();
    gameOverSoundPlayed = false;
    matchEndPresented = false;
    onlineState.matchEnded = false;
    onlineState.endInfo = null;
    onlineState.rematch = null;
    BOARD.clearSelection?.();
    moveHistory = moveHistory.slice(0, clamped);
    BOARD.replayHistory(moveHistory.map(h => h.moveId));
    lastMoveId = moveHistory.length > 0 ? moveHistory[moveHistory.length - 1].moveId : null;
    hintMoveId = null;
    mindMap = new Map();
    clearAllMctsCaches();
    resetTelemetry();
    playSound('undo');
    renderAll();
    const stNow = BOARD.getState();
    syncOnlineTurnStatus(stNow);
    if (!stNow.terminal && !stNow.autoPass && shouldAutoRefreshEval()) {
      refreshMindRoot();
    }
    return {
      ok: true,
      ply: moveHistory.length,
      stateHash: getCanonicalStateHash(),
      state: stNow,
    };
  }

  function applyMatchEnd(endInfo = {}) {
    if (!W) return;
    const info = (endInfo && typeof endInfo === 'object') ? endInfo : {};
    cancelSearch();
    BOARD.clearSelection?.();

    // Roll back any optimistic Guest move if authoritative finalPly is earlier
    if (Number.isInteger(info.finalPly) && info.finalPly >= 0 && info.finalPly < moveHistory.length) {
      moveHistory = moveHistory.slice(0, info.finalPly);
      BOARD.replayHistory(moveHistory.map(h => h.moveId));
      lastMoveId = moveHistory.length > 0 ? moveHistory[moveHistory.length - 1].moveId : null;
      clearAllMctsCaches();
    }

    const alreadyPresented = matchEndPresented;
    matchEndPresented = true;
    onlineState.matchEnded = true;
    if (info.clocks !== undefined) onlineState.clocks = info.clocks;
    if (info.stateEpoch !== undefined) onlineState.stateEpoch = info.stateEpoch;

    const st = BOARD.getState();
    const rawWinner = (info.winner === 0 || info.winner === 1 || info.winner === 2)
      ? info.winner
      : (st.terminal ? (st.winner === 3 ? 0 : st.winner) : 0);
    const winner = (rawWinner === 1 || rawWinner === 2) ? rawWinner : 0;
    const mySide = (onlineState.role === 'player') ? onlineState.mySeat : 0;
    const reason = String(info.reason || (st.terminal ? 'terminal' : 'match_end'));
    const p1Desc = `${seats[1].label} (${CFG.p1Label})`;
    const p2Desc = `${seats[2].label} (${CFG.p2Label})`;

    let goTitle = info.title || '';
    let goScore = info.scoreText !== undefined ? String(info.scoreText || '') : '';
    let goSub = info.sub || '';

    if (reason === 'resign') {
      if (!goTitle) {
        goTitle = winner === 0
          ? 'Match Aborted'
          : (mySide > 0 ? (winner === mySide ? 'Victory by Resignation' : 'Resigned') : `${winner === 1 ? CFG.p1Label : CFG.p2Label} Wins`);
      }
      if (!goScore) goScore = winner === 1 ? '1 – 0' : (winner === 2 ? '0 – 1' : '—');
      if (!goSub) goSub = winner === 1 ? `${p2Desc} resigned.` : (winner === 2 ? `${p1Desc} resigned.` : 'Match ended.');
    } else if (reason === 'clock_flag') {
      if (!goTitle) {
        goTitle = mySide > 0
          ? (winner === mySide ? 'Victory on Time' : 'Flagged on Time')
          : `${winner === 1 ? CFG.p1Label : CFG.p2Label} Wins on Time`;
      }
      if (!goScore) goScore = winner === 1 ? '1 – 0 · Time' : (winner === 2 ? '0 – 1 · Time' : 'Time');
      if (!goSub) goSub = winner === 1 ? `${p2Desc} ran out of time.` : `${p1Desc} ran out of time.`;
    } else if (reason === 'draw_agreement' || reason === 'draw_agreed') {
      if (!goTitle) goTitle = 'Draw by Agreement';
      if (!goScore) goScore = '½ – ½';
      if (!goSub) goSub = 'Both players agreed to a draw.';
    } else if (reason === 'abandon' || reason === 'abandoned' || reason === 'abort' || reason === 'first_move_abort') {
      if (!goTitle) goTitle = winner === 0 ? 'Match Aborted' : `${winner === 1 ? CFG.p1Label : CFG.p2Label} Wins by Abandonment`;
      if (!goScore) goScore = winner === 1 ? '1 – 0' : (winner === 2 ? '0 – 1' : 'Aborted');
      if (!goSub) goSub = winner === 0 ? 'No opening move was played within 30 seconds.' : 'Opponent disconnected and ran out of time.';
    } else if (st.terminal) {
      if (!goTitle) goTitle = st.goTitle;
      if (!goScore) goScore = st.goScore;
      if (!goSub) goSub = st.goSub;
    } else {
      if (!goTitle) goTitle = winner === 0 ? 'Match Drawn' : `${winner === 1 ? CFG.p1Label : CFG.p2Label} Wins`;
    }

    onlineState.endInfo = Object.assign({}, info, { winner, title: goTitle, scoreText: goScore, sub: goSub });
    elGoTitle.textContent = goTitle;
    elGoScore.textContent = goScore;
    elGoSub.textContent = goSub;

    const outcome = winner === 0 ? 'draw' : ((mySide === 0 || winner === mySide) ? 'win' : 'loss');
    if (!alreadyPresented) {
      triggerGameOverFlourish(outcome, mySide);
      elGoOverlay.classList.add('visible');
      if (!gameOverSoundPlayed) {
        gameOverSoundPlayed = true;
        playSound(outcome, { delay: 0.18 });
      }
    }

    setStatus(`${goTitle}${goScore ? ' · ' + goScore : ''} — Replay & local analysis unlocked`, false);
    if (st.terminal) {
      snapEvalForTerminalState(st);
    }
    renderAll();
    if (!st.terminal && !st.autoPass && shouldAutoRefreshEval()) {
      refreshMindRoot();
    }
  }

  function applyRematchStart(snap = null) {
    if (!W) return;
    if (elImportDialog && elImportDialog.open) elImportDialog.close();
    stopReplayPlayback();
    replayPly = null;
    cancelSearch();
    clearGameOverFlourish();
    gameOverSoundPlayed = false;
    matchEndPresented = false;
    BOARD.clearSelection?.();
    manualFlip = false;
    onlineState.matchEnded = false;
    onlineState.endInfo = null;
    onlineState.rematch = null;

    if (snap && typeof snap === 'object') {
      applyOnlineSnapshot(Object.assign({}, snap, { matchEnded: false, endInfo: null, matchEnd: null }));
      return;
    }

    if (onlineState.goRules && typeof BOARD.setRuleMode === 'function') {
      BOARD.setRuleMode(onlineState.goRules, { silent: true, force: true });
    }
    BOARD.reset();
    clearAllMctsCaches();
    moveHistory = [];
    lastMoveId = null;
    hintMoveId = null;
    mindMap = new Map();
    resetTelemetry();
    renderAll();
    const stNow = BOARD.getState();
    syncOnlineTurnStatus(stNow);
    if (!stNow.autoPass && shouldAutoRefreshEval()) {
      refreshMindRoot();
    }
  }

  function detachToOffline() {
    const wasActive = onlineState.active;
    if (wasActive) cancelSearch();
    matchEndPresented = false;
    onlineState = createDefaultOnlineState();
    syncSeatsFromOfflineMode(gameMode);
    if (gameMode === 'aivsai') {
      aiAwaitingStart = true;
      aiPaused = false;
    }

    setElVisible(elOnlineMatchBar, false);
    setElVisible(elOnlineOfferBanner, false);
    setElVisible(elSpectatorPill, false);
    setElVisible(elClockP1, false);
    setElVisible(elClockP2, false);
    setElVisible(elSeatBadgeP1, false);
    setElVisible(elSeatBadgeP2, false);
    setElVisible(elTabBtnChat, false);
    setElVisible(elChatUnreadBadge, false);
    setElVisible(elOnlineChatUnreadBadge, false);
    if (elAppShell) {
      elAppShell.classList.remove('online-hide-builtin-engine');
      elAppShell.classList.remove('online-hide-difficulty');
    }

    if (elTabChat && elTabChat.classList.contains('active')) {
      activateSidebarTab('engine');
    }
    selectUiEngine(gameMode === 'aivsai' ? dualBotIds[uiAiSide] : singleBotId);
    renderAll();
  }

  function getDifficultyInfo(engineId = null) {
    const eng = getEngineById(engineId || onlineBotId);
    const cal = eng.cal;
    let matched = null;
    const presets = cal.presets.map((pr) => {
      const proj = projectStrength(pr.sims, pr.solver, cal);
      const active = (pr.sims === eng.targetSims && pr.solver === eng.solverMode);
      if (active) matched = pr;
      return {
        id: pr.id,
        name: pr.name,
        shortText: proj.shortText,
        badgeText: proj.badgeText,
        elo: proj.elo,
        sims: pr.sims,
        solver: pr.solver,
        desc: pr.desc,
      };
    });
    const curProj = projectStrength(eng.targetSims, eng.solverMode, cal);
    return {
      engineId: eng.id,
      engineLabel: eng.label,
      presets,
      currentPresetId: matched ? matched.id : null,
      currentLabel: matched ? matched.name : `Custom (${fmtSims(eng.targetSims)})`,
      currentShort: matched ? matched.name : 'Custom',
      currentElo: curProj.elo,
      targetSims: eng.targetSims,
      solverMode: eng.solverMode,
      simsText: fmtSims(eng.targetSims),
    };
  }

  function setDifficultyPreset(engineId, presetId) {
    const eng = getEngineById(engineId || onlineBotId);
    const pr = eng.cal.presets.find((p) => p.id === presetId);
    if (!pr) return getDifficultyInfo(eng.id);
    eng.targetSims = pr.sims;
    eng.solverMode = pr.solver;
    onlineBotId = eng.id;
    if (!isOfflineAiVsAi()) selectUiEngine(eng.id);
    return getDifficultyInfo(eng.id);
  }

  function openChatTab(opts = null) {
    activateSidebarTab('chat');
    if (opts && opts.silent) return;
    const card = elTabBtnChat?.closest?.('.card');
    if (card && typeof card.scrollIntoView === 'function') {
      try { card.scrollIntoView({ behavior: 'smooth', block: 'nearest' }); } catch (_) {}
    }
    if (elChatInput && !elChatInput.disabled) {
      try { elChatInput.focus({ preventScroll: true }); } catch (_) {}
    }
  }

  async function runBuiltInAiMove(maxThinkMs, engineId = null) {
    const eng = getEngineById(engineId || onlineBotId);
    const budget = (maxThinkMs && maxThinkMs > 0)
      ? maxThinkMs
      : Math.max(4500, Math.min(20000, Math.round(eng.targetSims * 2.5)));
    return await runSearch(false, { maxThinkMs: budget, returnMove: true, engineId: eng.id });
  }

  function buildOnlineHostApi() {
    return {
      CFG,
      W,
      BOARD,
      GAME_ID,
      getBuiltinEngines: () => ENGINES.map(e => ({ id: e.id, label: e.label })),
      getSelectedOnlineEngine: () => onlineBotId,
      setSelectedOnlineEngine: (id) => {
        const eng = getEngineById(id);
        onlineBotId = eng.id;
        if (!isOfflineAiVsAi()) selectUiEngine(eng.id);
        ensureEngineReady(eng).then(() => { if (uiEngineId === eng.id) syncHwBadge(eng); }).catch(() => {});
        return eng.id;
      },
      getDifficultyInfo,
      setDifficultyPreset,
      openChatTab,
      dom: {
        btnOnline: elBtnOnline,
        btnFlip: elBtnFlip,
        clockP1: elClockP1,
        clockP2: elClockP2,
        spectatorPill: elSpectatorPill,
        seatBadgeP1: elSeatBadgeP1,
        seatBadgeP2: elSeatBadgeP2,
        onlineMatchBar: elOnlineMatchBar,
        onlineBarInfo: elOnlineBarInfo,
        btnOnlineChat: elBtnOnlineChat,
        onlineChatUnreadBadge: elOnlineChatUnreadBadge,
        btnOnlineInvite: elBtnOnlineInvite,
        btnOnlineTakeback: elBtnOnlineTakeback,
        btnOnlineDraw: elBtnOnlineDraw,
        btnOnlineResign: elBtnOnlineResign,
        btnOnlineLeave: elBtnOnlineLeave,
        onlineOfferBanner: elOnlineOfferBanner,
        tabBtnChat: elTabBtnChat,
        chatUnreadBadge: elChatUnreadBadge,
        tabChat: elTabChat,
        chatModeNote: elChatModeNote,
        chatChanBar: elChatChanBar,
        btnChatMute: elBtnChatMute,
        chatMessages: elChatMessages,
        chatForm: elChatForm,
        chatInput: elChatInput,
        btnChatSend: elBtnChatSend,
        modalMount: elModalMount,
      },
      getGameState: () => BOARD.getState(),
      getGoRules: () => (typeof BOARD.getRuleMode === 'function' ? BOARD.getRuleMode() : null),
      setGoRules: (r) => { if (typeof BOARD.setRuleMode === 'function') BOARD.setRuleMode(r, { silent: true, force: true }); },
      getStateHash: () => getCanonicalStateHash(),
      getMoveHistory: () => moveHistory.map(h => ({ moveId: h.moveId, side: h.side, notation: h.notation })),
      getReplayState: () => ({
        replayPly,
        viewPly: getViewPly(),
        totalPlies: moveHistory.length,
        replayPlaying,
        isReplaying: replayPly !== null || replayPlaying,
      }),
      formatMove: (mv) => BOARD.formatMove(mv),
      playSound: (kind, meta) => playSound(kind, meta),
      setStatus: (msg, thinking = false) => setStatus(msg, thinking),
      renderAll: () => renderAll(),
      applyOnlineState,
      applyOnlineSnapshot,
      applyRemoteMove,
      applyTakeback,
      applyMatchEnd,
      applyRematchStart,
      detachToOffline,
      runBuiltInAiMove,
    };
  }

  function showFileProtocolNotice() {
    const msg = 'Online mode requires HTTP or HTTPS (GitHub Pages or a local static web server); offline AI and replays work normally.';
    setStatus(msg, false);
    if (!elModalMount) return;
    let dlg = document.getElementById('bpFileProtoDialog');
    if (!dlg) {
      dlg = document.createElement('dialog');
      dlg.id = 'bpFileProtoDialog';
      dlg.innerHTML = [
        '<div class="bp-tut-head">',
        '  <div>',
        '    <div class="bp-tut-eyebrow">Local File Security Boundary</div>',
        '    <h2 class="bp-tut-title">Online Mode Requires Web Hosting</h2>',
        '  </div>',
        '  <button type="button" class="bp-tut-close" data-close-file-dlg aria-label="Close notice">✕</button>',
        '</div>',
        '<div class="bp-tut-copy" style="margin-bottom:12px;">',
        '  <p class="bp-tut-lead" style="margin-bottom:6px;">Browsers block loading companion WebAssembly networking modules when a standalone HTML file is opened directly from disk.</p>',
        '  <p style="font-size:0.82rem;color:var(--cream-muted);line-height:1.5;">Open this folder through <strong>GitHub Pages</strong> or a local static server over <strong>HTTP or HTTPS</strong> to host, join, or spectate encrypted online rooms. Offline neural AI, Spinor Mind, and transcript replays continue working 100% locally.</p>',
        '</div>',
        '<div style="display:flex;justify-content:flex-end;">',
        '  <button type="button" class="btn compact primary" data-close-file-dlg>Got It</button>',
        '</div>',
      ].join('\n');
      dlg.querySelectorAll('[data-close-file-dlg]').forEach(b => {
        b.addEventListener('click', () => dlg.close());
      });
      elModalMount.appendChild(dlg);
    }
    if (!dlg.open) dlg.showModal();
  }

  function ensureOnlineModuleLoaded() {
    if (onlineCtrl) return Promise.resolve(onlineCtrl);
    if (onlineLoadPromise) return onlineLoadPromise;

    onlineLoadPromise = new Promise((resolve) => {
      const finishAttach = async () => {
        if (!window.BoardPackOnline || typeof window.BoardPackOnline.attach !== 'function') {
          onlineLoadPromise = null;
          setStatus('Online module did not expose BoardPackOnline.attach — offline play remains active.', false);
          resolve(null);
          return;
        }
        try {
          onlineCtrl = await window.BoardPackOnline.attach(buildOnlineHostApi());
          resolve(onlineCtrl || null);
        } catch (err) {
          onlineLoadPromise = null;
          setStatus(`Online module failed to initialize: ${err && err.message ? err.message : String(err)}`, false);
          resolve(null);
        }
      };

      if (window.BoardPackOnline && typeof window.BoardPackOnline.attach === 'function') {
        finishAttach();
        return;
      }

      setStatus('Loading encrypted online multiplayer module…', true);
      const sc = document.createElement('script');
      sc.src = './boardpack_online.js';
      sc.async = true;
      sc.onload = () => { finishAttach(); };
      sc.onerror = () => {
        sc.remove();
        onlineLoadPromise = null;
        setStatus('Online companion module (boardpack_online.js) not found alongside this page — offline play remains active.', false);
        resolve(null);
      };
      document.head.appendChild(sc);
    });
    return onlineLoadPromise;
  }

  function hasSavedOnlineSession() {
    try {
      if (sessionStorage.getItem('bp_online_session_v1_' + GAME_ID)) return true;
      for (let i = 0; i < sessionStorage.length; i++) {
        const k = sessionStorage.key(i);
        if (k && k.startsWith('bp_online_session_v1')) return true;
      }
    } catch (_) {}
    return false;
  }

  if (elBtnOnline) {
    elBtnOnline.addEventListener('click', async () => {
      playSound('ui_click');
      if (location.protocol === 'file:') {
        showFileProtocolNotice();
        return;
      }
      const ctrl = await ensureOnlineModuleLoaded();
      if (ctrl && typeof ctrl.openLobby === 'function') {
        ctrl.openLobby();
      }
    });
  }

  syncSeatsFromOfflineMode(gameMode);
  renderAll();
  advanceTurn();

  // Auto-attach online module on #join= invite link or active sessionStorage recovery (ZERO auto-connect!)
  const hasInviteHash = typeof location !== 'undefined' && typeof location.hash === 'string' && location.hash.startsWith('#join=');
  if (hasInviteHash || hasSavedOnlineSession()) {
    if (typeof location !== 'undefined' && location.protocol === 'file:') {
      if (hasInviteHash) {
        setStatus('Online invite link detected — serve over HTTP or HTTPS to join encrypted online rooms.', false);
      }
    } else {
      ensureOnlineModuleLoaded();
    }
  }
})();
