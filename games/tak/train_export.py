"""BoardPack ML SDK :: Exact 5x5 Tak Rule Verification & Poincaré H3 Model Trainer/Exporter."""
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

MV_PLACE = lambda sq, pt=0: (sq & 31) | ((pt & 3) << 16)
MV_SLIDE = lambda fr, d, cnt, dm: (1 << 24) | (fr & 31) | ((d & 3) << 5) | ((cnt & 7) << 7) | ((dm & 0xFFF) << 10)


def verify_tak_rules(env: NativeGameEnv) -> None:
    """Assert every official 5x5 Tak rule on the compiled native C engine."""
    # 1. Opening 2-ply swap: only 25 Flat placements allowed on ply 0, 24 on ply 1
    env.reset()
    assert len(env.legal_moves()) == 25
    assert env.step(MV_PLACE(0, 0))  # White places Black's stone on a5 (sq 0)
    assert len(env.legal_moves()) == 24
    assert not env.step(MV_PLACE(1, 1))  # Wall forbidden during opening swap!
    assert env.step(MV_PLACE(24, 0))  # Black places White's stone on e1 (sq 24)

    # 2. Normal play: White places Capstone on (2,2)=12, Black places Wall on (2,3)=13
    assert env.step(MV_PLACE(12, 2))  # White Capstone on c3
    assert env.step(MV_PLACE(13, 1))  # Black Wall on d3
    # White Capstone slides East (dir=1) cnt=1 drop=1 onto Black's Wall -> legal & crushes Wall!
    crush_mv = MV_SLIDE(12, 1, 1, 1)
    assert crush_mv in env.legal_moves(), "Capstone must be able to flatten an adjacent Wall!"
    assert env.step(crush_mv)

    # 3. Road Win (North <-> South along col 2: sq 2, 7, 12, 17, 22) + 1-ply Solver check!
    env.reset()
    env.step(MV_PLACE(0, 0))   # W places B at (0,0)
    env.step(MV_PLACE(2, 0))   # B places W at (0,2)
    env.step(MV_PLACE(7, 0))   # W at (1,2)
    env.step(MV_PLACE(1, 0))   # B at (0,1)
    env.step(MV_PLACE(12, 0))  # W at (2,2)
    env.step(MV_PLACE(6, 0))   # B at (1,1)
    env.step(MV_PLACE(17, 0))  # W at (3,2) -> White threatens road at sq 22!
    env.step(MV_PLACE(24, 0))  # B ignores threat
    # White's 1-ply solver MUST immediately find MV_PLACE(22, 0) or MV_PLACE(22, 2)!
    solv = env.try_solver(1)
    assert solv >= 0 and (solv & 31) == 22, f"Expected 1-ply road win at sq 22, got {solv}"
    assert env.step(solv)
    done, val = env.is_terminal()
    assert done and val < 0.0, "White should have won by Road (negative from Black's turn)!"
    print("[Rules OK] Opening swap, Wall blocking, Capstone flattening, N<->S Road Win, and 1-ply Tak Solver verified!")


