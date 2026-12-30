"""HexODE PDEC1 v4 (Strip-7 Dual-Stage ExactXAXB) Binary Loader & Exact Reference Oracle.

Parses `PDEC1` version 4 checkpoints (`weights/hexode_champion_128k.bin`,
`weights/hexode_s7_28ep_128k.bin`) with exact `Dettmers QLoRA NF4 (g=32)`,
`INT8`, and `FP16` decoding, builds all symmetry-derived Stage-1 Chiral S^2-LLG
PDE operators and folded Stage-2A/2B Catcher operators, and provides a NumPy
FP32 oracle verified against `ref_vectors_champion.bin` (68/68 FP64 vectors).
"""
from __future__ import annotations

import math
import struct
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

import numpy as np

PDEC1_MAGIC = b"PDEC1\x00\x00\x00"

K_HALF = 6
K_DR = (0, 1, 1, 1, 2, 1)
K_DC = (1, 0, -1, 1, -1, -2)
INV_SQRT2 = 0.70710678118654752440
LOCKED_AXES_DEG = (150.0, 60.0, 150.0, 30.0)

QLORA_NF4_LUT = np.array(
    [
        -1.0,
        -0.6961928009986877,
        -0.5250730514526367,
        -0.39491748809814453,
        -0.28444138169288635,
        -0.18477343022823334,
        -0.09105003625154495,
        0.0,
        0.07958029955625534,
        0.16093020141124725,
        0.24611230194568634,
        0.33791524171829224,
        0.44070982933044434,
        0.5626170039176941,
        0.7229568362236023,
        1.0,
    ],
    dtype=np.float32,
)


def _softplus64(x: np.ndarray) -> np.ndarray:
    x = np.asarray(x, dtype=np.float64)
    return np.where(x > 20.0, x, np.log1p(np.exp(np.minimum(x, 20.0))))


def _sigmoid64(x: np.ndarray) -> np.ndarray:
    x = np.asarray(x, dtype=np.float64)
    return 1.0 / (1.0 + np.exp(-x))


def _fp16_to_f32(u16: np.ndarray) -> np.ndarray:
    return u16.view(np.float16).astype(np.float32)


def _build_spin_irrep_Q(hs: int) -> np.ndarray:
    P = hs // 2
    D = 3 * hs
    Q = np.zeros((D, D), dtype=np.float64)
    row = 0
    for k in range(P):
        a, b = 2 * k, 2 * k + 1
        Q[row, 3 * a + 2] = INV_SQRT2
        Q[row, 3 * b + 2] = -INV_SQRT2
        row += 1
    for k in range(P):
        a, b = 2 * k, 2 * k + 1
        Q[row, 3 * a + 2] = INV_SQRT2
        Q[row, 3 * b + 2] = INV_SQRT2
        row += 1
    for k in range(P):
        a, b = 2 * k, 2 * k + 1
        Q[row, 3 * a + 0] = INV_SQRT2
        Q[row, 3 * b + 1] = INV_SQRT2
        row += 1
        Q[row, 3 * a + 1] = INV_SQRT2
        Q[row, 3 * b + 0] = INV_SQRT2
        row += 1
    for k in range(P):
        a, b = 2 * k, 2 * k + 1
        Q[row, 3 * a + 0] = INV_SQRT2
        Q[row, 3 * b + 1] = -INV_SQRT2
        row += 1
        Q[row, 3 * a + 1] = INV_SQRT2
        Q[row, 3 * b + 0] = -INV_SQRT2
        row += 1
    return Q


def _unpack_sym_block(v: np.ndarray, n: int, r0: int, c0: int, M: np.ndarray) -> None:
    idx = 0
    for r in range(n):
        for c in range(r, n):
            val = float(v[idx])
            idx += 1
            M[r0 + r, c0 + c] = val
            M[r0 + c, c0 + r] = val


def _assemble_sym_c2(Q: np.ndarray, P: int, D: int, vEE: np.ndarray, vOO: np.ndarray) -> np.ndarray:
    M = np.zeros((D, D), dtype=np.float64)
    _unpack_sym_block(vEE, 2 * P, 0, 0, M)
    _unpack_sym_block(vOO, 4 * P, 2 * P, 2 * P, M)
    return Q.T @ M @ Q


def _assemble_sym_c2s(
    Q: np.ndarray,
    P: int,
    D: int,
    vpp: np.ndarray,
    vpm: np.ndarray,
    vmp: np.ndarray,
    vmm: np.ndarray,
) -> np.ndarray:
    M = np.zeros((D, D), dtype=np.float64)
    _unpack_sym_block(vpp, P, 0, 0, M)
    _unpack_sym_block(vpm, P, P, P, M)
    _unpack_sym_block(vmp, 2 * P, 2 * P, 2 * P, M)
    _unpack_sym_block(vmm, 2 * P, 4 * P, 4 * P, M)
    return Q.T @ M @ Q


def _assemble_dm(Q: np.ndarray, P: int, D: int, Kraw: np.ndarray, sigma_odd: bool) -> np.ndarray:
    M = np.zeros((D, D), dtype=np.float64)
    w = 2 * P
    K2 = Kraw.reshape(2 * P, w).astype(np.float64)
    for r in range(P):
        for c in range(w):
            v0 = K2[r, c]
            v1 = K2[P + r, c]
            if not sigma_odd:
                M[r, 2 * P + c] = v0
                M[2 * P + c, r] = -v0
                M[P + r, 4 * P + c] = v1
                M[4 * P + c, P + r] = -v1
            else:
                M[r, 4 * P + c] = v0
                M[4 * P + c, r] = -v0
                M[P + r, 2 * P + c] = v1
                M[2 * P + c, P + r] = -v1
    return Q.T @ M @ Q


@dataclass
class HexOdeStage2:
    cat_alpha: np.ndarray  # [112]
    cat_g1: np.ndarray  # [112]
    dw_pp: np.ndarray  # [40, 5]
    dw_pm: np.ndarray  # [40, 5]
    dw_mp: np.ndarray  # [16, 5]
    dw_mm: np.ndarray  # [16, 5]
    dr_mp_e: np.ndarray  # [80, 3]
    dr_mm_e: np.ndarray  # [80, 3]
    dr_mp_o: np.ndarray  # [32, 3]
    dr_mm_o: np.ndarray  # [32, 3]
    pw_pp: np.ndarray  # [40, 72] (with pw_diag folded into diag!)
    pw_pm: np.ndarray  # [40, 72]
    pw_mp: np.ndarray  # [16, 96]
    pw_mm: np.ndarray  # [16, 96]
    ls1: np.ndarray  # [112] (dt_c * tanh(raw_ls1))
    cat_g3: np.ndarray  # [80]
    att_Wq: np.ndarray  # [8, 80]
    att_Wk: np.ndarray  # [8, 80]
    att_Wve: np.ndarray  # [32, 80]
    att_Woe_pp: np.ndarray  # [40, 32]
    att_Woe_pm: np.ndarray  # [40, 32]
    att_yk_b: np.ndarray  # [2]
    att_yk_xi: np.ndarray  # [2]
    ls3: np.ndarray  # [80] (dt_c * tanh(raw_ls3))
    cat_g2: np.ndarray  # [112]
    se_W1pp: np.ndarray  # [32, 152]
    se_W2pp: np.ndarray  # [152, 32]
    se_bpp: np.ndarray  # [152]
    se_W1pm: np.ndarray  # [16, 40]
    se_W2pm: np.ndarray  # [40, 16]
    cb_Wge: np.ndarray  # [160, 80]
    cb_Wue: np.ndarray  # [160, 80]
    cb_ce: np.ndarray  # [160, 2] -> [c1, c2]
    cb_Wde_pp: np.ndarray  # [40, 160]
    cb_Wde_pm: np.ndarray  # [40, 160]
    cb_Wgo: np.ndarray  # [48, 80]
    cb_Wuo: np.ndarray  # [48, 32]
    cb_co: np.ndarray  # [48, 2] -> [c1, c2]
    cb_Wdo_mp: np.ndarray  # [16, 48]
    cb_Wdo_mm: np.ndarray  # [16, 48]
    oo_W1: np.ndarray  # [32, 32]
    oo_W2: np.ndarray  # [32, 32]
    oo_Wpp: np.ndarray  # [40, 32]
    oo_Wpm: np.ndarray  # [40, 32]
    ls2: np.ndarray  # [112] (ls2_cap * tanh((dt_c * raw_ls2)/ls2_cap))
    cb_kap_e: np.ndarray  # [160] (Softplus64 applied!)
    cb_kap_o: np.ndarray  # [48]  (Softplus64 applied!)


