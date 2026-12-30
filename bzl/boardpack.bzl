"""First-class Bazel Starlark rules for the BoardPack Engine & WebGL2+WASM Kernel Fusion Compiler.

Pipeline per game instance (`boardpack_game` macro):
  1. [optional] `boardpack_extract_checkpoint` -> extracts archived `.mars`/`.ctrl1`
  2. `boardpack_fuse`       -> AOT compiles checkpoint into specialized GLSL/JS + `bp_fused_config.h` + fusion report JSON
  3. `boardpack_wasm`       -> compiles `game.c` + `//engine/runtime:headers` + `bp_fused_config.h` -> zero-import WASM SIMD128
  4. `boardpack_pack`       -> bundles standalone zero-PII deflate-raw HTML + metadata JSON
  5. `boardpack_audit_test` -> Bazel test auditing standalone HTML for zero PII, zero external URLs, zero WASM imports/custom sections
  6. `boardpack_rules_test` -> Bazel test compiling & executing `rules_test.c` natively via Zig
"""

load("@boardpack_tools//:defs.bzl", "IS_WINDOWS", "PYTHON_BIN", "PYTHON_TARGET", "ZIG_CC_TARGET")

def _cli_env(ctx):
    return {"PYTHONDONTWRITEBYTECODE": "1"}

# ---------------------------------------------------------------------------
# 1. Extract checkpoint from archive
# ---------------------------------------------------------------------------
def _extract_checkpoint_impl(ctx):
    out = ctx.outputs.out
    args = ctx.actions.args()
    args.add(ctx.file._cli)
    args.add("extract")
    args.add("--archive", ctx.file.archive)
    args.add("--inner", ctx.attr.inner)
    args.add("--output", out)
    ctx.actions.run(
        executable = ctx.executable._python,
        arguments = [args],
        inputs = depset([ctx.file.archive, ctx.file._cli], transitive = [ctx.attr._engine_py.files]),
        outputs = [out],
        mnemonic = "BoardPackExtractCkpt",
        progress_message = "Extracting checkpoint %s" % out.basename,
        env = _cli_env(ctx),
        use_default_shell_env = True,
    )
    return [DefaultInfo(files = depset([out]))]

boardpack_extract_checkpoint = rule(
    implementation = _extract_checkpoint_impl,
    attrs = {
        "archive": attr.label(allow_single_file = True, mandatory = True),
        "inner": attr.string(mandatory = True),
        "out": attr.output(mandatory = True),
        "_cli": attr.label(default = "//engine/compiler:cli.py", allow_single_file = True),
        "_engine_py": attr.label(default = "//engine:py_sources"),
        "_logo_badge": attr.label(default = "//engine/web:logo_badge.jpg", allow_single_file = True),
        "_logo_svg": attr.label(default = "//engine/web:logo.svg", allow_single_file = True),
        "_python": attr.label(default = PYTHON_TARGET, allow_single_file = True, executable = True, cfg = "exec"),
    },
)

# ---------------------------------------------------------------------------
# 2. AOT WebGL2 + WASM Kernel Fusion Compiler Action
# ---------------------------------------------------------------------------
def _boardpack_fuse_impl(ctx):
    out_js = ctx.outputs.out_js
    out_header = ctx.outputs.out_header
    out_report = ctx.outputs.out_report

    args = ctx.actions.args()
    args.add(ctx.file._cli)
    args.add("fuse")
    args.add("--checkpoint", ctx.file.checkpoint)
    args.add("--game", ctx.attr.game)
    args.add("--max-batch", str(ctx.attr.max_batch))
    args.add("--out-js", out_js)
    args.add("--out-header", out_header)
    args.add("--out-report", out_report)

    ctx.actions.run(
        executable = ctx.executable._python,
        arguments = [args],
        inputs = depset(
            [ctx.file.checkpoint, ctx.file._cli],
            transitive = [ctx.attr._engine_py.files, ctx.attr._fallback_web.files],
        ),
        outputs = [out_js, out_header, out_report],
        mnemonic = "BoardPackFuse",
        progress_message = "Fusing WebGL2 + WASM kernels for %s (B=%d)" % (ctx.attr.game, ctx.attr.max_batch),
        env = _cli_env(ctx),
        use_default_shell_env = True,
    )
    return [DefaultInfo(files = depset([out_js, out_header, out_report]))]

