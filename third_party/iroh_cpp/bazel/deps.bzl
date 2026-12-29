"""Subproject-safe Bzlmod module extension for iroh-cpp dependencies.

Provides:
  - @iroh_ngtcp2: ngtcp2 v1.27.1 (pure C99 sans-I/O IETF QUIC + OpenSSL crypto adapter)
  - @iroh_openssl_wasm: OpenSSL 4.1.1 configured for 32-bit ILP32 single-threaded
    wasm32-emscripten (THIRTY_TWO_BIT + BN_LLONG, OPENSSL_NO_ASM, OPENSSL_NO_THREADS,
    no -pthread linkopt, full TLS 1.3 RFC 7250 RPK + Ed25519 + X25519MLKEM768 + QUIC CBS).
"""

_NGTCP2_VERSION = "1.27.1"
_NGTCP2_VERSION_NUM = "0x011b01"
_NGTCP2_URL = "https://github.com/ngtcp2/ngtcp2/releases/download/v1.27.1/ngtcp2-1.27.1.tar.gz"
_NGTCP2_SHA256 = "dc5dce3e5ac1085af046f0d2f1fd8ef8a1e84d697fdad785893c334aba3ed9f8"

_OPENSSL_URL = "https://github.com/openssl/openssl/releases/download/openssl-4.1.1/openssl-4.1.1.tar.gz"
_OPENSSL_INTEGRITY = "sha256-y2oQgO3S9x/Qz3hdV99Hn+Z5mKoWYVH0B8tQ5Q24/GI="
_OPENSSL_PREGEN_URL = "https://github.com/raccoons-build/bazel-openssl-cc/releases/download/4.1.1.bcr.2/bazel-openssl-cc-4.1.1.bcr.2.tar.gz"
_OPENSSL_PREGEN_INTEGRITY = "sha256-kmMkg4HrIY5/XnwDJgTyppYa1TNI/SyW8djzRLYNkPU="

def _ngtcp2_repo_impl(rctx):
    rctx.download_and_extract(
        url = _NGTCP2_URL,
        sha256 = _NGTCP2_SHA256,
        stripPrefix = "ngtcp2-" + _NGTCP2_VERSION,
    )

    version_in = rctx.read("lib/includes/ngtcp2/version.h.in")
    version_h = version_in.replace("@PACKAGE_VERSION@", _NGTCP2_VERSION).replace(
        "@PACKAGE_VERSION_NUM@",
        _NGTCP2_VERSION_NUM,
    )
    rctx.file("lib/includes/ngtcp2/version.h", version_h, executable = False)

    rctx.file("config/config.h", rctx.read(rctx.attr._config_h), executable = False)
    rctx.template(
        "BUILD.bazel",
        rctx.attr._build_file,
        substitutions = {
            "@@OPENSSL_SSL_DEP@@": str(rctx.attr._openssl_ssl),
        },
        executable = False,
    )

_ngtcp2_repo = repository_rule(
    implementation = _ngtcp2_repo_impl,
    attrs = {
        "_build_file": attr.label(
            default = Label("//third_party/ngtcp2:ngtcp2.BUILD.bazel"),
        ),
        "_config_h": attr.label(
            default = Label("//third_party/ngtcp2:config.h"),
        ),
        "_openssl_ssl": attr.label(
            default = Label("//third_party/openssl:ssl"),
        ),
    },
)

def _openssl_wasm_repo_impl(rctx):
    rctx.download_and_extract(
        url = _OPENSSL_URL,
        integrity = _OPENSSL_INTEGRITY,
        stripPrefix = "openssl-4.1.1",
    )
    rctx.download_and_extract(
        url = _OPENSSL_PREGEN_URL,
        integrity = _OPENSSL_PREGEN_INTEGRITY,
        stripPrefix = "pregen/generated/common",
    )

    rctx.file(
        "include/openssl/configuration.h",
        rctx.read(rctx.attr._configuration_h),
        executable = False,
    )
    rctx.file(
        "include/crypto/dso_conf.h",
        rctx.read(rctx.attr._dso_conf_h),
        executable = False,
    )
    rctx.template(
        "BUILD.bazel",
        rctx.attr._build_file,
        substitutions = {
            "@@OPENSSL_COMMON_BZL@@": str(rctx.attr._openssl_common_bzl),
            "@@OPENSSL_NO_ASM_BZL@@": str(rctx.attr._openssl_no_asm_bzl),
            "@@OPENSSL_GEN_SRCS_BZL@@": str(rctx.attr._openssl_gen_srcs_bzl),
            "@@OPENSSL_TEMPLATES_BZL@@": str(rctx.attr._openssl_templates_bzl),
        },
        executable = False,
    )

_openssl_wasm_repo = repository_rule(
    implementation = _openssl_wasm_repo_impl,
    attrs = {
        "_build_file": attr.label(
            default = Label("//third_party/openssl_wasm:openssl_wasm.BUILD.bazel"),
        ),
        "_configuration_h": attr.label(
            default = Label("//third_party/openssl_wasm:configuration.h"),
        ),
        "_dso_conf_h": attr.label(
            default = Label("//third_party/openssl_wasm:dso_conf.h"),
        ),
        "_openssl_common_bzl": attr.label(
            default = Label("@openssl//bazel/constants:common.bzl"),
        ),
        "_openssl_no_asm_bzl": attr.label(
            default = Label("@openssl//bazel/constants:no_asm.bzl"),
        ),
        "_openssl_gen_srcs_bzl": attr.label(
            default = Label("@openssl//bazel/constants:generated_srcs.bzl"),
        ),
        "_openssl_templates_bzl": attr.label(
            default = Label("@openssl//bazel/constants:templates.bzl"),
        ),
    },
)

def _iroh_deps_impl(mctx):
    _ngtcp2_repo(name = "iroh_ngtcp2")
    _openssl_wasm_repo(name = "iroh_openssl_wasm")
    return mctx.extension_metadata(reproducible = True)

iroh_deps = module_extension(
    implementation = _iroh_deps_impl,
)
