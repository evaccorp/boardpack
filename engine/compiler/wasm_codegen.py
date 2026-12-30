"""BoardPack Fusion Compiler :: Zero-Import WASM SIMD128 & Native Rules Test Compiler Driver."""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Union


def _zig_env() -> Dict[str, str]:
    """Ensure Zig always has writable cache directories even in scrubbed Bazel sandboxes."""
    env = dict(os.environ)
    cache_root = Path(tempfile.gettempdir()) / "boardpack_zig_cache"
    env.setdefault("ZIG_GLOBAL_CACHE_DIR", str(cache_root / "global"))
    env.setdefault("ZIG_LOCAL_CACHE_DIR", str(cache_root / "local"))
    return env


def find_zig_cc(explicit_zig: Optional[str] = None) -> List[str]:
    """Locate a portable Zig C compiler (`zig cc` or `uvx --from ziglang python -m ziglang cc`)."""
    cand = explicit_zig or os.environ.get("BOARDPACK_ZIG_CC") or os.environ.get("BOARDPACK_ZIG")
    if cand:
        p = Path(cand)
        if p.exists():
            if p.name.lower().startswith("zig_cc"):
                return [str(p)]
            if "uvx" in p.name.lower():
                return [str(p), "--from", "ziglang", "python", "-m", "ziglang", "cc"]
            return [str(p), "cc"]
    zig = shutil.which("zig")
    if zig:
        return [zig, "cc"]
    uvx = shutil.which("uvx")
    if not uvx:
        home = Path.home()
        for rel in (".local/bin/uvx.exe", ".local/bin/uvx"):
            probe = home / rel
            if probe.exists():
                uvx = str(probe)
                break
    if uvx:
        return [uvx, "--from", "ziglang", "python", "-m", "ziglang", "cc"]
    raise RuntimeError(
        "Zig C compiler not found. Install `zig` on PATH, install `uvx`, or set BOARDPACK_ZIG."
    )


def audit_wasm_sections(wasm_bytes: bytes) -> List[str]:
    """Verify zero custom sections (id=0) and zero external imports (id=2) in compiled WASM."""
    issues: List[str] = []
    if len(wasm_bytes) < 8 or wasm_bytes[:4] != b"\x00asm":
        return ["Invalid WASM magic"]

    def read_uleb(p: int):
        v, sh = 0, 0
        while True:
            b = wasm_bytes[p]
            p += 1
            v |= (b & 0x7F) << sh
            if not (b & 0x80):
                return v, p
            sh += 7

    pos = 8
    while pos < len(wasm_bytes):
        sid = wasm_bytes[pos]
        pos += 1
        slen, pos = read_uleb(pos)
        if sid == 0:
            issues.append(f"WASM contains custom section (len={slen})")
        elif sid == 2:
            issues.append(f"WASM contains external import section (len={slen})")
        pos += slen
    return issues


def compile_wasm_aot(
    src_path: Union[str, Path],
    output_wasm: Union[str, Path],
    *,
    include_dirs: Sequence[Union[str, Path]],
    fused_header: Optional[Union[str, Path]] = None,
    defines: Sequence[str] = (),
    initial_memory_mb: int = 64,
    max_memory_mb: int = 128,
    zig_cc_cmd: Optional[Sequence[str]] = None,
) -> bytes:
    """Compile a game `.c` file with engine runtime headers and AOT `bp_fused_config.h` into WASM SIMD128."""
    src = Path(src_path).resolve()
    out = Path(output_wasm).resolve()
    out.parent.mkdir(parents=True, exist_ok=True)

    cmd = list(zig_cc_cmd) if zig_cc_cmd else find_zig_cc()
    is_cpp = src.suffix.lower() in (".cpp", ".cc", ".cxx")
    if is_cpp:
        # Switch `zig cc` -> `zig c++` (or `python -m ziglang cc` -> `c++`)
        if cmd and cmd[-1] == "cc":
            cmd[-1] = "c++"
        cmd.extend([
            "-target", "wasm32-freestanding",
            "-std=c++17", "-O3", "-msimd128",
            "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics", "-fno-builtin",
        ])
    else:
        cmd.extend([
            "-target", "wasm32-freestanding",
            "-O3", "-msimd128",
            "-fno-exceptions", "-fno-builtin",
        ])
    for inc in include_dirs:
        cmd.append(f"-I{Path(inc).resolve()}")
    if fused_header is not None:
        cmd.extend(["-include", str(Path(fused_header).resolve())])
    for d in defines:
        cmd.append(f"-D{d}")
    cmd.extend([
        "-Wl,--no-entry",
        "-Wl,--export-dynamic",
        "-Wl,--strip-all",
        f"-Wl,--initial-memory={initial_memory_mb * 1024 * 1024}",
        f"-Wl,--max-memory={max_memory_mb * 1024 * 1024}",
        str(src),
        "-o", str(out),
    ])

    res = subprocess.run(cmd, capture_output=True, text=True, env=_zig_env())
    if res.returncode != 0:
        raise RuntimeError(f"WASM compilation failed for {src.name}:\n{res.stderr}\n{res.stdout}")

    wasm_bytes = out.read_bytes()
    issues = audit_wasm_sections(wasm_bytes)
    if issues:
        raise RuntimeError(f"WASM section audit failed for {out.name}: {issues}")
    return wasm_bytes


def compile_native_test_exe(
    src_path: Union[str, Path],
    output_exe: Union[str, Path],
    *,
    include_dirs: Sequence[Union[str, Path]],
    fused_header: Optional[Union[str, Path]] = None,
    defines: Sequence[str] = (),
    zig_cc_cmd: Optional[Sequence[str]] = None,
) -> Path:
    """Compile a standalone native C rules test executable via Zig."""
    src = Path(src_path).resolve()
    out = Path(output_exe).resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = list(zig_cc_cmd) if zig_cc_cmd else find_zig_cc()
    if src.suffix.lower() in (".cpp", ".cc", ".cxx"):
        if cmd and cmd[-1] == "cc":
            cmd[-1] = "c++"
        cmd.extend(["-std=c++17", "-O2", "-fno-exceptions", "-fno-rtti", "-fno-threadsafe-statics"])
    else:
        cmd.extend(["-O2"])
    for inc in include_dirs:
        cmd.append(f"-I{Path(inc).resolve()}")
    if fused_header is not None:
        cmd.extend(["-include", str(Path(fused_header).resolve())])
    for d in defines:
        cmd.append(f"-D{d}")
    cmd.extend([str(src), "-o", str(out)])
    res = subprocess.run(cmd, capture_output=True, text=True, env=_zig_env())
    if res.returncode != 0:
        raise RuntimeError(f"Native rules test build failed for {src.name}:\n{res.stderr}\n{res.stdout}")
    return out
