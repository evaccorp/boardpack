"""BoardPack SDK helpers (formats, bundler, calibration, plugin descriptors, tutorials)."""
from .bundler import audit_pii, audit_wasm_sections, build_standalone_html
from .calibration import get_game_calibration
from .formats import (
    ARCH_NAMES,
    CTRL1_MAGIC,
    MARS_MAGIC,
    SUPPORTED_CTRL_ARCHS,
    load_bytes,
    pack_ctrl1_native_int8,
    pack_fp32_rotl1,
    parse_ctrl1,
    parse_mars,
)
from .plugin import GamePlugin, ModelBackend, default_calibration
from .tutorials import get_game_tutorial

__all__ = [
    "ARCH_NAMES",
    "CTRL1_MAGIC",
    "MARS_MAGIC",
    "SUPPORTED_CTRL_ARCHS",
    "GamePlugin",
    "ModelBackend",
    "audit_pii",
    "audit_wasm_sections",
    "build_standalone_html",
    "default_calibration",
    "get_game_calibration",
    "get_game_tutorial",
    "load_bytes",
    "pack_ctrl1_native_int8",
    "pack_fp32_rotl1",
    "parse_ctrl1",
    "parse_mars",
]
