"""Binary model format parsers, layout builders, and bit-exact weight packers.

Supports:
  - `.mars`  (MarsV4 H4 S^2 Spinor LLG + Kadanoff V-Cycle, Othello 8x8)
  - `.ctrl1` (SpinorFlow / Hyperbolic Poincare H3, Mobius S2, Hybrid-ConvViT,
              WT-RelViT across Chess 8x8, Go 9x9, Hex 9x9, Hex 11x11)
"""
from __future__ import annotations

import dataclasses
import struct
import zipfile
from typing import Dict, List, Optional, Tuple
import numpy as np

# ---------------------------------------------------------------------------
# Constants matching ctrl_spec.h bit-for-bit
# ---------------------------------------------------------------------------
CTRL1_MAGIC = b"CTRL1\x00\x00\x00"
MARS_MAGIC = b"LOMG"

GAME_IDS = {0: "ttt", 1: "hex9", 2: "go9", 3: "chess", 4: "hex11", 5: "go13", 6: "go19"}
GAME_NAME_TO_ID = {v: k for k, v in GAME_IDS.items()}

ARCH_NAMES = {
    0: "wt_relvit", 1: "untied_relvit", 2: "resnet_se", 3: "wt_resnet_se",
    4: "llg_relvit", 5: "llg_resnet_se", 6: "spinor_max", 7: "hybrid_conv_vit",
    8: "weyl_spinor_max", 9: "s7_spinor_max", 10: "floquet_s2_spinor",
    11: "cayley_res_spinor", 12: "mobius_s2", 13: "poincare_h3",
}

SUPPORTED_CTRL_ARCHS = {7, 12, 13}  # hybrid_conv_vit, mobius_s2, poincare_h3


def load_bytes(path_or_zip: str) -> bytes:
    """Load bytes from a regular filesystem path or `archive.zip::inner/path`."""
    if "::" in path_or_zip:
        zpath, inner = path_or_zip.split("::", 1)
        with zipfile.ZipFile(zpath, "r") as zf:
            return zf.read(inner)
    with open(path_or_zip, "rb") as f:
        return f.read()


# ---------------------------------------------------------------------------
# MarsV4 (.mars)
# ---------------------------------------------------------------------------
@dataclasses.dataclass
class MarsSpec:
    format: str = "mars"
    game: str = "othello"
    arch_name: str = "marsv4_h4"
    version: int = 4
    nparams: int = 32666
    spec_id: int = 4

    def to_meta(self) -> Dict:
        return {
            "format": "mars",
            "game": self.game,
            "arch": self.arch_name,
            "nparams": self.nparams,
            "R": 8, "C": 8,
        }


def parse_mars(data: bytes) -> Tuple[MarsSpec, np.ndarray]:
    if len(data) < 16 or data[:4] != MARS_MAGIC:
        raise ValueError("Invalid .mars checkpoint magic (expected LOMG)")
    _, ver, nparams, spec_id = struct.unpack("<4sIII", data[:16])
    if len(data) != 16 + nparams * 4:
        raise ValueError(f".mars length mismatch: {len(data)} vs {16 + nparams * 4}")
    params = np.frombuffer(data[16:], dtype=np.float32).copy()
    return MarsSpec(version=ver, nparams=nparams, spec_id=spec_id), params


# ---------------------------------------------------------------------------
# SpinorFlow / Control Shootout (.ctrl1)
# ---------------------------------------------------------------------------
@dataclasses.dataclass
class CtrlQuantSpan:
    offset: int
    rows: int
    cols: int
    kind: int  # 0=Per-Row INT8+FP16scale, 1=Per-Span INT8+FP16scale, 2=Exact FP16


