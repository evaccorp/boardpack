<p align="center">
  <img src="assets/boardpack_logo.png" alt="BoardPack Emblem" width="164">
</p>

# BoardPack — AOT WebGL2 + WASM Kernel Fusion Compiler & Neural Board-Game Suite

BoardPack compiles compact neural board-game models (`.ctrl1` Poincaré H³ / Möbius S² / Hybrid-ConvViT, `.pdec4` HexODE S7 Chiral S²-LLG PDE, and `.mars` S² Spinor LLG + Kadanoff V-Cycle) together with freestanding C game rules and physical tabletop renderers into **single-file, zero-dependency, offline `.html` applications** (147–462 KiB each) built end-to-end with **Bazel**.

Every standalone HTML embeds its compressed neural weights, AOT-fused WebGL2 GLSL ES 3.00 shaders, zero-import WASM SIMD128 rules + 3-wave Async PBO PUCT MCTS engine, interactive 1-turn board replays with transcript import/export, empirical Elo scaling curves, and an illustrated 4-step *How to Play* guide — with **zero external URLs, zero PII, zero WASM imports, and bit-verified GPU ↔ WASM FP32 parity (`glErr=0`)**.

---

## Repository Architecture

The codebase cleanly separates the **engine + kernel fusion compiler** from **each board game instance**:

```text
.
├── MODULE.bazel                 # Bzlmod configuration & auto-discovered Python/Zig toolchain
├── bzl/
│   ├── toolchain.bzl            # Cross-platform Bzlmod extension (@boardpack_tools)
│   └── boardpack.bzl            # Starlark rules: boardpack_fuse, boardpack_wasm, boardpack_pack,
│                                #   boardpack_audit_test, boardpack_rules_test, boardpack_game
├── engine/                      # <<< ENGINE + WEBGL2/WASM KERNEL FUSION COMPILER >>>
│   ├── compiler/                # Multi-pass AOT IR, vertical/MRT fusion passes, GLSL/WASM codegen & CLI
│   │   ├── ir.py                # Typed tensor-operator DAG IR & FusionReport telemetry
│   │   ├── ctrl1_fusion.py      # Poincaré H³ / Ctrl1 AOT WebGL2+WASM fusion pipeline
│   │   ├── marsv4_fusion.py     # MarsV4 S² Spinor AOT WebGL2+WASM fusion pipeline
│   │   ├── wasm_codegen.py      # Zig wasm32-freestanding SIMD128 driver & section auditor
│   │   ├── cli.py               # Hermetic Bazel CLI (fuse, compile-wasm, pack, audit, gallery, rules-test)
│   │   └── runfiles_exec.py     # Cross-platform Bazel runfiles manifest runner
│   ├── runtime/                 # Freestanding zero-import C/WASM SIMD128 headers
│   │   ├── bp_sdk.h             # 7-hook public plugin C interface
│   │   ├── bp_sdk_main.h        # Standard WASM exports & optional native C RL bridge
│   │   ├── ctrl1_common.h       # Specialized SIMD128 evaluator & L1-hot GPU plane packer
│   │   └── ctrl1_mcts.h         # 3-wave Async PBO SIMD128 PUCT MCTS + cached vis_pol + TT + LCB + PV
│   ├── web/                     # Game-agnostic tabletop UI shell, tutorial modal & parity harness
│   ├── sdk/                     # Checkpoint parsers, quantization packers, PII auditor & calibration
│   └── tests/                   # Fusion compiler unit tests (//engine/tests:fusion_compiler_test)
├── games/                       # <<< 10 SELF-CONTAINED BOARD GAME INSTANCES >>>
│   ├── BUILD.bazel              # //games:suite (10 HTMLs + gallery + companions) and //games:publish
│   ├── go_common/               # Shared Go engine (9/13/19 bitboards, Chinese & Japanese scoring, Neural/MC territory)
│   ├── othello/                 # MarsV4 H4 · Othello 8×8 (+ exact α-β endgame solver)
│   ├── chess/                   # Poincaré H³ 130K · FIDE Chess 8×8 (+ Mate-in-2 solver)
│   ├── go9/                     # Poincaré H³ 32K + 2D Loxo-Rel · Go 9×9 (Chinese 7.5 / Japanese 6.5)
│   ├── go13/                    # Poincaré H³ 128K + 2D Loxo-Rel · Go 13×13 (16-plane + Neural Ownership)
│   ├── go19/                    # Poincaré H³ 256K + 2D Loxo-Rel · Go 19×19 (16-plane + Neural Ownership)
│   ├── hex9/                    # Poincaré H³ 32K · Hex 9×9 (+ Pie rule & 1-ply connection solver)
│   ├── hex11/                   # Unified Hex 11×11 (HexODE S7 128K + Poincaré H³ 32K dual-bot selector)
│   ├── hexode/                  # HexODE S7 128K engine & native rules (bundled into games/hex11/hex11.html)
│   ├── connect4/                # Poincaré H³ 18K · Connect Four 6×7 (+ Win/Block solver)
│   ├── tak/                     # Poincaré H³ 18K · Tak 5×5 (stacks, walls, capstones & Tak check)
│   └── santorini/               # Poincaré H³ 18K · Santorini 5×5 (360° rotatable isometric 3D diorama)
└── web/                         # Published standalone offline HTML builds + gallery index.html
```

