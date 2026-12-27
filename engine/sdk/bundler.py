"""Self-unpacking compressed Base64 HTML bundler & strict PII/metadata auditor."""
from __future__ import annotations

import base64
import json
import os
import re
import socket
import struct
import zlib
from typing import Any, Dict, List, Tuple


def minify_css(s: str) -> str:
    s = re.sub(r"/\*.*?\*/", "", s, flags=re.S)
    s = re.sub(r"\s+", " ", s)
    s = re.sub(r"\s*([{}:;,>+~])\s*", r"\1", s)
    s = s.replace(";}", "}")
    return s.strip()


def minify_html(s: str) -> str:
    s = re.sub(r"<!--.*?-->", "", s, flags=re.S)
    s = re.sub(r">\s+<", "><", s)
    s = re.sub(r"\s{2,}", " ", s)
    return s.strip()


def safe_strip_js(src: str) -> str:
    """Strip JS comments outside string/template literals and trim indentation.
    Preserves newlines inside template literals (essential for GLSL #version 300 es)."""
    out: List[str] = []
    i, n = 0, len(src)
    in_str = None
    while i < n:
        ch = src[i]
        if in_str:
            if ch == "\\" and i + 1 < n:
                out.append(src[i : i + 2])
                i += 2
                continue
            if ch == in_str:
                in_str = None
            out.append(ch)
            i += 1
        else:
            if ch in ("'", '"', "`"):
                in_str = ch
                out.append(ch)
                i += 1
            elif ch == "/" and i + 1 < n and src[i + 1] == "/":
                while i < n and src[i] != "\n":
                    i += 1
            elif ch == "/" and i + 1 < n and src[i + 1] == "*":
                i += 2
                while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                    i += 1
                i += 2
            else:
                out.append(ch)
                i += 1
    return "\n".join(ln.strip() for ln in "".join(out).splitlines() if ln.strip())


def audit_wasm_sections(wasm_bytes: bytes) -> List[str]:
    """Verify zero custom sections (id=0) and zero external imports (id=2) in WASM."""
    issues: List[str] = []
    if len(wasm_bytes) < 8 or wasm_bytes[:4] != b"\x00asm":
        return ["Invalid WASM magic"]

    def read_uleb(p: int) -> Tuple[int, int]:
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


def audit_pii(text: str, wasm_bytes: bytes = b"") -> List[str]:
    """Strict PII, local-path, and external-URL check across HTML/CSS/JS and WASM."""
    issues: List[str] = []
    checks = [
        ("local_home_path", r"(?:[A-Za-z]:[/\\]Users[/\\]|/Users/|/home/)"),
        ("win_abs_path", r"(?:[A-Za-z]:\\[A-Za-z0-9_.\-\\]{2,})"),
        ("email", r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}"),
        ("external_url", r"https?://(?!www\.w3\.org/)[^\s\"'<>]+"),
    ]
    cur_user = os.environ.get("USERNAME") or os.environ.get("USER") or ""
    if len(cur_user) >= 3 and cur_user.lower() not in ("root", "user", "admin", "runner", "builder"):
        checks.append(("host_username", r"\b" + re.escape(cur_user) + r"\b"))
    cur_host = socket.gethostname() or ""
    if len(cur_host) >= 4 and cur_host.lower() not in ("localhost", "runner", "builder"):
        checks.append(("host_name", r"\b" + re.escape(cur_host) + r"\b"))
    for name, pat in checks:
        hits = re.findall(pat, text, flags=re.IGNORECASE)
        if hits:
            issues.append(f"{name}: {hits[:5]}")
    if wasm_bytes:
        issues.extend(audit_wasm_sections(wasm_bytes))
    return issues