@dataclasses.dataclass
class CtrlSpec:
    game_id: int
    game: str
    R: int
    C: int
    N: int
    Rm: int
    Cm: int
    C_in: int
    sym_mode: int
    macro_sym_mode: int
    rel_bins: int
    macro_rel_bins: int
    policy_mode: int   # 0=PerSite, 1=PerSitePass, 2=Bilinear
    pol_rank: int
    n_actions: int
    n_promo: int
    margin_scale: float
    ctrl_type: int
    D: int
    H: int
    d_h_attn: int
    d_ff: int
    L: int
    K: int
    se_r: int
    val_head_mode: int
    val_hid: int
    promo_mode: int
    flags: int
    total_params: int
    stem_3x3: bool
    prequantized: bool
    use_loxo_rel: bool
    has_own_head: bool = False
    # Computed offsets
    offsets: Dict[str, int] = dataclasses.field(default_factory=dict)
    spans: List[CtrlQuantSpan] = dataclasses.field(default_factory=list)
    int8_bytes: int = 0

    @property
    def arch_name(self) -> str:
        return ARCH_NAMES.get(self.ctrl_type, f"type_{self.ctrl_type}")

    @property
    def is_llg(self) -> bool:
        return self.ctrl_type in (4, 5, 6, 8, 9, 10, 12, 13)

    @property
    def is_hybrid(self) -> bool:
        return self.ctrl_type in (6, 7, 8, 9, 10, 11, 12, 13)

    @property
    def is_poincare(self) -> bool:
        return self.ctrl_type == 13

    @property
    def is_mobius(self) -> bool:
        return self.ctrl_type == 12

    @property
    def has_gains(self) -> bool:
        return (not self.is_llg) or (self.ctrl_type in (10, 12, 13))

    @property
    def has_floquet(self) -> bool:
        return self.ctrl_type in (10, 12, 13)

    @property
    def has_tether(self) -> bool:
        return self.is_llg and not self.is_poincare

    @property
    def has_diag_tether(self) -> bool:
        return self.ctrl_type in (9, 12)

    @property
    def has_om_gam(self) -> bool:
        return self.is_llg and self.ctrl_type not in (12, 13)

    @property
    def h_spin(self) -> int:
        if self.ctrl_type == 9:
            return self.D // 8
        return (self.D // 3) if (self.is_llg or self.ctrl_type == 11) else 0

    @property
    def attn_dim(self) -> int:
        if self.H <= 0:
            return 0
        return (self.H * self.d_h_attn) if self.d_h_attn > 0 else self.D

    @property
    def head_dim(self) -> int:
        if self.H <= 0:
            return 0
        return self.d_h_attn if self.d_h_attn > 0 else (self.D // self.H)

    @property
    def feat_dim(self) -> int:
        return 2 * self.D + self.C_in

    @property
    def has_pass(self) -> bool:
        return self.policy_mode == 1

    @property
    def is_bilinear(self) -> bool:
        return self.policy_mode == 2

    def build_layout_and_spans(self) -> None:
        """Exact mirror of CtrlSpec::BuildLayout() + CtrlBuildQuantSpans() in ctrl_spec.h."""
        D = self.D
        Da = self.attn_dim
        hs = self.h_spin
        stem_in = (9 * self.C_in) if self.stem_3x3 else self.C_in
        has_dw5 = self.is_hybrid
        has_attn = (self.ctrl_type in (0, 1, 4)) or self.is_hybrid
        has_conv3 = self.ctrl_type in (2, 3, 5)
        has_se = has_conv3 or self.is_hybrid

        cur = 0
        off: Dict[str, int] = {}
        spans: List[CtrlQuantSpan] = []

        def add_span(name: str, r: int, c: int, kind: int) -> int:
            nonlocal cur
            o = cur
            cur += r * c
            off[name] = o
            spans.append(CtrlQuantSpan(o, r, c, kind))
            return o

        def add_mat(name: str, r: int, c: int) -> int:
            k = 0 if (r > 1 and c >= 4) else 1
            return add_span(name, r, c, k)

        def add_vec_i8(name: str, n: int) -> int:
            return add_span(name, 1, n, 1)

        def add_fp16(name: str, n: int) -> int:
            return add_span(name, 1, n, 2)

        # 1. Stem
        add_mat("w_in", D, stem_in)
        add_fp16("b_in", D)

        # 2. L unique blocks
        for l in range(self.L):
            p = f"b{l}_"
            if self.has_gains:
                add_fp16(p + "g_a", D)
            if has_dw5:
                add_mat(p + "w_dw5", D, 25)
                add_mat(p + "w_pw", D, D)
            if has_attn:
                add_mat(p + "w_qkv", 3 * Da, D)
                if self.use_loxo_rel:
                    add_fp16(p + "loxo_a", self.H)
                    add_fp16(p + "loxo_b", self.H)
                else:
                    add_mat(p + "e_rel", self.H, self.rel_bins)
                add_mat(p + "w_o", D, Da)
            if has_conv3:
                add_mat(p + "w_conv", D, 9 * D)
            if has_se:
                add_mat(p + "w_se1", self.se_r, 2 * D)
                add_fp16(p + "b_se1", self.se_r)
                add_mat(p + "w_se2", 2 * D, self.se_r)
                add_fp16(p + "b_se2", 2 * D)
            if self.has_gains:
                add_fp16(p + "g_m", D)
            add_mat(p + "w_gu", 2 * self.d_ff, D)
            add_mat(p + "w_dn", D, self.d_ff)
            if self.has_tether:
                tf = D if self.has_diag_tether else (hs * 9)
                add_fp16(p + "a_teth", tf)
                add_fp16(p + "b_mix", D)

        # 3. Schedules
        if not self.is_llg:
            add_fp16("alpha_a", self.K * D)
            add_fp16("alpha_m", self.K * D)
            add_fp16("g_fin", D)
            if self.ctrl_type == 11:
                add_fp16("om_a", self.K * hs)
                add_fp16("om_m", self.K * hs)
        else:
            if self.has_om_gam:
                add_fp16("om_a", self.K * hs)
                add_fp16("gam_a", self.K * hs)
                add_fp16("om_m", self.K * hs)
                add_fp16("gam_m", self.K * hs)
            if self.ctrl_type == 8:
                add_fp16("rho_a", self.K * hs)
                add_fp16("rho_m", self.K * hs)
            if self.has_floquet:
                add_fp16("flq_a", self.K * D)
                add_fp16("flq_m", self.K * D)
                add_fp16("g_fin", D)
            if self.is_poincare:
                add_fp16("kap", hs)
                add_fp16("sa", self.K)
                add_fp16("sm", self.K)

        # 4. Readout heads
        if self.is_bilinear:
            add_mat("wfrom", self.pol_rank, D)
            add_mat("wto", self.pol_rank, D)
            add_vec_i8("wbf", D)
            add_vec_i8("wbt", D)
        else:
            add_vec_i8("wpol", D)
            add_mat("upol", self.pol_rank, D)
            add_mat("vpol", self.pol_rank, D)
            add_vec_i8("vgap", self.pol_rank * self.C_in)
            add_vec_i8("bpol", 1)
            if self.has_pass:
                add_vec_i8("wpass", D)
                add_vec_i8("wpass_gap", self.C_in)
                add_vec_i8("bpass", 1)

        fd = self.feat_dim
        if self.val_head_mode == 0:
            off["wval"] = cur
            add_vec_i8("wval_m", D)
            add_vec_i8("wval_s", D)
            add_vec_i8("wval_g", self.C_in)
            add_vec_i8("bval", 1)
            off["wmar"] = cur
            add_vec_i8("wmar_m", D)
            add_vec_i8("wmar_s", D)
            add_vec_i8("wmar_g", self.C_in)
            add_vec_i8("bmar", 1)
        elif self.val_head_mode == 1:
            add_mat("wwdl", 3, fd)
            add_vec_i8("bwdl", 3)
        else:
            add_mat("wvh", self.val_hid, fd)
            add_vec_i8("bvh", self.val_hid)
            add_mat("wwdl", 3, self.val_hid)
            add_vec_i8("bwdl", 3)

        if self.n_promo > 0:
            add_mat("wpromo", self.n_promo, fd)
            add_vec_i8("bpromo", self.n_promo)
            if self.promo_mode == 1:
                add_mat("wpromo_from", self.n_promo, D)
                add_mat("wpromo_to", self.n_promo, D)

        if self.has_own_head:
            add_vec_i8("wown", D)
            add_vec_i8("bown", 1)

        if self.total_params == 0:
            self.total_params = cur
        elif cur != self.total_params:
            raise ValueError(f"CTRL1 layout param mismatch: computed {cur} != file {self.total_params}")

        tot_b = 0
        for s in spans:
            n = s.rows * s.cols
            if s.kind == 2:
                tot_b += n * 2
            elif s.kind == 0:
                tot_b += n + s.rows * 2
            else:
                tot_b += n + 2
        self.offsets = off
        self.spans = spans
        self.int8_bytes = tot_b

    def to_meta(self) -> Dict:
        return {
            "format": "ctrl1",
            "game": self.game,
            "game_id": self.game_id,
            "arch": self.arch_name,
            "ctrl_type": self.ctrl_type,
            "R": self.R, "C": self.C, "N": self.N, "C_in": self.C_in,
            "D": self.D, "H": self.H, "d_h": self.head_dim,
            "d_ff": self.d_ff, "L": self.L, "K": self.K, "se_r": self.se_r,
            "sym_mode": self.sym_mode, "rel_bins": self.rel_bins,
            "policy_mode": self.policy_mode, "pol_rank": self.pol_rank,
            "n_actions": self.n_actions, "n_promo": self.n_promo,
            "val_head_mode": self.val_head_mode, "val_hid": self.val_hid,
            "promo_mode": self.promo_mode, "use_loxo_rel": self.use_loxo_rel,
            "has_own_head": self.has_own_head,
            "margin_scale": self.margin_scale,
            "nparams": self.total_params, "int8_bytes": self.int8_bytes,
            "kib_tier": max(16, int(round(self.int8_bytes / 1024.0))),
        }


def parse_ctrl1(data: bytes) -> Tuple[CtrlSpec, np.ndarray]:
    if len(data) < 120 or data[:8] != CTRL1_MAGIC:
        raise ValueError("Invalid .ctrl1 checkpoint magic")
    ver = struct.unpack("<I", data[8:12])[0]
    if ver != 1:
        raise ValueError(f"Unsupported .ctrl1 version: {ver}")
    ghdr = struct.unpack("<14I", data[12:68])
    mscale = struct.unpack("<f", data[68:72])[0]
    chdr = struct.unpack("<12I", data[72:120])
    gid, R, C, Rm, Cm, C_in, sym, msym, rbins, mrbins, pmode, prank, nact, npromo = ghdr
    ctype, D, H, d_ff, L, K, se_r, vmode, vhid, prmode, flags, nparams = chdr
    if len(data) != 120 + nparams * 4:
        raise ValueError(f".ctrl1 payload length mismatch: {len(data)} vs {120 + nparams * 4}")
    sp = CtrlSpec(
        game_id=gid, game=GAME_IDS.get(gid, f"game{gid}"),
        R=R, C=C, N=R * C, Rm=Rm, Cm=Cm, C_in=C_in,
        sym_mode=sym, macro_sym_mode=msym, rel_bins=rbins, macro_rel_bins=mrbins,
        policy_mode=pmode, pol_rank=prank, n_actions=nact, n_promo=npromo,
        margin_scale=mscale, ctrl_type=ctype, D=D, H=H,
        d_h_attn=(flags >> 8) & 0xFF, d_ff=d_ff, L=L, K=K, se_r=se_r,
        val_head_mode=vmode, val_hid=vhid, promo_mode=prmode, flags=flags,
        total_params=nparams,
        stem_3x3=bool(flags & 1), prequantized=bool(flags & 2),
        use_loxo_rel=bool(flags & 8), has_own_head=bool(flags & 16),
    )
    sp.build_layout_and_spans()
    params = np.frombuffer(data[120:], dtype=np.float32).copy()
    return sp, params


# ---------------------------------------------------------------------------
# Bit-Exact Weight Packing (FP32 rotl1-shuffled & Ctrl1 native INT8+FP16!)
# ---------------------------------------------------------------------------
def pack_fp32_rotl1(params: np.ndarray) -> bytes:
    """100% bit-exact lossless FP32 transform: rotl1 + 4-byte-plane transpose."""
    u32 = np.ascontiguousarray(params, dtype=np.float32).view(np.uint32)
    rot1 = ((u32 << np.uint32(1)) | (u32 >> np.uint32(31))).astype(np.uint32)
    return np.ascontiguousarray(rot1.view(np.uint8).reshape(-1, 4).T).tobytes()


def _float_to_fp16_u16(x: float) -> int:
    """Bit-exact match to CtrlFloatToFp16Bits in ctrl_spec.h (clamps inf to 0x7BFF)."""
    arr = np.array([x], dtype=np.float32)
    f = int(arr.view(np.uint32)[0])
    sign = (f >> 16) & 0x8000
    exp = (f >> 23) & 0xFF
    mant = f & 0x7FFFFF
    if exp == 0xFF:
        return (sign | 0x7BFF) if mant == 0 else (sign | 0x7E00)
    exp16 = exp - 127 + 15
    if exp16 >= 31:
        return sign | 0x7BFF
    if exp16 <= 0:
        if exp16 < -10:
            return sign
        sig = mant | 0x800000
        shift = 14 - exp16
        hm = sig >> shift
        rem = sig & ((1 << shift) - 1)
        half = 1 << (shift - 1)
        if rem > half or (rem == half and (hm & 1)):
            hm += 1
        return sign | hm
    hm = mant >> 13
    rem = mant & 0x1FFF
    if rem > 0x1000 or (rem == 0x1000 and (hm & 1)):
        hm += 1
        if hm == 0x400:
            hm = 0
            exp16 += 1
            if exp16 >= 31:
                return sign | 0x7BFF
    return sign | (exp16 << 10) | hm


def _fp16_u16_to_float(h: int) -> float:
    return float(np.array([h], dtype=np.uint16).view(np.float16).astype(np.float32)[0])


def pack_ctrl1_native_int8(sp: CtrlSpec, params: np.ndarray) -> Tuple[bytes, np.ndarray]:
    """Pack `.ctrl1` into exact Per-Row INT8 + FP16-scale + FP16-1D wire format.

    Wire layout (compact & super compressible with deflate-raw!):
      - 64-byte header: 15x uint32 + 1x float32 (exact CtrlSpec geometry)
      - Contiguous FP16 plane: all kind==2 elements + all kind==0/1 row scales (uint16 LE)
      - Contiguous INT8 plane: all kind==0/1 int8 quantized weights (int8)

    Splitting FP16 and INT8 into separate contiguous streams improves deflate-raw
    compression and makes JS/WASM unpacking trivial (~30 lines of JS)!
    Returns `(wire_bytes, exact_dequantized_f32)` so callers can verify 0-drift parity.
    """
    fp16_vals: List[int] = []
    int8_chunks: List[np.ndarray] = []
    deq = np.zeros(sp.total_params, dtype=np.float32)

    def quant_1d(vec: np.ndarray, dst_slice: np.ndarray) -> None:
        amax = float(np.max(np.abs(vec))) if vec.size > 0 else 0.0
        if amax <= 1e-12:
            fp16_vals.append(0)
            int8_chunks.append(np.zeros(vec.size, dtype=np.int8))
            dst_slice[:] = 0.0
            return
        s16 = _float_to_fp16_u16(amax / 127.0)
        s32 = _fp16_u16_to_float(s16)
        if s32 <= 0.0:
            s16 = 0x0001
            s32 = _fp16_u16_to_float(s16)
        inv_s = 1.0 / s32
        # Match std::round (round half away from zero) + clamp(-127, 127)
        scaled = np.clip(vec.astype(np.float64) * inv_s, -127.0, 127.0)
        q = np.where(scaled >= 0.0, np.floor(scaled + 0.5), np.ceil(scaled - 0.5)).astype(np.int8)
        fp16_vals.append(s16)
        int8_chunks.append(q)
        dst_slice[:] = q.astype(np.float32) * np.float32(s32)

    for s in sp.spans:
        n = s.rows * s.cols
        src = params[s.offset : s.offset + n]
        dst = deq[s.offset : s.offset + n]
        if s.kind == 2:
            for i in range(n):
                h = _float_to_fp16_u16(float(src[i]))
                fp16_vals.append(h)
                dst[i] = _fp16_u16_to_float(h)
        elif s.kind == 0:
            for r in range(s.rows):
                c0, c1 = r * s.cols, (r + 1) * s.cols
                quant_1d(src[c0:c1], dst[c0:c1])
        else:
            quant_1d(src, dst)

    int8_arr = np.concatenate(int8_chunks) if int8_chunks else np.zeros(0, dtype=np.int8)
    fp16_arr = np.array(fp16_vals, dtype=np.uint16)
    # Byte-plane shuffle the FP16 array (all low bytes, then all high bytes) for extra deflate savings!
    fp16_shuf = np.ascontiguousarray(fp16_arr.view(np.uint8).reshape(-1, 2).T).tobytes()

    # Exact 64-byte header matching ctrl1_common.h CtrlHeader
    hdr = struct.pack(
        "<15If",
        sp.game_id, sp.R, sp.C, sp.C_in, sp.sym_mode,
        sp.rel_bins, sp.policy_mode, sp.pol_rank, sp.n_promo,
        sp.ctrl_type, sp.D, sp.H, sp.head_dim, sp.d_ff,
        (sp.L & 0xFF) | ((sp.K & 0xFF) << 8) | ((sp.se_r & 0xFF) << 16)
        | ((sp.val_head_mode & 0x3) << 24) | ((sp.promo_mode & 0x3) << 26)
        | ((1 if sp.use_loxo_rel else 0) << 28) | ((1 if sp.stem_3x3 else 0) << 29)
        | ((1 if sp.has_own_head else 0) << 30),
        float(sp.margin_scale),
    )
    # Also append val_hid, total_params, n_fp16, n_int8 (16 bytes -> 80-byte total header)
    hdr2 = struct.pack("<4I", sp.val_hid, sp.total_params, fp16_arr.size, int8_arr.size)
    wire = hdr + hdr2 + fp16_shuf + int8_arr.tobytes()
    assert len(fp16_arr) * 2 + len(int8_arr) == sp.int8_bytes, (
        f"INT8 byte mismatch: {len(fp16_arr)*2 + len(int8_arr)} vs {sp.int8_bytes}"
    )
    return wire, deq