@dataclass
class HexOdeModel:
    # Dimensions
    hs: int
    K_pde: int
    Kw_pde: int
    m_on: int
    de_h: int
    do_h: int
    me: int
    mo: int
    moo: int
    se_r: int
    se_pm_r: int
    K_cat: int
    Kw_cat: int
    K_2a: int
    K_2b: int
    Kw_2a: int
    Kw_2b: int
    Hp: int
    dh: int
    dve: int
    dvo: int
    pr: int
    dt: float
    eta_min: float
    eta_max: float
    ls2_cap: float
    phi4_huber_a: float
    n_bytes_file: int
    n_payload_bytes: int
    n_params: int
    n_nf4_tensors: int

    # Stage-1 PDE derived operators
    W: np.ndarray  # [6, D, D]
    Ast: np.ndarray  # [3, D, D]
    bsp: np.ndarray  # [4, D]
    hvec: np.ndarray  # [D]
    om: np.ndarray  # [hs]
    gam: np.ndarray  # [hs]
    on_Wpp: np.ndarray  # [M, P]
    on_Wpm: np.ndarray  # [M, P]
    on_Wmp: np.ndarray  # [M, 2P]
    on_Wmm: np.ndarray  # [M, 2P]
    on_bocc: np.ndarray  # [M]
    on_bemp: np.ndarray  # [M]
    on_bsgn: np.ndarray  # [M]
    on_al: np.ndarray  # [M]

    # Stem
    st_Wpp: np.ndarray  # [De_h, Fpp]
    st_bpp: np.ndarray  # [De_h]
    st_Wpm: np.ndarray  # [De_h, Fpm]
    st_Wmp: np.ndarray  # [Do_h, Fmp]
    st_Wmm: np.ndarray  # [Do_h, Fmm]

    # Stage-2A and Stage-2B
    stages: List[HexOdeStage2]

    # Readout
    gf: np.ndarray  # [Dtot]
    h_wv: np.ndarray  # [2*De]
    h_bv: float
    h_wm: np.ndarray  # [2*De]
    h_bm: float
    p_w: np.ndarray  # [De]
    p_U: np.ndarray  # [pr, De]
    p_V: np.ndarray  # [pr, Z]
    p_b: float

    @property
    def P(self) -> int:
        return self.hs // 2

    @property
    def D(self) -> int:
        return 3 * self.hs

    @property
    def De(self) -> int:
        return 2 * self.de_h

    @property
    def Do(self) -> int:
        return 2 * self.do_h

    @property
    def Dtot(self) -> int:
        return self.De + self.Do

    @property
    def Cpp(self) -> int:
        return 3 * self.de_h + 2 * self.do_h

    @property
    def Z(self) -> int:
        return 2 * self.De + self.Do + 3

    def to_meta(self, S: int = 11) -> Dict[str, object]:
        return {
            "R": S,
            "C": S,
            "C_in": 3,
            "D": self.Dtot,
            "H": self.Hp * 2,
            "K": self.K_2a + self.K_2b,
            "d_ff": self.me,
            "nparams": self.n_params,
            "total_params": self.n_params,
            "int8_bytes": self.n_payload_bytes,
            "file_bytes": self.n_bytes_file,
            "nf4_tensors": self.n_nf4_tensors,
            "arch_name": "hexode_s7",
            "pretty_arch": "Chiral S²-LLG PDE + Dual-Stage ExactXAXB",
            "kib_tier": 128,
        }


