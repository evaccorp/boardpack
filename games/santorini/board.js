// =============================================================================
// BoardPack SDK Plugin :: Santorini (5x5) Continuous 360° Isometric 3D Diorama
// Features:
//   - True continuous orthographic 3D projection with smooth back-face culling
//     & dynamic sunlit Mediterranean shading across all 4 marble facades
//   - Natural drag-around-the-field turntable rotation (mouse & touch + inertia)
//     plus smooth 90-degree snap buttons (Q / E)
//   - Tasteful translucent backlit shadow-silhouettes whenever a Builder or
//     active Move/Build target is obscured behind a taller foreground tower
// =============================================================================
window.BoardAdapter = (() => {
  const N = 5, CELLS = 25, NO_BUILD = 31;
  const FILES = ['a', 'b', 'c', 'd', 'e'];

  // Continuous Isometric 3D Projection Constants (viewBox 600 x 500)
  // At camAngle = Math.PI / 4 (45 deg): half-width = 48.1px, half-height = 25.0px!
  const OX = 300, OY = 276;
  const SCALE = 68.0;
  const TILT  = 0.52;
  const FH    = 23.0; // vertical pixel rise per Cycladic marble floor
  const CLIFF_H = 48.0;
  const SUN_X = -0.94, SUN_Y = 0.34; // Warm sunlit Mediterranean upper-left-front light!

  const mvIsStep = (m) => ((m >>> 15) & 1) === 1;
  const mvSetup  = (sq) => (sq & 31) >>> 0;
  const mvStep   = (fr, to, bld) => (0x8000 | (fr & 31) | ((to & 31) << 5) | ((bld & 31) << 10)) >>> 0;
  const mvFr     = (m) => m & 31;
  const mvTo     = (m) => (m >>> 5) & 31;
  const mvBld    = (m) => (m >>> 10) & 31;
  const sqName   = (sq) => (sq >= 0 && sq < CELLS) ? (FILES[sq % N] + String(N - Math.floor(sq / N))) : '—';

  function formatMove(m) {
    if (m === null || m === undefined) return '—';
    const u = m >>> 0;
    if (!mvIsStep(u)) return '@' + sqName(u & 31);
    const fr = mvFr(u), to = mvTo(u), bld = mvBld(u);
    if (bld === NO_BUILD) return `${sqName(fr)}→${sqName(to)}★`;
    return `${sqName(fr)}→${sqName(to)}+${sqName(bld)}`;
  }

  let W, cfg, mountEl, cbs;
  let wellEl, svgEl, stepPillEl, cancelBtnEl, compassEl, footEl;
  let cachedState = null;
  let lastUi = { showMind: false, mindMap: new Map(), humanCanAct: false, lastMove: null, hintMove: null };

  // Continuous 360-degree camera orbit + inertia + smooth 90-deg snap + 3D move/build animations
  let camAngle = Math.PI / 4; // Classic NW isometric starting angle (45 deg)
  let camVel = 0;
  let animTarget = null;
  let moveAnim = null;
  let rafId = 0;
  let hoverSq = -1;

  // Interactive Move -> Build state
  let selFr = -1;
  let selTo = -1;

  // Pointer drag & click state (tracks activePointerId so multi-touch and RAF redraws never misfire)
  let dragActive = false;
  let dragMoved = false;
  let activePointerId = null;
  let downSq = -1;
  let lastPointerWasDrag = false;
  let handledByPointer = false;
  let dragStartX = 0, dragStartY = 0;
  let dragLastX = 0, dragLastY = 0;
  let dragLastT = 0;

  function clearSelection() { selFr = -1; selTo = -1; }

  // Normalize angle to [0, 2*PI)
  function normAngle(a) {
    const t = Math.PI * 2;
    return ((a % t) + t) % t;
  }

  function compassLabel(angle) {
    // World projection: ry = u*sinT + v*cosT (top of screen is (-sinT, -cosT)).
    // At angle = PI/4 -> NW; +PI/2 -> W; +3PI/4 -> SW; +PI -> S; +5PI/4 -> SE; +3PI/2 -> E; +7PI/4 -> NE; 0 -> N.
    const deg = ((angle - Math.PI / 4) * 180 / Math.PI + 3600) % 360;
    const idx = Math.round(deg / 45) & 7;
    const map = ['NW', 'W', 'SW', 'S', 'SE', 'E', 'NE', 'N'];
    return map[idx];
  }

  // Project 3D world point (u, v, zPx) into SVG screen coordinates [x, y, depth]
  // u = col - 2.0 in [-2.5..+2.5], v = row - 2.0 in [-2.5..+2.5], zPx = upward pixels
  function proj3(u, v, zPx, cosT, sinT) {
    const rx = u * cosT - v * sinT;
    const ry = u * sinT + v * cosT;
    return [OX + rx * SCALE, OY + ry * SCALE * TILT - zPx, ry];
  }

  function sqViewportPt(sq, zPx) {
    if (!svgEl || sq < 0 || sq >= CELLS) return null;
    const r = svgEl.getBoundingClientRect();
    if (!r.width || !r.height) return null;
    const p = proj3((sq % N) - 2.0, Math.floor(sq / N) - 2.0, zPx, Math.cos(camAngle), Math.sin(camAngle));
    return [r.left + (p[0] / 600) * r.width, r.top + (p[1] / 500) * r.height];
  }

  function polyStr(pts) {
    return pts.map(p => `${p[0].toFixed(1)},${p[1].toFixed(1)}`).join(' ');
  }

  // Smooth RGB color lerp for dynamic sunlit Mediterranean walls & sandstone cliffs
  function lerpRgb(c1, c2, t) {
    const k = Math.max(0, Math.min(1, t));
    const r = Math.round(c1[0] + (c2[0] - c1[0]) * k);
    const g = Math.round(c1[1] + (c2[1] - c1[1]) * k);
    const b = Math.round(c1[2] + (c2[2] - c1[2]) * k);
    return `rgb(${r},${g},${b})`;
  }

  // 4 horizontal wall normals & corner pairs (local u, v offsets of unit square half-size h)
  // Ordered so each face's outward normal is (nx, ny):
  const WALL_DEFS = [
    { nx:  0, ny:  1, a: [-1,  1], b: [ 1,  1] }, // South (+v)
    { nx:  1, ny:  0, a: [ 1,  1], b: [ 1, -1] }, // East  (+u)
    { nx:  0, ny: -1, a: [ 1, -1], b: [-1, -1] }, // North (-v)
    { nx: -1, ny:  0, a: [-1, -1], b: [-1,  1] }, // West  (-u)
  ];

  // Draw one continuous-angle 3D Cycladic whitewashed marble tier at (uc, vc) from z0 -> z1
  // Returns { svg, minX, maxX, minY, maxY } for exact foreground occlusion checks!
  function marbleBlock3D(uc, vc, half, z0, z1, floorIdx, cosT, sinT) {
    const out = [];
    let minX = 1e9, maxX = -1e9, minY = 1e9, maxY = -1e9;
    const track = (p) => {
      if (p[0] < minX) minX = p[0];
      if (p[0] > maxX) maxX = p[0];
      if (p[1] < minY) minY = p[1];
      if (p[1] > maxY) maxY = p[1];
    };

    // Subtle cast ledge shadow under upper floors
    if (floorIdx > 1) {
      const sh = half * 1.045;
      const sp = [
        proj3(uc - sh, vc - sh, z0 - 0.8, cosT, sinT),
        proj3(uc + sh, vc - sh, z0 - 0.8, cosT, sinT),
        proj3(uc + sh, vc + sh, z0 - 0.8, cosT, sinT),
        proj3(uc - sh, vc + sh, z0 - 0.8, cosT, sinT),
      ];
      out.push(`<polygon points="${polyStr(sp)}" fill="rgba(44,32,20,0.22)"/>`);
    }

    // Draw only front-facing vertical walls with smooth sunlit directional shading!
    for (const w of WALL_DEFS) {
      const rxN = w.nx * cosT - w.ny * sinT;
      const ryN = w.nx * sinT + w.ny * cosT;
      if (ryN <= 0.002) continue; // back-face culled!

      // Sunlight factor based on rotated normal dotted with warm upper-left sun
      const sunDot = rxN * SUN_X + ryN * SUN_Y; // roughly [-1 .. +1]
      const lightT = 0.52 + 0.48 * Math.max(-1, Math.min(1, sunDot * 1.15));
      const wallCol = lerpRgb([180, 165, 144], [250, 245, 234], lightT);
      const strkCol = lerpRgb([146, 132, 112], [208, 196, 178], lightT);

      const p0 = proj3(uc + w.a[0] * half, vc + w.a[1] * half, z0, cosT, sinT);
      const p1 = proj3(uc + w.b[0] * half, vc + w.b[1] * half, z0, cosT, sinT);
      const p2 = proj3(uc + w.b[0] * half, vc + w.b[1] * half, z1, cosT, sinT);
      const p3 = proj3(uc + w.a[0] * half, vc + w.a[1] * half, z1, cosT, sinT);
      track(p0); track(p1); track(p2); track(p3);

      out.push(`<polygon points="${polyStr([p0, p1, p2, p3])}" fill="${wallCol}" stroke="${strkCol}" stroke-width="0.85" stroke-linejoin="round"/>`);

      // Subtle Cycladic arched doorway on L1 & round window on L2 (fades gracefully at grazing angles!)
      const faceVis = Math.min(1, (ryN - 0.12) * 2.2);
      if (faceVis > 0.08 && (floorIdx === 1 || floorIdx === 2)) {
        const winCol = lerpRgb([106, 92, 76], [156, 140, 118], lightT);
        const mx = (p0[0] + p1[0]) * 0.5;
        const myBot = (p0[1] + p1[1]) * 0.5;
        const myTop = (p2[1] + p3[1]) * 0.5;
        const dxW = (p1[0] - p0[0]) * 0.13;
        const dyW = (p1[1] - p0[1]) * 0.13;
        if (floorIdx === 1) {
          const bL = [mx - dxW, myBot - dyW - 1.0];
          const bR = [mx + dxW, myBot + dyW - 1.0];
          const hMid = (myBot - myTop) * 0.56;
          const tL = [bL[0], bL[1] - hMid * 0.68];
          const tR = [bR[0], bR[1] - hMid * 0.68];
          const apex = [mx, myBot - hMid - 3.0];
          out.push(
            `<path d="M${bL[0].toFixed(1)} ${bL[1].toFixed(1)} L${tL[0].toFixed(1)} ${tL[1].toFixed(1)} Q${apex[0].toFixed(1)} ${apex[1].toFixed(1)} ${tR[0].toFixed(1)} ${tR[1].toFixed(1)} L${bR[0].toFixed(1)} ${bR[1].toFixed(1)} Z" fill="${winCol}" opacity="${(0.50 * faceVis).toFixed(2)}"/>`
          );
        } else {
          const cyW = (myBot + myTop) * 0.5;
          out.push(
            `<ellipse cx="${mx.toFixed(1)}" cy="${cyW.toFixed(1)}" rx="${(2.9 * Math.max(0.45, ryN)).toFixed(1)}" ry="3.1" fill="${winCol}" opacity="${(0.46 * faceVis).toFixed(2)}"/>`
          );
        }
      }
    }

    // Sunlit whitewashed roof terrace
    const rp = [
      proj3(uc - half, vc - half, z1, cosT, sinT),
      proj3(uc + half, vc - half, z1, cosT, sinT),
      proj3(uc + half, vc + half, z1, cosT, sinT),
      proj3(uc - half, vc + half, z1, cosT, sinT),
    ];
    for (const p of rp) track(p);
    out.push(`<polygon points="${polyStr(rp)}" fill="url(#sanRoof)" stroke="#dfd5c3" stroke-width="0.9" stroke-linejoin="round"/>`);

    // Golden inlaid crown border on winning Level 3 terrace!
    if (floorIdx === 3) {
      const ih = half * 0.66;
      const ip = [
        proj3(uc - ih, vc - ih, z1, cosT, sinT),
        proj3(uc + ih, vc - ih, z1, cosT, sinT),
        proj3(uc + ih, vc + ih, z1, cosT, sinT),
        proj3(uc - ih, vc + ih, z1, cosT, sinT),
      ];
      out.push(`<polygon points="${polyStr(ip)}" fill="none" stroke="#dfb66b" stroke-width="1.4" opacity="0.90"/>`);
    }

    return { svg: out.join(''), minX, maxX, minY, maxY };
  }

  // Glossy Aegean Cobalt Dome capping a Level 3 tower
  function cobaltDomeSvg(cx, topY) {
    const rx = 25.5, ry = 13.4;
    return (
      `<g pointer-events="none">` +
        `<ellipse cx="${cx.toFixed(1)}" cy="${(topY + 1.5).toFixed(1)}" rx="${(rx + 2).toFixed(1)}" ry="${(ry + 1.2).toFixed(1)}" fill="rgba(12,26,48,0.34)"/>` +
        `<ellipse cx="${cx.toFixed(1)}" cy="${topY.toFixed(1)}" rx="${(rx + 1).toFixed(1)}" ry="${(ry + 0.6).toFixed(1)}" fill="#e9e0cf" stroke="#b9ab94" stroke-width="0.9"/>` +
        `<path d="M${(cx - rx).toFixed(1)} ${topY.toFixed(1)} A${rx.toFixed(1)} ${(rx * 1.08).toFixed(1)} 0 0 1 ${(cx + rx).toFixed(1)} ${topY.toFixed(1)} A${rx.toFixed(1)} ${ry.toFixed(1)} 0 0 1 ${(cx - rx).toFixed(1)} ${topY.toFixed(1)} Z" fill="url(#sanDome)" stroke="#0e316e" stroke-width="1.15"/>` +
        `<path d="M${(cx - rx * 0.62).toFixed(1)} ${(topY - rx * 0.34).toFixed(1)} Q${(cx - rx * 0.25).toFixed(1)} ${(topY - rx * 0.86).toFixed(1)} ${(cx + rx * 0.14).toFixed(1)} ${(topY - rx * 0.80).toFixed(1)}" fill="none" stroke="rgba(218,242,255,0.68)" stroke-width="2.3" stroke-linecap="round"/>` +
        `<circle cx="${cx.toFixed(1)}" cy="${(topY - rx * 1.07).toFixed(1)}" r="3.4" fill="#f2cf88" stroke="#6d4c18" stroke-width="1.0"/>` +
      `</g>`
    );
  }

  // Sculpted Miniature Greek Builder (Azure P1 vs Terracotta P2)
  function builderSvg(cx, roofY, player, isSelected, isPreview, extraLift = 0) {
    const lift = (isSelected ? -6 : 0) - extraLift;
    const by = roofY + lift;
    const shScale = Math.max(0.55, 1.0 - extraLift * 0.012);
    const shOp = Math.max(0.18, 0.44 - extraLift * 0.008);
    const grad = player === 1 ? 'url(#sanP1)' : 'url(#sanP2)';
    const stroke = player === 1 ? '#0c2a5e' : '#631810';
    const trim = player === 1 ? '#c9e8ff' : '#ffe1a8';
    const op = isPreview ? '0.78' : '1';
    const selRing = isSelected
      ? `<ellipse cx="${cx.toFixed(1)}" cy="${(roofY + 1).toFixed(1)}" rx="18" ry="9.5" fill="none" stroke="#f7dc8e" stroke-width="2.6"/>`
      : '';
    return (
      selRing +
      `<g opacity="${op}" pointer-events="none">` +
        `<ellipse cx="${cx.toFixed(1)}" cy="${(roofY + 1.5).toFixed(1)}" rx="${(13.5 * shScale).toFixed(1)}" ry="${(7.2 * shScale).toFixed(1)}" fill="rgba(10,16,26,${shOp.toFixed(2)})"/>` +
        `<ellipse cx="${cx.toFixed(1)}" cy="${(by - 1).toFixed(1)}" rx="12" ry="6.2" fill="${grad}" stroke="${stroke}" stroke-width="1.3"/>` +
        `<path d="M${(cx - 10.5).toFixed(1)} ${(by - 2).toFixed(1)} C${(cx - 9.5).toFixed(1)} ${(by - 16).toFixed(1)}, ${(cx - 6.5).toFixed(1)} ${(by - 24).toFixed(1)}, ${cx.toFixed(1)} ${(by - 25).toFixed(1)} C${(cx + 6.5).toFixed(1)} ${(by - 24).toFixed(1)}, ${(cx + 9.5).toFixed(1)} ${(by - 16).toFixed(1)}, ${(cx + 10.5).toFixed(1)} ${(by - 2).toFixed(1)} Q${cx.toFixed(1)} ${(by + 3.2).toFixed(1)} ${(cx - 10.5).toFixed(1)} ${(by - 2).toFixed(1)} Z" fill="${grad}" stroke="${stroke}" stroke-width="1.35"/>` +
        `<path d="M${(cx - 7.4).toFixed(1)} ${(by - 12).toFixed(1)} Q${cx.toFixed(1)} ${(by - 9.2).toFixed(1)} ${(cx + 7.4).toFixed(1)} ${(by - 12).toFixed(1)}" fill="none" stroke="${trim}" stroke-width="1.8" stroke-linecap="round"/>` +
        `<circle cx="${cx.toFixed(1)}" cy="${(by - 30).toFixed(1)}" r="7.2" fill="${grad}" stroke="${stroke}" stroke-width="1.3"/>` +
        `<circle cx="${(cx - 2.3).toFixed(1)}" cy="${(by - 32.3).toFixed(1)}" r="2.2" fill="#ffffff" opacity="0.55"/>` +
      `</g>`
    );
  }

  // Tasteful Backlit Shadow-Silhouette for a Builder obscured behind a taller foreground tower!
  // Looks like a soft tinted shadow through alabaster marble with a subtle dotted contour.
  function obscuredBuilderShadowSvg(cx, roofY, player, isSelected) {
    const lift = isSelected ? -6 : 0;
    const by = roofY + lift;
    const fill = player === 1 ? '#113c7a' : '#7a2016';
    const rim  = player === 1 ? '#92ceff' : '#ffbaa0';
    return (
      `<g class="san-obscured-shadow" pointer-events="none">` +
        `<ellipse cx="${cx.toFixed(1)}" cy="${(roofY + 1.5).toFixed(1)}" rx="13.5" ry="7.0" fill="${fill}" opacity="0.22"/>` +
        `<path d="M${(cx - 10.5).toFixed(1)} ${(by - 2).toFixed(1)} C${(cx - 9.5).toFixed(1)} ${(by - 16).toFixed(1)}, ${(cx - 6.5).toFixed(1)} ${(by - 24).toFixed(1)}, ${cx.toFixed(1)} ${(by - 25).toFixed(1)} C${(cx + 6.5).toFixed(1)} ${(by - 24).toFixed(1)}, ${(cx + 9.5).toFixed(1)} ${(by - 16).toFixed(1)}, ${(cx + 10.5).toFixed(1)} ${(by - 2).toFixed(1)} Q${cx.toFixed(1)} ${(by + 3.0).toFixed(1)} ${(cx - 10.5).toFixed(1)} ${(by - 2).toFixed(1)} Z" fill="${fill}" fill-opacity="0.30" stroke="${rim}" stroke-width="1.35" stroke-dasharray="3.2 2.4" stroke-opacity="0.82"/>` +
        `<circle cx="${cx.toFixed(1)}" cy="${(by - 30).toFixed(1)}" r="7.2" fill="${fill}" fill-opacity="0.32" stroke="${rim}" stroke-width="1.35" stroke-dasharray="3 2.2" stroke-opacity="0.86"/>` +
      `</g>`
    );
  }

  // Check if a 2D screen point (px, py) at depth `myDepth` is covered by any strictly closer foreground tier or dome
  function isPointObscured(px, py, myDepth, occluders) {
    for (let i = 0; i < occluders.length; i++) {
      const o = occluders[i];
      if (o.depth <= myDepth + 0.08) continue;
      if (o.kind === 'dome') {
        const rx = o.rx - 2;
        const ry = (py <= o.cy) ? (o.ryTop - 2) : (o.ryBot - 2);
        const dx = (px - o.cx) / rx;
        const dy = (py - o.cy) / ry;
        if (dx * dx + dy * dy <= 1.0) return true;
      } else if (px >= o.minX + 3 && px <= o.maxX - 3 && py >= o.minY + 3 && py <= o.maxY - 2) {
        return true;
      }
    }
    return false;
  }

  function legalMoveDests(st, fr) {
    const dests = new Set();
    for (const m of st.legalMoves) {
      if (mvIsStep(m) && mvFr(m) === fr) dests.add(mvTo(m));
    }
    return dests;
  }

  function legalBuildTargets(st, fr, to) {
    const blds = new Map();
    for (const m of st.legalMoves) {
      if (mvIsStep(m) && mvFr(m) === fr && mvTo(m) === to) blds.set(mvBld(m), m);
    }
    return blds;
  }

  function onTileClick(sq) {
    if (!Number.isInteger(sq) || sq < 0 || sq >= CELLS) return;
    if (!cbs.isHumanTurn() || !cachedState || cachedState.terminal) return;
    const st = cachedState;

    // 1. Setup phase (plies 0..3)
    if (st.ply < 4) {
      const mv = mvSetup(sq);
      if (st.legalMoves.includes(mv)) cbs.onHumanMove(mv);
      return;
    }

    // 2. Step B: Build target selection
    if (selFr >= 0 && selTo >= 0) {
      if (sq === selTo) {
        selTo = -1;
        render(st, lastUi);
        return;
      }
      const bMap = legalBuildTargets(st, selFr, selTo);
      if (bMap.has(sq)) {
        const mv = bMap.get(sq);
        clearSelection();
        cbs.onHumanMove(mv);
        return;
      }
      clearSelection();
      render(st, lastUi);
      return;
    }

    // 3. Step A: Move destination selection
    const myWorkers = st.turn === 1 ? [st.workers[0], st.workers[1]] : [st.workers[2], st.workers[3]];
    if (selFr >= 0) {
      if (sq === selFr) {
        clearSelection();
        render(st, lastUi);
        return;
      }
      const dests = legalMoveDests(st, selFr);
      if (dests.has(sq)) {
        const winMv = mvStep(selFr, sq, NO_BUILD);
        if (st.legalMoves.includes(winMv)) {
          clearSelection();
          cbs.onHumanMove(winMv);
          return;
        }
        selTo = sq;
        render(st, lastUi);
        return;
      }
    }

    // 4. Select own Builder
    if (myWorkers.includes(sq)) {
      if (legalMoveDests(st, sq).size > 0) {
        selFr = sq;
        selTo = -1;
        render(st, lastUi);
      }
      return;
    }

    if (selFr >= 0) {
      clearSelection();
      render(st, lastUi);
    }
  }

  // Smooth animation loop for 90-degree button snaps & flick inertia!
  function ensureAnimLoop() {
    if (rafId) return;
    const tick = () => {
      rafId = 0;
      let keep = false;
      if (animTarget !== null) {
        let diff = animTarget - camAngle;
        while (diff > Math.PI) diff -= Math.PI * 2;
        while (diff < -Math.PI) diff += Math.PI * 2;
        if (Math.abs(diff) < 0.005) {
          camAngle = normAngle(animTarget);
          animTarget = null;
        } else {
          camAngle = normAngle(camAngle + diff * 0.24);
          keep = true;
        }
      } else if (!dragActive && Math.abs(camVel) > 0.0008) {
        camAngle = normAngle(camAngle + camVel);
        camVel *= 0.89;
        keep = true;
      } else {
        camVel = 0;
      }
      if (moveAnim) {
        const el = performance.now() - moveAnim.t0;
        const tot = moveAnim.kind === 'setup' ? moveAnim.dur : (moveAnim.bld !== NO_BUILD ? (moveAnim.buildDelay + moveAnim.buildDur) : moveAnim.moveDur);
        if (el >= tot) moveAnim = null;
        else keep = true;
      }
      if (cachedState) renderDiorama(cachedState, lastUi);
      if (keep) rafId = requestAnimationFrame(tick);
    };
    rafId = requestAnimationFrame(tick);
  }

  // Smoothly snap 90 degrees left/right to the nearest crisp isometric diagonal!
  function snapRotate(dir) {
    camVel = 0;
    const base = animTarget !== null ? animTarget : camAngle;
    const quarter = Math.PI / 2;
    // Nearest 45 + k*90 angle in direction `dir` (-1 or +1)
    const idx = Math.round((base - Math.PI / 4) / quarter);
    animTarget = normAngle(Math.PI / 4 + (idx + dir) * quarter);
    ensureAnimLoop();
  }

  function init(wasm, config, mount, callbacks) {
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    document.getElementById('boardCabinet')?.classList.add('san-cabinet');

    mountEl.innerHTML =
      '<div class="san-wrap">' +
        '<div class="san-toolbar">' +
          '<div class="san-step-pill" id="sanStepPill">✨ Setup: Place Builder</div>' +
          '<div class="san-cam-group">' +
            '<button class="san-cam-btn cancel" id="sanCancelBtn" style="display:none;" title="Cancel move preview">✕ Back</button>' +
            '<button class="san-cam-btn" id="sanRotL" title="Rotate 3D island 90° left (shortcut: Q)">⟲</button>' +
            '<span class="san-compass" id="sanCompass">NW</span>' +
            '<button class="san-cam-btn" id="sanRotR" title="Rotate 3D island 90° right (shortcut: E)">⟳</button>' +
          '</div>' +
        '</div>' +
        '<div class="san-well" id="sanWell">' +
          '<svg class="san-svg" id="sanSvg" viewBox="0 0 600 500" role="img" aria-label="Santorini 5x5 Rotatable Isometric 3D Diorama"></svg>' +
        '</div>' +
        '<div class="san-footbar" id="sanFoot"></div>' +
      '</div>';

    wellEl = mountEl.querySelector('#sanWell');
    svgEl = mountEl.querySelector('#sanSvg');
    stepPillEl = mountEl.querySelector('#sanStepPill');
    cancelBtnEl = mountEl.querySelector('#sanCancelBtn');
    compassEl = mountEl.querySelector('#sanCompass');
    footEl = mountEl.querySelector('#sanFoot');

    mountEl.querySelector('#sanRotL').addEventListener('click', () => snapRotate(-1));
    mountEl.querySelector('#sanRotR').addEventListener('click', () => snapRotate(1));
    cancelBtnEl.addEventListener('click', () => {
      if (selTo >= 0) selTo = -1; else clearSelection();
      if (cachedState) render(cachedState, lastUi);
    });

    // Natural Drag-Around-The-Field 360° Turntable Orbit (Mouse + Touch + Inertia!)
    // Defer setPointerCapture until drag threshold (>= 6px) and resolve tile taps on pointerup
    // so 60fps moveAnim SVG rebuilds never drop valid clicks and slow clicks after drags never misfire!
    wellEl.addEventListener('pointerdown', (e) => {
      if (activePointerId !== null) return;
      if (e.button !== undefined && e.button !== 0) return;
      activePointerId = e.pointerId;
      dragActive = true;
      dragMoved = false;
      lastPointerWasDrag = false;
      handledByPointer = false;
      const hit = e.target && e.target.closest ? e.target.closest('[data-sq]') : null;
      downSq = (hit && svgEl.contains(hit)) ? Number(hit.dataset.sq) : -1;
      animTarget = null;
      camVel = 0;
      dragStartX = dragLastX = e.clientX;
      dragStartY = dragLastY = e.clientY;
      dragLastT = performance.now();
    });

    wellEl.addEventListener('pointermove', (e) => {
      if (dragActive) {
        if (e.pointerId !== activePointerId) return;
        const dx = e.clientX - dragLastX;
        const dy = e.clientY - dragLastY;
        const totalDist = Math.hypot(e.clientX - dragStartX, e.clientY - dragStartY);
        if (!dragMoved && totalDist >= 6) {
          dragMoved = true;
          wellEl.classList.add('dragging');
          try { wellEl.setPointerCapture(e.pointerId); } catch (_) {}
        }
        if (dragMoved) {
          const rect = svgEl.getBoundingClientRect();
          const scaleX = 600 / Math.max(1, rect.width);
          const scaleY = 500 / Math.max(1, rect.height);
          const mx = (e.clientX - rect.left) * scaleX;
          const my = (e.clientY - rect.top) * scaleY;
          const sdx = dx * scaleX;
          const sdy = dy * scaleY;

          // Natural hybrid turntable: circular tangential spin around the rim/sea,
          // smoothly blending to direct horizontal turntable drag right over the center!
          const rxE = mx - OX;
          const ryE = (my - OY) / TILT;
          const distE = Math.hypot(rxE, ryE);
          const dHoriz = -sdx * 0.0085;
          let dTheta = dHoriz;
          if (distE > 55) {
            const dPolar = (rxE * (sdy / TILT) - ryE * sdx) / (distE * distE);
            const w = Math.min(1, (distE - 55) / 85);
            dTheta = dHoriz * (1 - w) + Math.max(-0.22, Math.min(0.22, dPolar)) * w;
          }
          camAngle = normAngle(camAngle + dTheta);
          const now = performance.now();
          const dt = Math.max(4, now - dragLastT);
          camVel = camVel * 0.45 + (dTheta * (16 / dt)) * 0.55;
          dragLastT = now;
          if (cachedState) renderDiorama(cachedState, lastUi);
        }
        dragLastX = e.clientX;
        dragLastY = e.clientY;
        return;
      }

      // Hover tile inspection when not dragging
      const hit = e.target.closest('[data-sq]');
      const sq = hit ? Number(hit.dataset.sq) : -1;
      if (sq !== hoverSq) {
        hoverSq = sq;
        if (cachedState) renderFooter(cachedState);
      }
    });

    const endDrag = (e) => {
      if (!dragActive || (activePointerId !== null && e.pointerId !== activePointerId)) return;
      const wasMoved = dragMoved;
      const startedSq = downSq;
      dragActive = false;
      activePointerId = null;
      downSq = -1;
      wellEl.classList.remove('dragging');
      try { if (wellEl.hasPointerCapture(e.pointerId)) wellEl.releasePointerCapture(e.pointerId); } catch (_) {}
      if (wasMoved) {
        lastPointerWasDrag = true;
        handledByPointer = false;
        if (Math.abs(camVel) > 0.003) ensureAnimLoop();
        else camVel = 0;
      } else if (e.type === 'pointerup') {
        lastPointerWasDrag = false;
        const topEl = document.elementFromPoint(e.clientX, e.clientY);
        const upHit = topEl && topEl.closest ? topEl.closest('[data-sq]') : null;
        const upSq = (upHit && svgEl.contains(upHit)) ? Number(upHit.dataset.sq) : -1;
        if (upSq >= 0 && (startedSq < 0 || upSq === startedSq)) {
          handledByPointer = true;
          onTileClick(upSq);
        }
      }
    };
    wellEl.addEventListener('pointerup', endDrag);
    wellEl.addEventListener('pointercancel', endDrag);
    window.addEventListener('pointerup', endDrag);
    window.addEventListener('pointercancel', endDrag);
    wellEl.addEventListener('mouseleave', () => {
      if (!dragActive && hoverSq !== -1) { hoverSq = -1; if (cachedState) renderFooter(cachedState); }
    });

    // Q / E keyboard camera snap (ignored while typing or while tutorial/dialog modal is open)
    document.addEventListener('keydown', (e) => {
      if (document.getElementById('bpTutBackdrop')?.classList.contains('open')) return;
      if (document.querySelector('dialog[open]')) return;
      if (/INPUT|TEXTAREA|SELECT/.test((document.activeElement?.tagName) || '')) return;
      if (e.key === 'q' || e.key === 'Q') snapRotate(-1);
      else if (e.key === 'e' || e.key === 'E') snapRotate(1);
      else if (e.key === 'Escape' && selFr >= 0) { clearSelection(); if (cachedState) render(cachedState, lastUi); }
    });

    // Fallback for programmatic/accessibility synthetic click events (suppressed after real pointer drags/taps)
    svgEl.addEventListener('click', (e) => {
      if (handledByPointer) { handledByPointer = false; return; }
      if (lastPointerWasDrag) { lastPointerWasDrag = false; return; }
      const hit = e.target && e.target.closest ? e.target.closest('[data-sq]') : null;
      if (hit) onTileClick(Number(hit.dataset.sq));
    });

    reset();
  }

  function reset() {
    W.wasm_game_reset();
    clearSelection();
    moveAnim = null;
    hoverSq = -1;
    getState();
  }

  function getState() {
    const s = new Int32Array(W.memory.buffer, W.wasm_game_get_state(), 256);
    const turn = s[0], ply = s[1], winner = s[2], winType = s[3], term = s[4] === 1;
    const lastFr = s[5], lastTo = s[6], lastBld = s[7];
    const workers = [s[8], s[9], s[10], s[11]];
    const maxH1 = s[12], maxH2 = s[13], domes = s[14], threatMask = s[15] >>> 0, nm = s[16];
    const levels = new Int32Array(CELLS);
    for (let i = 0; i < CELLS; i++) levels[i] = s[17 + i];
    const legalMoves = [];
    for (let i = 0; i < nm; i++) legalMoves.push(s[42 + i] >>> 0);

    let goTitle = 'Draw Game', goScore = `L${maxH1} — L${maxH2}`, goSub = 'Reached maximum turn cap.';
    if (winner === 1) {
      goTitle = winType === 1 ? 'Azure Reaches Level 3!' : 'Azure Wins (Trapped)!';
      goSub = winType === 1 ? `Ascended a Level 3 marble tower in ${ply} plies.` : `Left Terracotta with zero legal moves in ${ply} plies.`;
    } else if (winner === 2) {
      goTitle = winType === 1 ? 'Terracotta Reaches Level 3!' : 'Terracotta Wins (Trapped)!';
      goSub = winType === 1 ? `Ascended a Level 3 marble tower in ${ply} plies.` : `Left Azure with zero legal moves in ${ply} plies.`;
    }

    cachedState = {
      turn, ply, winner, winType, terminal: term,
      lastFr, lastTo, lastBld, workers, maxH1, maxH2, domes, threatMask,
      levels, legalMoves,
      p1Score: `L${maxH1}`, p2Score: `L${maxH2}`,
      metaTag: ply < 4 ? `Setup · ${ply}/4 placed` : `Ply ${ply} · ${domes} domes`,
      goTitle, goScore, goSub,
      specialBtn: null,
      statusHint: ply < 4 ? 'Setup (place Builder) · ' : (threatMask ? '⚠ L3 Threat! ' : ''),
    };
    return cachedState;
  }

  function playMove(mv) {
    if (typeof mv !== 'number' || !Number.isInteger(mv) || mv < 0 || mv > 0xFFFF) return { ok: false };
    const prevSt = cachedState || getState();
    const u = mv >>> 0;
    const ok = W.wasm_game_play(u);
    if (!ok) return { ok: false };
    clearSelection();
    const post = getState();
    if (!mvIsStep(u)) {
      const sq = u & 31;
      moveAnim = { kind: 'setup', sq, t0: performance.now(), dur: 260 };
      ensureAnimLoop();
      if (cbs && cbs.fx) {
        const pt = sqViewportPt(sq, 8);
        if (pt) {
          const isP1 = (prevSt ? prevSt.turn : 1) === 1;
          cbs.fx.burst(pt[0], pt[1], {
            delay: 145, count: 12,
            colors: isP1 ? ['#82d2ff', '#ffffff', '#fae09c'] : ['#ff9e78', '#fae09c', '#fff4dc'],
            speed: 1.65, size: 2.8, life: 480, shape: 'mixed',
            ring: { color: isP1 ? '#82d2ff' : '#ffa880', radius: 28, width: 1.8 },
          });
        }
      }
      return { ok: true, notation: formatMove(u), soundType: 'place', fxHandled: true };
    }
    const fr = mvFr(u), to = mvTo(u), bld = mvBld(u);
    const newLv = (bld !== NO_BUILD) ? post.levels[bld] : 0;
    const fromZ = (prevSt ? Math.min(prevSt.levels[fr], 3) : 0) * FH;
    const toZ = Math.min(post.levels[to], 3) * FH;
    const player = prevSt ? prevSt.turn : 1;
    moveAnim = {
      kind: 'step', fr, to, bld, player, fromZ, toZ, newLv,
      t0: performance.now(), moveDur: 225, buildDelay: 145, buildDur: 230,
    };
    ensureAnimLoop();
    if (cbs && cbs.fx) {
      const isP1 = player === 1;
      const toPt = sqViewportPt(to, toZ + 8);
      if (toPt) {
        if (bld === NO_BUILD) {
          cbs.fx.burst(toPt[0], toPt[1] - 10, {
            delay: 210, count: 24, colors: ['#fae09c', '#fff6d8', '#82d2ff', '#f2b84b'],
            speed: 2.5, size: 3.6, life: 780, shape: 'diamond',
            ring: { color: '#fae09c', radius: 46, width: 2.4 },
          });
        } else {
          cbs.fx.burst(toPt[0], toPt[1], {
            delay: 195, count: 8,
            colors: isP1 ? ['#a2deff', '#fff8e8'] : ['#ffb08e', '#fff8e8'],
            speed: 1.25, size: 2.3, life: 360, shape: 'dust',
          });
        }
      }
      if (bld !== NO_BUILD) {
        const bPt = sqViewportPt(bld, newLv === 4 ? (3 * FH + 16) : (newLv * FH));
        if (bPt) {
          if (newLv === 4) {
            cbs.fx.burst(bPt[0], bPt[1], {
              delay: 255, count: 22, colors: ['#7ed0ff', '#3a8cff', '#fae09c', '#ffffff'],
              speed: 2.25, size: 3.3, life: 680, shape: 'diamond',
              ring: { color: '#7ed0ff', radius: 40, width: 2.2 },
            });
          } else {
            cbs.fx.burst(bPt[0], bPt[1], {
              delay: 245, count: 11, colors: ['#fffaf0', '#efe4d0', '#fae09c'],
              speed: 1.5, gravity: 0.06, size: 2.6, life: 460, shape: 'dust',
            });
          }
        }
      }
    }
    return {
      ok: true,
      notation: formatMove(u),
      soundType: 'step',
      soundMeta: { buildLv: newLv, isDome: newLv === 4, isWin: bld === NO_BUILD },
      fxHandled: true,
    };
  }

  function replayHistory(mvs) {
    reset();
    let applied = 0, ok = true;
    for (const m of mvs) {
      if (typeof m !== 'number' || !Number.isInteger(m) || m < 0 || m > 0xFFFF || !W.wasm_game_play(m >>> 0)) {
        ok = false; break;
      }
      applied++;
    }
    moveAnim = null;
    getState();
    return { ok, applied };
  }

  function renderFooter(st) {
    const rightTxt = `Domes: ${st.domes} · Drag or Q/E to rotate`;
    if (hoverSq >= 0 && hoverSq < CELLS) {
      const lv = st.levels[hoverSq];
      const lvName = lv === 0 ? 'Ground Terrace' : (lv === 4 ? 'Cobalt Dome (Locked)' : `Level ${lv} Tower`);
      let occTxt = '';
      if (hoverSq === st.workers[0] || hoverSq === st.workers[1]) occTxt = ' · Azure Builder';
      else if (hoverSq === st.workers[2] || hoverSq === st.workers[3]) occTxt = ' · Terracotta Builder';
      footEl.innerHTML = `<span><strong>${sqName(hoverSq)}</strong> · ${lvName}${occTxt}</span><span>${rightTxt}</span>`;
    } else {
      footEl.innerHTML = `<span>Drag field to orbit 360° · Hover to inspect</span><span>${rightTxt}</span>`;
    }
  }

  // Fast SVG-only diorama redraw (called at 60fps during continuous drag/inertia!)
  function renderDiorama(st, ui) {
    compassEl.textContent = compassLabel(camAngle);
    const cosT = Math.cos(camAngle), sinT = Math.sin(camAngle);
    const myWorkers = st.turn === 1 ? [st.workers[0], st.workers[1]] : [st.workers[2], st.workers[3]];
    const moveDests = (selFr >= 0 && selTo < 0 && ui.humanCanAct) ? legalMoveDests(st, selFr) : new Set();
    const buildMap = (selFr >= 0 && selTo >= 0 && ui.humanCanAct) ? legalBuildTargets(st, selFr, selTo) : new Map();

    // Aggregate Spinor Mind probabilities onto target squares
    const sqMind = new Map();
    if (ui.showMind && ui.mindMap && ui.mindMap.size > 0) {
      ui.mindMap.forEach((v, mv) => {
        const u = mv >>> 0;
        let sq;
        if (!mvIsStep(u)) sq = u & 31;
        else if (selFr >= 0 && selTo >= 0) {
          if (mvFr(u) === selFr && mvTo(u) === selTo && mvBld(u) !== NO_BUILD) sq = mvBld(u);
          else return;
        } else if (selFr >= 0) {
          if (mvFr(u) === selFr) sq = mvTo(u);
          else return;
        } else {
          sq = mvTo(u);
        }
        sqMind.set(sq, (sqMind.get(sq) || 0) + v.share);
      });
    }

    let hintFr = -1, hintTo = -1, hintBld = -1;
    if (ui.hintMove !== null && ui.hintMove !== undefined) {
      const hm = ui.hintMove >>> 0;
      if (!mvIsStep(hm)) hintTo = hm & 31;
      else { hintFr = mvFr(hm); hintTo = mvTo(hm); hintBld = mvBld(hm); }
    }

    const parts = [];
    parts.push(`<defs>
      <linearGradient id="sanTileA" x1="0" y1="0" x2="1" y2="1">
        <stop offset="0%" stop-color="#6fa567"/><stop offset="100%" stop-color="#558951"/>
      </linearGradient>
      <linearGradient id="sanTileB" x1="0" y1="0" x2="1" y2="1">
        <stop offset="0%" stop-color="#62985c"/><stop offset="100%" stop-color="#4a7d47"/>
      </linearGradient>
      <linearGradient id="sanRoof" x1="0" y1="0" x2="1" y2="1">
        <stop offset="0%" stop-color="#ffffff"/><stop offset="100%" stop-color="#f0e7d5"/>
      </linearGradient>
      <radialGradient id="sanDome" cx="35%" cy="28%" r="72%">
        <stop offset="0%" stop-color="#80c6ff"/><stop offset="38%" stop-color="#276fd8"/><stop offset="82%" stop-color="#144496"/><stop offset="100%" stop-color="#0b2861"/>
      </radialGradient>
      <radialGradient id="sanP1" cx="32%" cy="25%" r="74%">
        <stop offset="0%" stop-color="#8fd1ff"/><stop offset="42%" stop-color="#2975e2"/><stop offset="86%" stop-color="#134294"/><stop offset="100%" stop-color="#0b2862"/>
      </radialGradient>
      <radialGradient id="sanP2" cx="32%" cy="25%" r="74%">
        <stop offset="0%" stop-color="#ffbe9e"/><stop offset="42%" stop-color="#df533d"/><stop offset="86%" stop-color="#9e2a1d"/><stop offset="100%" stop-color="#69170f"/>
      </radialGradient>
    </defs>`);

    // 1. Shimmering Mediterranean ripples gently rotating around the floating cliff base
    const seaY = OY + CLIFF_H * 0.92;
    parts.push(
      `<ellipse cx="${OX}" cy="${seaY.toFixed(1)}" rx="268" ry="134" fill="none" stroke="rgba(182,232,255,0.15)" stroke-width="2" stroke-dasharray="28 18" stroke-dashoffset="${(camAngle * 140).toFixed(1)}"/>` +
      `<ellipse cx="${OX}" cy="${seaY.toFixed(1)}" rx="248" ry="120" fill="rgba(6,22,38,0.34)"/>` +
      `<ellipse cx="${OX}" cy="${seaY.toFixed(1)}" rx="240" ry="114" fill="none" stroke="rgba(218,246,255,0.26)" stroke-width="2.1"/>`
    );

    // 2. Continuous 3D Aegean Sandstone Cliff Plinth (exact back-face culled + dynamic sun!)
    const HP = 2.60; // slightly wider than 2.5 grid for carved marble apron rim
    const coordLayer = [];
    for (let wi = 0; wi < WALL_DEFS.length; wi++) {
      const w = WALL_DEFS[wi];
      const rxN = w.nx * cosT - w.ny * sinT;
      const ryN = w.nx * sinT + w.ny * cosT;
      if (ryN <= 0.002) continue;

      const sunDot = rxN * SUN_X + ryN * SUN_Y;
      const lightT = 0.50 + 0.50 * Math.max(-1, Math.min(1, sunDot * 1.1));
      const cTop = lerpRgb([144, 114, 80], [216, 192, 154], lightT);
      const cStrk = lerpRgb([74, 54, 34], [126, 98, 66], lightT);

      const t0 = proj3(w.a[0] * HP, w.a[1] * HP, 0, cosT, sinT);
      const t1 = proj3(w.b[0] * HP, w.b[1] * HP, 0, cosT, sinT);
      const b1 = proj3(w.b[0] * HP * 0.955, w.b[1] * HP * 0.955, -CLIFF_H, cosT, sinT);
      const b0 = proj3(w.a[0] * HP * 0.955, w.a[1] * HP * 0.955, -CLIFF_H, cosT, sinT);

      parts.push(`<polygon points="${polyStr([t0, t1, b1, b0])}" fill="${cTop}" stroke="${cStrk}" stroke-width="1.2" stroke-linejoin="round"/>`);
      // Sandstone strata bands
      const s1a = proj3(w.a[0] * HP * 0.985, w.a[1] * HP * 0.985, -16, cosT, sinT);
      const s1b = proj3(w.b[0] * HP * 0.985, w.b[1] * HP * 0.985, -16, cosT, sinT);
      const s2a = proj3(w.a[0] * HP * 0.97,  w.a[1] * HP * 0.97,  -32, cosT, sinT);
      const s2b = proj3(w.b[0] * HP * 0.97,  w.b[1] * HP * 0.97,  -32, cosT, sinT);
      parts.push(
        `<line x1="${s1a[0].toFixed(1)}" y1="${s1a[1].toFixed(1)}" x2="${s1b[0].toFixed(1)}" y2="${s1b[1].toFixed(1)}" stroke="rgba(255,244,220,0.24)" stroke-width="1.4"/>` +
        `<line x1="${s2a[0].toFixed(1)}" y1="${s2a[1].toFixed(1)}" x2="${s2b[0].toFixed(1)}" y2="${s2b[1].toFixed(1)}" stroke="rgba(42,26,12,0.26)" stroke-width="1.5"/>`
      );

      // Front-facing edge coordinates gliding smoothly along whichever sandstone walls face you!
      const lblOp = Math.min(1, Math.max(0, (ryN - 0.14) / 0.28));
      if (lblOp > 0.05) {
        for (let i = 0; i < N; i++) {
          let uL, vL, lbl;
          if (wi === 0) { uL = i - 2; vL = HP; lbl = FILES[i].toUpperCase(); }          // South: A..E
          else if (wi === 2) { uL = i - 2; vL = -HP; lbl = FILES[i].toUpperCase(); }    // North: A..E
          else if (wi === 1) { uL = HP; vL = i - 2; lbl = String(N - i); }              // East:  5..1
          else { uL = -HP; vL = i - 2; lbl = String(N - i); }                           // West:  5..1
          const lp = proj3(uL * 0.99, vL * 0.99, -23, cosT, sinT);
          coordLayer.push(
            `<text x="${lp[0].toFixed(1)}" y="${(lp[1] + 4).toFixed(1)}" text-anchor="middle" fill="#fff4d8" stroke="rgba(38,24,10,0.72)" stroke-width="2.1" paint-order="stroke" font-family="monospace" font-size="11.5" font-weight="700" opacity="${lblOp.toFixed(2)}" pointer-events="none">${lbl}</text>`
          );
        }
      }
    }

    // Carved limestone island apron top
    const apronPts = [
      proj3(-HP, -HP, 0, cosT, sinT),
      proj3( HP, -HP, 0, cosT, sinT),
      proj3( HP,  HP, 0, cosT, sinT),
      proj3(-HP,  HP, 0, cosT, sinT),
    ];
    parts.push(`<polygon points="${polyStr(apronPts)}" fill="#e6dac3" stroke="#b9a68a" stroke-width="1.5" stroke-linejoin="round"/>`);

    // 3. Exact Painter's Depth Sort over all 25 tiles at ANY angle theta!
    const drawOrder = [];
    for (let r = 0; r < N; r++) {
      for (let c = 0; c < N; c++) {
        const u = c - 2.0, v = r - 2.0;
        const depth = u * sinT + v * cosT;
        drawOrder.push({ sq: r * N + c, r, c, u, v, depth });
      }
    }
    drawOrder.sort((a, b) => a.depth - b.depth);

    // Effective worker positions (accounting for Step-B preview when selTo >= 0)
    const effWorkers = st.workers.slice();
    if (selFr >= 0 && selTo >= 0) {
      const idx = effWorkers.indexOf(selFr);
      if (idx >= 0) effWorkers[idx] = selTo;
    }

    // Collect foreground occluder bounding boxes, builder anchors, obscured roof hints, Mind pills, and priority hit-targets
    const occluders = [];
    const builderMeta = [];
    const targetRoofMeta = [];
    const mindLayer = [];
    const hitLayer = [];
    const fxLayer = [];
    const animNow = moveAnim ? (performance.now() - moveAnim.t0) : 0;
    const hopActive = !!(moveAnim && moveAnim.kind === 'step' && animNow < moveAnim.moveDur);
    const buildActive = !!(moveAnim && moveAnim.kind === 'step' && moveAnim.bld !== NO_BUILD);
    const buildBt = buildActive ? Math.max(0, Math.min(1, (animNow - moveAnim.buildDelay) / moveAnim.buildDur)) : 1;
    const setupActive = !!(moveAnim && moveAnim.kind === 'setup' && animNow < moveAnim.dur);

    for (const item of drawOrder) {
      const { sq, r, c, u, v, depth } = item;
      const rawLv = st.levels[sq];
      const isBuildTile = buildActive && sq === moveAnim.bld;
      const lv = (isBuildTile && animNow < moveAnim.buildDelay) ? Math.max(0, rawLv - 1) : rawLv;
      const isDark = ((r + c) & 1) === 1;

      const isSetupTarget = st.ply < 4 && ui.humanCanAct && !st.terminal && st.legalMoves.includes(mvSetup(sq));
      const isMoveDest = moveDests.has(sq);
      const isBuildDest = buildMap.has(sq);
      const isOwnMovable = st.ply >= 4 && selTo < 0 && ui.humanCanAct && !st.terminal && myWorkers.includes(sq) && legalMoveDests(st, sq).size > 0;
      const isPreviewWorker = (selTo === sq);
      const clickable = isSetupTarget || isMoveDest || isBuildDest || isOwnMovable || isPreviewWorker;

      const isLast = st.ply > 0 && (sq === st.lastTo || sq === st.lastBld);
      const isThreat = ((st.threatMask >>> sq) & 1) === 1;
      const isHint = (sq === hintFr || sq === hintTo || sq === hintBld);

      // Ground meadow tile
      const gh = 0.485;
      const gPts = [
        proj3(u - gh, v - gh, 0, cosT, sinT),
        proj3(u + gh, v - gh, 0, cosT, sinT),
        proj3(u + gh, v + gh, 0, cosT, sinT),
        proj3(u - gh, v + gh, 0, cosT, sinT),
      ];
      let tileSvg = `<g class="san-tile-hit${clickable ? ' clickable' : ''}" data-sq="${sq}">`;
      tileSvg += `<polygon points="${polyStr(gPts)}" fill="${isDark ? 'url(#sanTileB)' : 'url(#sanTileA)'}" stroke="#396637" stroke-width="1.15"/>`;

      // Stack 3D Cycladic marble floors (1..min(lv, 3)), animating newly dropped floor!
      const floors = Math.min(lv, 3);
      const halfSc = [0.46, 0.44, 0.405, 0.37];
      const buildEase = 1 - Math.pow(1 - buildBt, 3);
      const blockDrop = (isBuildTile && animNow >= moveAnim.buildDelay && rawLv <= 3 && buildBt < 1)
        ? (1 - buildEase) * 24 : 0;
      for (let f = 1; f <= floors; f++) {
        const dz = (f === floors) ? blockDrop : 0;
        const blk = marbleBlock3D(u, v, halfSc[f], (f - 1) * FH + dz, f * FH + dz, f, cosT, sinT);
        tileSvg += blk.svg;
        // Register each individual marble tier so narrow upper tiers never inherit L1's wide X footprint
        occluders.push({ sq, depth, kind: 'box', minX: blk.minX, maxX: blk.maxX, minY: blk.minY, maxY: blk.maxY });
      }

      const roofZ = floors * FH;
      const roofCenter = proj3(u, v, roofZ, cosT, sinT);
      const cx = roofCenter[0], roofY = roofCenter[1];
      const rh = halfSc[floors] * 0.92;
      const roofPoly = [
        proj3(u - rh, v - rh, roofZ, cosT, sinT),
        proj3(u + rh, v - rh, roofZ, cosT, sinT),
        proj3(u + rh, v + rh, roofZ, cosT, sinT),
        proj3(u - rh, v + rh, roofZ, cosT, sinT),
      ];
      const roofPolyStr = polyStr(roofPoly);

      // Cobalt Dome if level == 4 (with drop-in bounce on freshly built dome!)
      if (lv === 4) {
        const domeDrop = (isBuildTile && animNow >= moveAnim.buildDelay && buildBt < 1) ? (1 - buildEase) * 26 : 0;
        tileSvg += cobaltDomeSvg(cx, roofY - domeDrop);
        occluders.push({ sq, depth, kind: 'dome', cx, cy: roofY - domeDrop, rx: 25.5, ryTop: 27.5, ryBot: 13.4 });
      }
      if (isBuildTile && animNow >= moveAnim.buildDelay && buildBt > 0.45 && buildBt < 1) {
        const rt = (buildBt - 0.45) / 0.55;
        const rrx = 16 + rt * 18, rry = 8 + rt * 9;
        const rcol = rawLv === 4 ? '#9ad5ff' : '#fff0be';
        fxLayer.push(`<ellipse cx="${cx.toFixed(1)}" cy="${roofY.toFixed(1)}" rx="${rrx.toFixed(1)}" ry="${rry.toFixed(1)}" fill="none" stroke="${rcol}" stroke-width="2.2" opacity="${((1 - rt) * 0.85).toFixed(2)}" pointer-events="none"/>`);
      }

      // Highlight overlays directly on the elevated roof quad
      if (lv < 4) {
        if (isLast) {
          tileSvg += `<polygon points="${roofPolyStr}" fill="rgba(242,207,136,0.22)" stroke="#f2cf88" stroke-width="1.8" pointer-events="none"/>`;
        }
        if (isThreat && !st.terminal) {
          tileSvg += `<polygon points="${roofPolyStr}" fill="rgba(232,74,60,0.34)" stroke="#ff8e7a" stroke-width="2.2" pointer-events="none"/>`;
          if (!isMoveDest && !isBuildDest) {
            targetRoofMeta.push({ sq, cx, roofY, depth, polyStr: roofPolyStr, kind: 'threat', lbl: 'L3!' });
          }
        }
        if (isHint) {
          tileSvg += `<polygon points="${roofPolyStr}" fill="rgba(70,200,132,0.34)" stroke="#7ef5b4" stroke-width="2.4" pointer-events="none"/>`;
        }
        if (isSetupTarget) {
          tileSvg += `<circle cx="${cx.toFixed(1)}" cy="${roofY.toFixed(1)}" r="5" fill="rgba(255,244,205,0.62)" stroke="#234d2c" stroke-width="1.2" pointer-events="none"/>`;
        }
        if (isMoveDest) {
          const isWinStep = (rawLv === 3);
          const colFill = isWinStep ? 'rgba(248,205,88,0.48)' : 'rgba(66,216,136,0.38)';
          const colStrk = isWinStep ? '#fff1a8' : '#7ef5b4';
          tileSvg += `<polygon points="${roofPolyStr}" fill="${colFill}" stroke="${colStrk}" stroke-width="2.4" pointer-events="none"/>`;
          if (isWinStep) {
            tileSvg += `<text x="${cx.toFixed(1)}" y="${(roofY + 4).toFixed(1)}" text-anchor="middle" fill="#fff8d0" stroke="#4a2e08" stroke-width="2.4" paint-order="stroke" font-size="11.5" font-weight="700" pointer-events="none">★ WIN</text>`;
          } else {
            tileSvg += `<circle cx="${cx.toFixed(1)}" cy="${roofY.toFixed(1)}" r="6" fill="#176138" stroke="#9bf5c4" stroke-width="1.8" pointer-events="none"/>`;
          }
          targetRoofMeta.push({ sq, cx, roofY, depth, polyStr: roofPolyStr, kind: isWinStep ? 'win' : 'move', lbl: isWinStep ? '★ WIN' : '' });
        }
        if (isBuildDest) {
          const isDomeBuild = (rawLv === 3);
          const bFill = isDomeBuild ? 'rgba(72,158,255,0.42)' : 'rgba(245,184,72,0.42)';
          const bStrk = isDomeBuild ? '#9ed4ff' : '#ffe08a';
          const bTxt = isDomeBuild ? 'DOME' : `+L${rawLv + 1}`;
          tileSvg += `<polygon points="${roofPolyStr}" fill="${bFill}" stroke="${bStrk}" stroke-width="2.4" pointer-events="none"/>`;
          tileSvg += `<text x="${cx.toFixed(1)}" y="${(roofY + 4).toFixed(1)}" text-anchor="middle" fill="#ffffff" stroke="#2c1a08" stroke-width="2.4" paint-order="stroke" font-family="monospace" font-size="10.2" font-weight="700" pointer-events="none">${bTxt}</text>`;
          targetRoofMeta.push({ sq, cx, roofY, depth, polyStr: roofPolyStr, kind: isDomeBuild ? 'dome' : 'build', lbl: bTxt });
        }
        if (clickable) {
          tileSvg += `<polygon class="san-hover-hi" points="${roofPolyStr}" fill="#fff5d0"/>`;
        }
      }

      // Sculpted Builder standing on top of roofY (deferred to parabolic arc while hopping!)
      let wOwner = 0;
      if (sq === effWorkers[0] || sq === effWorkers[1]) wOwner = 1;
      else if (sq === effWorkers[2] || sq === effWorkers[3]) wOwner = 2;
      if (wOwner > 0 && !(hopActive && sq === moveAnim.to)) {
        const isSel = (selFr === sq && selTo < 0) || (selTo === sq);
        let setupLift = 0;
        if (setupActive && sq === moveAnim.sq) {
          const stT = animNow / moveAnim.dur;
          setupLift = Math.pow(1 - stT, 2.6) * 26;
        }
        tileSvg += builderSvg(cx, roofY, wOwner, isSel, selTo === sq, setupLift);
        builderMeta.push({ sq, cx, roofY, depth, player: wOwner, isSel });
      }

      // Priority click & hover hit-target for active Move/Build/Setup/OwnBuilder/PreviewWorker tiles
      // Rendered in painter's drawOrder so foreground Builders (including Step-B preview) always win clicks over behind-tiles!
      if (clickable && rawLv < 4) {
        if (isMoveDest || isBuildDest || isSetupTarget) {
          hitLayer.push(`<polygon class="san-tile-hit san-hit-roof clickable" data-sq="${sq}" points="${roofPolyStr}"/>`);
        } else if (isOwnMovable || isPreviewWorker) {
          hitLayer.push(`<polygon class="san-tile-hit san-hit-roof clickable" data-sq="${sq}" points="${roofPolyStr}"/>`);
          hitLayer.push(`<ellipse class="san-tile-hit clickable" data-sq="${sq}" cx="${cx.toFixed(1)}" cy="${(roofY - 14).toFixed(1)}" rx="15" ry="20" fill="transparent"/>`);
        }
      }

      // Floating Spinor Mind roof probability pill (shifted above roof badges so it never covers ★ WIN / DOME / +L#)
      if (ui.showMind && sqMind.has(sq) && lv < 4 && wOwner === 0) {
        const pct = Math.round(sqMind.get(sq) * 100);
        if (pct >= 3) {
          const pillY = (isMoveDest || isBuildDest) ? (roofY - 18) : roofY;
          mindLayer.push(
            `<g pointer-events="none">` +
              `<rect x="${(cx - 15).toFixed(1)}" y="${(pillY - 8.5).toFixed(1)}" width="30" height="16" rx="5" fill="rgba(14,11,9,0.88)" stroke="#f2cf88" stroke-width="1.1"/>` +
              `<text x="${cx.toFixed(1)}" y="${(pillY + 3).toFixed(1)}" text-anchor="middle" fill="#f7dc94" font-family="monospace" font-size="9.8" font-weight="700">${pct}%</text>` +
            `</g>`
          );
        }
      }

      tileSvg += '</g>';
      parts.push(tileSvg);
    }

    // 4. Tasteful Shadowed Silhouette Overlay for any Builder or active target obscured behind a tall tower!
    const obscuredLayer = [];
    for (const b of builderMeta) {
      const hiddenBase = isPointObscured(b.cx, b.roofY - 8, b.depth, occluders);
      const hiddenHead = isPointObscured(b.cx, b.roofY - 26, b.depth, occluders);
      if (hiddenBase || hiddenHead) {
        obscuredLayer.push(obscuredBuilderShadowSvg(b.cx, b.roofY, b.player, b.isSel));
      }
    }
    for (const t of targetRoofMeta) {
      if (isPointObscured(t.cx, t.roofY, t.depth, occluders)) {
        const strokeCol = t.kind === 'threat' ? '#ff9c8a' : (t.kind === 'win' ? '#fff0a6' : (t.kind === 'move' ? '#7ef5b4' : (t.kind === 'dome' ? '#9ed4ff' : '#ffe08a')));
        const fillCol = t.kind === 'threat' ? 'rgba(130,30,22,0.32)' : (t.kind === 'move' ? 'rgba(22,82,48,0.28)' : 'rgba(66,46,16,0.28)');
        obscuredLayer.push(
          `<g class="san-obscured-target" pointer-events="none">` +
            `<polygon points="${t.polyStr}" fill="${fillCol}" stroke="${strokeCol}" stroke-width="1.8" stroke-dasharray="4 3" opacity="0.88"/>` +
            (t.lbl ? `<text x="${t.cx.toFixed(1)}" y="${(t.roofY + 3.5).toFixed(1)}" text-anchor="middle" fill="${strokeCol}" stroke="rgba(18,12,8,0.82)" stroke-width="2.2" paint-order="stroke" font-family="monospace" font-size="9.5" font-weight="700">${t.lbl}</text>` : '') +
          `</g>`
        );
      }
    }

    // Smooth 3D Parabolic Hop Arc for moving Builder!
    if (hopActive) {
      const mt = Math.max(0, Math.min(1, animNow / moveAnim.moveDur));
      const sm = mt * mt * (3 - 2 * mt);
      const uFr = (moveAnim.fr % N) - 2.0, vFr = Math.floor(moveAnim.fr / N) - 2.0;
      const uTo = (moveAnim.to % N) - 2.0, vTo = Math.floor(moveAnim.to / N) - 2.0;
      const uH = uFr + (uTo - uFr) * sm;
      const vH = vFr + (vTo - vFr) * sm;
      const zGround = moveAnim.fromZ + (moveAnim.toZ - moveAnim.fromZ) * sm;
      const arc = Math.sin(mt * Math.PI) * 28;
      const hp = proj3(uH, vH, zGround, cosT, sinT);
      fxLayer.push(builderSvg(hp[0], hp[1], moveAnim.player, false, false, arc));
    }

    parts.push(...coordLayer, ...obscuredLayer, ...fxLayer, ...mindLayer, ...hitLayer);
    svgEl.innerHTML = parts.join('');
  }

  function render(st, ui) {
    const u = ui || lastUi;
    lastUi = u;
    const myWorkers = st.turn === 1 ? [st.workers[0], st.workers[1]] : [st.workers[2], st.workers[3]];
    if (!u.humanCanAct || st.terminal || st.ply < 4 ||
        (selFr >= 0 && (!myWorkers.includes(selFr) || legalMoveDests(st, selFr).size === 0)) ||
        (selTo >= 0 && legalBuildTargets(st, selFr, selTo).size === 0)) {
      clearSelection();
    }

    cancelBtnEl.style.display = (selFr >= 0 && u.humanCanAct && !st.terminal) ? 'inline-flex' : 'none';
    if (st.terminal) {
      stepPillEl.className = 'san-step-pill';
      stepPillEl.textContent = `🏛 ${st.goTitle}`;
    } else if (!u.humanCanAct) {
      stepPillEl.className = 'san-step-pill';
      stepPillEl.textContent = `⏳ ${cfg.modelDisplay} planning tower move…`;
    } else if (st.ply < 4) {
      const num = (st.turn === 1 ? (st.workers[0] < 0 ? 1 : 2) : (st.workers[2] < 0 ? 1 : 2));
      stepPillEl.className = 'san-step-pill';
      stepPillEl.textContent = `✨ Setup: Place your Builder ${num} of 2 on any tile`;
    } else if (selTo >= 0) {
      stepPillEl.className = 'san-step-pill build-phase';
      stepPillEl.textContent = `🔨 Step 2: Click a golden square near ${sqName(selTo)} to Build`;
    } else if (selFr >= 0) {
      stepPillEl.className = 'san-step-pill';
      stepPillEl.textContent = `👣 Step 1: Move ${sqName(selFr)} to a glowing green roof`;
    } else if (st.threatMask) {
      stepPillEl.className = 'san-step-pill threat-phase';
      stepPillEl.textContent = '⚠ Level 3 Threat! Cap it with a Dome or Win!';
    } else {
      stepPillEl.className = 'san-step-pill';
      stepPillEl.textContent = '👣 Step 1: Click one of your Builders to move';
    }

    renderDiorama(st, u);
    renderFooter(st);
  }

  function prepareMctsReset(r) { return W.wasm_game_reset_mcts(r ? 1 : 0); }
  function prepareRootEval() { W.wasm_game_prepare_root_eval(); }

  function trySolver(mode, st, evalOneFn) {
    if (mode <= 0 || st.terminal) return { found: false };
    const raw = W.wasm_game_try_solver(mode);
    if (raw < 0) return { found: false };
    const isBlock = (raw & 0x10000) !== 0;
    const mv = (raw & 0xFFFF) >>> 0;
    const isL3Win = !isBlock && mvBld(mv) === NO_BUILD;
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
      label: isL3Win ? 'Level 3 Victory!' : (isBlock ? 'Forced Dome Defense' : 'Forced Trap Win!'),
      evalP1,
      marginText: isL3Win ? 'Instant L3 Win' : (isBlock ? 'Forced Block' : 'Opponent Trapped'),
    };
  }

  function evalFromP1(q, st) { return st.turn === 1 ? q : -q; }
  function formatMargin(mar, qP1, st) {
    const dh = st.maxH1 - st.maxH2;
    const hStr = dh === 0 ? `Tied L${st.maxH1}` : (dh > 0 ? `Azure +${dh}F` : `Terra +${-dh}F`);
    return `${hStr} (${Math.round((qP1 + 1) * 50)}%)`;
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
    init, reset, getState, playMove, replayHistory, render, formatMove, clearSelection,
    prepareMctsReset, prepareRootEval, trySolver, evalFromP1, formatMargin, runParityTest,
  };
})();
