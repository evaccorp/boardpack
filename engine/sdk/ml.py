"""BoardPack ML SDK :: Model builder, PyTorch/NumPy `.ctrl1` exporter, & native C RL bridge."""
from __future__ import annotations

import ctypes
import struct
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Tuple, Union
import numpy as np

from boardpack.compiler import compile_native_bridge
from .formats import (
    ARCH_NAMES,
    CTRL1_MAGIC,
    CtrlSpec,
    GAME_NAME_TO_ID,
    SUPPORTED_CTRL_ARCHS,
    pack_ctrl1_native_int8,
)

ARCH_NAME_TO_ID = {v: k for k, v in ARCH_NAMES.items()}


def compute_rel_bins(rows: int, cols: int, sym_mode: int) -> int:
    """Exact relative-position bin count matching `ctrl_rel_bin` in `ctrl1_common.h`."""
    if sym_mode == 0:
        if rows != cols:
            raise ValueError(f"sym_mode=0 (D4 square symmetry) requires rows==cols, got {rows}x{cols}; use sym_mode=2 or use_loxo_rel=True")
        return rows * (rows + 1) // 2
    if sym_mode == 1:
        return cols + (rows - 1) * (2 * cols - 1)
    return (2 * rows - 1) * cols


def build_ctrl1_spec(
    *,
    rows: int,
    cols: int,
    c_in: int,
    arch: str = "poincare_h3",
    D: int = 48,
    H: int = 4,
    d_h: int = 8,
    d_ff: int = 96,
    K: int = 8,
    se_r: int = 16,
    policy_mode: int = 0,
    pol_rank: int = 8,
    val_head_mode: int = 0,
    val_hid: int = 0,
    n_promo: int = 0,
    promo_mode: int = 0,
    sym_mode: Optional[int] = None,
    use_loxo_rel: bool = False,
    margin_scale: float = 1.0,
    game: str = "custom",
) -> CtrlSpec:
    """Construct a validated `CtrlSpec` for ANY rectangular `(rows, cols)` board & architecture."""
    if arch not in ARCH_NAME_TO_ID:
        raise ValueError(f"Unknown arch '{arch}'. Supported: {[ARCH_NAMES[a] for a in sorted(SUPPORTED_CTRL_ARCHS)]}")
    ctrl_type = ARCH_NAME_TO_ID[arch]
    if ctrl_type not in SUPPORTED_CTRL_ARCHS:
        raise ValueError(f"Architecture '{arch}' (type {ctrl_type}) is not supported by the WebGL2 runtime.")
    if D % 3 != 0 or D < 6 or D > 144:
        raise ValueError(f"D must be divisible by 3 and in [6, 144], got D={D}")
    if rows * cols > 361:
        raise ValueError(f"Board area rows*cols={rows*cols} exceeds max supported 19x19=361")
    if d_h != 8:
        raise ValueError(f"WebGL2 2-MRT attention requires d_h=8 (got {d_h})")

    if sym_mode is None:
        sym_mode = 0 if rows == cols else 2
    rel_bins = compute_rel_bins(rows, cols, sym_mode)
    N = rows * cols
    n_actions = N + (1 if policy_mode == 1 else 0) if policy_mode != 2 else N * N
    flags = ((d_h & 0xFF) << 8) | (8 if use_loxo_rel else 0)

    sp = CtrlSpec(
        game_id=GAME_NAME_TO_ID.get(game, 99),
        game=game,
        R=rows, C=cols, N=N, Rm=1, Cm=1, C_in=c_in,
        sym_mode=sym_mode, macro_sym_mode=0,
        rel_bins=rel_bins, macro_rel_bins=0,
        policy_mode=policy_mode, pol_rank=pol_rank,
        n_actions=n_actions, n_promo=n_promo,
        margin_scale=float(margin_scale),
        ctrl_type=ctrl_type, D=D, H=H, d_h_attn=d_h, d_ff=d_ff,
        L=1, K=K, se_r=se_r,
        val_head_mode=val_head_mode, val_hid=val_hid, promo_mode=promo_mode,
        flags=flags, total_params=0, stem_3x3=False, prequantized=False,
        use_loxo_rel=use_loxo_rel,
    )
    sp.build_layout_and_spans()
    return sp


