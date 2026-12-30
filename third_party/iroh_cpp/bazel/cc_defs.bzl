"""Shared C++20 and WASM build macros for iroh-cpp.

Designed to work cleanly both when iroh-cpp is built standalone and when it is
consumed as a Bzlmod bazel_dep subproject (without inheriting .bazelrc).
"""

load("@emsdk//emscripten_toolchain:wasm_rules.bzl", "wasm_cc_binary")
load("@rules_cc//cc:defs.bzl", "cc_binary", "cc_library", "cc_test")

IROH_CXXOPTS = select({
    "@rules_cc//cc/compiler:msvc-cl": [
        "/std:c++20",
        "/Zc:__cplusplus",
        "/utf-8",
        "/W3",
    ],
    "//conditions:default": [
        "-std=c++20",
        "-Wall",
        "-Wextra",
    ],
})

IROH_LOCAL_DEFINES = select({
    "@platforms//os:windows": [
        "WIN32_LEAN_AND_MEAN",
        "NOMINMAX",
    ],
    "//conditions:default": [],
})

def iroh_cc_library(name, cxxopts = [], local_defines = [], **kwargs):
    cc_library(
        name = name,
        cxxopts = IROH_CXXOPTS + cxxopts,
        local_defines = IROH_LOCAL_DEFINES + local_defines,
        **kwargs
    )

def iroh_cc_binary(name, cxxopts = [], local_defines = [], **kwargs):
    cc_binary(
        name = name,
        cxxopts = IROH_CXXOPTS + cxxopts,
        local_defines = IROH_LOCAL_DEFINES + local_defines,
        **kwargs
    )

def iroh_cc_test(name, cxxopts = [], local_defines = [], **kwargs):
    cc_test(
        name = name,
        cxxopts = IROH_CXXOPTS + cxxopts,
        local_defines = IROH_LOCAL_DEFINES + local_defines,
        **kwargs
    )

_PATH_TAKING_FLAGS = (
    "-I",
    "-isystem",
    "-iquote",
    "-imacros",
    "-idirafter",
    "-include",
    "-isysroot",
    "--sysroot",
)

def _strip_msvc_flags(flags):
    out = []
    keep_next = False
    for f in flags:
        if keep_next:
            out.append(f)
            keep_next = False
            continue
        if f in _PATH_TAKING_FLAGS:
            out.append(f)
            keep_next = True
            continue
        if not f.startswith("/"):
            out.append(f)
    return out

def _wasm_sanitize_flags_transition_impl(settings, _attr):
    copts = _strip_msvc_flags(settings["//command_line_option:copt"])
    cxxopts = _strip_msvc_flags(settings["//command_line_option:cxxopt"])
    if "-std=c++20" not in cxxopts:
        cxxopts.append("-std=c++20")
    return {
        "//command_line_option:copt": copts,
        "//command_line_option:cxxopt": cxxopts,
    }

_wasm_sanitize_flags_transition = transition(
    implementation = _wasm_sanitize_flags_transition_impl,
    inputs = [
        "//command_line_option:copt",
        "//command_line_option:cxxopt",
    ],
    outputs = [
        "//command_line_option:copt",
        "//command_line_option:cxxopt",
    ],
)

def _wasm_sanitize_wrapper_impl(ctx):
    target = ctx.attr.target[0]
    files = target[DefaultInfo].files
    return [
        DefaultInfo(
            files = files,
            data_runfiles = ctx.runfiles(transitive_files = files),
        ),
    ]

_wasm_sanitize_wrapper = rule(
    implementation = _wasm_sanitize_wrapper_impl,
    attrs = {
        "target": attr.label(
            cfg = _wasm_sanitize_flags_transition,
            mandatory = True,
        ),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
)

def iroh_wasm_binary(
        name,
        cc_target,
        outputs,
        threads = "off",
        simd = "off",
        exit_runtime = False,
        visibility = None,
        tags = []):
    """Builds a single-threaded wasm32-emscripten bundle from a cc_binary.

    Safely strips any Windows MSVC /... flags from --copt/--cxxopt so this
    target builds cleanly both with and without --config=wasm on Windows.
    """
    inner_name = name + "_inner"
    inner_tags = list(tags) + ([] if "manual" in tags else ["manual"])
    wasm_cc_binary(
        name = inner_name,
        cc_target = cc_target,
        outputs = outputs,
        threads = threads,
        simd = simd,
        exit_runtime = exit_runtime,
        visibility = ["//visibility:private"],
        tags = inner_tags,
    )
    _wasm_sanitize_wrapper(
        name = name,
        target = ":" + inner_name,
        visibility = visibility,
        tags = tags,
    )