def parse_pdec4(raw: bytes) -> HexOdeModel:
    if len(raw) < 16 or raw[:8] != PDEC1_MAGIC:
        raise ValueError("Invalid PDEC1 magic")
    ver, ncfg = struct.unpack_from("<II", raw, 8)
    if ver != 4 or ncfg < 55:
        raise ValueError(f"Expected PDEC1 v4 S7 (ncfg>=55), got ver={ver} ncfg={ncfg}")
    iv = struct.unpack_from(f"<{ncfg}i", raw, 16)
    fc = struct.unpack_from("<8f", raw, 16 + 4 * ncfg)
    off = 16 + 4 * ncfg + 32

    hs, K_pde, Kw_pde, m_on = iv[0], iv[1], iv[2], iv[3]
    de_h, do_h, me, mo, moo = iv[4], iv[5], iv[6], iv[7], iv[8]
    tied_cubic, se_r = iv[9], iv[10]
    K_cat, Kw_cat, Hp, dh, dve, dvo, pr = iv[11], iv[12], iv[13], iv[14], iv[15], iv[16], iv[17]
    crystal_dm, pack_pde_A, yukawa_attn, damped_catcher = iv[18], iv[19], iv[20], iv[21]
    n_tensors = iv[37]
    val_pol_pool = iv[38]
    drop_fl = iv[39]
    drop_c0 = iv[40]
    diag_dw_pw = iv[41]
    se_pm_r = iv[42]
    dead_rd_pruned = iv[43]
    exact_grad_phi4 = iv[44]
    lg4_explicit = iv[45]
    strip5_flags = iv[46]
    router_pure_quad = (strip5_flags & 1) != 0
    drop_att_vo_odd = (strip5_flags & 2) != 0
    se_phys_thermostat = (strip5_flags & 4) != 0
    phi4_huber = (strip5_flags & 8) != 0
    dual_stage_catcher = (strip5_flags & 16) != 0
    nf4_group_size = iv[48]
    n_cat_stages = iv[50]
    K_2a, K_2b, Kw_2a, Kw_2b = iv[51], iv[52], iv[53], iv[54]
    dt, eta_min, eta_max, ls2_cap, phi4_huber_a = fc[0], fc[1], fc[2], fc[3], fc[4]

    if not (
        crystal_dm
        and pack_pde_A
        and yukawa_attn
        and damped_catcher == 2
        and val_pol_pool
        and drop_fl
        and drop_c0
        and diag_dw_pw
        and se_pm_r > 0
        and dead_rd_pruned
        and exact_grad_phi4
        and not lg4_explicit
        and not router_pure_quad
        and drop_att_vo_odd
        and not se_phys_thermostat
        and phi4_huber
        and dual_stage_catcher
        and n_cat_stages == 2
        and tied_cubic == 0
    ):
        raise ValueError("Only HexODE Strip-7 Dual-Stage ExactXAXB v4 flags are supported")

    n_read = 0
    n_params = 0
    n_payload_bytes = 0
    n_nf4 = 0

    def rd_t(expect: int, shape: Optional[Tuple[int, ...]] = None) -> np.ndarray:
        nonlocal off, n_read, n_params, n_payload_bytes, n_nf4
        kind, rows, cols = struct.unpack_from("<III", raw, off)
        off += 12
        n = rows * cols
        if n != expect:
            raise ValueError(f"Tensor #{n_read} size mismatch: got {n}, expect {expect}")
        if kind == 0:
            arr = np.frombuffer(raw, dtype=np.float32, count=n, offset=off).copy()
            off += 4 * n
            n_payload_bytes += 4 * n
        elif kind == 2:
            u16 = np.frombuffer(raw, dtype=np.uint16, count=n, offset=off)
            off += 2 * n
            n_payload_bytes += 2 * n
            arr = _fp16_to_f32(u16)
        elif kind == 1:
            sh = np.frombuffer(raw, dtype=np.uint16, count=rows, offset=off)
            off += 2 * rows
            q = np.frombuffer(raw, dtype=np.int8, count=n, offset=off)
            off += n
            n_payload_bytes += 2 * rows + n
            sc = _fp16_to_f32(sh).reshape(rows, 1)
            arr = (q.reshape(rows, cols).astype(np.float32) * sc).reshape(n)
        elif kind == 3:
            g = nf4_group_size if nf4_group_size > 0 else cols
            ng = n // g
            nb = n // 2
            sh = np.frombuffer(raw, dtype=np.uint16, count=ng, offset=off)
            off += 2 * ng
            pk = np.frombuffer(raw, dtype=np.uint8, count=nb, offset=off)
            off += nb
            n_payload_bytes += 2 * ng + nb
            n_nf4 += 1
            sc = _fp16_to_f32(sh).reshape(ng, 1)
            lo = pk & 0x0F
            hi = pk >> 4
            nibs = np.empty(n, dtype=np.uint8)
            nibs[0::2] = lo
            nibs[1::2] = hi
            arr = (QLORA_NF4_LUT[nibs].reshape(ng, g) * sc).reshape(n)
        else:
            raise ValueError(f"Unknown tensor kind {kind}")
        n_read += 1
        n_params += n
        return arr.reshape(shape) if shape is not None else arr

    P = hs // 2
    D = 3 * hs
    M = m_on
    De = 2 * de_h
    Do = 2 * do_h
    Dtot = De + Do
    Cpp = 3 * de_h + 2 * do_h
    Z = 2 * De + Do + 3
    Fpp, Fpm, Fmp, Fmm = 6 * P + 3, 6 * P + 2, 6 * P + 1, 6 * P + 1
    in_pw_e = de_h + Do
    in_pw_o = do_h + De
    tri = lambda k: k * (k + 1) // 2

    # Symmetry operators
    sg = np.zeros(D, dtype=np.float64)
    for a in range(hs):
        sg[3 * a + 0] = -1.0
        sg[3 * a + 1] = -1.0
        sg[3 * a + 2] = 1.0
    Rs = np.zeros((D, D), dtype=np.float64)
    for k in range(P):
        a, b = 2 * k, 2 * k + 1
        Rs[3 * a + 0, 3 * b + 1] = 1.0
        Rs[3 * a + 1, 3 * b + 0] = 1.0
        Rs[3 * a + 2, 3 * b + 2] = -1.0
        Rs[3 * b + 0, 3 * a + 1] = 1.0
        Rs[3 * b + 1, 3 * a + 0] = 1.0
        Rs[3 * b + 2, 3 * a + 2] = -1.0

    def Ps(X: np.ndarray) -> np.ndarray:
        return Rs @ X @ Rs

    Qir = _build_spin_irrep_Q(hs)

    # ---- 1. Stage-1 PDE ----
    sA_EE = rd_t(tri(2 * P))
    sA_OO = rd_t(tri(4 * P))
    sB_pp = rd_t(tri(P))
    sB_pm = rd_t(tri(P))
    sB_mp = rd_t(tri(2 * P))
    sB_mm = rd_t(tri(2 * P))
    sC_pp = rd_t(tri(P))
    sC_pm = rd_t(tri(P))
    sC_mp = rd_t(tri(2 * P))
    sC_mm = rd_t(tri(2 * P))
    sD_EE = rd_t(tri(2 * P))
    sD_OO = rd_t(tri(4 * P))
    dm_r1 = rd_t(4 * P * P)
    dm_b2 = rd_t(4 * P * P)

    SA = _assemble_sym_c2(Qir, P, D, sA_EE, sA_OO)
    SB = _assemble_sym_c2s(Qir, P, D, sB_pp, sB_pm, sB_mp, sB_mm)
    SC = _assemble_sym_c2s(Qir, P, D, sC_pp, sC_pm, sC_mp, sC_mm)
    SD = _assemble_sym_c2(Qir, P, D, sD_EE, sD_OO)
    AR1 = _assemble_dm(Qir, P, D, dm_r1, False)
    BB2 = _assemble_dm(Qir, P, D, dm_b2, True)
    W = np.stack([SA + AR1, Ps(SA) + AR1, SB, SC, SD + BB2, Ps(SD) + BB2], axis=0).astype(np.float32)

    am_EE = rd_t(tri(2 * P))
    am_OO = rd_t(tri(4 * P))
    ae_pp = rd_t(tri(P))
    ae_pm = rd_t(tri(P))
    ae_mp = rd_t(tri(2 * P))
    ae_mm = rd_t(tri(2 * P))
    Am = _assemble_sym_c2(Qir, P, D, am_EE, am_OO)
    Ao = Ps(Am)
    Ae = _assemble_sym_c2s(Qir, P, D, ae_pp, ae_pm, ae_mp, ae_mm)
    Ast = np.stack([Am, Ao, Ae], axis=0).astype(np.float32)

    pde_hz = rd_t(P)
    pde_bT = rd_t(hs * 3, (hs, 3))
    pde_om = rd_t(P)
    pde_gam = rd_t(P)
    on_Wpp = rd_t(M * P, (M, P))
    on_Wpm = rd_t(M * P, (M, P))
    on_Wmp = rd_t(M * 2 * P, (M, 2 * P))
    on_Wmm = rd_t(M * 2 * P, (M, 2 * P))
    on_bocc = rd_t(M)
    on_bemp = rd_t(M)
    on_bsgn = rd_t(M)
    on_al = rd_t(M)

    T = np.zeros(D, dtype=np.float64)
    for a in range(hs):
        v = pde_bT[a].astype(np.float64)
        inv = 1.0 / math.sqrt(float(np.dot(v, v)) + 1e-12)
        T[3 * a : 3 * a + 3] = v * inv
    Lvec = Rs @ T
    bsp = np.stack([T, sg * T, Lvec, sg * Lvec], axis=0).astype(np.float32)

    hvec = np.zeros(D, dtype=np.float32)
    om = np.zeros(hs, dtype=np.float32)
    gam = np.zeros(hs, dtype=np.float32)
    for k in range(P):
        hvec[3 * (2 * k) + 2] = pde_hz[k]
        hvec[3 * (2 * k + 1) + 2] = pde_hz[k]
        om[2 * k] = om[2 * k + 1] = pde_om[k]
        g = float(_softplus64(float(pde_gam[k])) + 1e-4)
        gam[2 * k] = gam[2 * k + 1] = g

    # ---- 2. Stem ----
    st_Wpp = rd_t(de_h * Fpp, (de_h, Fpp))
    st_bpp = rd_t(de_h)
    st_Wpm = rd_t(de_h * Fpm, (de_h, Fpm))
    st_Wmp = rd_t(do_h * Fmp, (do_h, Fmp))
    st_Wmm = rd_t(do_h * Fmm, (do_h, Fmm))

    # ---- 3. Dual-Stage Catcher (2A & 2B) ----
    stages: List[HexOdeStage2] = []
    for _ in range(n_cat_stages):
        cat_eta = rd_t(Dtot)
        cat_dtc = rd_t(Dtot)
        cat_alpha = (float(eta_min) + (float(eta_max) - float(eta_min)) * _sigmoid64(cat_eta)).astype(np.float32)
        dt_c = 1.25 * _sigmoid64(cat_dtc)

        cat_g1 = rd_t(Dtot)
        dw_pp = rd_t(de_h * 5, (de_h, 5))
        dw_pm = rd_t(de_h * 5, (de_h, 5))
        dw_mp = rd_t(do_h * 5, (do_h, 5))
        dw_mm = rd_t(do_h * 5, (do_h, 5))
        dr_mp_e = rd_t(De * 3, (De, 3))
        dr_mm_e = rd_t(De * 3, (De, 3))
        dr_mp_o = rd_t(Do * 3, (Do, 3))
        dr_mm_o = rd_t(Do * 3, (Do, 3))
        pw_pp = rd_t(de_h * in_pw_e, (de_h, in_pw_e)).copy()
        pw_pm = rd_t(de_h * in_pw_e, (de_h, in_pw_e)).copy()
        pw_mp = rd_t(do_h * in_pw_o, (do_h, in_pw_o)).copy()
        pw_mm = rd_t(do_h * in_pw_o, (do_h, in_pw_o)).copy()
        pw_diag = rd_t(Dtot)
        for ch in range(de_h):
            pw_pp[ch, ch] += pw_diag[ch]
            pw_pm[ch, ch] += pw_diag[de_h + ch]
        for ch in range(do_h):
            pw_mp[ch, ch] += pw_diag[De + ch]
            pw_mm[ch, ch] += pw_diag[De + do_h + ch]
        ls1_raw = rd_t(Dtot)
        ls1 = (dt_c * np.tanh(ls1_raw.astype(np.float64))).astype(np.float32)

        cat_g3 = rd_t(De)
        att_Wq = rd_t(Hp * dh * De, (Hp * dh, De))
        att_Wk = rd_t(Hp * dh * De, (Hp * dh, De))
        att_Wve = rd_t(Hp * dve * De, (Hp * dve, De))
        att_Woe_pp = rd_t(de_h * Hp * dve, (de_h, Hp * dve))
        att_Woe_pm = rd_t(de_h * Hp * dve, (de_h, Hp * dve))
        att_yk_b = rd_t(Hp)
        att_yk_xi = rd_t(Hp)
        ls3_raw = rd_t(De)
        ls3 = (dt_c[:De] * np.tanh(ls3_raw.astype(np.float64))).astype(np.float32)

        cat_g2 = rd_t(Dtot)
        se_W1pp = rd_t(se_r * Cpp, (se_r, Cpp))
        se_W2pp = rd_t(Cpp * se_r, (Cpp, se_r))
        se_bpp = rd_t(Cpp)
        se_W1pm = rd_t(se_pm_r * de_h, (se_pm_r, de_h))
        se_W2pm = rd_t(de_h * se_pm_r, (de_h, se_pm_r))

        cb_Wge = rd_t(me * De, (me, De))
        cb_Wue = rd_t(me * De, (me, De))
        cb_ce = rd_t(me * 2, (me, 2))
        cb_Wde_pp = rd_t(de_h * me, (de_h, me))
        cb_Wde_pm = rd_t(de_h * me, (de_h, me))

        cb_Wgo = rd_t(mo * De, (mo, De))
        cb_Wuo = rd_t(mo * Do, (mo, Do))
        cb_co = rd_t(mo * 2, (mo, 2))
        cb_Wdo_mp = rd_t(do_h * mo, (do_h, mo))
        cb_Wdo_mm = rd_t(do_h * mo, (do_h, mo))

        oo_W1 = rd_t(moo * Do, (moo, Do))
        oo_W2 = rd_t(moo * Do, (moo, Do))
        oo_Wpp = rd_t(de_h * moo, (de_h, moo))
        oo_Wpm = rd_t(de_h * moo, (de_h, moo))

        ls2_raw = rd_t(Dtot)
        cap = float(ls2_cap)
        ls2 = (cap * np.tanh((dt_c * ls2_raw.astype(np.float64)) / cap)).astype(np.float32)

        cb_kap_e = _softplus64(rd_t(me)).astype(np.float32)
        cb_kap_o = _softplus64(rd_t(mo)).astype(np.float32)

        stages.append(
            HexOdeStage2(
                cat_alpha=cat_alpha,
                cat_g1=cat_g1,
                dw_pp=dw_pp,
                dw_pm=dw_pm,
                dw_mp=dw_mp,
                dw_mm=dw_mm,
                dr_mp_e=dr_mp_e,
                dr_mm_e=dr_mm_e,
                dr_mp_o=dr_mp_o,
                dr_mm_o=dr_mm_o,
                pw_pp=pw_pp,
                pw_pm=pw_pm,
                pw_mp=pw_mp,
                pw_mm=pw_mm,
                ls1=ls1,
                cat_g3=cat_g3,
                att_Wq=att_Wq,
                att_Wk=att_Wk,
                att_Wve=att_Wve,
                att_Woe_pp=att_Woe_pp,
                att_Woe_pm=att_Woe_pm,
                att_yk_b=att_yk_b,
                att_yk_xi=att_yk_xi,
                ls3=ls3,
                cat_g2=cat_g2,
                se_W1pp=se_W1pp,
                se_W2pp=se_W2pp,
                se_bpp=se_bpp,
                se_W1pm=se_W1pm,
                se_W2pm=se_W2pm,
                cb_Wge=cb_Wge,
                cb_Wue=cb_Wue,
                cb_ce=cb_ce,
                cb_Wde_pp=cb_Wde_pp,
                cb_Wde_pm=cb_Wde_pm,
                cb_Wgo=cb_Wgo,
                cb_Wuo=cb_Wuo,
                cb_co=cb_co,
                cb_Wdo_mp=cb_Wdo_mp,
                cb_Wdo_mm=cb_Wdo_mm,
                oo_W1=oo_W1,
                oo_W2=oo_W2,
                oo_Wpp=oo_Wpp,
                oo_Wpm=oo_Wpm,
                ls2=ls2,
                cb_kap_e=cb_kap_e,
                cb_kap_o=cb_kap_o,
            )
        )

    # ---- 4. Readout ----
    gf = rd_t(Dtot)
    h_wv = rd_t(2 * De)
    h_bv = float(rd_t(1)[0])
    h_wm = rd_t(2 * De)
    h_bm = float(rd_t(1)[0])
    p_w = rd_t(De)
    p_U = rd_t(pr * De, (pr, De))
    p_V = rd_t(pr * Z, (pr, Z))
    p_b = float(rd_t(1)[0])

    if n_read != n_tensors or off != len(raw):
        raise ValueError(f"PDEC4 mismatch: tensors={n_read}/{n_tensors}, off={off}/{len(raw)}")

    return HexOdeModel(
        hs=hs,
        K_pde=K_pde,
        Kw_pde=Kw_pde,
        m_on=m_on,
        de_h=de_h,
        do_h=do_h,
        me=me,
        mo=mo,
        moo=moo,
        se_r=se_r,
        se_pm_r=se_pm_r,
        K_cat=K_cat,
        Kw_cat=Kw_cat,
        K_2a=K_2a,
        K_2b=K_2b,
        Kw_2a=Kw_2a,
        Kw_2b=Kw_2b,
        Hp=Hp,
        dh=dh,
        dve=dve,
        dvo=dvo,
        pr=pr,
        dt=float(dt),
        eta_min=float(eta_min),
        eta_max=float(eta_max),
        ls2_cap=float(ls2_cap),
        phi4_huber_a=float(phi4_huber_a),
        n_bytes_file=len(raw),
        n_payload_bytes=n_payload_bytes,
        n_params=n_params,
        n_nf4_tensors=n_nf4,
        W=W,
        Ast=Ast,
        bsp=bsp,
        hvec=hvec,
        om=om,
        gam=gam,
        on_Wpp=on_Wpp,
        on_Wpm=on_Wpm,
        on_Wmp=on_Wmp,
        on_Wmm=on_Wmm,
        on_bocc=on_bocc,
        on_bemp=on_bemp,
        on_bsgn=on_bsgn,
        on_al=on_al,
        st_Wpp=st_Wpp,
        st_bpp=st_bpp,
        st_Wpm=st_Wpm,
        st_Wmp=st_Wmp,
        st_Wmm=st_Wmm,
        stages=stages,
        gf=gf,
        h_wv=h_wv,
        h_bv=h_bv,
        h_wm=h_wm,
        h_bm=h_bm,
        p_w=p_w,
        p_U=p_U,
        p_V=p_V,
        p_b=p_b,
    )


