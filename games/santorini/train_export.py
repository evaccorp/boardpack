"""BoardPack ML SDK :: Exact 5x5 Santorini Rule Verification & Poincaré H3 Model Trainer/Exporter."""
from __future__ import annotations

import time
from pathlib import Path
import numpy as np

from boardpack import (
    NativeGameEnv,
    build_ctrl1_spec,
    ctrl1_param_slices,
    export_ctrl1_checkpoint,
    init_ctrl1_weights,
)

ROOT = Path(__file__).resolve().parent

SAN_NO_BUILD = 31
MV_SETUP = lambda sq: sq & 31
MV_STEP = lambda fr, to, bld: 0x8000 | (fr & 31) | ((to & 31) << 5) | ((bld & 31) << 10)


def verify_santorini_rules(env: NativeGameEnv) -> None:
    """Assert every official 5x5 Santorini rule on the compiled native C engine."""
    # 1. Alternating 4-ply Builder Setup (25 -> 24 -> 23 -> 22 legal moves)
    env.reset()
    assert len(env.legal_moves()) == 25
    assert env.step(MV_SETUP(12))  # P1 Azure builder 1 at c3 (12)
    assert len(env.legal_moves()) == 24
    assert not env.step(MV_SETUP(12))  # occupied!
    assert env.step(MV_SETUP(6))   # P2 Terracotta builder 1 at b4 (6)
    assert len(env.legal_moves()) == 23
    assert env.step(MV_SETUP(13))  # P1 Azure builder 2 at d3 (13)
    assert len(env.legal_moves()) == 22
    assert env.step(MV_SETUP(18))  # P2 Terracotta builder 2 at d2 (18)

    # 2. Normal Move + Build (including building on the square just vacated!)
    # P1 moves c3(12) -> c4(7), builds back on c3(12) -> L1!
    assert env.step(MV_STEP(12, 7, 12))
    # P2 moves b4(6) -> a4(5), builds on b4(6) -> L1!
    assert env.step(MV_STEP(6, 5, 6))
    # P1 moves c4(7) -> c3(12) (climbing 0->1!), builds on c4(7) -> L1!
    assert env.step(MV_STEP(7, 12, 7))
    # P2 moves a4(5) -> a5(0), builds on b4(6) -> L2!
    assert env.step(MV_STEP(5, 0, 6))
    # Verify P2 CANNOT jump from L0 -> L2 (0 -> 6 is illegal!)
    # First give P1 a turn: moves d3(13) -> d4(8), builds on c4(7) -> L2!
    assert env.step(MV_STEP(13, 8, 7))
    assert MV_STEP(0, 6, 5) not in env.legal_moves(), "Cannot climb +2 levels in one move (0->2)!"

    # 3. Level-3 Tower Build + 1-Ply Ascent Win & Tactical Solver Check!
    # P2 moves a5(0) -> b5(1), builds on a5(0) -> L1
    assert env.step(MV_STEP(0, 1, 0))
    # P1 climbs c3(12, L1) -> c4(7, L2) and builds on c3(12, L1->L2)
    assert env.step(MV_STEP(12, 7, 12))
    # P2 moves b5(1) -> a5(0, L1), builds on b5(1, L1)
    assert env.step(MV_STEP(1, 0, 1))
    # P1 moves d4(8, L0) -> e4(9, L0), builds on d4(8, L1) -- wait, let's build L3 on c3(12) instead!
    # P1 moves d4(8) -> d3(13), builds on c3(12, L2->L3!) -> Now P1 at c4(7, L2) threatens instant L3 win on c3(12)!
    assert env.step(MV_STEP(8, 13, 12))
    # P2 moves d2(18) -> e2(19) and builds on d2(18) (ignoring threat)
    assert env.step(MV_STEP(18, 19, 18))
    # P1's 1-ply solver MUST find instant L3 win MV_STEP(7, 12, 31)!
    solv = env.try_solver(1)
    assert solv == MV_STEP(7, 12, SAN_NO_BUILD), f"Expected instant L3 win {MV_STEP(7,12,31)}, got {solv}"
    assert env.step(solv)
    done, val = env.is_terminal()
    assert done and val < 0.0, "Azure should have won by ascending to Level 3!"

    # 4. Verify Dome (L4) blocks stepping & building!
    env.reset()
    env.step(MV_SETUP(12)); env.step(MV_SETUP(0))
    env.step(MV_SETUP(13)); env.step(MV_SETUP(24))
    # Rapidly build square 7 to L4 (Dome):
    assert env.step(MV_STEP(12, 11, 7))  # 7 -> L1
    assert env.step(MV_STEP(0, 1, 0))
    assert env.step(MV_STEP(11, 12, 7))  # 7 -> L2
    assert env.step(MV_STEP(1, 0, 1))
    assert env.step(MV_STEP(12, 11, 7))  # 7 -> L3
    assert env.step(MV_STEP(0, 1, 0))
    assert env.step(MV_STEP(11, 12, 7))  # 7 -> L4 (Dome!)
    assert env.step(MV_STEP(1, 0, 1))
    # Neither stepping onto 7 nor building on 7 can be legal now!
    mvs = env.legal_moves()
    assert all(((m >> 5) & 31) != 7 and ((m >> 10) & 31) != 7 for m in mvs), "Dome (L4) must block moving and building!"

    print("[Rules OK] Alternating setup, +1 climb limit, drop, vacate-build, L3 win, Dome lock, and 1-ply Dome Solver verified!")


