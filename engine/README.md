# BoardPack Engine & Kernel Fusion Compiler (`//engine/...`)

This directory contains the game-agnostic neural engine, AOT WebGL2 + WASM kernel fusion compiler, freestanding C/WASM SIMD128 runtime, shared web tabletop shell, and unit test suite.

## Layout
- [`compiler/`](compiler/) — Typed operator DAG IR (`ir.py`), `.ctrl1` & `.mars` AOT fusion compilers (`ctrl1_fusion.py`, `marsv4_fusion.py`), Zig SIMD128 WASM builder (`wasm_codegen.py`), and Bazel CLI (`cli.py`).
- [`runtime/`](runtime/) — Zero-import freestanding C headers (`bp_sdk.h`, `bp_sdk_main.h`, `ctrl1_common.h`, `ctrl1_mcts.h`).
- [`web/`](web/) — Shared UI shell (`shell.html`, `shell.css`, `shell_app.js`) powering all games.
- [`sdk/`](sdk/) — Binary format parsers, INT8/FP16 packers, calibration curves, and strict PII/WASM auditor.
- [`tests/`](tests/) — Compiler unit tests (`bazel test //engine/tests:fusion_compiler_test`).