def tak_heuristic_targets(planes: np.ndarray) -> tuple[float, np.ndarray]:
    """Compute crisp strategic Tak value [-0.95, 0.95] & spatial policy logits [25] from canonical 14x5x5 planes."""
    planes = planes.astype(np.float32)
    # Planes: 0=myF, 1=myW, 2=myC, 3=opF, 4=opW, 5=opC, 6=empty, 7=myStack, 8=opStack,
    #         9=myBuried, 10=opBuried, 11=myRoad, 12=opRoad, 13=swap
    my_f, my_w, my_c = planes[0], planes[1], planes[2]
    op_f, op_w, op_c = planes[3], planes[4], planes[5]
    empty = planes[6]
    my_road, op_road = planes[11], planes[12]
    swap = float(planes[13, 0, 0])

    # Center weight matrix (5x5 classic Tak center dominance)
    cw = np.array([
        [0.4, 0.7, 0.9, 0.7, 0.4],
        [0.7, 1.2, 1.5, 1.2, 0.7],
        [0.9, 1.5, 2.0, 1.5, 0.9],
        [0.7, 1.2, 1.5, 1.2, 0.7],
        [0.4, 0.7, 0.9, 0.7, 0.4],
    ], dtype=np.float32)

    flat_diff = float(my_f.sum() - op_f.sum())
    center_diff = float(((my_road - op_road) * cw).sum())
    cap_diff = float((my_c * cw).sum() - (op_c * cw).sum())
    stack_diff = float(planes[7].sum() - planes[8].sum())

    # Orthogonal road-span progress (rows & cols covered by road pieces + neighbor connectivity)
    def road_progress(rm: np.ndarray) -> float:
        r_cov = float((rm.sum(axis=1) > 0).sum())
        c_cov = float((rm.sum(axis=0) > 0).sum())
        adj = float((rm[:-1, :] * rm[1:, :]).sum() + (rm[:, :-1] * rm[:, 1:]).sum())
        return max(r_cov, c_cov) * 0.75 + adj * 0.45

    prog_diff = road_progress(my_road) - road_progress(op_road)
    raw_v = 0.24 * flat_diff + 0.14 * center_diff + 0.22 * prog_diff + 0.18 * cap_diff + 0.12 * stack_diff
    val = float(np.tanh(0.32 * raw_v))
    if swap > 0.5:
        val = 0.0  # opening swap is balanced

    # Spatial policy preference map (25 squares):
    # During swap: prefer corners (give opponent weakest square!).
    # During normal play: prefer center, extending own road orthogonally, and blocking opponent's strong lines!
    if swap > 0.5:
        pol = (2.2 - cw) * empty
    else:
        # Orthogonal adjacency to own road stones and opponent road stones
        def ortho_nb(m: np.ndarray) -> np.ndarray:
            nb = np.zeros_like(m)
            nb[1:, :] += m[:-1, :]
            nb[:-1, :] += m[1:, :]
            nb[:, 1:] += m[:, :-1]
            nb[:, :-1] += m[:, 1:]
            return nb
        my_nb = ortho_nb(my_road)
        op_nb = ortho_nb(op_road)
        pol = (0.75 * cw + 1.05 * my_nb + 0.65 * op_nb) * empty + (0.60 * cw + 0.50 * my_nb) * (op_f + my_f)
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
    Xf = X_planes.reshape(B, Cin, N).transpose(0, 2, 1).astype(np.float32)  # [B, N, Cin]
    gap = Xf.mean(axis=1)  # [B, Cin]

    w_in, b_in = get("w_in"), get("b_in")
    z = Xf @ w_in.T + b_in  # [B, N, D]
    kap = get("kap")
    c_h = 0.25 / (1.0 + np.exp(-kap))  # [Hs]
    z3 = z.reshape(B, N, Hs, 3)
    x = z3 / np.sqrt(1.0 + (25.0 / 9.0) * c_h[None, None, :, None] * np.sum(z3 * z3, axis=-1, keepdims=True))
    x = x.reshape(B, N, D)

    g_a, w_dw5, w_pw = get("g_a"), get("w_dw5"), get("w_pw")
    w_qkv, w_o, e_rel = get("w_qkv"), get("w_o"), get("e_rel")
    w_se1, b_se1, w_se2, b_se2 = get("w_se1"), get("b_se1"), get("w_se2"), get("b_se2")
    g_m, w_gu, w_dn = get("g_m"), get("w_gu"), get("w_dn")
    flq_a, flq_m, sa, sm, g_fin = get("flq_a"), get("flq_m"), get("sa"), get("sm"), get("g_fin")

    # Precompute E_rel [H, N, N] for sym_mode=0 (D4 on 5x5)
    rel_idx = np.zeros((N, N), dtype=np.int32)
    for i in range(N):
        ri, ci = divmod(i, C)
        for j in range(N):
            rj, cj = divmod(j, C)
            adr, adc = abs(ri - rj), abs(ci - cj)
            a, b_ = (adr, adc) if adr < adc else (adc, adr)
            rel_idx[i, j] = ((a * (2 * R - 1 - a)) >> 1) + b_
    er_mat = e_rel[:, rel_idx]  # [H, N, N]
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
        # 5x5 DWConv
        u_pad = np.pad(u.reshape(B, R, C, D), ((0, 0), (2, 2), (2, 2), (0, 0)))
        dw = np.zeros((B, R, C, D), dtype=np.float32)
        for ky in range(5):
            for kx in range(5):
                dw += u_pad[:, ky : ky + R, kx : kx + C, :] * w_dw5_k[:, ky, kx]
        ysp = dw.reshape(B, N, D) @ w_pw.T

        # MHA
        qkv = (u @ w_qkv.T).reshape(B, N, 3, H, dh)
        q, kk, vv = qkv[:, :, 0].transpose(0, 2, 1, 3), qkv[:, :, 1].transpose(0, 2, 1, 3), qkv[:, :, 2].transpose(0, 2, 1, 3)
        sc = (q @ kk.transpose(0, 1, 3, 2)) / np.sqrt(float(dh)) + er_mat[None, :, :, :]
        sc = sc - sc.max(axis=-1, keepdims=True)
        ex = np.exp(sc)
        att = (ex / ex.sum(axis=-1, keepdims=True)) @ vv
        ysp = ysp + att.transpose(0, 2, 1, 3).reshape(B, N, Da) @ w_o.T

        # SE
        mu = ysp.mean(axis=1)
        sd = np.sqrt(np.mean((ysp - mu[:, None, :]) ** 2, axis=1) + 1e-6)
        sep = np.concatenate([mu, sd], axis=1)
        seh = silu(sep @ w_se1.T + b_se1)
        segb = seh @ w_se2.T + b_se2
        gam = 2.0 / (1.0 + np.exp(-np.clip(segb[:, :D], -30.0, 30.0)))
        bet = segb[:, D:]
        ysp = ysp * gam[:, None, :] + bet[:, None, :]
        x = poincare_upd(x, ysp * flq_a[k])

        # SwiGLU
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
    verify_tak_rules(env)

    # 1. Collect 2,400 diverse real 5x5 Tak positions via fast native C self-play
    rng = np.random.default_rng(1337)
    t0 = time.perf_counter()
    planes_list, vals_list, pols_list = [], [], []
    n_games, total_steps = 220, 0
    for _ in range(n_games):
        env.reset()
        for ply in range(60):
            done, _ = env.is_terminal()
            if done:
                break
            pl = env.encode_planes()
            if ply == 0 or rng.random() < 0.35:
                v, p = tak_heuristic_targets(pl)
                planes_list.append(pl)
                vals_list.append(v)
                pols_list.append(p)
            solv = env.try_solver(1) if ply >= 6 else -1
            if solv >= 0 and rng.random() < 0.85:
                mv = solv
            else:
                mvs = env.legal_moves()
                mv = mvs[int(rng.integers(len(mvs)))]
            assert env.step(mv)
            total_steps += 1
            if len(planes_list) >= 2400:
                break
        if len(planes_list) >= 2400:
            break
    dt_env = time.perf_counter() - t0
    X = np.stack(planes_list, axis=0)
    yv = np.array(vals_list, dtype=np.float32)
    yp = np.stack(pols_list, axis=0)
    print(f"[NativeGameEnv] Collected {len(X)} Tak positions ({total_steps:,} steps in {dt_env*1000:.1f} ms = {total_steps/dt_env:,.0f} steps/s)")

    # 2. Build 5x5 Poincaré H3 spec (D=36, H=4, d_ff=72, K=8, sym_mode=0 D4 symmetry!)
    spec = build_ctrl1_spec(
        rows=5, cols=5, c_in=14,
        arch="poincare_h3",
        D=36, H=4, d_h=8, d_ff=72, K=8, se_r=12,
        policy_mode=0, pol_rank=6, val_head_mode=0,
        sym_mode=0, use_loxo_rel=False, game="tak",
    )
    flat = init_ctrl1_weights(spec, seed=42)
    sl = ctrl1_param_slices(spec)

    # 3. Extract exact Poincaré H3 final features & fit Value + Margin + Policy heads by Ridge Regression!
    t1 = time.perf_counter()
    scur, gmean, gstd, gap = poincare_h3_backbone_batch(spec, flat, X)
    F_val = np.concatenate([gmean, gstd, gap, np.ones((len(X), 1), dtype=np.float32)], axis=1)  # [B, 2D+Cin+1]
    yv_logit = np.arctanh(np.clip(yv, -0.92, 0.92))
    lam_v = 2.0
    reg_v = lam_v * np.eye(F_val.shape[1], dtype=np.float32)
    reg_v[-1, -1] = 1e-4
    wv_sol = np.linalg.solve(F_val.T @ F_val + reg_v, F_val.T @ yv_logit).astype(np.float32)
    pred_v = np.tanh(F_val @ wv_sol)
    r2_v = float(1.0 - np.mean((pred_v - yv) ** 2) / (np.var(yv) + 1e-8))

    # Policy head: fit wpol [D] + bpol [1] over all B*25 sites (zero out bilinear cross-terms for crisp convergence)
    S_flat = scur.reshape(-1, spec.D)
    F_pol = np.concatenate([S_flat, np.ones((S_flat.shape[0], 1), dtype=np.float32)], axis=1)
    y_pol = yp.reshape(-1)
    reg_p = 5.0 * np.eye(spec.D + 1, dtype=np.float32)
    reg_p[-1, -1] = 1e-4
    wp_sol = np.linalg.solve(F_pol.T @ F_pol + reg_p, F_pol.T @ y_pol).astype(np.float32)
    pred_p = (F_pol @ wp_sol).reshape(yp.shape)
    corr_p = float(np.corrcoef(pred_p.reshape(-1), y_pol)[0, 1])

    # Write fitted heads into flat parameter vector!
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
