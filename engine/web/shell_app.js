// =============================================================================
// BoardPack :: Unified Tabletop Controller (WebGL2 + WASM MCTS + Calibration)
// Boots from window.__BP_BOOT = { cfg, wasmBytes, weightsBytes }
// Works seamlessly across Othello, Chess, Go 9x9, Hex 9x9, and Hex 11x11!
// =============================================================================
(async () => {
  const BOOT = window.__BP_BOOT;
  if (!BOOT) throw new Error('Missing __BP_BOOT payload');
  const CFG = BOOT.cfg;
  const CAL = CFG.calibration;
  const BOARD = window.BoardAdapter;

  // --- DOM Handles ---
  const $ = (id) => document.getElementById(id);
  const elHwDot = $('hwDot'), elHwLabel = $('hwLabel'), elGpuShort = $('gpuShort');
  const elBtnHowToPlay = $('btnHowToPlay');
  const elTutBack = $('bpTutBackdrop'), elTutEye = $('bpTutEye'), elTutTitle = $('bpTutTitle');
  const elTutStepper = $('bpTutStepper'), elTutPanel = $('bpTutPanel'), elTutDiag = $('bpTutDiag'), elTutCap = $('bpTutCap');
  const elTutCopy = $('bpTutCopy'), elTutCount = $('bpTutCount');
  const elTutPrev = $('bpTutPrev'), elTutNext = $('bpTutNext'), elTutClose = $('bpTutClose');
  const elBtnBackend = $('btnBackend'), elBtnMind = $('btnMind'), elBtnSound = $('btnSound');
  const elBadgeP1 = $('badgeP1'), elBadgeP2 = $('badgeP2');
  const elNameP1 = $('nameP1'), elNameP2 = $('nameP2');
  const elRoleP1 = $('roleP1'), elRoleP2 = $('roleP2');
  const elScoreP1 = $('scoreP1'), elScoreP2 = $('scoreP2');
  const elEvalBarP1 = $('evalBarP1'), elEvalLabel = $('evalLabel');
  const elStatusDot = $('statusDot'), elStatusMsg = $('statusMsg'), elThinkProg = $('thinkProgress');
  const elBtnSpecial = $('btnSpecial'), elBtnPlayNow = $('btnPlayNow'), elBtnPauseAi = $('btnPauseAi');
  const elMetaTag = $('boardMetaTag'), elBtnUndo = $('btnUndo'), elBtnHint = $('btnHint');
  const elPresetGrid = $('presetGrid'), elPresetTag = $('presetTag');
  const elProjEg = $('projEg'), elProjDesc = $('projDesc'), elProjElo = $('projElo'), elProjEta = $('projEta');
  const elSimsSlider = $('simsSlider'), elSimsReadout = $('simsReadout'), elScalingSvg = $('scalingSvg');
  const elSolverPills = $('solverPills');
  const elStatSpeed = $('statSpeed'), elStatMargin = $('statMargin'), elStatTree = $('statTree'), elStatSolver = $('statSolver');
  const elPvStrip = $('pvStrip'), elFusionStrip = $('fusionStrip'), elParityOut = $('parityOut');
  const elMovesList = $('movesList'), elPlyCount = $('plyCount');
  const elGoOverlay = $('gameoverOverlay'), elGoTitle = $('goTitle'), elGoScore = $('goScore'), elGoSub = $('goSub');
  const elReplayBar = $('replayBar'), elBtnRpStart = $('btnRpStart'), elBtnRpPrev = $('btnRpPrev');
  const elBtnRpPlay = $('btnRpPlay'), elBtnRpNext = $('btnRpNext'), elBtnRpEnd = $('btnRpEnd');
  const elBtnRpSpeed = $('btnRpSpeed'), elReplaySlider = $('replaySlider'), elReplayPlyLabel = $('replayPlyLabel');
  const elBtnResumeHere = $('btnResumeHere'), elBtnRpImport = $('btnRpImport'), elBtnImportMoves = $('btnImportMoves');
  const elBtnGoReplay = $('btnGoReplay');
  const elImportDialog = $('bpImportDialog'), elImportClose = $('bpImportClose');
  const elImportInput = $('bpImportInput'), elImportHint = $('bpImportHint'), elImportErr = $('bpImportErr');
  const elBtnImportLoadEnd = $('btnImportLoadEnd'), elBtnImportLoadPlay = $('btnImportLoadPlay');

  // --- Apply Dynamic Game Theme & Metadata ---
  const markEl = $('brandMark');
  if (CFG.brandMarkClass) markEl.classList.add(CFG.brandMarkClass);
  if (CFG.brandGlyph) markEl.textContent = CFG.brandGlyph;
  $('brandTitle').innerHTML = `${CFG.modelDisplay} <span>· ${CFG.gameDisplay}</span>`;
  $('brandSub').textContent = CFG.subtitle;
  $('diffTitle').textContent = `${CFG.modelDisplay} Difficulty`;
  $('chartTitle').textContent = CAL.chartTitle;
  $('solverLbl').textContent = CFG.solverLabel || 'Tactical Solver';
  $('statMarginKey').textContent = CFG.marginStatLabel || 'Est. Margin';

  $('discP1').className = 'mini-disc ' + CFG.p1Color;
  $('discP2').className = 'mini-disc ' + CFG.p2Color;
  if (CFG.evalBarClass) $('evalBarTrack').classList.add(CFG.evalBarClass);
  elRoleP1.textContent = CFG.p1Role;
  elRoleP2.textContent = CFG.p2Role;
  $('btnModeP1').textContent = `Play ${CFG.p1Label}`;
  $('btnModeP2').textContent = `Play ${CFG.p2Label}`;
  $('aboutCopy').innerHTML = (CFG.aboutParagraphs || []).map(p => `<p>${p}</p>`).join('');

  // Build Solver Pills dynamically from calibration
  elSolverPills.innerHTML = '';
  for (const sp of CAL.solverPills) {
    const b = document.createElement('button');
    b.className = 'solver-pill';
    b.dataset.solver = String(sp.val);
    b.textContent = sp.label;
    elSolverPills.appendChild(b);
  }

  // --- Runtime State ---
  let W = null;
  let gpu = null;
  let useGpu = false;
  let measuredSimsPerSec = CFG.defaultSpeed || 6000;
  let gameMode = 'p1'; // 'p1' | 'p2' | 'aivsai'
  let targetSims = 1000;
  let solverMode = 0;
  let showMind = false;
  let soundOn = true;
  let aiPaused = false;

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
  let searchActive = false;
  let searchCancel = false;
  let searchForceCommit = false;
  let searchSeq = 0;

  // --- Preloaded Zero-Latency Procedural Acoustic Sound Engine ---
  // Pre-renders game-specific physical-modeling PCM AudioBuffers at page boot and
  // primes the audio pipeline on the earliest pointerdown/keydown gesture so the
  // very first move sound plays instantaneously with zero cold-start lag.
  const GAME_ID = CFG.game || 'othello';
  let audioCtx = null;
  let audioPrimed = false;
  const soundBank = new Map();

  function makeNoisePrng(seed) {
    let s = (seed >>> 0) || 1337;
    return () => {
      s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
      return (s / 2147483648.0) - 1.0;
    };
  }

  function synthPcmBuffer(ctx, durSec, seed, sampleFn) {
    const sr = ctx.sampleRate || 44100;
    const len = Math.max(64, Math.ceil(sr * durSec));
    const buf = ctx.createBuffer(1, len, sr);
    const ch = buf.getChannelData(0);
    const rng = makeNoisePrng(seed);
    let lp = 0, hp = 0, prevN = 0;
    for (let i = 0; i < len; i++) {
      const t = i / sr;
      const n = rng();
      lp += 0.22 * (n - lp);
      hp = 0.84 * (hp + n - prevN);
      prevN = n;
      const raw = sampleFn(t, n, lp, hp, durSec);
      // Soft acoustic limiter + 2ms fade-out tail to guarantee zero clicks
      const tail = (len - i < 88) ? ((len - i) / 88) : 1.0;
      ch[i] = Math.tanh(raw * 1.1) * 0.92 * tail;
    }
    return buf;
  }

  function preloadSoundBank(ctx) {
    if (!ctx || soundBank.size > 0) return;
    const S = (name, dur, seed, fn) => soundBank.set(name, synthPcmBuffer(ctx, dur, seed, fn));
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

    // 3. Go 9x9 Authentic Slate & Clamshell "Pachi!" on Kaya Goban + Pebble Capture Clink
    S('go_stone', 0.115, 301, (t, n, lp, hp) => {
      const crack = hp * Math.exp(-t * 540) * 0.85
                  + Math.sin(PI2 * 3550 * t) * Math.exp(-t * 340) * 0.30
                  + Math.sin(PI2 * 2240 * t) * Math.exp(-t * 240) * 0.28;
      const kaya = Math.sin(PI2 * 345 * t) * Math.exp(-t * 48) * 0.50
                 + Math.sin(PI2 * 695 * t) * Math.exp(-t * 78) * 0.28
                 + Math.sin(PI2 * 1160 * t) * Math.exp(-t * 130) * 0.16;
      return crack + kaya;
    });
    S('go_clink', 0.085, 302, (t, n, lp, hp) => {
      return hp * Math.exp(-t * 480) * 0.35
           + Math.sin(PI2 * 2680 * t) * Math.exp(-t * 110) * 0.28
           + Math.sin(PI2 * 3890 * t) * Math.exp(-t * 145) * 0.22
           + Math.sin(PI2 * 5120 * t) * Math.exp(-t * 210) * 0.10;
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

  function ensureAudioReady() {
    try {
      if (!audioCtx) {
        const AC = window.AudioContext || window.webkitAudioContext;
        if (!AC) return null;
        audioCtx = new AC();
      }
      if (soundBank.size === 0) preloadSoundBank(audioCtx);
      return audioCtx;
    } catch (_) {
      return null;
    }
  }

  function primeAudioOnGesture() {
    const ctx = ensureAudioReady();
    if (!ctx) return;
    if (ctx.state === 'suspended') {
      try { ctx.resume().catch(() => {}); } catch (_) {}
    }
    if (!audioPrimed) {
      audioPrimed = true;
      try {
        // Fire a silent 1-sample buffer to warm up the OS audio output thread immediately
        const b = ctx.createBuffer(1, 1, ctx.sampleRate || 44100);
        const s = ctx.createBufferSource();
        s.buffer = b;
        s.connect(ctx.destination);
        s.start(0);
      } catch (_) {}
    }
  }

  // Eagerly construct + synthesize all AudioBuffers at boot, then unlock on earliest gesture
  ensureAudioReady();
  for (const ev of ['pointerdown', 'mousedown', 'touchstart', 'keydown']) {
    window.addEventListener(ev, primeAudioOnGesture, { capture: true, passive: true });
  }

  function fireBuf(key, delaySec = 0, gainVal = 0.52, rate = 1.0) {
    if (!soundOn) return;
    const ctx = ensureAudioReady();
    if (!ctx) return;
    const buf = soundBank.get(key);
    if (!buf) return;
    if (ctx.state === 'suspended') {
      try { ctx.resume().catch(() => {}); } catch (_) {}
    }
    try {
      const src = ctx.createBufferSource();
      const g = ctx.createGain();
      src.buffer = buf;
      src.playbackRate.value = Math.max(0.5, Math.min(2.0, rate));
      const t0 = ctx.currentTime + Math.max(0, delaySec);
      g.gain.setValueAtTime(gainVal, t0);
      src.connect(g);
      g.connect(ctx.destination);
      src.start(t0);
    } catch (_) {}
  }

  const jitter = (amt = 0.035) => 1.0 + (Math.random() * 2 - 1) * amt;

  function playSound(kind, meta = {}) {
    if (!soundOn) return;
    const m = meta || {};
    if (kind === 'win' || kind === 'loss' || kind === 'draw' || kind === 'pass' || kind === 'undo' || kind === 'hint' || kind === 'ui_click') {
      fireBuf(kind, m.delay || 0, kind === 'ui_click' ? 0.25 : 0.48, 1.0);
      return;
    }
    if (kind === 'gameover') {
      fireBuf('win', 0.18, 0.45, 1.0);
      return;
    }

    if (GAME_ID === 'othello') {
      fireBuf('othello_place', 0, 0.56, jitter(0.03));
      const delays = Array.isArray(m.flipDelays) ? m.flipDelays : [];
      const maxClacks = Math.min(delays.length, 7);
      for (let i = 0; i < maxClacks; i++) {
        fireBuf('othello_flip', delays[i] / 1000, 0.34 + 0.03 * Math.min(i, 4), 0.94 + i * 0.042 + (Math.random() - 0.5) * 0.02);
      }
      return;
    }

    if (GAME_ID === 'chess') {
      if (kind === 'castle') {
        fireBuf('chess_place', 0, 0.56, 0.96);
        fireBuf('chess_place', 0.115, 0.50, 1.08);
      } else if (kind === 'promote') {
        fireBuf('chess_place', 0, 0.54, 1.02);
        fireBuf('chess_promote', 0.045, 0.44, 1.0);
      } else if (kind === 'capture') {
        fireBuf('chess_capture', 0, 0.62, jitter(0.03));
      } else {
        fireBuf('chess_place', 0, 0.56, jitter(0.035));
      }
      if (m.check) fireBuf('chess_check', 0.055, 0.42, 1.0);
      return;
    }

    if (GAME_ID === 'go9') {
      fireBuf('go_stone', 0, 0.58, jitter(0.04));
      if (kind === 'capture' && (m.count || 0) > 0) {
        const n = Math.min(m.count, 6);
        for (let i = 0; i < n; i++) {
          fireBuf('go_clink', 0.085 + i * 0.045, 0.34, 0.92 + i * 0.055 + (Math.random() - 0.5) * 0.04);
        }
      }
      return;
    }

    if (GAME_ID === 'hex9' || GAME_ID === 'hex11') {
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
  function projectStrength(sims, solv) {
    const pureElo = interpLogX(sims, CAL.pureEloKnots);
    const bonus = (CAL.solverBonus && CAL.solverBonus[String(solv)]) || 0;
    const elo = Math.round(pureElo + bonus);
    const yVal = interpLin(elo, CAL.oppAnchors);
    let badgeText, shortText;
    if (CAL.rankMode === 'go') {
      const rk = goRankFromElo(elo);
      badgeText = `≈ ${rk} (${elo} CGOS)`;
      shortText = `${elo}`;
    } else if (CAL.rankMode === 'elo_only') {
      badgeText = `≈ ${elo.toLocaleString()} ${CAL.oppName}`;
      shortText = `${elo}`;
    } else {
      badgeText = `≈ ${CAL.oppName} ${CAL.oppPrefix}${yVal.toFixed(1)}`;
      shortText = `${CAL.oppPrefix}${yVal.toFixed(1)}`;
    }
    return { elo, yVal, badgeText, shortText };
  }

  const MAX_SIMS = CAL.maxSliderSims || 32000;
  function sliderToSims(v) {
    const t = v / 1000;
    const raw = Math.pow(MAX_SIMS, t);
    if (raw < 10) return Math.max(1, Math.round(raw));
    if (raw < 100) return Math.round(raw / 2) * 2;
    if (raw < 1000) return Math.round(raw / 10) * 10;
    if (raw < 10000) return Math.round(raw / 100) * 100;
    return Math.round(raw / 500) * 500;
  }
  function simsToSlider(s) {
    return Math.round(1000 * Math.log(Math.max(1, Math.min(MAX_SIMS, s))) / Math.log(MAX_SIMS));
  }
  function fmtSims(s) { return s <= 1 ? '1 eval (0-ply)' : `${s.toLocaleString()} sims`; }
  function fmtEta(sims) {
    const sec = sims / Math.max(20, measuredSimsPerSec);
    if (sec < 0.05) return 'instant';
    if (sec < 1.0) return `~${Math.round(sec * 1000)} ms / move`;
    return `~${sec.toFixed(1)} s / move`;
  }

  function renderScalingChart() {
    const Wv = 340, Hv = 106;
    const padL = 32, padR = 10, padT = 10, padB = 20;
    const pw = Wv - padL - padR, ph = Hv - padT - padB;
    const logMax = Math.log10(MAX_SIMS);
    const yMin = CAL.yMin, yMax = CAL.yMax;
    const xOf = (s) => padL + (Math.log10(Math.max(1, s)) / logMax) * pw;
    const yOf = (y) => padT + (1 - (Math.max(yMin, Math.min(yMax, y)) - yMin) / (yMax - yMin)) * ph;

    let parts = [];
    for (const yt of CAL.yTicks) {
      const yy = yOf(yt).toFixed(1);
      const lbl = (CAL.rankMode === 'go' || CAL.rankMode === 'elo_only') ? String(yt) : (CAL.oppPrefix + yt);
      parts.push(`<line x1="${padL}" y1="${yy}" x2="${Wv - padR}" y2="${yy}" stroke="rgba(214,174,104,0.12)" stroke-width="1"/>`);
      parts.push(`<text x="${padL - 4}" y="${(+yy + 3).toFixed(1)}" text-anchor="end" fill="#8b7d6b" font-size="8" font-family="monospace">${lbl}</text>`);
    }
    const xTicks = [1, 10, 100, 1000, 10000].filter(v => v <= MAX_SIMS);
    for (const xt of xTicks) {
      const xx = xOf(xt).toFixed(1);
      const lbl = xt >= 1000 ? (xt / 1000) + 'K' : String(xt);
      parts.push(`<line x1="${xx}" y1="${padT}" x2="${xx}" y2="${Hv - padB}" stroke="rgba(214,174,104,0.09)" stroke-width="1"/>`);
      parts.push(`<text x="${xx}" y="${Hv - 6}" text-anchor="middle" fill="#8b7d6b" font-size="8" font-family="monospace">${lbl}</text>`);
    }

    const pts = [];
    for (let i = 0; i <= 48; i++) {
      const s = Math.pow(MAX_SIMS, i / 48);
      const p = projectStrength(s, solverMode);
      pts.push(`${xOf(s).toFixed(1)},${yOf(p.yVal).toFixed(1)}`);
    }
    const areaPts = `${xOf(1).toFixed(1)},${(Hv - padB).toFixed(1)} ${pts.join(' ')} ${xOf(MAX_SIMS).toFixed(1)},${(Hv - padB).toFixed(1)}`;
    parts.push(`<defs><linearGradient id="cg" x1="0" y1="0" x2="0" y2="1"><stop offset="0%" stop-color="#dfb66b" stop-opacity="0.34"/><stop offset="100%" stop-color="#dfb66b" stop-opacity="0.02"/></linearGradient></defs>`);
    parts.push(`<polygon points="${areaPts}" fill="url(#cg)"/>`);
    parts.push(`<polyline points="${pts.join(' ')}" fill="none" stroke="#e5bd72" stroke-width="2" stroke-linecap="round"/>`);

    for (const pin of CAL.benchmarkPins) {
      if (pin.sims > MAX_SIMS) continue;
      const px = xOf(pin.sims), py = yOf(pin.y);
      parts.push(`<polygon points="${px.toFixed(1)},${(py - 3.6).toFixed(1)} ${(px + 3.6).toFixed(1)},${py.toFixed(1)} ${px.toFixed(1)},${(py + 3.6).toFixed(1)} ${(px - 3.6).toFixed(1)},${py.toFixed(1)}" fill="#46c884" stroke="#13100d" stroke-width="0.8"/>`);
    }

    const cur = projectStrength(targetSims, solverMode);
    const cx = xOf(targetSims), cy = yOf(cur.yVal);
    parts.push(`<line x1="${cx.toFixed(1)}" y1="${padT}" x2="${cx.toFixed(1)}" y2="${Hv - padB}" stroke="rgba(242,207,136,0.55)" stroke-dasharray="3 2" stroke-width="1"/>`);
    parts.push(`<circle cx="${cx.toFixed(1)}" cy="${cy.toFixed(1)}" r="5" fill="#f2cf88" stroke="#1a120a" stroke-width="1.6"/>`);
    elScalingSvg.innerHTML = parts.join('');
  }

  function buildPresets() {
    elPresetGrid.innerHTML = '';
    for (const pr of CAL.presets) {
      const st = projectStrength(pr.sims, pr.solver);
      const btn = document.createElement('button');
      btn.className = 'preset-btn';
      btn.dataset.pid = pr.id;
      btn.title = `${pr.desc} (${fmtSims(pr.sims)})`;
      btn.innerHTML = `<div class="preset-name">${pr.name}</div><div class="preset-lv">${st.shortText}</div>`;
      btn.addEventListener('click', () => {
        targetSims = pr.sims;
        solverMode = pr.solver;
        syncDifficultyUI();
      });
      elPresetGrid.appendChild(btn);
    }
  }

  function syncDifficultyUI() {
    const proj = projectStrength(targetSims, solverMode);
    elSimsSlider.value = String(simsToSlider(targetSims));
    elSimsReadout.textContent = fmtSims(targetSims);
    elProjEg.textContent = proj.badgeText;
    elProjElo.textContent = `~${proj.elo.toLocaleString()} Elo`;
    elProjEta.textContent = fmtEta(targetSims);

    let matched = null;
    for (const pr of CAL.presets) {
      if (pr.sims === targetSims && pr.solver === solverMode) matched = pr;
    }
    elPresetTag.textContent = matched ? matched.name : 'Custom';
    elProjDesc.textContent = matched ? matched.desc : `Empirical projection · ${CAL.scaleName}`;
    elPresetGrid.querySelectorAll('.preset-btn').forEach(b => b.classList.toggle('active', !!matched && b.dataset.pid === matched.id));
    elSolverPills.querySelectorAll('.solver-pill').forEach(b => b.classList.toggle('active', Number(b.dataset.solver) === solverMode));
    renderScalingChart();
  }

  // --- Turn Ownership Helpers ---
  function getViewPly() {
    return replayPly === null ? moveHistory.length : replayPly;
  }
  function isSideAi(side) {
    if (gameMode === 'aivsai') return true;
    return (gameMode === 'p1') ? (side === 2) : (side === 1);
  }
  function isHumanTurn() {
    const st = BOARD.getState();
    return !st.terminal && !searchActive && !replayPlaying && !isSideAi(st.turn);
  }

  function updateEvalBar(qP1) {
    lastEvalP1 = Math.max(-1, Math.min(1, qP1));
    const pct = Math.round((lastEvalP1 + 1) * 50);
    elEvalBarP1.style.width = `${Math.max(4, Math.min(96, pct))}%`;
    const who = Math.abs(lastEvalP1) < 0.04 ? 'Even' : (lastEvalP1 > 0 ? `${CFG.p1Label} +` : `${CFG.p2Label} +`);
    elEvalLabel.textContent = `${pct}% · ${who}`;
  }

  function renderTranscript() {
    const total = moveHistory.length;
    const curPly = getViewPly();
    elPlyCount.textContent = (replayPly !== null && curPly < total) ? `Ply ${curPly} / ${total}` : `Ply ${total}`;
    if (total === 0) {
      elMovesList.innerHTML = `<div style="color:var(--cream-faint);font-style:italic;">Opening position — ${CFG.p1Label} to move.</div>`;
      return;
    }
    const mkBtn = (m, plyNum, cls) => {
      if (!m) return '<span></span>';
      const isAct = (curPly === plyNum);
      const isFut = (plyNum > curPly);
      const c = `${cls} mv-btn${isAct ? ' active-ply' : ''}${isFut ? ' future-ply' : ''}`;
      const curAttr = isAct ? ' aria-current="step"' : '';
      return `<button type="button" class="${c}" data-ply="${plyNum}"${curAttr}>${m.notation}</button>`;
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
    elReplayBar.classList.toggle('replaying', inReplay || replayPlaying);
    elBtnRpStart.disabled = (total === 0 || cur === 0);
    elBtnRpPrev.disabled = (total === 0 || cur === 0);
    elBtnRpPlay.disabled = (total === 0);
    elBtnRpPlay.classList.toggle('playing', replayPlaying);
    elBtnRpPlay.textContent = replayPlaying ? '❚❚' : '▶\uFE0E';
    elBtnRpPlay.setAttribute('aria-label', replayPlaying ? 'Pause replay' : 'Play replay');
    elBtnRpNext.disabled = (total === 0 || cur >= total);
    elBtnRpEnd.disabled = (total === 0 || (!inReplay && cur >= total) || (cur >= total && !replayPlaying));
    elReplaySlider.max = String(total);
    elReplaySlider.value = String(cur);
    elReplaySlider.disabled = (total === 0);
    elReplayPlyLabel.textContent = `${cur}/${total}`;
    elBtnRpSpeed.textContent = REPLAY_SPEEDS[replaySpeedIdx].label;
    const showResume = !replayPlaying && !st.terminal && inReplay && (cur < total || isSideAi(st.turn));
    elBtnResumeHere.style.display = showResume ? 'inline-flex' : 'none';
  }

  function setStatus(msg, thinking = false) {
    elStatusMsg.textContent = msg;
    elStatusDot.classList.toggle('thinking', thinking);
  }

  function renderAll() {
    const st = BOARD.getState();
    elNameP1.textContent = (gameMode === 'p1') ? 'You' : CFG.modelDisplay;
    elNameP2.textContent = (gameMode === 'p2') ? 'You' : CFG.modelDisplay;
    elScoreP1.textContent = String(st.p1Score);
    elScoreP2.textContent = String(st.p2Score);
    elMetaTag.textContent = st.metaTag;
    elBadgeP1.classList.toggle('active-turn', !st.terminal && st.turn === 1);
    elBadgeP2.classList.toggle('active-turn', !st.terminal && st.turn === 2);

    const humanCanAct = !st.terminal && !searchActive && !replayPlaying && !isSideAi(st.turn);
    elBtnUndo.disabled = (moveHistory.length === 0 || searchActive || replayPlaying || replayPly !== null);
    elBtnHint.disabled = (!humanCanAct);

    // Contextual game action button (Go Pass / Hex Swap)
    if (st.specialBtn && humanCanAct) {
      elBtnSpecial.style.display = 'inline-flex';
      elBtnSpecial.textContent = st.specialBtn.label;
      elBtnSpecial.dataset.moveId = String(st.specialBtn.moveId);
    } else {
      elBtnSpecial.style.display = 'none';
    }

    elBtnPauseAi.style.display = (gameMode === 'aivsai' && !st.terminal && replayPly === null) ? 'inline-flex' : 'none';
    elBtnPauseAi.textContent = aiPaused ? 'Resume' : 'Pause';

    BOARD.render(st, {
      showMind, mindMap, humanCanAct, gameMode,
      lastMove: lastMoveId, hintMove: hintMoveId,
    });
    renderTranscript();
    syncReplayUI(st);
  }

  // --- Neural Evaluation Helpers ---
  function evalBatchAuto(B) {
    if (useGpu && gpu && gpu.ready) gpu.evalBatch(B);
    else W.wasm_eval_batch_cpu(B);
  }

  function readMctsResult(useLcb) {
    const ptr = W.wasm_mcts_get_result(useLcb ? 1 : 0);
    const M = CFG.mctsMaxLegal;
    const i32 = new Int32Array(W.memory.buffer, ptr, 18 + 4 * M);
    const u32 = new Uint32Array(W.memory.buffer, ptr, 18 + 4 * M);
    const f32 = new Float32Array(W.memory.buffer, ptr, 18 + 4 * M);
    const nm = i32[17];
    const pvLen = Math.min(8, i32[6]);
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
      bestMove: CFG.unsignedMoves ? u32[0] : i32[0],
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

  function updateTelemetry(res, state, sps, solverLabel) {
    if (sps > 0) elStatSpeed.textContent = `${Math.round(sps).toLocaleString()} sims/s`;
    const qP1 = BOARD.evalFromP1(res.rootQ, state);
    updateEvalBar(qP1);
    elStatMargin.textContent = BOARD.formatMargin(res.rootMar, qP1, state);
    const hitPct = res.totalSims > 0 ? Math.round((res.cacheHits / res.totalSims) * 100) : 0;
    elStatTree.textContent = `${res.nodes.toLocaleString()} nds · ${hitPct}% TT`;
    elStatSolver.textContent = solverLabel || 'PUCT MCTS';
    elPvStrip.innerHTML = `<span>PV:</span> ${res.pv.map(m => BOARD.formatMove(m)).join(' → ') || '—'}`;
  }

  // Zero-clamp event-loop yield (avoids Chrome's 4ms nested setTimeout clamp!)
  const yieldTick = (() => {
    if (typeof MessageChannel !== 'undefined') {
      const ch = new MessageChannel();
      let resFn = null;
      ch.port1.onmessage = () => { const r = resFn; resFn = null; if (r) r(); };
      return () => new Promise(r => { resFn = r; ch.port2.postMessage(0); });
    }
    return () => new Promise(r => setTimeout(r, 0));
  })();

  function selectBatchSlot(slot, B, goal) {
    const cPuct = CFG.cPuct || 1.5, fpu = CFG.fpuRed || 0.25;
    if (W.wasm_mcts_select_batch_slot) return W.wasm_mcts_select_batch_slot(slot, B, goal, cPuct, 1.0, fpu, 1.0);
    return W.wasm_mcts_select_batch(B, goal, cPuct, 1.0, fpu, 1.0);
  }
  function backpropSlot(slot, bn) {
    if (W.wasm_mcts_expand_backprop_slot) W.wasm_mcts_expand_backprop_slot(slot, bn, 1.0);
    else W.wasm_mcts_expand_backprop(bn, 1.0);
  }

  // --- Quick 1-Eval Root Mind Refresh (when human turns on Spinor Mind!) ---
  function refreshMindRoot() {
    if (!W) return;
    const st = BOARD.getState();
    if (st.terminal || searchActive) return;
    BOARD.prepareMctsReset(true);
    const bn = selectBatchSlot(0, 1, 1);
    if (bn > 0) {
      evalBatchAuto(bn);
      backpropSlot(0, bn);
    }
    const res = readMctsResult(false);
    populateMindFromResult(res);
    const qP1 = BOARD.evalFromP1(res.rootQ, st);
    updateEvalBar(qP1);
    elStatMargin.textContent = BOARD.formatMargin(res.rootMar, qP1, st);
    renderAll();
  }

  // --- Async Non-Blocking MCTS + Solver Engine Search ---
  async function runSearch(isHint = false) {
    if (!W || searchActive) return;
    const st = BOARD.getState();
    if (st.terminal) return;

    const mySeq = ++searchSeq;
    searchActive = true;
    searchCancel = false;
    searchForceCommit = false;
    hintMoveId = null;
    elBtnPlayNow.style.display = isHint ? 'none' : 'inline-flex';
    elThinkProg.style.width = '0%';
    renderAll();

    const sideLabel = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
    setStatus(isHint ? `Analyzing best move for ${sideLabel}…` : `${CFG.modelDisplay} (${sideLabel}) thinking…`, true);

    // 1. Check tactical/endgame solver first (if enabled and not a 1-eval raw policy preset)
    if (solverMode > 0 && targetSims > 1) {
      const solv = BOARD.trySolver(solverMode, st, () => evalBatchAuto(1));
      if (solv && solv.found) {
        elStatSolver.textContent = solv.label;
        if (solv.marginText) elStatMargin.textContent = solv.marginText;
        updateEvalBar(solv.evalP1);
        elThinkProg.style.width = '100%';
        searchActive = false;
        elBtnPlayNow.style.display = 'none';
        if (isHint) {
          hintMoveId = solv.move;
          playSound('hint');
          setStatus(`Hint: ${BOARD.formatMove(solv.move)} (${solv.label})`, false);
          renderAll();
        } else {
          await new Promise(r => setTimeout(r, 140));
          if (mySeq === searchSeq) commitMove(solv.move, true);
        }
        return;
      }
    }

    // 2. Chunked 3-Wave Pipelined PUCT MCTS loop (Triple-Buffered Async PBO CPU<->GPU overlap!)
    BOARD.prepareMctsReset(true);
    const goal = isHint ? Math.min(Math.max(400, targetSims), 4000) : Math.max(1, targetSims);
    const usePipe = !!(useGpu && gpu && gpu.ready && gpu.supportsAsync && W.wasm_mcts_select_batch_slot && goal > 8);
    const maxWaves = (usePipe && gpu.waveSlots >= 2) ? gpu.waveSlots : 2;
    const batchSz = (useGpu && gpu && gpu.ready) ? Math.min(CFG.gpuBatch || 256, gpu.maxB || 256) : 8;
    const tStart = performance.now();
    let res = readMctsResult(goal >= 64);

    // Ensure root is expanded before launching wave pipelining
    if (usePipe && res.rootDone === 0 && res.totalSims < goal) {
      const bn0 = selectBatchSlot(0, 1, goal);
      if (bn0 > 0) {
        gpu.evalBatch(bn0);
        backpropSlot(0, bn0);
      }
      res = readMctsResult(goal >= 64);
    }

    const waveQueue = [];
    let nextSlot = 0;
    const getSims = () => (W.wasm_mcts_get_total_sims ? W.wasm_mcts_get_total_sims() : readMctsResult(false).totalSims);
    let totalSimsNow = res.totalSims;
    while (!searchCancel && !searchForceCommit && totalSimsNow < goal) {
      const chunkStart = performance.now();
      let stuck = false;
      if (usePipe) {
        while (totalSimsNow < goal && (performance.now() - chunkStart) < 42) {
          let submitted = false;
          if (waveQueue.length < maxWaves) {
            const slot = nextSlot;
            const bn = selectBatchSlot(slot, batchSz, goal);
            if (bn > 0) {
              gpu.submitAsync(slot, bn);
              waveQueue.push({ slot, bn });
              nextSlot = (nextSlot + 1) % maxWaves;
              submitted = true;
            }
          }
          if (waveQueue.length >= maxWaves || (!submitted && waveQueue.length > 0)) {
            const done = waveQueue.shift();
            gpu.finishAsync(done.slot, done.bn);
            backpropSlot(done.slot, done.bn);
            totalSimsNow = getSims();
          } else if (!submitted && waveQueue.length === 0) {
            stuck = true; break;
          }
        }
        if (waveQueue.length > 0 && (totalSimsNow >= goal || searchCancel || searchForceCommit || stuck)) {
          while (waveQueue.length > 0) {
            const done = waveQueue.shift();
            gpu.finishAsync(done.slot, done.bn);
            backpropSlot(done.slot, done.bn);
          }
          totalSimsNow = getSims();
        }
      } else {
        while (totalSimsNow < goal && (performance.now() - chunkStart) < 38) {
          const prevSims = totalSimsNow;
          const bn = selectBatchSlot(0, batchSz, goal);
          if (bn > 0) {
            evalBatchAuto(bn);
            backpropSlot(0, bn);
          }
          totalSimsNow = getSims();
          if (bn === 0 && totalSimsNow === prevSims) { stuck = true; break; }
        }
      }
      res = readMctsResult(goal >= 64);
      totalSimsNow = res.totalSims;
      const now = performance.now();
      const elapsed = Math.max(1, now - tStart);
      const sps = (res.totalSims * 1000) / elapsed;
      if (res.totalSims >= 40) measuredSimsPerSec = measuredSimsPerSec * 0.6 + sps * 0.4;

      elThinkProg.style.width = `${Math.min(100, (res.totalSims / goal) * 100).toFixed(1)}%`;
      populateMindFromResult(res);
      updateTelemetry(res, st, sps, goal <= 1 ? '0-Ply Policy' : (usePipe ? `PUCT · ${maxWaves}-Wave PBO` : 'PUCT MCTS'));
      setStatus(
        `${isHint ? 'Hint' : CFG.modelDisplay} · ${res.totalSims.toLocaleString()} / ${goal.toLocaleString()} sims (${Math.round(sps).toLocaleString()}/s)`,
        true
      );
      if (showMind) renderAll();
      if (stuck || res.totalSims >= goal) break;
      await yieldTick();
    }
    while (waveQueue.length > 0) {
      const done = waveQueue.shift();
      gpu.finishAsync(done.slot, done.bn);
      backpropSlot(done.slot, done.bn);
    }

    elBtnPlayNow.style.display = 'none';
    elThinkProg.style.width = '0%';
    searchActive = false;
    syncDifficultyUI();

    if (searchCancel || mySeq !== searchSeq) {
      renderAll();
      return;
    }

    res = readMctsResult(goal >= 64);
    populateMindFromResult(res);
    const chosen = res.bestMove;

    if (isHint) {
      hintMoveId = chosen;
      playSound('hint');
      setStatus(`Hint: ${BOARD.formatMove(chosen)} (Q ${(res.rootQ >= 0 ? '+' : '') + res.rootQ.toFixed(2)})`, false);
      renderAll();
      return;
    }

    // Small human-comfortable breath for super-fast moves so board changes feel tactile
    const dt = performance.now() - tStart;
    if (dt < 130 && gameMode !== 'aivsai') await new Promise(r => setTimeout(r, 130 - dt));
    if (mySeq !== searchSeq) return;
    commitMove(chosen, true);
  }

  // --- Commit Move & Advance Game Loop ---
  function commitMove(moveId, fromAi = false) {
    const pre = BOARD.getState();
    const res = BOARD.playMove(moveId);
    if (!res.ok) return;

    moveHistory.push({ moveId, side: pre.turn, notation: res.notation });
    lastMoveId = moveId;
    hintMoveId = null;
    mindMap = new Map();
    const sm = Object.assign({ side: pre.turn, fromAi }, res.soundMeta || {});
    playSound(res.soundType || 'place', sm);
    renderAll();
    advanceTurn();
  }

  function advanceTurn() {
    const st = BOARD.getState();
    if (st.terminal) {
      setStatus(`${st.goTitle} · ${st.goScore}`, false);
      elGoTitle.textContent = st.goTitle;
      elGoScore.textContent = st.goScore;
      elGoSub.textContent = st.goSub;
      elGoOverlay.classList.add('visible');
      const humanSide = gameMode === 'p1' ? 1 : (gameMode === 'p2' ? 2 : 0);
      const outcomeSound = st.winner === 0 ? 'draw' : ((humanSide === 0 || st.winner === humanSide) ? 'win' : 'loss');
      playSound(outcomeSound, { delay: 0.24 });
      renderAll();
      return;
    }

    // Othello forced auto-pass when a player has zero legal moves
    if (st.autoPass) {
      const who = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
      setStatus(`${who} has no legal moves — automatic pass.`, false);
      setTimeout(() => {
        if (!searchActive) commitMove(-1, true);
      }, 620);
      return;
    }

    const sideLabel = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
    if (isSideAi(st.turn)) {
      if (gameMode === 'aivsai' && aiPaused) {
        setStatus(`AI vs AI paused — ${sideLabel} to move.`, false);
        renderAll();
      } else {
        setTimeout(() => {
          if (!searchActive && !(gameMode === 'aivsai' && aiPaused)) runSearch(false);
        }, gameMode === 'aivsai' ? 160 : 50);
      }
    } else {
      setStatus(`${st.statusHint}Your turn (${sideLabel}).`, false);
      if (showMind) refreshMindRoot();
    }
  }

  function cancelSearch() {
    searchCancel = true;
    searchSeq++;
    searchActive = false;
    elBtnPlayNow.style.display = 'none';
    elThinkProg.style.width = '0%';
  }

  function startNewGame() {
    stopReplayPlayback();
    replayPly = null;
    cancelSearch();
    elGoOverlay.classList.remove('visible');
    BOARD.reset();
    W.wasm_mcts_clear_cache();
    moveHistory = [];
    lastMoveId = null;
    hintMoveId = null;
    mindMap = new Map();
    aiPaused = false;
    updateEvalBar(0.0);
    elStatSolver.textContent = 'Standby';
    elPvStrip.innerHTML = '<span>PV:</span> —';
    renderAll();
    advanceTurn();
  }

  function undoMove() {
    if (searchActive || replayPlaying || replayPly !== null || moveHistory.length === 0) return;
    elGoOverlay.classList.remove('visible');
    if (gameMode === 'aivsai') {
      moveHistory.pop();
      BOARD.replayHistory(moveHistory.map(h => h.moveId));
    } else {
      const humanSide = gameMode === 'p1' ? 1 : 2;
      moveHistory.pop();
      BOARD.replayHistory(moveHistory.map(h => h.moveId));
      while (moveHistory.length > 0 && BOARD.getState().turn !== humanSide) {
        moveHistory.pop();
        BOARD.replayHistory(moveHistory.map(h => h.moveId));
      }
    }
    lastMoveId = moveHistory.length ? moveHistory[moveHistory.length - 1].moveId : null;
    hintMoveId = null;
    mindMap = new Map();
    W.wasm_mcts_clear_cache();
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
    if (st.terminal) {
      replayPly = null;
      setStatus(`${st.goTitle} · ${st.goScore}`, false);
    } else if (!isSideAi(st.turn)) {
      replayPly = null;
      const sideLabel = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
      setStatus(`Replay complete · Your turn (${sideLabel}).`, false);
    } else {
      replayPly = total;
      const sideLabel = st.turn === 1 ? CFG.p1Label : CFG.p2Label;
      setStatus(`Replay complete · Ply ${total} / ${total} (${sideLabel} to move — click Play Here to continue).`, false);
    }
    renderAll();
    if (showMind && !st.terminal) refreshMindRoot();
  }

  function goToReplayPly(targetPly, opts = {}) {
    const animate = !!opts.animate;
    const keepPlayback = !!opts.keepPlayback;
    if (!keepPlayback) stopReplayPlayback();
    const total = moveHistory.length;
    if (total === 0) return;

    cancelSearch();
    if (gameMode === 'aivsai') aiPaused = true;
    elGoOverlay.classList.remove('visible');
    hintMoveId = null;
    mindMap = new Map();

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
    if (!replayPlaying && clamped === total && (stNow.terminal || !isSideAi(stNow.turn))) {
      replayPly = null;
    }
    renderAll();

    const stepNote = clamped > 0 ? moveHistory[clamped - 1].notation : 'Start';
    if (replayPly === null) {
      if (stNow.terminal) setStatus(`${stNow.goTitle} · ${stNow.goScore}`, false);
      else setStatus(`${stNow.statusHint}Your turn (${stNow.turn === 1 ? CFG.p1Label : CFG.p2Label}).`, false);
    } else {
      const prefix = replayPlaying ? 'Replaying' : 'Replay';
      setStatus(`${prefix} · Ply ${clamped} / ${total} (${stepNote})`, false);
    }
    if (showMind && !replayPlaying && !stNow.terminal) refreshMindRoot();
  }

  function jumpToLatest() {
    stopReplayPlayback();
    const total = moveHistory.length;
    if (total === 0) return;
    cancelSearch();
    elGoOverlay.classList.remove('visible');
    hintMoveId = null;
    mindMap = new Map();
    BOARD.replayHistory(moveHistory.map(h => h.moveId));
    lastMoveId = moveHistory[total - 1].moveId;
    finishReplayPlayback();
  }

  function scheduleNextReplayStep(customDelay) {
    if (!replayPlaying) return;
    const delay = (customDelay !== undefined) ? customDelay : REPLAY_SPEEDS[replaySpeedIdx].ms;
    replayTimer = setTimeout(() => {
      replayTimer = null;
      if (!replayPlaying) return;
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
    if (moveHistory.length === 0) return;
    stopReplayPlayback();
    cancelSearch();
    if (gameMode === 'aivsai') aiPaused = true;
    elGoOverlay.classList.remove('visible');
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
    if (moveHistory.length === 0) return;
    if (replayPlaying) {
      stopReplayPlayback();
      renderAll();
      setStatus(`Replay paused · Ply ${getViewPly()} / ${moveHistory.length}`, false);
      const st = BOARD.getState();
      if (showMind && !st.terminal) refreshMindRoot();
    } else {
      startReplayPlayback(false);
    }
  }

  function resumeFromReplay() {
    stopReplayPlayback();
    cancelSearch();
    elGoOverlay.classList.remove('visible');
    const cur = getViewPly();
    if (cur < moveHistory.length) {
      moveHistory = moveHistory.slice(0, cur);
    }
    replayPly = null;
    hintMoveId = null;
    mindMap = new Map();
    aiPaused = false;
    lastMoveId = moveHistory.length ? moveHistory[moveHistory.length - 1].moveId : null;
    W.wasm_mcts_clear_cache();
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
    } else if (GAME_ID === 'go9' || GAME_ID === 'othello') {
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
    const tokens = tokenizeTranscript(rawText);
    if (tokens.length === 0) {
      return { ok: false, error: 'Paste at least one move to load a replay.' };
    }

    const savedHistory = moveHistory.slice();
    const savedPly = replayPly;
    stopReplayPlayback();
    cancelSearch();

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
    W.wasm_mcts_clear_cache();
    if (gameMode === 'aivsai') aiPaused = true;
    elGoOverlay.classList.remove('visible');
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

  function openImportDialog() {
    if (!elImportDialog) return;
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
    if (tutReturnFocus && document.contains(tutReturnFocus) && typeof tutReturnFocus.focus === 'function') {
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
      if (elImportDialog && elImportDialog.open) return;
      if (tutOpen) {
        const inTabs = elTutStepper.contains(document.activeElement);
        if (e.key === 'Escape') { e.preventDefault(); closeHowToPlay(); }
        else if (e.key === 'ArrowRight' && tutPage < TUT.pages.length - 1) {
          e.preventDefault(); tutPage++; renderHowToPlay();
          if (inTabs && tutStepBtns[tutPage]) tutStepBtns[tutPage].focus();
        } else if (e.key === 'ArrowLeft' && tutPage > 0) {
          e.preventDefault(); tutPage--; renderHowToPlay();
          if (inTabs && tutStepBtns[tutPage]) tutStepBtns[tutPage].focus();
        } else if (e.key === 'Tab') {
          const modal = elTutBack.querySelector('.bp-tut-modal');
          const focusables = Array.from(modal.querySelectorAll('button:not(:disabled), [tabindex]:not([tabindex="-1"])'));
          if (focusables.length > 0) {
            const first = focusables[0], last = focusables[focusables.length - 1];
            if (e.shiftKey && document.activeElement === first) { e.preventDefault(); last.focus(); }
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
    if (tutOpen || (elImportDialog && elImportDialog.open)) return;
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

  // --- Wire UI Events ---
  elBtnBackend.addEventListener('click', () => {
    if (!gpu || !gpu.ready) return;
    useGpu = !useGpu;
    elHwDot.classList.toggle('gpu', useGpu);
    elHwLabel.textContent = useGpu ? (CFG.fusion ? 'WebGL2 Fused GPU' : 'WebGL2 GPU') : 'WASM SIMD CPU';
    measuredSimsPerSec = useGpu ? (CFG.defaultSpeed || 8000) : Math.max(80, Math.round((CFG.defaultSpeed || 8000) * 0.08));
    syncDifficultyUI();
  });

  elBtnMind.addEventListener('click', () => {
    showMind = !showMind;
    elBtnMind.classList.toggle('active', showMind);
    if (showMind && mindMap.size === 0) refreshMindRoot();
    else renderAll();
  });

  elBtnSound.addEventListener('click', () => {
    soundOn = !soundOn;
    elBtnSound.classList.toggle('active', soundOn);
    if (soundOn) {
      primeAudioOnGesture();
      playSound('ui_click');
    }
  });

  $('modeGroup').querySelectorAll('.seg-btn').forEach(btn => {
    btn.addEventListener('click', () => {
      $('modeGroup').querySelectorAll('.seg-btn').forEach(b => b.classList.remove('active'));
      btn.classList.add('active');
      gameMode = btn.dataset.mode;
      aiPaused = false;
      stopReplayPlayback();
      cancelSearch();
      renderAll();
      if (replayPly === null) advanceTurn();
    });
  });

  $('btnNew').addEventListener('click', startNewGame);
  $('btnRematch').addEventListener('click', startNewGame);
  if (elBtnGoReplay) elBtnGoReplay.addEventListener('click', () => startReplayPlayback(true));
  $('btnDismissGo').addEventListener('click', () => elGoOverlay.classList.remove('visible'));
  elBtnUndo.addEventListener('click', undoMove);
  elBtnHint.addEventListener('click', () => runSearch(true));
  elBtnPlayNow.addEventListener('click', () => { searchForceCommit = true; });
  elBtnPauseAi.addEventListener('click', () => {
    aiPaused = !aiPaused;
    if (!aiPaused && !searchActive) advanceTurn();
    else renderAll();
  });
  elBtnSpecial.addEventListener('click', () => {
    if (!isHumanTurn()) return;
    const mv = Number(elBtnSpecial.dataset.moveId);
    if (!Number.isNaN(mv)) {
      if (replayPly !== null) {
        stopReplayPlayback();
        if (replayPly < moveHistory.length) moveHistory = moveHistory.slice(0, replayPly);
        replayPly = null;
        W.wasm_mcts_clear_cache();
      }
      commitMove(mv, false);
    }
  });

  // --- Wire Board Replay & Transcript Import Controls ---
  if (elBtnRpStart) elBtnRpStart.addEventListener('click', () => goToReplayPly(0));
  if (elBtnRpPrev) elBtnRpPrev.addEventListener('click', () => goToReplayPly(getViewPly() - 1));
  if (elBtnRpPlay) elBtnRpPlay.addEventListener('click', toggleReplayPlayback);
  if (elBtnRpNext) elBtnRpNext.addEventListener('click', () => goToReplayPly(getViewPly() + 1, { animate: true }));
  if (elBtnRpEnd) elBtnRpEnd.addEventListener('click', jumpToLatest);
  if (elBtnRpSpeed) elBtnRpSpeed.addEventListener('click', () => {
    replaySpeedIdx = (replaySpeedIdx + 1) % REPLAY_SPEEDS.length;
    elBtnRpSpeed.textContent = REPLAY_SPEEDS[replaySpeedIdx].label;
  });
  if (elReplaySlider) elReplaySlider.addEventListener('input', () => {
    goToReplayPly(Number(elReplaySlider.value));
  });
  if (elBtnResumeHere) elBtnResumeHere.addEventListener('click', resumeFromReplay);
  if (elBtnRpImport) elBtnRpImport.addEventListener('click', openImportDialog);
  if (elBtnImportMoves) elBtnImportMoves.addEventListener('click', openImportDialog);
  elMovesList.addEventListener('click', (e) => {
    const btn = e.target.closest('.mv-btn[data-ply]');
    if (!btn) return;
    goToReplayPly(Number(btn.dataset.ply));
  });

  if (elImportDialog) {
    elImportClose.addEventListener('click', () => elImportDialog.close());
    elImportDialog.addEventListener('close', () => { elImportDialog.returnValue = ''; });
    const runImport = (autoPlay) => {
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
    elBtnImportLoadPlay.addEventListener('click', () => runImport(true));
    elBtnImportLoadEnd.addEventListener('click', () => runImport(false));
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
    targetSims = sliderToSims(Number(elSimsSlider.value));
    syncDifficultyUI();
  });

  elScalingSvg.addEventListener('click', (e) => {
    const rect = elScalingSvg.getBoundingClientRect();
    const xRel = (e.clientX - rect.left) / rect.width;
    const padL = 32 / 340, padR = 10 / 340;
    const t = Math.max(0, Math.min(1, (xRel - padL) / (1 - padL - padR)));
    targetSims = sliderToSims(t * 1000);
    syncDifficultyUI();
  });

  elSolverPills.addEventListener('click', (e) => {
    const btn = e.target.closest('.solver-pill');
    if (!btn) return;
    solverMode = Number(btn.dataset.solver);
    syncDifficultyUI();
  });

  document.querySelectorAll('.tab-btn').forEach(btn => {
    btn.addEventListener('click', () => {
      document.querySelectorAll('.tab-btn').forEach(b => b.classList.remove('active'));
      document.querySelectorAll('.tab-pane').forEach(p => p.classList.remove('active'));
      btn.classList.add('active');
      $('tab-' + btn.dataset.tab).classList.add('active');
    });
  });

  $('btnCopyMoves').addEventListener('click', () => {
    const txt = moveHistory.map((m, i) => (i % 2 === 0 ? `${(i >> 1) + 1}. ` : '') + m.notation).join(' ');
    navigator.clipboard?.writeText(txt).catch(() => {});
    setStatus('Move transcript copied to clipboard.', false);
  });

  $('btnParity').addEventListener('click', () => {
    if (!gpu || !gpu.ready) {
      elParityOut.textContent = 'WebGL2 unavailable — running on WASM SIMD CPU.';
      elParityOut.className = 'parity-out visible warn';
      return;
    }
    const res = BOARD.runParityTest(gpu);
    elParityOut.textContent = res.summary;
    elParityOut.className = 'parity-out visible' + (res.pass ? '' : ' warn');
  });

  // --- Boot WASM + Unpack Weights + Init WebGL2 ---
  const { instance } = await WebAssembly.instantiate(BOOT.wasmBytes, {});
  W = instance.exports;

  if (CFG.format === 'mars') {
    const w = BOOT.weightsBytes;
    const n = w.length >>> 2;
    const out = new Uint32Array(W.memory.buffer, W.wasm_get_params_ptr(), n);
    for (let i = 0; i < n; i++) {
      const rot = (w[i] | (w[n + i] << 8) | (w[2 * n + i] << 16) | (w[3 * n + i] << 24)) >>> 0;
      out[i] = ((rot >>> 1) | (rot << 31)) >>> 0;
    }
    W.wasm_init();
    try { gpu = new MarsV4WebGL(W); } catch (e) { gpu = null; }
  } else {
    const w = BOOT.weightsBytes;
    new Uint8Array(W.memory.buffer, W.wasm_get_wire_ptr(), w.length).set(w);
    const np = W.wasm_init_ctrl1(w.length);
    if (np < 0) throw new Error('wasm_init_ctrl1 failed: ' + np);
    try { gpu = new Ctrl1WebGL(W); } catch (e) { gpu = null; }
  }

  useGpu = !!(gpu && gpu.ready);
  elHwDot.classList.toggle('gpu', useGpu);
  const fusedTag = CFG.fusion ? 'WebGL2 Fused GPU' : 'WebGL2 GPU';
  elHwLabel.textContent = useGpu ? fusedTag : 'WASM SIMD CPU';
  if (elFusionStrip && CFG.fusion && CFG.fusion.summaryBadge) {
    elFusionStrip.style.display = 'block';
    elFusionStrip.innerHTML = `<span>Compiler:</span> ${CFG.fusion.summaryBadge}`;
  }
  elGpuShort.textContent = useGpu
    ? (gpu.rendererInfo || 'WebGL2')
        .replace(/^ANGLE \((?:[^,]+,\s*)?/, '')
        .replace(/\s*\(0x[0-9a-fA-F]+.*/, '')
        .replace(/\s*Direct3D.*/i, '')
        .trim()
        .slice(0, 26)
    : 'CPU SIMD128';

  // Init default preset
  const defPr = CAL.presets.find(p => p.id === CAL.defaultPreset) || CAL.presets[4] || CAL.presets[0];
  targetSims = defPr.sims;
  solverMode = defPr.solver;
  buildPresets();
  syncDifficultyUI();

  // Init physical board adapter
  BOARD.init(W, CFG, $('boardMount'), {
    isHumanTurn,
    onHumanMove: (mv) => {
      if (!isHumanTurn()) return;
      if (replayPly !== null) {
        stopReplayPlayback();
        if (replayPly < moveHistory.length) moveHistory = moveHistory.slice(0, replayPly);
        replayPly = null;
        W.wasm_mcts_clear_cache();
      }
      commitMove(mv, false);
    },
    requestRender: renderAll,
    openHowToPlay,
    playSound,
  });

  renderAll();
  advanceTurn();
})();