boardpack_fuse = rule(
    implementation = _boardpack_fuse_impl,
    attrs = {
        "checkpoint": attr.label(allow_single_file = True, mandatory = True),
        "game": attr.string(mandatory = True),
        "max_batch": attr.int(default = 256),
        "out_js": attr.output(mandatory = True),
        "out_header": attr.output(mandatory = True),
        "out_report": attr.output(mandatory = True),
        "_cli": attr.label(default = "//engine/compiler:cli.py", allow_single_file = True),
        "_engine_py": attr.label(default = "//engine:py_sources"),
        "_fallback_web": attr.label(default = "//engine/web:shell_files"),
        "_python": attr.label(default = PYTHON_TARGET, allow_single_file = True, executable = True, cfg = "exec"),
    },
)

# ---------------------------------------------------------------------------
# 3. Freestanding Zero-Import WASM SIMD128 Compiler Action
# ---------------------------------------------------------------------------
def _boardpack_wasm_impl(ctx):
    out = ctx.outputs.out
    runtime_hdrs = ctx.files._runtime_headers
    inc_dirs = {h.dirname: True for h in runtime_hdrs}
    for h in ctx.files.hdrs:
        inc_dirs[h.dirname] = True
    inc_dirs[ctx.file.src.dirname] = True

    args = ctx.actions.args()
    args.add(ctx.file._cli)
    args.add("compile-wasm")
    args.add("--source", ctx.file.src)
    args.add("--output", out)
    args.add("--zig-cc", ctx.executable._zig_cc)
    args.add("--initial-memory-mb", str(ctx.attr.initial_memory_mb))
    args.add("--max-memory-mb", str(ctx.attr.max_memory_mb))
    for d in sorted(inc_dirs.keys()):
        args.add("--include-dir", d)
    if ctx.file.fused_header:
        args.add("--fused-header", ctx.file.fused_header)
    for df in ctx.attr.defines:
        args.add("--define", df)

    inputs = [ctx.file.src, ctx.file._cli] + runtime_hdrs + ctx.files.hdrs
    if ctx.file.fused_header:
        inputs.append(ctx.file.fused_header)

    ctx.actions.run(
        executable = ctx.executable._python,
        tools = [ctx.executable._zig_cc],
        arguments = [args],
        inputs = depset(inputs, transitive = [ctx.attr._engine_py.files]),
        outputs = [out],
        mnemonic = "BoardPackWasm",
        progress_message = "Compiling zero-import WASM SIMD128 %s" % out.basename,
        env = _cli_env(ctx),
        use_default_shell_env = True,
    )
    return [DefaultInfo(files = depset([out]))]

boardpack_wasm = rule(
    implementation = _boardpack_wasm_impl,
    attrs = {
        "src": attr.label(allow_single_file = [".c", ".cpp"], mandatory = True),
        "hdrs": attr.label_list(allow_files = True),
        "fused_header": attr.label(allow_single_file = [".h"]),
        "defines": attr.string_list(),
        "initial_memory_mb": attr.int(default = 64),
        "max_memory_mb": attr.int(default = 128),
        "out": attr.output(mandatory = True),
        "_cli": attr.label(default = "//engine/compiler:cli.py", allow_single_file = True),
        "_engine_py": attr.label(default = "//engine:py_sources"),
        "_runtime_headers": attr.label(default = "//engine/runtime:headers"),
        "_python": attr.label(default = PYTHON_TARGET, allow_single_file = True, executable = True, cfg = "exec"),
        "_zig_cc": attr.label(default = ZIG_CC_TARGET, allow_single_file = True, executable = True, cfg = "exec"),
    },
)