def build_board_geo(m: HexOdeModel, S: int) -> Dict[str, np.ndarray]:
    N = S * S
    D = m.D
    nb = np.full((12, N), -1, dtype=np.int32)
    for p in range(K_HALF):
        dr, dc = K_DR[p], K_DC[p]
        for r in range(S):
            for c in range(S):
                i = r * S + c
                r2, c2 = r + dr, c + dc
                if 0 <= r2 < S and 0 <= c2 < S:
                    nb[p, i] = r2 * S + c2
                r2, c2 = r - dr, c - dc
                if 0 <= r2 < S and 0 <= c2 < S:
                    nb[6 + p, i] = r2 * S + c2

    def bkind(r: int, c: int) -> int:
        if 0 <= r < S and 0 <= c < S:
            return -1
        if 0 <= c < S and r < 0:
            return 0
        if 0 <= c < S and r >= S:
            return 1
        if 0 <= r < S and c < 0:
            return 2
        if 0 <= r < S and c >= S:
            return 3
        return -1

    Bb = np.zeros((N, D), dtype=np.float32)
    for r in range(S):
        for c in range(S):
            i = r * S + c
            for p in range(K_HALF):
                Wp = m.W[p]
                k1 = bkind(r + K_DR[p], c + K_DC[p])
                if k1 >= 0:
                    Bb[i] += Wp @ m.bsp[k1]
                k2 = bkind(r - K_DR[p], c - K_DC[p])
                if k2 >= 0:
                    Bb[i] += Wp.T @ m.bsp[k2]

    # Yukawa attention bias [stage, 2(a/b), Hp, N, N]
    sq3_2 = 0.8660254037844386
    rs = np.arange(N) // S
    cs = np.arange(N) % S
    dr = (rs[:, None] - rs[None, :]).astype(np.float64)
    dc = (cs[:, None] - cs[None, :]).astype(np.float64)
    x = dc + 0.5 * dr
    y = sq3_2 * dr
    rr = np.sqrt(x * x + y * y)
    r2 = np.maximum(x * x + y * y, 1e-12)
    c2 = np.where(rr > 1e-9, (x * x - y * y) / r2, 0.0)
    s2 = np.where(rr > 1e-9, (2.0 * x * y) / r2, 0.0)

    yk_bias = np.zeros((len(m.stages), 2, m.Hp, N, N), dtype=np.float32)
    for si, st in enumerate(m.stages):
        for h in range(m.Hp):
            bh = float(st.att_yk_b[h])
            xih = float(_softplus64(float(st.att_yk_xi[h])) + 0.25)
            deg = LOCKED_AXES_DEG[h % 4]
            tha = math.radians(deg)
            thb = math.radians(60.0 - deg)
            env = bh * np.exp(-rr / xih)
            yk_bias[si, 0, h] = (env * (c2 * math.cos(2 * tha) + s2 * math.sin(2 * tha))).astype(np.float32)
            yk_bias[si, 1, h] = (env * (c2 * math.cos(2 * thb) + s2 * math.sin(2 * thb))).astype(np.float32)

    return {"nb": nb, "Bb": Bb, "yk_bias": yk_bias}


