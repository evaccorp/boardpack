"""Cross-platform Bazel runfiles dispatcher (works with and without --enable_runfiles on Windows/Linux/macOS)."""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Dict, List


def _load_manifest() -> Dict[str, str]:
    mf = os.environ.get("RUNFILES_MANIFEST_FILE", "")
    mapping: Dict[str, str] = {}
    if mf and Path(mf).exists():
        for line in Path(mf).read_text(encoding="utf-8").splitlines():
            if " " in line:
                k, v = line.split(" ", 1)
                mapping[k] = v
    return mapping


def _resolve(key: str, manifest: Dict[str, str]) -> str:
    k = key.replace("\\", "/")
    if k in manifest:
        return manifest[k]
    if k.startswith("../"):
        k2 = k[3:]
        if k2 in manifest:
            return manifest[k2]
    if f"_main/{k}" in manifest:
        return manifest[f"_main/{k}"]
    # Fallback: resolve directory prefixes via any matching entry in manifest
    prefix = f"_main/{k.rstrip('/')}/"
    for mk, mv in manifest.items():
        if mk.startswith(prefix):
            rel_tail = mk[len(prefix) :]
            depth = len(Path(rel_tail).parts)
            p = Path(mv)
            for _ in range(depth):
                p = p.parent
            return str(p)
    # Fallback to RUNFILES_DIR or CWD (Linux/macOS with symlinked runfiles)
    rf_dir = os.environ.get("RUNFILES_DIR", "")
    if rf_dir:
        cand = Path(rf_dir) / "_main" / k
        if cand.exists():
            return str(cand)
        cand2 = Path(rf_dir) / k
        if cand2.exists():
            return str(cand2)
    return key


def main(argv: List[str]) -> int:
    if len(argv) < 2:
        print("Usage: runfiles_exec.py <py|publish> ...", file=sys.stderr)
        return 2
    manifest = _load_manifest()
    mode = argv[1]

    if mode == "publish":
        dest_rel = argv[2]
        ws = os.environ.get("BUILD_WORKSPACE_DIRECTORY", "")
        if not ws:
            print("BUILD_WORKSPACE_DIRECTORY is not set (run via `bazel run`)", file=sys.stderr)
            return 2
        dest = Path(ws) / dest_rel
        dest.mkdir(parents=True, exist_ok=True)
        files = argv[3:]
        for rf in files:
            src = Path(_resolve(rf, manifest))
            dst = dest / src.name
            if dst.exists():
                os.chmod(dst, 0o666)
            dst.write_bytes(src.read_bytes())
        print(f"Published {len(files)} standalone fused tabletop files to {dest}")
        return 0

    if mode == "py":
        # Arguments prefixed with `@rf:` are resolved through Bazel runfiles!
        raw_args = argv[2:]
        resolved_args: List[str] = []
        for a in raw_args:
            if a.startswith("@rf:"):
                resolved_args.append(_resolve(a[4:], manifest))
            else:
                resolved_args.append(a)

        env = dict(os.environ)
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        # Ensure workspace root containing `engine/__init__.py` is on PYTHONPATH
        eng_init = _resolve("engine/__init__.py", manifest)
        if Path(eng_init).exists():
            repo_root = str(Path(eng_init).resolve().parents[1])
            prev = env.get("PYTHONPATH", "")
            env["PYTHONPATH"] = repo_root + (os.pathsep + prev if prev else "")

        res = subprocess.run([sys.executable, *resolved_args], env=env)
        return res.returncode

    print(f"Unknown mode: {mode}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