# ---------------------------------------------------------------------------
# 4. Standalone Zero-PII HTML Bundler Action
# ---------------------------------------------------------------------------
def _boardpack_pack_impl(ctx):
    out_html = ctx.outputs.out_html
    out_meta = ctx.outputs.out_meta

    args = ctx.actions.args()
    args.add(ctx.file._cli)
    args.add("pack")
    args.add("--checkpoint", ctx.file.checkpoint)
    args.add("--wasm", ctx.file.wasm)
    args.add("--fused-js", ctx.file.fused_js)
    args.add("--fusion-report", ctx.file.fusion_report)
    args.add("--manifest", ctx.file.manifest)
    args.add("--tutorial", ctx.file.tutorial)
    args.add("--board-js", ctx.file.board_js)
    args.add("--shell-html", ctx.file._shell_html)
    args.add("--shell-css", ctx.file._shell_css)
    args.add("--shell-js", ctx.file._shell_js)
    args.add("--favicon", ctx.file._logo_svg)
    if ctx.file.extra_css:
        args.add("--extra-css", ctx.file.extra_css)
    if ctx.attr.model_name:
        args.add("--model-name", ctx.attr.model_name)
    for eid in ctx.attr.extra_ids:
        args.add("--extra-id", eid)
    for ename in ctx.attr.extra_names:
        args.add("--extra-name", ename)
    for f in ctx.files.extra_checkpoints:
        args.add("--extra-checkpoint", f)
    for f in ctx.files.extra_wasms:
        args.add("--extra-wasm", f)
    for f in ctx.files.extra_fused_jss:
        args.add("--extra-fused-js", f)
    for f in ctx.files.extra_fusion_reports:
        args.add("--extra-fusion-report", f)
    for f in ctx.files.extra_manifests:
        args.add("--extra-manifest", f)
    args.add("--output", out_html)
    args.add("--out-meta", out_meta)

    inputs = [
        ctx.file._cli,
        ctx.file.checkpoint,
        ctx.file.wasm,
        ctx.file.fused_js,
        ctx.file.fusion_report,
        ctx.file.manifest,
        ctx.file.tutorial,
        ctx.file.board_js,
        ctx.file._shell_html,
        ctx.file._shell_css,
        ctx.file._shell_js,
        ctx.file._logo_svg,
    ] + ctx.files.extra_checkpoints + ctx.files.extra_wasms + ctx.files.extra_fused_jss + ctx.files.extra_fusion_reports + ctx.files.extra_manifests
    if ctx.file.extra_css:
        inputs.append(ctx.file.extra_css)

    ctx.actions.run(
        executable = ctx.executable._python,
        arguments = [args],
        inputs = depset(inputs, transitive = [ctx.attr._engine_py.files]),
        outputs = [out_html, out_meta],
        mnemonic = "BoardPackBundle",
        progress_message = "Packing standalone zero-PII %s" % out_html.basename,
        env = _cli_env(ctx),
        use_default_shell_env = True,
    )
    return [DefaultInfo(files = depset([out_html, out_meta]))]

boardpack_pack = rule(
    implementation = _boardpack_pack_impl,
    attrs = {
        "checkpoint": attr.label(allow_single_file = True, mandatory = True),
        "wasm": attr.label(allow_single_file = [".wasm"], mandatory = True),
        "fused_js": attr.label(allow_single_file = [".js"], mandatory = True),
        "fusion_report": attr.label(allow_single_file = [".json"], mandatory = True),
        "manifest": attr.label(allow_single_file = [".json"], mandatory = True),
        "tutorial": attr.label(allow_single_file = [".json"], mandatory = True),
        "board_js": attr.label(allow_single_file = [".js"], mandatory = True),
        "extra_css": attr.label(allow_single_file = [".css"]),
        "model_name": attr.string(default = ""),
        "extra_ids": attr.string_list(),
        "extra_names": attr.string_list(),
        "extra_checkpoints": attr.label_list(allow_files = True),
        "extra_wasms": attr.label_list(allow_files = [".wasm"]),
        "extra_fused_jss": attr.label_list(allow_files = [".js"]),
        "extra_fusion_reports": attr.label_list(allow_files = [".json"]),
        "extra_manifests": attr.label_list(allow_files = [".json"]),
        "out_html": attr.output(mandatory = True),
        "out_meta": attr.output(mandatory = True),
        "_cli": attr.label(default = "//engine/compiler:cli.py", allow_single_file = True),
        "_engine_py": attr.label(default = "//engine:py_sources"),
        "_shell_html": attr.label(default = "//engine/web:shell.html", allow_single_file = True),
        "_shell_css": attr.label(default = "//engine/web:shell.css", allow_single_file = True),
        "_shell_js": attr.label(default = "//engine/web:shell_app.js", allow_single_file = True),
        "_logo_svg": attr.label(default = "//engine/web:logo.svg", allow_single_file = True),
        "_python": attr.label(default = PYTHON_TARGET, allow_single_file = True, executable = True, cfg = "exec"),
    },
)