def map_state_to_opp(m: HexOdeModel, S: int, state: Tuple[np.ndarray, np.ndarray, np.ndarray]):
    S_in, XA_in, XB_in = state
    N = S * S
    P = m.P
    de_h, do_h, De = m.de_h, m.do_h, m.De
    idx = np.array([c * S + r for r in range(S) for c in range(S)], dtype=np.int32)

    S_out = np.empty_like(S_in)
    S_tr = S_in[idx]
    for k in range(P):
        a, b = 2 * k, 2 * k + 1
        S_out[:, 3 * a + 0] = S_tr[:, 3 * b + 1]
        S_out[:, 3 * a + 1] = S_tr[:, 3 * b + 0]
        S_out[:, 3 * a + 2] = -S_tr[:, 3 * b + 2]
        S_out[:, 3 * b + 0] = S_tr[:, 3 * a + 1]
        S_out[:, 3 * b + 1] = S_tr[:, 3 * a + 0]
        S_out[:, 3 * b + 2] = -S_tr[:, 3 * a + 2]

    def map_x(X: np.ndarray) -> np.ndarray:
        Y = X[idx].copy()
        Y[:, de_h:De] = -Y[:, de_h:De]
        Y[:, De + do_h :] = -Y[:, De + do_h :]
        return Y

    return S_out, map_x(XA_in), map_x(XB_in)


def _pde_field(m: HexOdeModel, geo: Dict[str, np.ndarray], ct: np.ndarray, S_arr: np.ndarray) -> np.ndarray:
    N = len(ct)
    D, P = m.D, m.P
    nb = geo["nb"]
    Bf = geo["Bb"].copy()
    for p in range(K_HALF):
        Wp = m.W[p]
        j1 = nb[p]
        m1 = j1 >= 0
        if np.any(m1):
            Bf[m1] += S_arr[j1[m1]] @ Wp.T
        j2 = nb[6 + p]
        m2 = j2 >= 0
        if np.any(m2):
            Bf[m2] += S_arr[j2[m2]] @ Wp

    for t in range(3):
        mt = ct == t
        if np.any(mt):
            Bf[mt] += S_arr[mt] @ m.Ast[t].T
            if t == 0:
                Bf[mt] += m.hvec
            elif t == 1:
                Bf[mt] -= m.hvec

    # Onsite Walsh-Hadamard V_on
    S3 = S_arr.reshape(N, m.hs, 3)
    sa = S3[:, 0::2, :]  # [N, P, 3]
    sb = S3[:, 1::2, :]  # [N, P, 3]
    qpp = np.float32(INV_SQRT2) * (sa[:, :, 2] - sb[:, :, 2])
    qpm = np.float32(INV_SQRT2) * (sa[:, :, 2] + sb[:, :, 2])
    qmp = np.empty((N, 2 * P), dtype=np.float32)
    qmm = np.empty((N, 2 * P), dtype=np.float32)
    qmp[:, 0::2] = np.float32(INV_SQRT2) * (sa[:, :, 0] + sb[:, :, 1])
    qmp[:, 1::2] = np.float32(INV_SQRT2) * (sa[:, :, 1] + sb[:, :, 0])
    qmm[:, 0::2] = np.float32(INV_SQRT2) * (sa[:, :, 0] - sb[:, :, 1])
    qmm[:, 1::2] = np.float32(INV_SQRT2) * (sa[:, :, 1] - sb[:, :, 0])

    x0 = qpp @ m.on_Wpp.T + np.where(ct[:, None] == 2, m.on_bemp[None, :], m.on_bocc[None, :])
    sgn = np.where(ct == 0, 1.0, np.where(ct == 1, -1.0, 0.0)).astype(np.float32)[:, None]
    x1 = qpm @ m.on_Wpm.T + sgn * m.on_bsgn[None, :]
    x2 = qmp @ m.on_Wmp.T
    x3 = qmm @ m.on_Wmm.T

    al4 = (0.25 * m.on_al)[None, :]
    g0 = al4 * np.tanh(x0 + x1 + x2 + x3)
    g1 = al4 * np.tanh(x0 + x1 - x2 - x3)
    g2 = al4 * np.tanh(x0 - x1 + x2 - x3)
    g3 = al4 * np.tanh(x0 - x1 - x2 + x3)
    gpp = (g0 + g1) + (g2 + g3)
    gpm = (g0 + g1) - (g2 + g3)
    gmp = (g0 - g1) + (g2 - g3)
    gmm = (g0 - g1) - (g2 - g3)

    bpp = gpp @ m.on_Wpp
    bpm = gpm @ m.on_Wpm
    bmp = gmp @ m.on_Wmp
    bmm = gmm @ m.on_Wmm

    Bf3 = Bf.reshape(N, m.hs, 3)
    Bf3[:, 0::2, 2] += np.float32(INV_SQRT2) * (bpm + bpp)
    Bf3[:, 1::2, 2] += np.float32(INV_SQRT2) * (bpm - bpp)
    Bf3[:, 0::2, 0] += np.float32(INV_SQRT2) * (bmp[:, 0::2] + bmm[:, 0::2])
    Bf3[:, 1::2, 1] += np.float32(INV_SQRT2) * (bmp[:, 0::2] - bmm[:, 0::2])
    Bf3[:, 0::2, 1] += np.float32(INV_SQRT2) * (bmp[:, 1::2] + bmm[:, 1::2])
    Bf3[:, 1::2, 0] += np.float32(INV_SQRT2) * (bmp[:, 1::2] - bmm[:, 1::2])
    return Bf


def _cayley_step(m: HexOdeModel, S_arr: np.ndarray, Bf: np.ndarray) -> np.ndarray:
    N = S_arr.shape[0]
    S3 = S_arr.reshape(N, m.hs, 3)
    B3 = Bf.reshape(N, m.hs, 3)
    wa = (m.dt * m.om)[None, :, None]
    ga = (m.dt * m.gam)[None, :, None]
    c = np.cross(S3, B3)
    O = wa * B3 + ga * c
    On2 = np.sum(O * O, axis=-1, keepdims=True)
    inv = 1.0 / (1.0 + 0.25 * On2)
    Os = np.sum(O * S3, axis=-1, keepdims=True)
    k1 = 1.0 - 0.25 * On2
    OxS = np.cross(O, S3)
    S_new = (k1 * S3 + OxS + 0.5 * Os * O) * inv
    return S_new.reshape(N, m.D).astype(np.float32)