---

## WebGL2 + WASM Kernel Fusion Compiler (`BoardPack-Fusion-3.1`)

At Bazel build time (`boardpack_fuse`), the compiler ingests each game's exact checkpoint, builds a typed operator DAG, runs a sequence of lossless FP32 optimization passes, and emits **both** a specialized WebGL2 GLSL ES 3.00 runtime and a model-specialized `bp_fused_config.h` WASM SIMD128 header:

1. **Dual-Spinor 4-MRT Tensor Packing (`dual_spinor_4mrt_packing`)**: Splits spatial activations across paired even/odd half-height textures (`Hs/2`), halving fragment count and cutting activation texture bandwidth by `2×` across `Stem`, `DW5`, `SpatialMix`, `SpatialUpd`, and `W_dn + MlpUpd`.
2. **Transposed 4-Row Dense `RGBA32F` Weight Packing (`transposed_vec4_weights`, `BP_FUSED_TRANSPOSED_W`)**: Transposes `tWqkv` (`W=D, H=3·Da4`) and zero-padded `tWgu` (`W=D, H=2·dff16·4`) to eliminate wasted `.w` channels — cutting QKV/SwiGLU weight fetches & texture footprint by `25%`, replacing scalar `dot` + indexed `vec4[t]` writes with pure register `vec4` FMA, and making `SwiGLU` 100% branch-free across all `d_ff` dimensions.
3. **Vertical Operator Fusion & Board-Size-Aware Parallel Reduction (`fuse_pw_wo`, `fuse_pool_se1`, `fuse_se2_spatial_upd`)**:
   - Fuses Pointwise `1×1` directly into `W_o` (`SpatialMix`, with hoisted even/odd branch), eliminating `K` FBO passes and the `tPwOut` VRAM round-trip.
   - Fuses channel mean/std pooling directly into warp-uniform `SE1` (`FusedPoolSE1`, branchless unrolled when `se_r % 4 == 0`) on compact boards (`N < 160`), and automatically switches to **parallel `PoolStats → SE1`** on large boards (`N ≥ 160`: Go 13×13 & Go 19×19) to eliminate `4×` redundant full-board DRAM scans.
   - Fuses `SE2` gating directly into `SpatialUpd + NextMlpScale`, eliminating `K` tiny FBO switches and `tSeGb`.
4. **L1-Resident `(dr, dc)` Loxo2D LUT + Branchless Zero-`log()` Flash-Softmax (`dual_query_l1_loxo_attn`)**: Compresses the 2D Loxo-Rel attention table from `N × H·N` (`8.34 MB` on 19×19) to an L1-resident `C × H·R` LUT (`23.1 KiB` on 19×19 — **`361×` smaller**, `10.8 KiB` on 13×13, `28.2 KiB` signed C2 on Hex 11×11), eliminates all integer `/`/`%` via nested `(rj, cj)` indexing, and folds `0.5·(1+e⁻²φ)·den` directly into the softmax weight to eliminate **100% of `log()` calls** in the `O(N²)` inner loop with zero warp divergence.
5. **Shared-KV Multi-Query MRT Attention**: Tiles 2 adjacent query sites into 4-MRT outputs in `.ctrl1` (`2×` fewer `K/V` loads + optimal register occupancy) and tiles **4 query squares** into 4-MRT outputs (`W=16, H=B·24`) in MarsV4 `MicroAttn`.
6. **Dead-Op Elimination & Epilogue Fusion**: Strips bilinear `POL_RANK` loops when weights are zero (Tak, Santorini) and fuses `FinalPool + ValAux` directly into `pOut` (`175 → 67` draws, `-61.7%`); emits 4-row fused Chess policy readout (`dot_row4`).
7. **Static Texture-Unit Register Allocation & State Elision**: Pins all tick-loop static weight textures to dedicated WebGL2 units (`6..15`), binds sampler uniforms once at link time, and caches dynamic binds/programs/viewports.
8. **WASM SIMD128 MCTS + Triple-Buffered 3-Wave Async PBO (`B = 128–256`)**: Tightens static buffers in `bp_fused_config.h` (omitting unused `g_tex_rel` on Loxo2D models and Chess-only buffers on PerSite games), vectorizes PUCT child selection and `bp_expf4` softmax priors with WASM SIMD128 (`v128_t`), and overlaps CPU tree expansion with GPU inference across a 3-wave PBO ring.