# ---------------------------------------------------------------------------
# 5. Test Rules: Zero-PII / WASM Audit Test, Native Rules Test, Python Unit Test
# ---------------------------------------------------------------------------
def _make_runfiles_launcher(ctx, mode, args_list, runfiles_list):
    ext = ".bat" if IS_WINDOWS else ".sh"
    exe = ctx.actions.declare_file(ctx.label.name + ext)
    runner_key = "_main/" + ctx.file._runner.short_path
    if IS_WINDOWS:
        # Resolve runfiles_exec.py from RUNFILES_MANIFEST_FILE inside a tiny inline Python bootstrap!
        arg_str = " ".join(['"%s"' % a for a in args_list])
        body = (
            "@echo off\r\n" +
            "setlocal\r\n" +
            "set PYTHONDONTWRITEBYTECODE=1\r\n" +
            'if not defined RUNFILES_MANIFEST_FILE if exist "%~f0.runfiles_manifest" set "RUNFILES_MANIFEST_FILE=%~f0.runfiles_manifest"\r\n' +
            '"%s" -c "import os,runpy,sys;mf=os.environ.get(\'RUNFILES_MANIFEST_FILE\',\'\');' % PYTHON_BIN +
            'm=dict(l.split(\' \',1) for l in open(mf,encoding=\'utf-8\').read().splitlines() if \' \' in l) if mf else {};' +
            'p=m.get(\'%s\',\'%s\');sys.argv=[p]+sys.argv[1:];runpy.run_path(p,run_name=\'__main__\')" %s %s\r\n' % (runner_key, ctx.file._runner.short_path, mode, arg_str) +
            "exit /b %ERRORLEVEL%\r\n"
        )
    else:
        arg_str = " ".join(['"%s"' % a for a in args_list])
        body = (
            "#!/usr/bin/env bash\nset -euo pipefail\nexport PYTHONDONTWRITEBYTECODE=1\n" +
            'exec "%s" "%s" "%s" %s\n' % (PYTHON_BIN, ctx.file._runner.short_path, mode, arg_str)
        )
    ctx.actions.write(output = exe, content = body, is_executable = True)
    rf = ctx.runfiles(files = [ctx.file._runner] + runfiles_list)
    return [DefaultInfo(executable = exe, runfiles = rf)]

def _boardpack_audit_test_impl(ctx):
    args = ["@rf:" + ctx.file._cli.short_path, "audit", "--html", "@rf:" + ctx.file.html.short_path]
    rf = [ctx.file._cli, ctx.file.html] + ctx.files._engine_py
    return _make_runfiles_launcher(ctx, "py", args, rf)

boardpack_audit_test = rule(
    implementation = _boardpack_audit_test_impl,
    test = True,
    attrs = {
        "html": attr.label(allow_single_file = [".html"], mandatory = True),
        "_cli": attr.label(default = "//engine/compiler:cli.py", allow_single_file = True),
        "_runner": attr.label(default = "//engine/compiler:runfiles_exec.py", allow_single_file = True),
        "_engine_py": attr.label(default = "//engine:py_sources"),
    },
)

def _boardpack_net_audit_test_impl(ctx):
    args = ["@rf:" + ctx.file._cli.short_path, "audit-net"]
    for f in ctx.files.srcs:
        args.extend(["--file", "@rf:" + f.short_path])
    rf = [ctx.file._cli] + ctx.files.srcs + ctx.files._engine_py
    return _make_runfiles_launcher(ctx, "py", args, rf)

boardpack_net_audit_test = rule(
    implementation = _boardpack_net_audit_test_impl,
    test = True,
    attrs = {
        "srcs": attr.label_list(allow_files = [".js", ".wasm"], mandatory = True),
        "_cli": attr.label(default = "//engine/compiler:cli.py", allow_single_file = True),
        "_runner": attr.label(default = "//engine/compiler:runfiles_exec.py", allow_single_file = True),
        "_engine_py": attr.label(default = "//engine:py_sources"),
    },
)