def ctrl1_param_slices(sp: CtrlSpec) -> Dict[str, Tuple[int, Tuple[int, ...]]]:
    """Return `{tensor_name: (flat_offset, shape)}` matching `ctrl1_common.h` bit-for-bit.

    Makes exporting weights from PyTorch, JAX, or NumPy into `.ctrl1` trivial!
    """
    D, H, Da, dff, ser, K, Cin = sp.D, sp.H, sp.H * sp.head_dim, sp.d_ff, sp.se_r, sp.K, sp.C_in
    Hs = D // 3
    fd = 2 * D + Cin
    out: Dict[str, Tuple[int, Tuple[int, ...]]] = {}
    cur = 0

    def reg(name: str, shape: Tuple[int, ...]) -> None:
        nonlocal cur
        n = 1
        for d in shape:
            n *= d
        out[name] = (cur, shape)
        cur += n

    reg("w_in", (D, Cin))
    reg("b_in", (D,))
    reg("g_a", (D,))
    reg("w_dw5", (D, 25))
    reg("w_pw", (D, D))
    reg("w_qkv", (3 * Da, D))
    reg("w_o", (D, Da))
    if sp.use_loxo_rel:
        reg("loxo_a", (H,))
        reg("loxo_b", (H,))
    else:
        reg("e_rel", (H, sp.rel_bins))
    reg("w_se1", (ser, 2 * D))
    reg("b_se1", (ser,))
    reg("w_se2", (2 * D, ser))
    reg("b_se2", (2 * D,))
    reg("g_m", (D,))
    reg("w_gu", (2 * dff, D))
    reg("w_dn", (D, dff))

    if sp.ctrl_type == 7:
        reg("alpha_a", (K, D))
        reg("alpha_m", (K, D))
    elif sp.ctrl_type == 12:
        reg("flq_a", (K, D))
        reg("flq_m", (K, D))
        reg("a_teth", (D,))
        reg("b_mix", (D,))
    elif sp.ctrl_type == 13:
        reg("flq_a", (K, D))
        reg("flq_m", (K, D))
        reg("kap", (Hs,))
        reg("sa", (K,))
        reg("sm", (K,))

    reg("g_fin", (D,))
    if sp.policy_mode == 2:
        reg("wfrom", (sp.pol_rank, D))
        reg("wto", (sp.pol_rank, D))
        reg("wbf", (D,))
        reg("wbt", (D,))
    else:
        reg("wpol", (D,))
        reg("upol", (sp.pol_rank, D))
        reg("vpol", (sp.pol_rank, D))
        reg("vgap", (sp.pol_rank, Cin))
        reg("bpol", (1,))
        if sp.policy_mode == 1:
            reg("wpass", (D,))
            reg("wpass_gap", (Cin,))
            reg("bpass", (1,))

    if sp.val_head_mode == 0:
        reg("wval", (fd,))
        reg("bval", (1,))
        reg("wmar", (fd,))
        reg("bmar", (1,))
    elif sp.val_head_mode == 1:
        reg("wwdl", (3, fd))
        reg("bwdl", (3,))
    else:
        reg("wvh", (sp.val_hid, fd))
        reg("bvh", (sp.val_hid,))
        reg("wwdl", (3, sp.val_hid))
        reg("bwdl", (3,))

    if sp.n_promo > 0:
        reg("wpromo", (sp.n_promo, fd))
        reg("bpromo", (sp.n_promo,))
        if sp.promo_mode == 1:
            reg("wpromo_from", (sp.n_promo, D))
            reg("wpromo_to", (sp.n_promo, D))

    if getattr(sp, "has_own_head", False):
        reg("wown", (D,))
        reg("bown", (1,))

    assert cur == sp.total_params, f"Slice layout mismatch: {cur} vs {sp.total_params}"
    return out


def init_ctrl1_weights(sp: CtrlSpec, seed: int = 42) -> np.ndarray:
    """Create well-conditioned initial weights for a `CtrlSpec` (great for prototyping/training)."""
    rng = np.random.default_rng(seed)
    flat = np.zeros(sp.total_params, dtype=np.float32)
    slices = ctrl1_param_slices(sp)
    for name, (off, shape) in slices.items():
        n = int(np.prod(shape))
        if name in ("g_a", "g_m", "g_fin", "sa", "sm"):
            flat[off : off + n] = 1.0
        elif name in ("flq_a", "flq_m", "alpha_a", "alpha_m"):
            flat[off : off + n] = 0.25
        elif name == "kap":
            flat[off : off + n] = 0.0  # c_h = 0.125
        elif name in ("loxo_a", "loxo_b"):
            flat[off : off + n] = -0.5
        elif name.startswith("b") or name == "e_rel":
            flat[off : off + n] = 0.0
        else:
            fan_in = shape[-1] if len(shape) >= 2 else shape[0]
            std = float(np.sqrt(1.0 / max(1, fan_in))) * 0.5
            flat[off : off + n] = rng.normal(0.0, std, size=n).astype(np.float32)
    return flat


def _to_f32_numpy(val: Any) -> np.ndarray:
    if hasattr(val, "detach"):
        val = val.detach().cpu().numpy()
    return np.asarray(val, dtype=np.float32)