def _compute_stem(m: HexOdeModel, S_sz: int, ct: np.ndarray, S_arr: np.ndarray, Bf: np.ndarray) -> np.ndarray:
    N = S_sz * S_sz
    P = m.P
    S3 = S_arr.reshape(N, m.hs, 3)
    B3 = Bf.reshape(N, m.hs, 3)
    sa, sb = S3[:, 0::2, :], S3[:, 1::2, :]
    ba, bb = B3[:, 0::2, :], B3[:, 1::2, :]
    tqa = np.cross(sa, ba)
    tqb = np.cross(sb, bb)
    sba = np.sum(sa * ba, axis=-1)
    sbb = np.sum(sb * bb, axis=-1)
    q1a = sa[:, :, 0] ** 2 - sa[:, :, 1] ** 2
    q1b = sb[:, :, 0] ** 2 - sb[:, :, 1] ** 2
    q2a = 2.0 * sa[:, :, 0] * sa[:, :, 1]
    q2b = 2.0 * sb[:, :, 0] * sb[:, :, 1]
    tn2a = np.sum(tqa * tqa, axis=-1)
    tn2b = np.sum(tqb * tqb, axis=-1)

    is2 = np.float32(INV_SQRT2)
    r = np.arange(N) // S_sz
    c = np.arange(N) % S_sz
    e_tb = ((r == 0) | (r == S_sz - 1)).astype(np.float32)
    e_lr = ((c == 0) | (c == S_sz - 1)).astype(np.float32)
    o_tb = (r == 0).astype(np.float32) - (r == S_sz - 1).astype(np.float32)
    o_lr = (c == 0).astype(np.float32) - (c == S_sz - 1).astype(np.float32)

    fpp = np.concatenate(
        [
            is2 * (sa[:, :, 2] - sb[:, :, 2]),
            is2 * (ba[:, :, 2] - bb[:, :, 2]),
            is2 * (sba + sbb),
            is2 * (q1a - q1b),
            is2 * (q2a + q2b),
            is2 * (tn2a + tn2b),
            (ct != 2).astype(np.float32)[:, None],
            (ct == 2).astype(np.float32)[:, None],
            (e_tb + e_lr)[:, None],
        ],
        axis=1,
    )
    fpm = np.concatenate(
        [
            is2 * (sa[:, :, 2] + sb[:, :, 2]),
            is2 * (ba[:, :, 2] + bb[:, :, 2]),
            is2 * (sba - sbb),
            is2 * (q1a + q1b),
            is2 * (q2a - q2b),
            is2 * (tn2a - tn2b),
            np.where(ct == 0, 1.0, np.where(ct == 1, -1.0, 0.0)).astype(np.float32)[:, None],
            (e_tb - e_lr)[:, None],
        ],
        axis=1,
    )
    fmp = np.concatenate(
        [
            is2 * (sa[:, :, 0] + sb[:, :, 1]),
            is2 * (sa[:, :, 1] + sb[:, :, 0]),
            is2 * (ba[:, :, 0] + bb[:, :, 1]),
            is2 * (ba[:, :, 1] + bb[:, :, 0]),
            is2 * (tqa[:, :, 0] + tqb[:, :, 1]),
            is2 * (tqa[:, :, 1] + tqb[:, :, 0]),
            (o_tb + o_lr)[:, None],
        ],
        axis=1,
    )
    fmm = np.concatenate(
        [
            is2 * (sa[:, :, 0] - sb[:, :, 1]),
            is2 * (sa[:, :, 1] - sb[:, :, 0]),
            is2 * (ba[:, :, 0] - bb[:, :, 1]),
            is2 * (ba[:, :, 1] - bb[:, :, 0]),
            is2 * (tqa[:, :, 0] - tqb[:, :, 1]),
            is2 * (tqa[:, :, 1] - tqb[:, :, 0]),
            (o_tb - o_lr)[:, None],
        ],
        axis=1,
    )
    u_pp = fpp @ m.st_Wpp.T + m.st_bpp[None, :]
    u_pm = fpm @ m.st_Wpm.T
    u_mp = fmp @ m.st_Wmp.T
    u_mm = fmm @ m.st_Wmm.T
    return np.concatenate([u_pp, u_pm, u_mp, u_mm], axis=1).astype(np.float32)


def _rms_norm(x: np.ndarray, g: np.ndarray) -> np.ndarray:
    inv = 1.0 / np.sqrt(np.mean(x * x, axis=-1, keepdims=True) + np.float32(1e-6))
    return x[:, : len(g)] * inv * g[None, :]