def _boardpack_rules_test_impl(ctx):
    runtime_hdrs = ctx.files._runtime_headers
    inc_short = {}
    for h in runtime_hdrs:
        inc_short[h.short_path.rsplit("/", 1)[0]] = True
    for d in ctx.files.deps:
        if "/" in d.short_path:
            inc_short[d.short_path.rsplit("/", 1)[0]] = True
    src_sp = ctx.file.src.short_path
    inc_short[src_sp.rsplit("/", 1)[0]] = True

    args = [
        "@rf:" + ctx.file._cli.short_path,
        "rules-test",
        "--source", "@rf:" + src_sp,
        "--zig-cc", "@rf:" + ctx.executable._zig_cc.short_path,
    ]
    for d in sorted(inc_short.keys()):
        args.extend(["--include-dir", "@rf:" + d])
    if ctx.file.fused_header:
        args.extend(["--fused-header", "@rf:" + ctx.file.fused_header.short_path])
    for df in ctx.attr.defines:
        args.extend(["--define", df])

    rf = [ctx.executable._zig_cc, ctx.file._cli, ctx.file.src] + ctx.files.deps + runtime_hdrs + ctx.files._engine_py
    if ctx.file.fused_header:
        rf.append(ctx.file.fused_header)
    return _make_runfiles_launcher(ctx, "py", args, rf)

boardpack_rules_test = rule(
    implementation = _boardpack_rules_test_impl,
    test = True,
    attrs = {
        "src": attr.label(allow_single_file = [".c", ".cpp"], mandatory = True),
        "deps": attr.label_list(allow_files = True),
        "fused_header": attr.label(allow_single_file = [".h"]),
        "defines": attr.string_list(),
        "_cli": attr.label(default = "//engine/compiler:cli.py", allow_single_file = True),
        "_runner": attr.label(default = "//engine/compiler:runfiles_exec.py", allow_single_file = True),
        "_engine_py": attr.label(default = "//engine:py_sources"),
        "_runtime_headers": attr.label(default = "//engine/runtime:headers"),
        "_zig_cc": attr.label(default = ZIG_CC_TARGET, allow_single_file = True, executable = True, cfg = "exec"),
    },
)

def _boardpack_py_test_impl(ctx):
    args = ["@rf:" + ctx.file.src.short_path, "-v"]
    rf = [ctx.file.src] + ctx.files.data + ctx.files._engine_py
    return _make_runfiles_launcher(ctx, "py", args, rf)

boardpack_py_test = rule(
    implementation = _boardpack_py_test_impl,
    test = True,
    attrs = {
        "src": attr.label(allow_single_file = [".py"], mandatory = True),
        "data": attr.label_list(allow_files = True),
        "_runner": attr.label(default = "//engine/compiler:runfiles_exec.py", allow_single_file = True),
        "_engine_py": attr.label(default = "//engine:py_sources"),
    },
)

# ---------------------------------------------------------------------------
# 6. Suite Gallery & Publisher Rules
# ---------------------------------------------------------------------------
def _boardpack_gallery_impl(ctx):
    out = ctx.outputs.out
    args = ctx.actions.args()
    args.add(ctx.file._cli)
    args.add("gallery")
    for m in ctx.files.metas:
        args.add("--meta", m)
    args.add("--logo-badge", ctx.file._logo_badge)
    args.add("--favicon", ctx.file._logo_svg)
    args.add("--output", out)
    ctx.actions.run(
        executable = ctx.executable._python,
        arguments = [args],
        inputs = depset([ctx.file._cli, ctx.file._logo_badge, ctx.file._logo_svg] + ctx.files.metas, transitive = [ctx.attr._engine_py.files]),
        outputs = [out],
        mnemonic = "BoardPackGallery",
        progress_message = "Building standalone gallery %s" % out.basename,
        env = _cli_env(ctx),
        use_default_shell_env = True,
    )
    return [DefaultInfo(files = depset([out]))]

