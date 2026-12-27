"""BoardPack SDK :: One-Command Plugin Scaffolder (`python -m boardpack init ...`)."""
from __future__ import annotations

import json
from pathlib import Path
from typing import Dict


def scaffold_plugin(
    name: str,
    out_dir: str | Path,
    *,
    rows: int = 6,
    cols: int = 7,
    c_in: int = 3,
    display_name: str | None = None,
) -> Dict[str, Path]:
    """Generate a ready-to-compile, ready-to-pack starter BoardPack SDK plugin folder."""
    slug = "".join(ch for ch in name.lower() if ch.isalnum() or ch == "_")
    if not slug:
        raise ValueError("Plugin name must contain alphanumeric characters")
    disp = display_name or name.replace("_", " ").title()
    root = Path(out_dir).resolve()
    root.mkdir(parents=True, exist_ok=True)
    cells = rows * cols

    manifest = {
        "name": slug,
        "display_name": disp,
        "rows": rows,
        "cols": cols,
        "c_in": c_in,
        "wasm_source": "game.c",
        "board_js": "board.js",
        "extra_css": "board.css",
        "default_checkpoint": "model.ctrl1",
        "default_model_name": "Poincaré H3",
        "mcts_max_legal": cells + 2,
        "p1_label": "Red",
        "p2_label": "Blue",
        "p1_color": "red",
        "p2_color": "blue",
        "p1_role": "Red · First",
        "p2_role": "Blue · Second",
        "eval_bar_class": "hex-bar",
        "brand_glyph": "✦",
        "solver_label": "Tactical",
        "margin_stat_label": "Win Split",
    }
    p_manifest = root / "plugin.json"
    p_manifest.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    game_c = f"""// BoardPack SDK Starter Game Logic: {disp} ({rows}x{cols})
#include "bp_sdk.h"

#define G_R {rows}
#define G_C {cols}
#define G_N (G_R * G_C)
#define GAME_MAX_LEGAL (G_N + 2)

typedef struct {{
    uint8_t board[G_N]; // 0=empty, 1=P1, 2=P2
    uint8_t turn;       // 1 or 2
    uint8_t winner;     // 0=none, 1=P1, 2=P2
    uint16_t ply;
}} GameState;

static void game_reset(GameState* s) {{
    bp_zero(s, sizeof(*s));
    s->turn = 1;
}}

static int game_is_terminal(const GameState* s, float* out_val) {{
    if (s->winner != 0) {{
        *out_val = (s->winner == s->turn) ? 1.0f : -1.0f;
        return 1;
    }}
    if (s->ply >= G_N) {{ *out_val = 0.0f; return 1; }}
    return 0;
}}

static int game_gen_moves(const GameState* s, uint32_t* out_moves) {{
    if (s->winner != 0) return 0;
    int n = 0;
    for (int i = 0; i < G_N; ++i) if (s->board[i] == 0) out_moves[n++] = (uint32_t)i;
    return n;
}}

static int game_apply_move(GameState* s, uint32_t mv) {{
    if (mv >= G_N || s->board[mv] != 0 || s->winner != 0) return 0;
    s->board[mv] = s->turn;
    s->ply += 1;
    // TODO: Add your game's win condition here!
    s->turn = (uint8_t)(3 - s->turn);
    return 1;
}}

static uint64_t game_hash(const GameState* s) {{
    uint64_t h = bp_mix64((uint64_t)s->turn ^ ((uint64_t)s->ply << 8));
    for (int i = 0; i < G_N; ++i) if (s->board[i]) h ^= bp_mix64((uint64_t)(i * 3 + s->board[i]));
    return h;
}}

static void game_encode_planes(const GameState* s, uint8_t* out_u8) {{
    bp_zero(out_u8, (size_t)({c_in} * G_N));
    uint8_t me = s->turn, opp = (uint8_t)(3 - me);
    for (int i = 0; i < G_N; ++i) {{
        if (s->board[i] == me)  out_u8[0 * G_N + i] = 1;
        if (s->board[i] == opp) out_u8[1 * G_N + i] = 1;
        if ({c_in} > 2 && me == 1) out_u8[2 * G_N + i] = 1;
    }}
}}

static void game_write_ui_state(const GameState* s, int32_t* out) {{
    out[0] = s->turn;
    out[1] = s->ply;
    out[2] = s->winner;
    out[3] = (s->winner != 0 || s->ply >= G_N) ? 1 : 0;
    for (int i = 0; i < G_N; ++i) out[4 + i] = s->board[i];
}}

#include "bp_sdk_main.h"
"""
    p_c = root / "game.c"
    p_c.write_text(game_c, encoding="utf-8")

    board_css = f"""/* Custom tabletop styling for {disp} */
.sdk-grid {{
  width: 100%; height: 100%; display: grid;
  grid-template-columns: repeat({cols}, 1fr);
  grid-template-rows: repeat({rows}, 1fr);
  gap: 4px; padding: 8px; border-radius: 8px;
  background: radial-gradient(circle at 35% 25%, #2b211a, #17110d);
}}
.sdk-cell {{
  position: relative; border-radius: 8px; background: rgba(255,235,205,0.06);
  border: 1px solid rgba(214,174,104,0.20);
  display: flex; align-items: center; justify-content: center;
}}
.sdk-cell.legal {{ cursor: pointer; }}
.sdk-cell.legal:hover {{ border-color: #f2cf88; background: rgba(242,207,136,0.14); }}
.sdk-piece {{ width: 76%; height: 76%; border-radius: 50%; }}
.sdk-piece.p1 {{ background: radial-gradient(circle at 32% 26%, #ff9999, #d8363c 55%, #7d151b); }}
.sdk-piece.p2 {{ background: radial-gradient(circle at 32% 26%, #9ccbff, #2f70df 55%, #15377c); }}
"""
    p_css = root / "board.css"
    p_css.write_text(board_css, encoding="utf-8")

    board_js = f"""// BoardPack SDK Display Adapter for {disp} ({rows}x{cols})
window.BoardAdapter = (() => {{
  const R = {rows}, C = {cols}, N = R * C;
  let W, cfg, mountEl, cbs, cells = [];

  function formatMove(mv) {{
    if (mv < 0 || mv >= N) return '—';
    return String.fromCharCode(65 + (mv % C)) + String(Math.floor(mv / C) + 1);
  }}
  function init(wasm, config, mount, callbacks) {{
    W = wasm; cfg = config; mountEl = mount; cbs = callbacks;
    mountEl.innerHTML = '<div class="board-well" style="width:100%;height:100%"><div class="sdk-grid" id="sdkGrid"></div></div>';
    const g = mountEl.querySelector('#sdkGrid');
    cells = [];
    for (let i = 0; i < N; i++) {{
      const el = document.createElement('div');
      el.className = 'sdk-cell';
      el.addEventListener('click', () => cbs.onHumanMove(i));
      g.appendChild(el);
      cells.push(el);
    }}
    reset();
  }}
  function reset() {{ W.wasm_game_reset(); }}
  function getState() {{
    const s = new Int32Array(W.memory.buffer, W.wasm_game_get_state(), 4 + N);
    const turn = s[0], ply = s[1], winner = s[2], term = s[3] === 1;
    const board = new Int32Array(N), legalMoves = [];
    let p1 = 0, p2 = 0;
    for (let i = 0; i < N; i++) {{
      board[i] = s[4 + i];
      if (board[i] === 1) p1++; else if (board[i] === 2) p2++;
      else if (!term) legalMoves.push(i);
    }}
    return {{
      turn, ply, winner, board, p1Score: p1, p2Score: p2,
      metaTag: `Ply ${{ply}} · ${{N - p1 - p2}} open`, terminal: term,
      goTitle: winner === 1 ? `${{cfg.p1Label}} Wins` : winner === 2 ? `${{cfg.p2Label}} Wins` : 'Draw',
      goScore: `${{p1}} — ${{p2}}`, goSub: `Finished in ${{ply}} plies.`,
      legalMoves, specialBtn: null, statusHint: '',
    }};
  }}
  function playMove(mv) {{
    return W.wasm_game_play(mv) ? {{ ok: true, notation: formatMove(mv), soundType: 'stone' }} : {{ ok: false }};
  }}
  function replayHistory(mvs) {{ reset(); for (const m of mvs) W.wasm_game_play(m); }}
  function render(st, ui) {{
    const leg = new Set(st.legalMoves);
    for (let i = 0; i < N; i++) {{
      const v = st.board[i], el = cells[i];
      el.className = 'sdk-cell' + (!st.terminal && ui.humanCanAct && leg.has(i) ? ' legal' : '');
      const md = ui.showMind && ui.mindMap ? ui.mindMap.get(i) : null;
      if (v === 1 || v === 2) el.innerHTML = `<div class="sdk-piece p${{v}}"></div>`;
      else if (md && md.share >= 0.02) el.innerHTML = `<span style="font:700 11px monospace;color:#f2cf88">${{Math.round(md.share*100)}}%</span>`;
      else el.innerHTML = '';
    }}
  }}
  function prepareMctsReset(r) {{ return W.wasm_game_reset_mcts(r ? 1 : 0); }}
  function prepareRootEval() {{ W.wasm_game_prepare_root_eval(); }}
  function trySolver(m, st) {{
    if (m <= 0 || st.terminal) return {{ found: false }};
    const mv = W.wasm_game_try_solver(m);
    return mv >= 0 ? {{ found: true, move: mv, label: 'Tactical', evalP1: st.turn === 1 ? 0.99 : -0.99 }} : {{ found: false }};
  }}
  function evalFromP1(q, st) {{ return st.turn === 1 ? q : -q; }}
  function formatMargin(m, qP1) {{ const p = Math.round((qP1 + 1) * 50); return `${{cfg.p1Label}} ${{p}}%`; }}
  function runParityTest(gpu) {{
    prepareRootEval(); W.wasm_eval_batch_cpu(1);
    const cv = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const cl = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), N).slice();
    prepareRootEval(); gpu.evalBatch(1);
    const glErr = gpu.gl.getError();
    const gv = new Float32Array(W.memory.buffer, W.wasm_get_ptr(104), 1)[0];
    const gl = new Float32Array(W.memory.buffer, W.wasm_get_ptr(103), N);
    let md = 0; for (let i = 0; i < N; i++) md = Math.max(md, Math.abs(gl[i] - cl[i]));
    const dv = Math.abs(gv - cv), pass = (glErr === 0 && dv < 1e-4 && md < 1e-3);
    return {{ pass, glErr, summary: `${{pass ? 'PASS' : 'DIFF'}} · glErr=${{glErr}} · max|ΔV|=${{dv.toExponential(2)}} · max|ΔLogit|=${{md.toExponential(2)}}` }};
  }}
  return {{ init, reset, getState, playMove, replayHistory, render, formatMove, prepareMctsReset, prepareRootEval, trySolver, evalFromP1, formatMargin, runParityTest }};
}})();
"""
    p_js = root / "board.js"
    p_js.write_text(board_js, encoding="utf-8")

    make_model = f"""\"\"\"Generate a starter Poincaré H3 .ctrl1 checkpoint and test NativeGameEnv for {disp}.\"\"\"
from pathlib import Path
from boardpack import build_ctrl1_spec, export_ctrl1_checkpoint, init_ctrl1_weights, NativeGameEnv

ROOT = Path(__file__).resolve().parent
spec = build_ctrl1_spec(rows={rows}, cols={cols}, c_in={c_in}, arch="poincare_h3", D=36, H=4, d_h=8, d_ff=72, K=8, se_r=12, game="{slug}")
weights = init_ctrl1_weights(spec, seed=42)
export_ctrl1_checkpoint(spec, weights, ROOT / "model.ctrl1")
print(f"Exported {{spec.total_params:,}} params ({{spec.int8_bytes/1024:.1f}} KiB INT8) -> {{ROOT / 'model.ctrl1'}}")

# Demonstrate zero-drift NativeGameEnv for Python/PyTorch self-play!
env = NativeGameEnv(ROOT / "game.c", rows={rows}, cols={cols}, c_in={c_in})
print("Native C env legal moves at root:", env.legal_moves()[:8], "planes shape:", env.encode_planes().shape)
"""
    p_py = root / "make_model.py"
    p_py.write_text(make_model, encoding="utf-8")

    return {"manifest": p_manifest, "game_c": p_c, "board_js": p_js, "board_css": p_css, "make_model": p_py}
