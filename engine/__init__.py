"""BoardPack Engine & WebGL2+WASM Kernel Fusion Compiler."""
from .compiler import (
    COMPILER_VERSION,
    FusionArtifacts,
    FusionGraph,
    FusionPassRecord,
    FusionReport,
    compile_ctrl1_fused,
    compile_marsv4_fused,
    compile_wasm_aot,
)

__all__ = [
    "COMPILER_VERSION",
    "FusionArtifacts",
    "FusionGraph",
    "FusionPassRecord",
    "FusionReport",
    "compile_ctrl1_fused",
    "compile_marsv4_fused",
    "compile_wasm_aot",
]
