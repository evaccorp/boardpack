"""BoardPack AOT WebGL2 + WASM Kernel Fusion Compiler."""
from .ctrl1_fusion import COMPILER_VERSION, compile_ctrl1_fused
from .ir import FusionArtifacts, FusionGraph, FusionPassRecord, FusionReport, KernelOp, TensorDesc
from .marsv4_fusion import compile_marsv4_fused
from .wasm_codegen import audit_wasm_sections, compile_native_test_exe, compile_wasm_aot, find_zig_cc

__all__ = [
    "COMPILER_VERSION",
    "FusionArtifacts",
    "FusionGraph",
    "FusionPassRecord",
    "FusionReport",
    "KernelOp",
    "TensorDesc",
    "audit_wasm_sections",
    "compile_ctrl1_fused",
    "compile_marsv4_fused",
    "compile_native_test_exe",
    "compile_wasm_aot",
    "find_zig_cc",
]