def export_ctrl1_checkpoint(
    sp: CtrlSpec,
    weights: Union[np.ndarray, Mapping[str, Any]],
    output_path: Optional[Union[str, Path]] = None,
) -> bytes:
    """Serialize a `CtrlSpec` + flat array OR PyTorch/NumPy state dict to exact `.ctrl1` bytes."""
    if isinstance(weights, Mapping):
        flat = np.zeros(sp.total_params, dtype=np.float32)
        slices = ctrl1_param_slices(sp)
        missing = [k for k in slices if k not in weights]
        if missing:
            raise KeyError(f"Missing required tensors for .ctrl1 export: {missing}")
        for name, (off, shape) in slices.items():
            arr = _to_f32_numpy(weights[name])
            if tuple(arr.shape) != shape and arr.size != int(np.prod(shape)):
                raise ValueError(f"Tensor '{name}' shape mismatch: got {arr.shape}, expected {shape}")
            flat[off : off + arr.size] = arr.reshape(-1)
    else:
        flat = _to_f32_numpy(weights).reshape(-1)
        if flat.size != sp.total_params:
            raise ValueError(f"Flat weights length {flat.size} != spec.total_params {sp.total_params}")

    ghdr = struct.pack(
        "<14If",
        sp.game_id, sp.R, sp.C, sp.Rm, sp.Cm, sp.C_in,
        sp.sym_mode, sp.macro_sym_mode, sp.rel_bins, sp.macro_rel_bins,
        sp.policy_mode, sp.pol_rank, sp.n_actions, sp.n_promo,
        float(sp.margin_scale),
    )
    chdr = struct.pack(
        "<12I",
        sp.ctrl_type, sp.D, sp.H, sp.d_ff, sp.L, sp.K, sp.se_r,
        sp.val_head_mode, sp.val_hid, sp.promo_mode, sp.flags, sp.total_params,
    )
    blob = CTRL1_MAGIC + struct.pack("<I", 1) + ghdr + chdr + np.ascontiguousarray(flat, dtype="<f4").tobytes()
    # Validate round-trip INT8 wire packing immediately!
    pack_ctrl1_native_int8(sp, flat)
    if output_path is not None:
        p = Path(output_path)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(blob)
    return blob


class NativeGameEnv:
    """Zero-drift native C game environment compiled directly from a plugin's `game.c`.

    Lets Python / PyTorch RL training loops step the exact same C game logic
    that gets compiled into WASM for the browser — at native C speed!
    """

    def __init__(
        self,
        c_source: Union[str, Path],
        *,
        rows: int,
        cols: int,
        c_in: int,
        defines: Optional[List[str]] = None,
    ) -> None:
        self.rows = rows
        self.cols = cols
        self.c_in = c_in
        self.lib_path = compile_native_bridge(c_source, defines=defines)
        self.lib = ctypes.CDLL(str(self.lib_path))

        self.lib.bp_env_state_bytes.restype = ctypes.c_int
        self.lib.bp_env_max_legal.restype = ctypes.c_int
        self.lib.bp_env_reset.argtypes = [ctypes.c_void_p]
        self.lib.bp_env_is_terminal.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_float)]
        self.lib.bp_env_is_terminal.restype = ctypes.c_int
        self.lib.bp_env_gen_moves.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
        self.lib.bp_env_gen_moves.restype = ctypes.c_int
        self.lib.bp_env_apply_move.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        self.lib.bp_env_apply_move.restype = ctypes.c_int
        self.lib.bp_env_hash.argtypes = [ctypes.c_void_p]
        self.lib.bp_env_hash.restype = ctypes.c_uint64
        self.lib.bp_env_encode_planes.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint8)]
        self.lib.bp_env_try_solver.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.lib.bp_env_try_solver.restype = ctypes.c_int32

        self._state_size = self.lib.bp_env_state_bytes()
        self._max_legal = self.lib.bp_env_max_legal()
        self._buf = ctypes.create_string_buffer(self._state_size)
        self._moves_arr = (ctypes.c_uint32 * self._max_legal)()
        self._planes = np.zeros((c_in, rows, cols), dtype=np.uint8)
        self.reset()

    def reset(self) -> None:
        self.lib.bp_env_reset(self._buf)

    def is_terminal(self) -> Tuple[bool, float]:
        val = ctypes.c_float(0.0)
        done = self.lib.bp_env_is_terminal(self._buf, ctypes.byref(val))
        return bool(done), float(val.value)

    def legal_moves(self) -> List[int]:
        n = self.lib.bp_env_gen_moves(self._buf, self._moves_arr)
        return [int(self._moves_arr[i]) for i in range(n)]

    def step(self, move_id: int) -> bool:
        return bool(self.lib.bp_env_apply_move(self._buf, ctypes.c_uint32(move_id)))

    def state_hash(self) -> int:
        return int(self.lib.bp_env_hash(self._buf))

    def encode_planes(self) -> np.ndarray:
        self.lib.bp_env_encode_planes(self._buf, self._planes.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)))
        return self._planes.copy()

    def try_solver(self, mode: int = 1) -> int:
        return int(self.lib.bp_env_try_solver(self._buf, int(mode)))

    def snapshot(self) -> bytes:
        return self._buf.raw

    def restore(self, snap: bytes) -> None:
        ctypes.memmove(self._buf, snap, self._state_size)