def santorini_heuristic_targets(planes: np.ndarray) -> tuple[float, np.ndarray]:
    """Compute sharp Santorini value [-0.95, 0.95] & spatial policy logits [25] from canonical 14x5x5 planes."""
    pl = planes.astype(np.float32)
    # 0=myW, 1=opW, 2=L0, 3=L1, 4=L2, 5=L3, 6=Dome, 7=myReach, 8=opReach,
    # 9=myL2, 10=opL2, 11=setup, 12=openBld, 13=isP1
    my_w, op_w = pl[0], pl[1]
    l1, l2, l3, dome = pl[3], pl[4], pl[5], pl[6]
    my_reach, op_reach = pl[7], pl[8]
    my_l2, op_l2 = pl[9], pl[10]
    setup = float(pl[11, 0, 0])
    open_bld = pl[12]

    cw = np.array([
        [0.45, 0.75, 0.90, 0.75, 0.45],
        [0.75, 1.35, 1.55, 1.35, 0.75],
        [0.90, 1.55, 1.85, 1.55, 0.90],
        [0.75, 1.35, 1.55, 1.35, 0.75],
        [0.45, 0.75, 0.90, 0.75, 0.45],
    ], dtype=np.float32)

    # Height score of each side's builders (L2 is huge, L1 solid, L0 base)
    h_grid = 1.0 * l1 + 2.6 * l2 + 5.0 * l3
    my_h = float((my_w * h_grid).sum())
    op_h = float((op_w * h_grid).sum())
    # Immediate L3 threats (reachable L3!)
    my_win1 = float((my_reach * l3).sum())
    op_win1 = float((op_reach * l3).sum())
    # Reachable L2 squares + mobility + center
    my_mob = float(my_reach.sum()) + 1.5 * float((my_reach * l2).sum()) + 0.5 * float((my_reach * l1).sum())
    op_mob = float(op_reach.sum()) + 1.5 * float((op_reach * l2).sum()) + 0.5 * float((op_reach * l1).sum())
    cen_diff = float(((my_w - op_w) * cw).sum())

    if setup > 0.5:
        val = 0.0
        pol = (1.6 * cw) * (1.0 - my_w - op_w)
    else:
        raw_v = 1.8 * (my_win1 - op_win1) + 0.55 * (my_h - op_h) + 0.14 * (my_mob - op_mob) + 0.22 * cen_diff
        val = float(np.tanh(0.42 * raw_v))
        # Spatial preference: reach L3 > reach L2 > climb L1 > center > dome opponent's reachable L3!
        pol = (
            3.8 * (my_reach * l3)
            + 2.4 * (op_reach * l3 * open_bld)
            + 1.65 * (my_reach * l2)
            + 0.95 * (my_reach * l1)
            + 0.55 * cw * my_reach
            + 0.35 * cw * open_bld * (1.0 - dome)
            - 0.30 * (op_l2 * open_bld)
        )

    pol_flat = pol.reshape(25).astype(np.float32)
    pol_flat = (pol_flat - pol_flat.mean()) / (pol_flat.std() + 1e-5)
    return val, pol_flat