def _catcher_tick(m: HexOdeModel, geo: Dict[str, np.ndarray], st_idx: int, X: np.ndarray, anchor: np.ndarray) -> np.ndarray:
    st = m.stages[st_idx]
    N = X.shape[0]
    de_h, do_h, De, Do, Dtot = m.de_h, m.do_h, m.De, m.Do, m.Dtot
    nb = geo["nb"]

    # 0. Pre-tick damping tether
    al = st.cat_alpha[None, :]
    x0 = (1.0 - al) * X + al * anchor

    # 1. Local 2-ring Hex DW + Dirac Skew-Gradient + PW (with pw_diag folded in!)
    nx = _rms_norm(x0, st.cat_g1)
    pad = np.vstack([nx, np.zeros((1, Dtot), dtype=np.float32)])
    nb_idx = np.where(nb >= 0, nb, N)
    a = [pad[nb_idx[d]] for d in range(6)]
    b = [pad[nb_idx[6 + d]] for d in range(6)]
    S_nb = [a[d] + b[d] for d in range(6)]
    D_nb = [a[d] - b[d] for d in range(6)]
    spp0 = S_nb[0] + S_nb[1]
    spp1 = S_nb[2]
    spp2 = S_nb[3]
    spp3 = S_nb[4] + S_nb[5]
    dmp0 = D_nb[0] + D_nb[1]
    dmp1 = D_nb[3]
    dmp2 = D_nb[4] - D_nb[5]
    dmm0 = D_nb[0] - D_nb[1]
    dmm1 = D_nb[2]
    dmm2 = D_nb[4] + D_nb[5]

    dw_all = np.vstack([st.dw_pp, st.dw_pm, st.dw_mp, st.dw_mm])  # [112, 5]
    dr_mp_all = np.vstack([st.dr_mp_e, st.dr_mp_o])  # [112, 3]
    dr_mm_all = np.vstack([st.dr_mm_e, st.dr_mm_o])  # [112, 3]

    cv = (
        nx * dw_all[:, 0]
        + spp0 * dw_all[:, 1]
        + spp1 * dw_all[:, 2]
        + spp2 * dw_all[:, 3]
        + spp3 * dw_all[:, 4]
    )
    g_mp = dmp0 * dr_mp_all[:, 0] + dmp1 * dr_mp_all[:, 1] + dmp2 * dr_mp_all[:, 2]
    g_mm = dmm0 * dr_mm_all[:, 0] + dmm1 * dr_mm_all[:, 1] + dmm2 * dr_mm_all[:, 2]

    in_pp = np.concatenate([cv[:, 0:40], g_mp[:, 80:96], g_mm[:, 96:112]], axis=1)
    in_pm = np.concatenate([cv[:, 40:80], g_mp[:, 96:112], g_mm[:, 80:96]], axis=1)
    in_mp = np.concatenate([cv[:, 80:96], g_mp[:, 0:40], g_mm[:, 40:80]], axis=1)
    in_mm = np.concatenate([cv[:, 96:112], g_mp[:, 40:80], g_mm[:, 0:40]], axis=1)

    y_loc = np.concatenate(
        [
            in_pp @ st.pw_pp.T,
            in_pm @ st.pw_pm.T,
            in_mp @ st.pw_mp.T,
            in_mm @ st.pw_mm.T,
        ],
        axis=1,
    )
    x1 = x0 + y_loc * st.ls1[None, :]

    # 2. Even-Only Yukawa Attention
    nx_e = _rms_norm(x1, st.cat_g3)  # uses full 112-ch RMS, outputs 80 even ch!
    xp, xm = nx_e[:, :40], nx_e[:, 40:80]
    Wq_p, Wq_m = st.att_Wq[:, :40], st.att_Wq[:, 40:80]
    Wk_p, Wk_m = st.att_Wk[:, :40], st.att_Wk[:, 40:80]
    Wv_p, Wv_m = st.att_Wve[:, :40], st.att_Wve[:, 40:80]

    qp = (xp @ Wq_p.T).reshape(N, m.Hp, m.dh)
    qm = (xm @ Wq_m.T).reshape(N, m.Hp, m.dh)
    kp = (xp @ Wk_p.T).reshape(N, m.Hp, m.dh)
    km = (xm @ Wk_m.T).reshape(N, m.Hp, m.dh)
    vp = (xp @ Wv_p.T).reshape(N, m.Hp, m.dve)
    vm = (xm @ Wv_m.T).reshape(N, m.Hp, m.dve)

    Qa, Qb = qp + qm, qp - qm
    Ka, Kb = kp + km, kp - km
    Va, Vb = vp + vm, vp - vm

    isd = np.float32(1.0 / math.sqrt(m.dh))
    o_sum = np.empty((N, m.Hp * m.dve), dtype=np.float32)
    o_dif = np.empty((N, m.Hp * m.dve), dtype=np.float32)
    for h in range(m.Hp):
        sa = (Qa[:, h, :] * isd) @ Ka[:, h, :].T + geo["yk_bias"][st_idx, 0, h]
        sb = (Qb[:, h, :] * isd) @ Kb[:, h, :].T + geo["yk_bias"][st_idx, 1, h]
        sa -= np.max(sa, axis=-1, keepdims=True)
        sb -= np.max(sb, axis=-1, keepdims=True)
        wa = np.exp(sa)
        wb = np.exp(sb)
        wa /= np.sum(wa, axis=-1, keepdims=True)
        wb /= np.sum(wb, axis=-1, keepdims=True)
        oa = wa @ Va[:, h, :]
        ob = wb @ Vb[:, h, :]
        o_sum[:, h * m.dve : (h + 1) * m.dve] = oa + ob
        o_dif[:, h * m.dve : (h + 1) * m.dve] = oa - ob

    y_att = np.concatenate([o_sum @ st.att_Woe_pp.T, o_dif @ st.att_Woe_pm.T], axis=1)
    x2 = x1.copy()
    x2[:, :De] += y_att * st.ls3[None, :]

    # 3. Linear GlobalPool-SE + Cubic + Pseudo-Huber -grad Phi_4^Huber + Odd*Odd
    nx2 = _rms_norm(x2, st.cat_g2)
    mean_e = np.mean(nx2[:, :De], axis=0)
    rms_all = np.sqrt(np.mean(nx2 * nx2, axis=0) + np.float32(1e-6))
    ctx_pp = np.concatenate([mean_e[:40], rms_all[:40], rms_all[40:80], rms_all[80:96], rms_all[96:112]])
    ctx_pm = mean_e[40:80]
    se_pp = st.se_W2pp @ (st.se_W1pp @ ctx_pp) + st.se_bpp
    se_pm = st.se_W2pm @ (st.se_W1pm @ ctx_pm)

    x_se = np.empty_like(nx2)
    x_se[:, 0:40] = nx2[:, 0:40] * (1.0 + se_pp[0:40]) + se_pp[80:120]
    x_se[:, 40:80] = nx2[:, 40:80] * (1.0 + se_pp[40:80]) + se_pm[0:40]
    x_se[:, 80:112] = nx2[:, 80:112] * (1.0 + se_pp[120:152])

    ep, em, op, om = x_se[:, 0:40], x_se[:, 40:80], x_se[:, 80:96], x_se[:, 96:112]
    gp, gm = ep @ st.cb_Wge[:, :40].T, em @ st.cb_Wge[:, 40:80].T
    up, um = ep @ st.cb_Wue[:, :40].T, em @ st.cb_Wue[:, 40:80].T
    ga, gb = gp + gm, gp - gm
    ua, ub = up + um, up - um
    c1e, c2e = st.cb_ce[:, 0][None, :], st.cb_ce[:, 1][None, :]
    ha = (c1e * ga + c2e * ga * ga) * ua
    hb = (c1e * gb + c2e * gb * gb) * ub
    kap_e = st.cb_kap_e[None, :]
    ake = np.float32(m.phi4_huber_a) * kap_e
    wea = 1.0 / np.sqrt(1.0 + ake * (ga * ga) * (ua * ua))
    web = 1.0 / np.sqrt(1.0 + ake * (gb * gb) * (ub * ub))
    mke4 = np.float32(-0.25) * kap_e
    eua, eub = (wea * ga * ga) * ua, (web * gb * gb) * ub
    ega, egb = (wea * ua * ua) * ga, (web * ub * ub) * gb

    gop, gom = ep @ st.cb_Wgo[:, :40].T, em @ st.cb_Wgo[:, 40:80].T
    uop, uom = op @ st.cb_Wuo[:, :16].T, om @ st.cb_Wuo[:, 16:32].T
    goa, gob = gop + gom, gop - gom
    uoa, uob = uop + uom, uop - uom
    c1o, c2o = st.cb_co[:, 0][None, :], st.cb_co[:, 1][None, :]
    hoa = (c1o * goa + c2o * goa * goa) * uoa
    hob = (c1o * gob + c2o * gob * gob) * uob
    kap_o = st.cb_kap_o[None, :]
    ako = np.float32(m.phi4_huber_a) * kap_o
    woa = 1.0 / np.sqrt(1.0 + ako * (goa * goa) * (uoa * uoa))
    wob = 1.0 / np.sqrt(1.0 + ako * (gob * gob) * (uob * uob))
    mko4 = np.float32(-0.25) * kap_o
    oua, oub = (woa * goa * goa) * uoa, (wob * gob * gob) * uob
    oga, ogb = (woa * uoa * uoa) * goa, (wob * uob * uob) * gob

    p1p, p1m = op @ st.oo_W1[:, :16].T, om @ st.oo_W1[:, 16:32].T
    p2p, p2m = op @ st.oo_W2[:, :16].T, om @ st.oo_W2[:, 16:32].T
    ooa, oob = (p1p + p1m) * (p2p + p2m), (p1p - p1m) * (p2p - p2m)

    y_ep = (
        (ha + hb) @ st.cb_Wde_pp.T
        + (mke4 * (eua + eub)) @ st.cb_Wue[:, :40]
        + (mke4 * (ega + egb)) @ st.cb_Wge[:, :40]
        + (mko4 * (oga + ogb)) @ st.cb_Wgo[:, :40]
        + (ooa + oob) @ st.oo_Wpp.T
    )
    y_em = (
        (ha - hb) @ st.cb_Wde_pm.T
        + (mke4 * (eua - eub)) @ st.cb_Wue[:, 40:80]
        + (mke4 * (ega - egb)) @ st.cb_Wge[:, 40:80]
        + (mko4 * (oga - ogb)) @ st.cb_Wgo[:, 40:80]
        + (ooa - oob) @ st.oo_Wpm.T
    )
    y_op = (hoa + hob) @ st.cb_Wdo_mp.T + (mko4 * (oua + oub)) @ st.cb_Wuo[:, :16]
    y_om = (hoa - hob) @ st.cb_Wdo_mm.T + (mko4 * (oua - oub)) @ st.cb_Wuo[:, 16:32]

    y_mlp = np.concatenate([y_ep, y_em, y_op, y_om], axis=1)
    return (x2 + y_mlp * st.ls2[None, :]).astype(np.float32)


def _readout(m: HexOdeModel, ct: np.ndarray, X: np.ndarray) -> Tuple[np.ndarray, float, float]:
    N = X.shape[0]
    De = m.De
    nx = _rms_norm(X, m.gf)
    ne = nx[:, :De]
    no = nx[:, De:]
    mean_e = np.mean(ne, axis=0)
    rms_e = np.sqrt(np.mean(ne * ne, axis=0) + np.float32(1e-6))
    rms_o = np.sqrt(np.mean(no * no, axis=0) + np.float32(1e-6))
    oh = np.array([np.mean(ct == 0), np.mean(ct == 1), np.mean(ct == 2)], dtype=np.float32)
    z = np.concatenate([mean_e, rms_e, rms_o, oh])

    vz = m.p_V @ z
    une = ne @ m.p_U.T
    logits = (ne @ m.p_w + une @ vz + np.float32(m.p_b)).astype(np.float32)

    emp = ct == 2
    use_emp = bool(np.any(emp))
    mask = emp if use_emp else np.ones(N, dtype=bool)
    mx = float(np.max(logits[mask]))
    w = np.where(mask, np.exp(logits - mx), 0.0).astype(np.float32)
    pp = w / max(float(np.sum(w)), 1e-12)
    pol_e = pp @ ne
    z_val = np.concatenate([mean_e, pol_e])
    val = float(math.tanh(float(np.dot(z_val, m.h_wv)) + m.h_bv))
    mar = float(math.tanh(float(np.dot(z_val, m.h_wm)) + m.h_bm))
    return logits, val, mar