---

## Verified Benchmarks & Bit-Exact GPU ↔ WASM Parity

Measured live in Chrome WebGL2 (`NVIDIA GeForce RTX 5090`, 0 console errors across all 10 games + gallery, warm MCTS search with **BoardPack-Fusion-3.1** 3-wave Async PBO):

| Game Instance | Model & Params | Standalone HTML | Draws (Unfused → Fused) | GPU ↔ WASM FP32 Parity | Live Throughput |
|---|---|---:|---|---|---:|
| **Connect Four (6×7)** | Poincaré H³ · 18,195 | 146.9 KiB | `175 → 69` (`-60.6%`) | `PASS · glErr=0 · ΔV=0.00e+0 · ΔLogit=5.96e-8` | **553,633 sims/s** |
| **Santorini 5×5 (3D)** | Poincaré H³ · 18,431 | 162.4 KiB | `175 → 67` (`-61.7%`) | `PASS · glErr=0 · ΔV=2.38e-7 · ΔLogit=1.31e-6` | **282,551 sims/s** |
| **Tak 5×5** | Poincaré H³ · 18,431 | 161.4 KiB | `175 → 67` (`-61.7%`) | `PASS · glErr=0 · ΔV=2.09e-7 · ΔLogit=1.13e-6` | **262,726 sims/s** |
| **Hex 9×9** | Poincaré H³ · 30,277 | 170.0 KiB | `175 → 69` (`-60.6%`) | `PASS · glErr=0 · ΔV=2.98e-8 · ΔLogit=7.63e-6` | **153,125 sims/s** |
| **Othello 8×8** | MarsV4 H4 · 32,666 | 286.6 KiB | `87 → 47` (`-46.0%`) | `PASS · glErr=0 · ΔV=5.96e-8 · ΔLogit=3.43e-5` | **115,274 sims/s** |
| **Go 9×9 (Loxo2D)** | Poincaré H³ · 30,205 | 177.0 KiB | `175 → 69` (`-60.6%`) | `PASS · glErr=0 · ΔV=3.33e-7 · ΔLogit=1.10e-5` | **79,051 sims/s** |
| **Chess 8×8 (130K)** | Poincaré H³ · 127,703 | 299.4 KiB | `175 → 69` (`-60.6%`) | `PASS · glErr=0 · ΔV=7.26e-8 · ΔPol=8.52e-6` | **58,766 sims/s** |
| **Hex 11×11 (Loxo2D)** | Poincaré H³ · 30,281 | 170.6 KiB | `175 → 69` (`-60.6%`) | `PASS · glErr=0 · ΔV=2.98e-7 · ΔLogit=2.10e-5` | **49,412 sims/s** |
| **Go 13×13 (128K)** | Poincaré H³ · 125,934 | 297.5 KiB | `175 → 77` (`-56.0%`) | `PASS · glErr=0 · ΔV=2.09e-7 · ΔLogit=1.84e-5` | **17,170 sims/s** |
| **Go 19×19 (256K)** | Poincaré H³ · 254,030 | 462.1 KiB | `175 → 77` (`-56.0%`) | `PASS · glErr=0 · ΔV=1.19e-7 · ΔLogit=1.24e-5` | **4,205 sims/s** |

Combined 10-game offline suite size (plus Gallery, with unified dual-bot `hex11.html` bundling both **HexODE S7 128K** and **Poincaré H³ 32K** at 453.5 KiB): **2,902.4 KiB** (2.83 MiB total).
Hex 11×11 (`web/hex11.html`) lets players choose **HexODE S7** (default) or **Poincaré H³** in Human-vs-AI, pair any combination (including `HexODE S7` vs `Poincaré H³`) in AI-vs-AI, and pick either bot as Seat Controller in online multiplayer.
Go 9×9, 13×13, and 19×19 all support live-switchable **Chinese (Area, 7.5 Komi)** & **Japanese (Territory + Prisoners, 6.5 Komi)** scoring, **Atari (1-liberty) halos**, **group liberty hover inspection**, and **auto/click-to-toggle dead-stone review** at Game Over. Go 13×13 (128 KiB) and Go 19×19 (256 KiB) feature 16-plane tactical/liberty/Komi/ruleset inputs and a trained **per-intersection Neural Ownership head** for instant live territory & dead-stone estimation (Go 9×9 uses the WASM Monte-Carlo territory estimator).

---

## Quick Start with Bazel