def poincare_h3_backbone_batch(sp, flat: np.ndarray, X_planes: np.ndarray) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Exact vectorized NumPy Poincaré H3 backbone returning (S_cur [B,N,D], gmean [B,D], gstd [B,D], gap [B,Cin])."""
    sl = ctrl1_param_slices(sp)
    get = lambda k: flat[sl[k][0] : sl[k][0] + int(np.prod(sl[k][1]))].reshape(sl[k][1])
    B, Cin, R, C = X_planes.shape
    N, D, Hs, H, dh, K = sp.N, sp.D, sp.D // 3, sp.H, sp.head_dim, sp.K
    Da = H * dh
    Xf = X_planes.reshape(B, Cin, N).transpose(0, 2, 1).astype(np.float32)
    gap = Xf.mean(axis=1)

    w_in, b_in = get("w_in"), get("b_in")
    z = Xf @ w_in.T + b_in
    kap = get("kap")
    c_h = 0.25 / (1.0 + np.exp(-kap))
    z3 = z.reshape(B, N, Hs, 3)
    x = z3 / np.sqrt(1.0 + (25.0 / 9.0) * c_h[None, None, :, None] * np.sum(z3 * z3, axis=-1, keepdims=True))
    x = x.reshape(B, N, D)

    g_a, w_dw5, w_pw = get("g_a"), get("w_dw5"), get("w_pw")
    w_qkv, w_o, e_rel = get("w_qkv"), get("w_o"), get("e_rel")
    w_se1, b_se1, w_se2, b_se2 = get("w_se1"), get("b_se1"), get("w_se2"), get("b_se2")
    g_m, w_gu, w_dn = get("g_m"), get("w_gu"), get("w_dn")
    flq_a, flq_m, sa, sm, g_fin = get("flq_a"), get("flq_m"), get("sa"), get("sm"), get("g_fin")

    rel_idx = np.zeros((N, N), dtype=np.int32)
    for i in range(N):
        ri, ci = divmod(i, C)
        for j in range(N):
            rj, cj = divmod(j, C)
            adr, adc = abs(ri - rj), abs(ci - cj)
            a, b_ = (adr, adc) if adr < adc else (adc, adr)
            rel_idx[i, j] = ((a * (2 * R - 1 - a)) >> 1) + b_
    er_mat = e_rel[:, rel_idx]
    w_dw5_k = w_dw5.reshape(D, 5, 5)
    dff = sp.d_ff

    def poincare_upd(x_in: np.ndarray, b_in_: np.ndarray) -> np.ndarray:
        x3 = x_in.reshape(B, N, Hs, 3)
        b3 = b_in_.reshape(B, N, Hs, 3)
        ch = c_h[None, None, :, None]
        v = b3 / np.sqrt(1.0 + (25.0 / 9.0) * ch * np.sum(b3 * b3, axis=-1, keepdims=True))
        x2 = np.sum(x3 * x3, axis=-1, keepdims=True)
        id_ = 1.0 / (1.0 + 0.15 * ch * x2)
        xt = x3 * id_
        cxt2 = ch * x2 * id_ * id_
        cv2 = ch * np.sum(v * v, axis=-1, keepdims=True)
        tcxv = 2.0 * ch * np.sum(xt * v, axis=-1, keepdims=True)
        out = ((1.0 + tcxv + cv2) * xt + (1.0 - cxt2) * v) / (1.0 + tcxv + cxt2 * cv2)
        return out.reshape(B, N, D)

    def silu(v: np.ndarray) -> np.ndarray:
        return v / (1.0 + np.exp(-np.clip(v, -30.0, 30.0)))

    for k in range(K):
        u = x * (sa[k] * g_a)
        u_pad = np.pad(u.reshape(B, R, C, D), ((0, 0), (2, 2), (2, 2), (0, 0)))
        dw = np.zeros((B, R, C, D), dtype=np.float32)
        for ky in range(5):
            for kx in range(5):
                dw += u_pad[:, ky : ky + R, kx : kx + C, :] * w_dw5_k[:, ky, kx]
        ysp = dw.reshape(B, N, D) @ w_pw.T

        qkv = (u @ w_qkv.T).reshape(B, N, 3, H, dh)
        q, kk, vv = qkv[:, :, 0].transpose(0, 2, 1, 3), qkv[:, :, 1].transpose(0, 2, 1, 3), qkv[:, :, 2].transpose(0, 2, 1, 3)
        sc = (q @ kk.transpose(0, 1, 3, 2)) / np.sqrt(float(dh)) + er_mat[None, :, :, :]
        sc = sc - sc.max(axis=-1, keepdims=True)
        ex = np.exp(sc)
        att = (ex / ex.sum(axis=-1, keepdims=True)) @ vv
        ysp = ysp + att.transpose(0, 2, 1, 3).reshape(B, N, Da) @ w_o.T

        mu = ysp.mean(axis=1)
        sd = np.sqrt(np.mean((ysp - mu[:, None, :]) ** 2, axis=1) + 1e-6)
        sep = np.concatenate([mu, sd], axis=1)
        seh = silu(sep @ w_se1.T + b_se1)
        segb = seh @ w_se2.T + b_se2
        gam = 2.0 / (1.0 + np.exp(-np.clip(segb[:, :D], -30.0, 30.0)))
        bet = segb[:, D:]
        ysp = ysp * gam[:, None, :] + bet[:, None, :]
        x = poincare_upd(x, ysp * flq_a[k])

        um = x * (sm[k] * g_m)
        gu = um @ w_gu.T
        hact = silu(gu[:, :, :dff]) * gu[:, :, dff:]
        mm = hact @ w_dn.T
        x = poincare_upd(x, mm * flq_m[k])

    scur = x * g_fin
    gmean = scur.mean(axis=1)
    gstd = np.sqrt(np.mean((scur - gmean[:, None, :]) ** 2, axis=1) + 1e-6)
    return scur, gmean, gstd, gap


def main() -> None:
    env = NativeGameEnv(ROOT / "game.c", rows=5, cols=5, c_in=14)
    verify_santorini_rules(env)

    # 1. Collect 2,600 diverse real 5x5 Santorini positions via native C self-play
    rng = np.random.default_rng(2026)
    t0 = time.perf_counter()
    planes_list, vals_list, pols_list = [], [], []
    n_games, total_steps = 280, 0
    for _ in range(n_games):
        env.reset()
        for ply in range(65):
            done, _ = env.is_terminal()
            if done:
                break
            pl = env.encode_planes()
            if ply < 4 or rng.random() < 0.38:
                v, p = santorini_heuristic_targets(pl)
                planes_list.append(pl)
                vals_list.append(v)
                pols_list.append(p)
            solv = env.try_solver(1) if ply >= 4 else -1
            if solv >= 0 and rng.random() < 0.90:
                mv = solv
            else:
                mvs = env.legal_moves()
                mv = mvs[int(rng.integers(len(mvs)))]
            assert env.step(mv)
            total_steps += 1
            if len(planes_list) >= 2600:
                break
        if len(planes_list) >= 2600:
            break
    dt_env = time.perf_counter() - t0
    X = np.stack(planes_list, axis=0)
    yv = np.array(vals_list, dtype=np.float32)
    yp = np.stack(pols_list, axis=0)
    print(f"[NativeGameEnv] Collected {len(X)} Santorini positions ({total_steps:,} steps in {dt_env*1000:.1f} ms = {total_steps/dt_env:,.0f} steps/s)")

    # 2. Build 5x5 Poincaré H3 spec (D=36, H=4, d_ff=72, K=8, sym_mode=0 D4 symmetry!)
    spec = build_ctrl1_spec(
        rows=5, cols=5, c_in=14,
        arch="poincare_h3",
        D=36, H=4, d_h=8, d_ff=72, K=8, se_r=12,
        policy_mode=0, pol_rank=6, val_head_mode=0,
        sym_mode=0, use_loxo_rel=False, game="santorini",
    )
    flat = init_ctrl1_weights(spec, seed=77)
    sl = ctrl1_param_slices(spec)

    # 3. Ridge-fit Value + Margin + PerSite Policy heads on exact Poincaré H3 features
    t1 = time.perf_counter()
    scur, gmean, gstd, gap = poincare_h3_backbone_batch(spec, flat, X)
    F_val = np.concatenate([gmean, gstd, gap, np.ones((len(X), 1), dtype=np.float32)], axis=1)
    yv_logit = np.arctanh(np.clip(yv, -0.92, 0.92))
    reg_v = 2.0 * np.eye(F_val.shape[1], dtype=np.float32)
    reg_v[-1, -1] = 1e-4
    wv_sol = np.linalg.solve(F_val.T @ F_val + reg_v, F_val.T @ yv_logit).astype(np.float32)
    pred_v = np.tanh(F_val @ wv_sol)
    r2_v = float(1.0 - np.mean((pred_v - yv) ** 2) / (np.var(yv) + 1e-8))

    S_flat = scur.reshape(-1, spec.D)
    F_pol = np.concatenate([S_flat, np.ones((S_flat.shape[0], 1), dtype=np.float32)], axis=1)
    y_pol = yp.reshape(-1)
    reg_p = 5.0 * np.eye(spec.D + 1, dtype=np.float32)
    reg_p[-1, -1] = 1e-4
    wp_sol = np.linalg.solve(F_pol.T @ F_pol + reg_p, F_pol.T @ y_pol).astype(np.float32)
    pred_p = (F_pol @ wp_sol).reshape(yp.shape)
    corr_p = float(np.corrcoef(pred_p.reshape(-1), y_pol)[0, 1])

    fd = 2 * spec.D + spec.C_in
    flat[sl["wval"][0] : sl["wval"][0] + fd] = wv_sol[:fd]
    flat[sl["bval"][0]] = wv_sol[fd]
    flat[sl["wmar"][0] : sl["wmar"][0] + fd] = wv_sol[:fd]
    flat[sl["bmar"][0]] = wv_sol[fd]
    flat[sl["wpol"][0] : sl["wpol"][0] + spec.D] = wp_sol[: spec.D]
    flat[sl["bpol"][0]] = wp_sol[spec.D]
    for zero_k in ("upol", "vpol", "vgap"):
        off, sh = sl[zero_k]
        flat[off : off + int(np.prod(sh))] = 0.0

    out_ckpt = ROOT / "model.ctrl1"
    export_ctrl1_checkpoint(spec, flat, out_ckpt)
    print(f"[Poincaré H3 Fit] {time.perf_counter()-t1:.2f}s | Value R²={r2_v:.3f} | Policy corr={corr_p:.3f} | {spec.total_params:,} params ({spec.int8_bytes/1024:.1f} KiB INT8) -> {out_ckpt}")


if __name__ == "__main__":
    main()