def eval_hexode(
    m: HexOdeModel,
    geo: Dict[str, np.ndarray],
    S: int,
    ct: np.ndarray,
    init_state: Optional[Tuple[np.ndarray, np.ndarray, np.ndarray]] = None,
    k_pde: Optional[int] = None,
    k_cat: Optional[int] = None,
):
    N = S * S
    is_warm = init_state is not None
    if not is_warm:
        kp = m.K_pde if k_pde is None else k_pde
        kc_a, kc_b = m.K_2a, m.K_2b
        if k_cat is not None and k_cat != m.K_2a + m.K_2b:
            kc_a = k_cat >> 1
            kc_b = k_cat - kc_a
        S_arr = np.zeros((N, m.D), dtype=np.float32)
        for a in range(m.hs):
            S_arr[:, 3 * a + 2] = np.where(ct == 0, 1.0, np.where(ct == 1, -1.0, 1.0 if a % 2 == 0 else -1.0))
    else:
        kp = m.Kw_pde if k_pde is None else k_pde
        if k_cat is None or k_cat == m.Kw_2a + m.Kw_2b:
            kc_a, kc_b = m.Kw_2a, m.Kw_2b
        else:
            kc_a = k_cat >> 1
            kc_b = k_cat - kc_a
        S_arr = init_state[0].copy()

    for _ in range(kp):
        Bf = _pde_field(m, geo, ct, S_arr)
        S_arr = _cayley_step(m, S_arr, Bf)
    Bf = _pde_field(m, geo, ct, S_arr)
    u = _compute_stem(m, S, ct, S_arr, Bf)

    if not is_warm:
        XA = u.copy()
        for _ in range(kc_a):
            XA = _catcher_tick(m, geo, 0, XA, u)
        XB = XA.copy()
        for _ in range(kc_b):
            XB = _catcher_tick(m, geo, 1, XB, XA)
    else:
        XA = init_state[1].copy()
        XB = init_state[2].copy()
        for _ in range(kc_a):
            XA = _catcher_tick(m, geo, 0, XA, u)
        for _ in range(kc_b):
            XB = _catcher_tick(m, geo, 1, XB, XA)

    logits, val, mar = _readout(m, ct, XB)
    return logits, val, mar, (S_arr, XA, XB)


def verify_ref_vectors(model_bytes: bytes, ref_bytes: bytes) -> Dict[str, object]:
    m = parse_pdec4(model_bytes)
    geo11 = build_board_geo(m, 11)
    geo9 = build_board_geo(m, 9)

    nb, S11, nb9 = struct.unpack_from("<iii", ref_bytes, 0)
    off = 12 + 24
    N11, N9 = S11 * S11, 81

    def take_u8(n: int) -> np.ndarray:
        nonlocal off
        a = np.frombuffer(ref_bytes, dtype=np.uint8, count=n, offset=off).copy()
        off += n
        return a

    def take_i32(n: int) -> np.ndarray:
        nonlocal off
        a = np.frombuffer(ref_bytes, dtype=np.int32, count=n, offset=off).copy()
        off += 4 * n
        return a

    def take_f32(n: int) -> np.ndarray:
        nonlocal off
        a = np.frombuffer(ref_bytes, dtype=np.float32, count=n, offset=off).copy()
        off += 4 * n
        return a

    ct11 = take_u8(nb * N11).reshape(nb, N11)
    moves = take_i32(nb)
    lgc = take_f32(nb * N11).reshape(nb, N11)
    vc = take_f32(nb)
    mc = take_f32(nb)
    lgw1 = take_f32(nb * N11).reshape(nb, N11)
    vw1 = take_f32(nb)
    mw1 = take_f32(nb)
    lgw2 = take_f32(nb * N11).reshape(nb, N11)
    vw2 = take_f32(nb)
    mw2 = take_f32(nb)
    ct9 = take_u8(nb9 * N9).reshape(nb9, N9)
    lg9 = take_f32(nb9 * N9).reshape(nb9, N9)
    v9 = take_f32(nb9)
    m9 = take_f32(nb9)

    is_xaxb = False
    kc_w3 = 0
    lgw3 = vw3 = mw3 = None
    if off + 8 <= len(ref_bytes):
        magic, kc_w3 = struct.unpack_from("<II", ref_bytes, off)
        if magic == 0x42584158:
            off += 8
            is_xaxb = True
            lgw3 = take_f32(nb * N11).reshape(nb, N11)
            vw3 = take_f32(nb)
            mw3 = take_f32(nb)

    kc_w1 = 2 if is_xaxb else 1
    kc_w2 = 3 if is_xaxb else 2

    errs = {"cold11": 0.0, "w11": 0.0, "w12": 0.0, "w22": 0.0, "cold9": 0.0, "val": 0.0, "mar": 0.0}
    mm = 0
    for b in range(nb):
        bd = ct11[b]
        lg, v, mr, st_p = eval_hexode(m, geo11, S11, bd, None, m.K_pde, m.K_cat)
        errs["cold11"] = max(errs["cold11"], float(np.max(np.abs(lg - lgc[b]))))
        errs["val"] = max(errs["val"], abs(v - float(vc[b])))
        errs["mar"] = max(errs["mar"], abs(mr - float(mc[b])))
        mm += int(np.argmax(lg) != np.argmax(lgc[b]))

        ch = bd.copy()
        ch[int(moves[b])] = 0
        ch = ch.reshape(S11, S11).T.reshape(N11)
        ch = np.where(ch == 2, 2, 1 - ch).astype(np.uint8)
        st_m = map_state_to_opp(m, S11, st_p)

        for key, kc, rl, rv, rm in [
            ("w11", kc_w1, lgw1[b], vw1[b], mw1[b]),
            ("w12", kc_w2, lgw2[b], vw2[b], mw2[b]),
        ] + ([("w22", int(kc_w3), lgw3[b], vw3[b], mw3[b])] if is_xaxb else []):
            lgw, vw, mrw, _ = eval_hexode(m, geo11, S11, ch, st_m, m.Kw_pde, kc)
            errs[key] = max(errs[key], float(np.max(np.abs(lgw - rl))))
            errs["val"] = max(errs["val"], abs(vw - float(rv)))
            errs["mar"] = max(errs["mar"], abs(mrw - float(rm)))
            mm += int(np.argmax(lgw) != np.argmax(rl))

    for b in range(nb9):
        lg, v, mr, _ = eval_hexode(m, geo9, 9, ct9[b], None, m.K_pde, m.K_cat)
        errs["cold9"] = max(errs["cold9"], float(np.max(np.abs(lg - lg9[b]))))
        errs["val"] = max(errs["val"], abs(v - float(v9[b])))
        errs["mar"] = max(errs["mar"], abs(mr - float(m9[b])))
        mm += int(np.argmax(lg) != np.argmax(lg9[b]))

    n_vec = (4 if is_xaxb else 3) * nb + nb9
    ok = mm == 0 and max(errs["cold11"], errs["w11"], errs["w12"], errs["w22"], errs["cold9"]) < 1e-3 and errs["val"] < 2e-4
    return {"ok": ok, "n_vec": n_vec, "argmax_mm": mm, "errs": errs}


if __name__ == "__main__":
    import sys
    import zipfile

    if len(sys.argv) < 2:
        raise SystemExit("Usage: python hexode_spec.py <path-to-hex-archive.zip>")
    with zipfile.ZipFile(sys.argv[1]) as zf:
        for name, wpath, rpath in [
            ("champion", "HexODE/weights/hexode_champion_128k.bin", "HexODE/data/ref_vectors_champion.bin"),
            ("s7_28ep", "HexODE/weights/hexode_s7_28ep_128k.bin", "HexODE/data/ref_vectors_s7.bin"),
        ]:
            res = verify_ref_vectors(zf.read(wpath), zf.read(rpath))
            print(name, res)
