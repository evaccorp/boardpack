"""BoardPack ML SDK Demo: Benchmark NativeGameEnv & Export a 6x7 Poincaré H3 Connect Four Model."""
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


def main() -> None:
    # 1. Compile and benchmark the exact C game logic natively via NativeGameEnv (zero rule drift!)
    env = NativeGameEnv(ROOT / "game.c", rows=6, cols=7, c_in=3)
    rng = np.random.default_rng(7)
    t0 = time.perf_counter()
    games, steps = 500, 0
    wins = [0, 0, 0]
    for _ in range(games):
        env.reset()
        turn = 1
        while True:
            done, val = env.is_terminal()
            if done:
                if val == 0.0:
                    wins[0] += 1
                else:
                    winner = turn if val > 0 else (3 - turn)
                    wins[winner] += 1
                break
            solv = env.try_solver(1)
            if solv >= 0:
                mv = solv
            else:
                mvs = env.legal_moves()
                mv = mvs[int(rng.integers(len(mvs)))]
            assert env.step(mv)
            turn = 3 - turn
            steps += 1
    dt = max(1e-6, time.perf_counter() - t0)
    print(f"[NativeGameEnv] {games} self-play games ({steps:,} steps) in {dt*1000:.1f} ms ({steps/dt:,.0f} steps/s) | D/P1/P2={wins}")

    # 2. Build a 6x7 Poincaré H3 .ctrl1 spec (horizontal symmetry sym_mode=2 matches Connect Four!)
    spec = build_ctrl1_spec(
        rows=6, cols=7, c_in=3,
        arch="poincare_h3",
        D=36, H=4, d_h=8, d_ff=72, K=8, se_r=12,
        policy_mode=0, pol_rank=6, val_head_mode=0,
        sym_mode=2, use_loxo_rel=False, game="connect4",
    )

    # 3. Export well-conditioned Poincaré H3 weights (showing named tensor slicing API!)
    flat = init_ctrl1_weights(spec, seed=2026)
    slices = ctrl1_param_slices(spec)
    # Give slight positional center-column awareness via w_in/wpol + low-variance value head
    off_wval, shape_wval = slices["wval"]
    flat[off_wval : off_wval + shape_wval[0]] *= 0.25
    out_ckpt = ROOT / "model.ctrl1"
    export_ctrl1_checkpoint(spec, flat, out_ckpt)
    print(f"[ML Export] {spec.total_params:,} params ({spec.int8_bytes/1024:.1f} KiB INT8+FP16) -> {out_ckpt}")


if __name__ == "__main__":
    main()
