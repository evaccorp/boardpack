"""Bzlmod repository extension auto-discovering Python (with NumPy) and Zig C compiler.

Cross-platform (Windows / Linux / macOS), zero hardcoded usernames or machine paths.
Override via environment variables BOARDPACK_PYTHON and BOARDPACK_ZIG if desired.
"""

def _is_windows(rctx):
    return "windows" in rctx.os.name.lower()

def _probe_existing(rctx, candidates):
    for c in candidates:
        if not c:
            continue
        p = rctx.path(c)
        if p.exists:
            return str(p)
    return None

def _boardpack_tools_impl(rctx):
    win = _is_windows(rctx)
    ws_root = str(rctx.workspace_root)
    env = rctx.os.environ

    # 1. Locate Python interpreter (prefer workspace .venv which has numpy installed)
    py_candidates = [
        env.get("BOARDPACK_PYTHON", ""),
        ws_root + "/.venv/Scripts/python.exe" if win else ws_root + "/.venv/bin/python",
        ws_root + "/.venv/Scripts/python3.exe" if win else ws_root + "/.venv/bin/python3",
    ]
    py = _probe_existing(rctx, py_candidates)
    if not py:
        for name in (["python3", "python"] if not win else ["python.exe", "python3.exe"]):
            w = rctx.which(name)
            if w:
                py = str(w)
                break
    if not py and win:
        home = env.get("USERPROFILE", "")
        py = _probe_existing(rctx, [home + "/.local/bin/python3.12.exe", home + "/.local/bin/python.exe"])
    if not py:
        fail("BoardPack toolchain: Python interpreter not found. Set BOARDPACK_PYTHON or create .venv.")

    # 2. Locate Zig C compiler (native `zig` or `uvx --from ziglang python -m ziglang`)
    zig_env = env.get("BOARDPACK_ZIG", "")
    zig_bin = _probe_existing(rctx, [zig_env]) if zig_env else None
    zig_is_uvx = False
    if not zig_bin:
        w = rctx.which("zig")
        if w:
            zig_bin = str(w)
    if not zig_bin:
        w = rctx.which("uvx")
        if w:
            zig_bin = str(w)
            zig_is_uvx = True
        else:
            home = env.get("USERPROFILE", "") if win else env.get("HOME", "")
            uvx_cands = [home + "/.local/bin/uvx.exe"] if win else [home + "/.local/bin/uvx", "/usr/local/bin/uvx"]
            u = _probe_existing(rctx, uvx_cands)
            if u:
                zig_bin = u
                zig_is_uvx = True
    if not zig_bin:
        fail("BoardPack toolchain: neither `zig` nor `uvx` found. Install Zig or uvx, or set BOARDPACK_ZIG.")

    if win:
        py_win = py.replace("/", "\\")
        zig_win = zig_bin.replace("/", "\\")
        rctx.file(
            "python_exec.bat",
            '@echo off\r\n"%s" %%*\r\nexit /b %%ERRORLEVEL%%\r\n' % py_win,
            executable = True,
        )
        if zig_is_uvx:
            zig_bat = '@echo off\r\n"%s" --from ziglang python -m ziglang cc %%*\r\nexit /b %%ERRORLEVEL%%\r\n' % zig_win
        else:
            zig_bat = '@echo off\r\n"%s" cc %%*\r\nexit /b %%ERRORLEVEL%%\r\n' % zig_win
        rctx.file("zig_cc.bat", zig_bat, executable = True)
        rctx.file(
            "defs.bzl",
            'IS_WINDOWS = True\nPYTHON_TARGET = "@boardpack_tools//:python_exec.bat"\nZIG_CC_TARGET = "@boardpack_tools//:zig_cc.bat"\nPYTHON_BIN = %r\n' % py_win,
        )
        rctx.file(
            "BUILD.bazel",
            """exports_files([
    "python_exec.bat",
    "zig_cc.bat",
    "defs.bzl",
], visibility = ["//visibility:public"])
""",
        )
    else:
        rctx.file(
            "python_exec.sh",
            '#!/usr/bin/env bash\nexec "%s" "$@"\n' % py,
            executable = True,
        )
        if zig_is_uvx:
            zig_sh = '#!/usr/bin/env bash\nexec "%s" --from ziglang python -m ziglang cc "$@"\n' % zig_bin
        else:
            zig_sh = '#!/usr/bin/env bash\nexec "%s" cc "$@"\n' % zig_bin
        rctx.file("zig_cc.sh", zig_sh, executable = True)
        rctx.file(
            "defs.bzl",
            'IS_WINDOWS = False\nPYTHON_TARGET = "@boardpack_tools//:python_exec.sh"\nZIG_CC_TARGET = "@boardpack_tools//:zig_cc.sh"\nPYTHON_BIN = %r\n' % py,
        )
        rctx.file(
            "BUILD.bazel",
            """exports_files([
    "python_exec.sh",
    "zig_cc.sh",
    "defs.bzl",
], visibility = ["//visibility:public"])
""",
        )

_boardpack_tools_repo = repository_rule(
    implementation = _boardpack_tools_impl,
    environ = ["BOARDPACK_PYTHON", "BOARDPACK_ZIG", "PATH", "USERPROFILE", "HOME"],
)

def _boardpack_toolchain_impl(_module_ctx):
    _boardpack_tools_repo(name = "boardpack_tools")

boardpack_toolchain = module_extension(
    implementation = _boardpack_toolchain_impl,
)