def build_standalone_html(
    *,
    title: str,
    css_src: str,
    body_html: str,
    js_src: str,
    wasm_bytes: bytes,
    weights_bytes: bytes,
    config: Dict[str, Any],
    favicon_svg: str | None = None,
) -> Tuple[str, Dict[str, Any]]:
    """Pack CSS, HTML, JS, JSON config, WASM, and weights into a single deflate-raw Base64 HTML.

    Bundle binary format:
      [6x uint32 LE lengths: css, html, js, cfg_json, wasm, weights]
      + css + html + js + cfg_json + wasm + weights
    """
    css_b = minify_css(css_src).encode("utf-8")
    htm_b = minify_html(body_html).encode("utf-8")
    js_b = safe_strip_js(js_src).encode("utf-8")
    cfg_b = json.dumps(config, separators=(",", ":"), ensure_ascii=False).encode("utf-8")

    # Audit unpacked text + WASM before packing
    issues = audit_pii((css_b + b"\n" + htm_b + b"\n" + js_b + b"\n" + cfg_b).decode("utf-8"), wasm_bytes)
    if issues:
        raise ValueError(f"PII / metadata audit failed before packing: {issues}")

    raw_bundle = (
        struct.pack("<6I", len(css_b), len(htm_b), len(js_b), len(cfg_b), len(wasm_bytes), len(weights_bytes))
        + css_b + htm_b + js_b + cfg_b + wasm_bytes + weights_bytes
    )
    comp = zlib.compressobj(level=9, method=zlib.DEFLATED, wbits=-15, memLevel=9)
    def_bytes = comp.compress(raw_bundle) + comp.flush()
    assert zlib.decompress(def_bytes, -15) == raw_bundle
    pack_b64 = base64.b64encode(def_bytes).decode("ascii")

    # Ultra-compact self-unpacking loader (native DecompressionStream('deflate-raw'), zero white flash)
    safe_title = title.replace("<", "&lt;").replace(">", "&gt;")
    fav_tag = ""
    if favicon_svg:
        fav_b64 = base64.b64encode(minify_html(favicon_svg).encode("utf-8")).decode("ascii")
        fav_tag = f'<link rel="icon" type="image/svg+xml" href="data:image/svg+xml;base64,{fav_b64}">'
    html_out = (
        f'<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">'
        f'<meta name="viewport" content="width=device-width,initial-scale=1">'
        f'{fav_tag}'
        f'<title>{safe_title}</title>'
        f'<style>html,body{{background:#130f0c;color:#f4ece0;margin:0;min-height:100%}}</style>'
        f'</head><body><script>(async()=>{{try{{'
        f'const b=atob("{pack_b64}");'
        f'const u=new Uint8Array(b.length);for(let i=0;i<b.length;i++)u[i]=b.charCodeAt(i);'
        f'const r=new Uint8Array(await new Response(new Blob([u]).stream().pipeThrough(new DecompressionStream("deflate-raw"))).arrayBuffer());'
        f'const dv=new DataView(r.buffer),td=new TextDecoder();let o=24;'
        f'const lc=dv.getUint32(0,1),lh=dv.getUint32(4,1),lj=dv.getUint32(8,1),'
        f'lg=dv.getUint32(12,1),lw=dv.getUint32(16,1),lp=dv.getUint32(20,1);'
        f'const css=td.decode(r.subarray(o,o+=lc)),htm=td.decode(r.subarray(o,o+=lh)),'
        f'js=td.decode(r.subarray(o,o+=lj)),cfg=JSON.parse(td.decode(r.subarray(o,o+=lg)));'
        f'const wb=r.slice(o,o+=lw),wp=r.slice(o,o+=lp);'
        f'window.__BP_BOOT={{cfg,wasmBytes:wb,weightsBytes:wp}};'
        f'const st=document.createElement("style");st.textContent=css;document.head.appendChild(st);'
        f'document.body.innerHTML=htm;(0,eval)(js);'
        f'}}catch(e){{document.body.innerHTML="<pre style=padding:24px;color:#f2cf88>Boot error: "+e+"</pre>";}}}})();</script></body></html>\n'
    )

    outer_issues = audit_pii(html_out)
    if outer_issues:
        raise ValueError(f"PII audit failed on outer HTML: {outer_issues}")

    stats = {
        "css_bytes": len(css_b),
        "html_bytes": len(htm_b),
        "js_bytes": len(js_b),
        "cfg_bytes": len(cfg_b),
        "wasm_bytes": len(wasm_bytes),
        "weights_bytes": len(weights_bytes),
        "raw_bundle_bytes": len(raw_bundle),
        "deflate_bytes": len(def_bytes),
        "final_html_bytes": len(html_out.encode("utf-8")),
    }
    return html_out, stats