### Prerequisites
- **Bazel 9+** (Bzlmod enabled)
- **Python 3.10+ with NumPy** (auto-discovered from `.venv` or `PATH`; override via `BOARDPACK_PYTHON`)
- **Zig C Compiler** (`zig` on `PATH` or `uvx` with `ziglang`; override via `BOARDPACK_ZIG`)

### Build, Test & Publish

```bash
# Build all 10 fused standalone HTML tabletop games + gallery index.html + online companions
bazel build //games:suite

# Build a single game instance (fuses kernels -> compiles WASM -> bundles HTML)
bazel build //games/go19:go19
bazel build //games/hex11:hex11
bazel build //games/santorini:santorini

# Run all 23 Bazel tests (fusion compiler + net audit + 11 native rules tests + 10 zero-PII/WASM audits)
bazel test //engine/... //games/...

# Publish all 10 standalone offline HTML games + gallery index.html + online companions into ./web/
bazel run //games:publish
```

Open `web/index.html` (or any individual `web/*.html` file directly from disk or a static HTTP server) in any WebGL2-capable browser — works completely offline.

### Board Replays & Transcript Import
Every game includes an integrated replay bar directly under the board and clickable move history:
- **1-turn stepping & playback**: Use `|<`, `‹`, `▶ / ❚❚`, `›`, `>|`, the scrubber slider, clickable moves in the **Moves** tab, or keyboard shortcuts (`←`, `→`, `Home`, `End`) to inspect or animate any turn with full piece motion and sound (plus `0.5× / 1× / 2×` speed).
- **One-turn branching**: Play a move directly on the board from any paused replay position (or click **Play Here**) to branch and continue immediately from that turn.
- **Transcript import/export**: Use **Copy Transcript** and **Load / Load Transcript** to share or replay complete games across all 10 board games.

### Deploying to GitHub Pages
This repository is preconfigured to publish `web/` via GitHub Actions ([`.github/workflows/pages.yml`](.github/workflows/pages.yml), [`web/.nojekyll`](web/.nojekyll), and [`web/robots.txt`](web/robots.txt)):
1. Push the repository to GitHub (default branch `main`).
2. In your repository **Settings → Pages**, set **Source** to **GitHub Actions**.
3. The **Deploy BoardPack to GitHub Pages** workflow will automatically publish `web/` on every push to `main` (or via manual **Run workflow** dispatch).

---

## Adding Your Own Board Game Instance

1. Create a folder `games/mygame/` containing:
   - `game.c` — implement the 7 hooks in `engine/runtime/bp_sdk.h` and `#include "bp_sdk_main.h"` at the bottom.
   - `board.js` (+ optional `board.css`) — implement `window.BoardAdapter` (`init`, `getState`, `render`, `playMove`, `reset`, `replayHistory`, `prepareMctsReset`, `trySolver`, `evalFromP1`, `formatMargin`, `formatMove`, `runParityTest`).
   - `plugin.json` & `tutorial.json` — declarative game metadata and illustrated 4-step *How to Play* guide.
   - `model.ctrl1` — trained checkpoint (see `games/connect4/train_export.py` or `games/santorini/train_export.py` for an export template).
   - `rules_test.c` — native C rules assertions.
2. Add a 9-line `games/mygame/BUILD.bazel`:
   ```starlark
   load("//bzl:boardpack.bzl", "boardpack_game")

   boardpack_game(
       name = "mygame",
       checkpoint = "model.ctrl1",
       extra_css = "board.css",
       max_batch = 256,
       model_name = "Poincaré H3",
       output_html = "mygame_poincare.html",
   )
   ```
3. Build and test immediately with Bazel:
   ```bash
   bazel build //games/mygame:mygame
   bazel test //games/mygame/...
   ```

---

## Security, Privacy & Verification Guarantees

Every game build is automatically gated by `boardpack_audit_test` in Bazel, which decompresses the final HTML bundle and asserts:
- **Zero PII / Local Paths**: No usernames, home directories, workspace paths, or email addresses anywhere in HTML, CSS, JS, JSON config, or WASM.
- **Zero External Network Calls**: No `http://` or `https://` URLs (outside standard inline SVG XMLNS).
- **Zero WASM Imports & Custom Sections**: Verified directly on the compiled binary (`wasm32-freestanding`, `-Wl,--strip-all`).
- **Native Rules Correctness**: Every game runs an independent native C test binary (including Chess FIDE `perft(1..3) = 20 / 400 / 8,902`, Othello SWAR flips, Go Tromp-Taylor pass termination, Hex union-find chains, Connect Four all 4 win axes, Tak opening swap, and Santorini Level-3 climb victory).

---

## License

Source-available under the **MIT + NO CLAUDE License (MITNC-1.0)** (`SPDX-License-Identifier: LicenseRef-MITNC-1.0`) — see [LICENSE](LICENSE).
