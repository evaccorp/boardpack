"""BoardPack Fusion Compiler :: Intermediate Representation (IR) & Pass Framework.

Models neural forward graphs as explicit typed tensor-operator DAGs and records
every algebraic, vertical, MRT, spatial-tiling, constant-folding, dead-op, and
texture-register-allocation pass for reproducible Bazel build telemetry.
"""
from __future__ import annotations

import dataclasses
from typing import Any, Dict, List, Optional, Tuple


@dataclasses.dataclass
class TensorDesc:
    """Symbolic WebGL2 RGBA32F/RGBA32UI tensor buffer descriptor."""
    name: str
    width: int
    height_per_batch: int
    mrt_planes: int = 1
    dtype: str = "RGBA32F"
    static: bool = False
    pinned_unit: Optional[int] = None

    @property
    def bytes_per_batch(self) -> int:
        return self.width * self.height_per_batch * self.mrt_planes * 16


@dataclasses.dataclass
class KernelOp:
    """Single WebGL2 fragment dispatch node in the compiled schedule."""
    op_id: str
    kind: str
    inputs: List[str]
    outputs: List[str]
    width: int
    height_per_batch: int
    mrt_count: int = 1
    repeat: int = 1
    fused_from: List[str] = dataclasses.field(default_factory=list)
    notes: str = ""

    @property
    def draw_calls(self) -> int:
        return self.repeat

    @property
    def fragments_per_batch(self) -> int:
        return self.width * self.height_per_batch * self.repeat


@dataclasses.dataclass
class FusionPassRecord:
    """Audit record of a single compiler optimization pass."""
    pass_name: str
    description: str
    draws_before: int
    draws_after: int
    frags_before: int
    frags_after: int
    textures_eliminated: int = 0
    uniforms_eliminated: int = 0
    applied: bool = True

    def to_dict(self) -> Dict[str, Any]:
        return dataclasses.asdict(self)


@dataclasses.dataclass
class FusionReport:
    """Structured compiler diagnostics emitted into Bazel JSON & standalone HTML CFG."""
    compiler_version: str
    format: str
    arch: str
    game: str
    max_batch: int
    unfused_draw_calls: int
    baseline_draw_calls: int
    fused_draw_calls: int
    unfused_frags_per_batch: int
    fused_frags_per_batch: int
    gl_binds_before: int
    gl_binds_after: int
    pinned_static_units: int
    shader_count: int
    dual_spinor: bool
    dual_query_attn: bool
    zero_bilinear_dce: bool
    fused_val_into_out: bool
    wasm_specialized: bool
    passes: List[FusionPassRecord] = dataclasses.field(default_factory=list)
    wasm_defines: Dict[str, int] = dataclasses.field(default_factory=dict)

    @property
    def draw_reduction_vs_unfused_pct(self) -> float:
        if self.unfused_draw_calls <= 0:
            return 0.0
        return 100.0 * (1.0 - self.fused_draw_calls / self.unfused_draw_calls)

    @property
    def draw_reduction_vs_baseline_pct(self) -> float:
        if self.baseline_draw_calls <= 0:
            return 0.0
        return 100.0 * (1.0 - self.fused_draw_calls / self.baseline_draw_calls)

    @property
    def frag_reduction_pct(self) -> float:
        if self.unfused_frags_per_batch <= 0:
            return 0.0
        return 100.0 * (1.0 - self.fused_frags_per_batch / self.unfused_frags_per_batch)

    def to_dict(self) -> Dict[str, Any]:
        return {
            "compilerVersion": self.compiler_version,
            "format": self.format,
            "arch": self.arch,
            "game": self.game,
            "maxBatch": self.max_batch,
            "unfusedDrawCalls": self.unfused_draw_calls,
            "baselineDrawCalls": self.baseline_draw_calls,
            "fusedDrawCalls": self.fused_draw_calls,
            "drawReductionVsUnfusedPct": round(self.draw_reduction_vs_unfused_pct, 1),
            "drawReductionVsBaselinePct": round(self.draw_reduction_vs_baseline_pct, 1),
            "unfusedFragsPerBatch": self.unfused_frags_per_batch,
            "fusedFragsPerBatch": self.fused_frags_per_batch,
            "fragReductionPct": round(self.frag_reduction_pct, 1),
            "glBindsBefore": self.gl_binds_before,
            "glBindsAfter": self.gl_binds_after,
            "pinnedStaticUnits": self.pinned_static_units,
            "shaderCount": self.shader_count,
            "dualSpinor": self.dual_spinor,
            "dualQueryAttn": self.dual_query_attn,
            "zeroBilinearDce": self.zero_bilinear_dce,
            "fusedValIntoOut": self.fused_val_into_out,
            "wasmSpecialized": self.wasm_specialized,
            "passes": [p.to_dict() for p in self.passes],
            "wasmDefines": dict(self.wasm_defines),
            "summaryBadge": (
                f"AOT Fused · {self.unfused_draw_calls}→{self.fused_draw_calls} draws "
                f"(-{self.draw_reduction_vs_unfused_pct:.0f}%) · B={self.max_batch}"
            ),
        }


@dataclasses.dataclass
class FusionArtifacts:
    """Outputs emitted by the WebGL2 + WASM Kernel Fusion Compiler."""
    webgl_js: str
    wasm_header: str
    report: FusionReport


class FusionGraph:
    """Mutable operator DAG transformed sequentially by compiler fusion passes."""

    def __init__(self, name: str) -> None:
        self.name = name
        self.tensors: Dict[str, TensorDesc] = {}
        self.ops: List[KernelOp] = []

    def add_tensor(self, desc: TensorDesc) -> None:
        self.tensors[desc.name] = desc

    def add_op(self, op: KernelOp) -> None:
        self.ops.append(op)

    def total_draws(self) -> int:
        return sum(op.draw_calls for op in self.ops)

    def total_frags_per_batch(self) -> int:
        return sum(op.fragments_per_batch for op in self.ops)

    def replace_ops(self, target_ids: Tuple[str, ...], replacement: Optional[KernelOp]) -> bool:
        idxs = [i for i, op in enumerate(self.ops) if op.op_id in target_ids]
        if len(idxs) != len(target_ids):
            return False
        first = idxs[0]
        new_ops: List[KernelOp] = []
        for i, op in enumerate(self.ops):
            if i == first and replacement is not None:
                new_ops.append(replacement)
            if op.op_id not in target_ids:
                new_ops.append(op)
        self.ops = new_ops
        return True