boardpack_gallery = rule(
    implementation = _boardpack_gallery_impl,
    attrs = {
        "metas": attr.label_list(allow_files = [".json"], mandatory = True),
        "out": attr.output(mandatory = True),
        "_cli": attr.label(default = "//engine/compiler:cli.py", allow_single_file = True),
        "_engine_py": attr.label(default = "//engine:py_sources"),
        "_logo_badge": attr.label(default = "//engine/web:logo_badge.jpg", allow_single_file = True),
        "_logo_svg": attr.label(default = "//engine/web:logo.svg", allow_single_file = True),
        "_python": attr.label(default = PYTHON_TARGET, allow_single_file = True, executable = True, cfg = "exec"),
    },
)

def _boardpack_publish_impl(ctx):
    files = ctx.files.htmls + ctx.files.companions
    args = [ctx.attr.dest_dir] + [f.short_path for f in files]
    return _make_runfiles_launcher(ctx, "publish", args, files)

boardpack_publish = rule(
    implementation = _boardpack_publish_impl,
    executable = True,
    attrs = {
        "htmls": attr.label_list(allow_files = [".html"], mandatory = True),
        "companions": attr.label_list(allow_files = [".js", ".wasm"]),
        "dest_dir": attr.string(default = "web"),
        "_runner": attr.label(default = "//engine/compiler:runfiles_exec.py", allow_single_file = True),
    },
)

# ---------------------------------------------------------------------------
# 7. High-Level `boardpack_game` Macro (instantiates a complete game folder!)
# ---------------------------------------------------------------------------
def boardpack_game(
        name,
        output_html = None,
        checkpoint = None,
        checkpoint_archive = None,
        checkpoint_inner = None,
        src = "game.c",
        hdrs = [],
        board_js = "board.js",
        extra_css = None,
        manifest = "plugin.json",
        tutorial = "tutorial.json",
        rules_test = "rules_test.c",
        model_name = "",
        defines = [],
        max_batch = 256,
        initial_memory_mb = 64,
        max_memory_mb = 128,
        pack_html = True):
    """Instantiate a board game folder against the BoardPack Engine + Fusion Compiler."""
    if checkpoint == None:
        if checkpoint_archive == None or checkpoint_inner == None:
            fail("boardpack_game(%s): specify either checkpoint or (checkpoint_archive + checkpoint_inner)" % name)
        ckpt_target = name + "_ckpt"
        ckpt_ext = ".mars" if checkpoint_inner.endswith(".mars") else ".ctrl1"
        boardpack_extract_checkpoint(
            name = ckpt_target,
            archive = checkpoint_archive,
            inner = checkpoint_inner,
            out = name + ckpt_ext,
        )
        ckpt_label = ":" + ckpt_target
    else:
        ckpt_label = checkpoint

    boardpack_fuse(
        name = name + "_fused",
        checkpoint = ckpt_label,
        game = name,
        max_batch = max_batch,
        out_js = name + "_fused_webgl.js",
        out_header = name + "_bp_fused_config.h",
        out_report = name + "_fusion_report.json",
        visibility = ["//visibility:public"],
    )

    boardpack_wasm(
        name = name + "_wasm",
        src = src,
        hdrs = hdrs,
        fused_header = ":" + name + "_bp_fused_config.h",
        defines = defines,
        initial_memory_mb = initial_memory_mb,
        max_memory_mb = max_memory_mb,
        out = name + ".wasm",
        visibility = ["//visibility:public"],
    )

    if pack_html:
        if not output_html:
            fail("boardpack_game(%s): output_html is required when pack_html=True" % name)
        boardpack_pack(
            name = name,
            checkpoint = ckpt_label,
            wasm = ":" + name + ".wasm",
            fused_js = ":" + name + "_fused_webgl.js",
            fusion_report = ":" + name + "_fusion_report.json",
            manifest = manifest,
            tutorial = tutorial,
            board_js = board_js,
            extra_css = extra_css,
            model_name = model_name,
            out_html = output_html,
            out_meta = name + "_meta.json",
            visibility = ["//visibility:public"],
        )

        boardpack_audit_test(
            name = name + "_audit_test",
            html = ":" + output_html,
        )

    if rules_test:
        boardpack_rules_test(
            name = name + "_rules_test",
            src = rules_test,
            deps = [src] + hdrs,
            fused_header = ":" + name + "_bp_fused_config.h",
            defines = defines,
        )
