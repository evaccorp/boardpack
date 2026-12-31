"""Self-unpacking compressed Base64 HTML bundler & strict PII/metadata auditor."""
from __future__ import annotations

import base64
import html
import json
import os
from pathlib import Path
import re
import socket
import struct
from typing import Any, Dict, List, Sequence, Tuple
import urllib.parse
import zlib


def minify_css(s: str) -> str:
    """Spec-safe CSS minifier: preserves quoted strings, url(...), calc()/min()/max()/clamp() spacing,
    and descendant pseudo-class selectors (e.g. `.parent :hover`)."""
    out: List[str] = []
    i, n = 0, len(s)
    math_fn_depths: List[int] = []
    paren_depth = 0

    def last_word() -> str:
        j = len(out) - 1
        while j >= 0 and out[j] == " ":
            j -= 1
        chars: List[str] = []
        while j >= 0 and (out[j].isalnum() or out[j] in ("-", "_")):
            chars.append(out[j])
            j -= 1
        return "".join(reversed(chars)).lower()

    while i < n:
        ch = s[i]
        if ch in ("'", '"'):
            q = ch
            buf = [ch]
            i += 1
            while i < n:
                c = s[i]
                buf.append(c)
                if c == "\\" and i + 1 < n:
                    buf.append(s[i + 1])
                    i += 2
                    continue
                i += 1
                if c == q:
                    break
            out.append("".join(buf))
            continue
        if ch == "/" and i + 1 < n and s[i + 1] == "*":
            i += 2
            while i + 1 < n and not (s[i] == "*" and s[i + 1] == "/"):
                i += 1
            i += 2
            continue
        if ch.isspace():
            while i < n and s[i].isspace():
                i += 1
            if out and out[-1] != " ":
                out.append(" ")
            continue
        if ch == "(":
            w = last_word()
            paren_depth += 1
            if w in ("calc", "min", "max", "clamp"):
                math_fn_depths.append(paren_depth)
            if w == "url":
                # Copy url(...) verbatim until matching ')'
                buf = ["("]
                i += 1
                while i < n and s[i] != ")":
                    c = s[i]
                    if c in ("'", '"'):
                        q = c
                        buf.append(c)
                        i += 1
                        while i < n:
                            cc = s[i]
                            buf.append(cc)
                            if cc == "\\" and i + 1 < n:
                                buf.append(s[i + 1])
                                i += 2
                                continue
                            i += 1
                            if cc == q:
                                break
                    else:
                        buf.append(c)
                        i += 1
                if i < n and s[i] == ")":
                    buf.append(")")
                    i += 1
                paren_depth -= 1
                out.append("".join(buf))
                continue
            out.append("(")
            i += 1
            continue
        if ch == ")":
            if math_fn_depths and math_fn_depths[-1] == paren_depth:
                math_fn_depths.pop()
            if paren_depth > 0:
                paren_depth -= 1
            if out and out[-1] == " ":
                out.pop()
            out.append(")")
            i += 1
            continue

        in_math = bool(math_fn_depths)
        if ch in ("{", "}", ";", ",", ">", "~") or (ch == "+" and not in_math):
            if out and out[-1] == " ":
                out.pop()
            if ch == "}" and out and out[-1] == ";":
                out.pop()
            out.append(ch)
            i += 1
            while i < n and s[i].isspace():
                i += 1
            continue
        if ch == ":":
            # Never strip space BEFORE ':' (preserves `.parent :hover`), only strip space AFTER ':'
            out.append(":")
            i += 1
            while i < n and s[i].isspace():
                i += 1
            continue

        out.append(ch)
        i += 1

    return "".join(out).strip()


def minify_html(s: str) -> str:
    s = re.sub(r"<!--.*?-->", "", s, flags=re.S)
    s = re.sub(r">\s+<", "><", s)
    s = re.sub(r"\s{2,}", " ", s)
    return s.strip()


_REGEX_PREV_KEYWORDS = frozenset({
    "return", "case", "throw", "in", "instanceof", "typeof", "void",
    "delete", "new", "of", "yield", "await", "else", "do",
})
_REGEX_PREV_PUNCT = frozenset("=([{,;,:!?&|^~+-*/%<>")


def safe_strip_js(src: str) -> str:
    """Lex-aware JS comment stripper: safely handles regex literals, nested `${...}` template
    literals, block-comment token/ASI boundaries, and preserves multi-line template text verbatim."""
    out: List[str] = []
    i, n = 0, len(src)
    # mode: 'code' or 'template'
    mode = "code"
    tpl_braces: List[int] = []
    last_tok = ""  # last non-whitespace token (keyword/ident or single char)
    at_line_start = True

    while i < n:
        ch = src[i]
        if mode == "template":
            if ch == "\\" and i + 1 < n:
                out.append(src[i : i + 2])
                i += 2
                continue
            if ch == "`":
                out.append("`")
                mode = "code"
                last_tok = "`"
                at_line_start = False
                i += 1
                continue
            if ch == "$" and i + 1 < n and src[i + 1] == "{":
                out.append("${")
                tpl_braces.append(0)
                mode = "code"
                last_tok = "{"
                at_line_start = False
                i += 2
                continue
            out.append(ch)
            i += 1
            continue

        # mode == "code"
        if ch in (" ", "\t", "\r"):
            if at_line_start:
                i += 1
                continue
            out.append(ch)
            i += 1
            continue
        if ch == "\n":
            # Trim trailing spaces on the current code line & collapse blank lines
            while out and out[-1] in (" ", "\t", "\r"):
                out.pop()
            if out and out[-1] != "\n":
                out.append("\n")
            at_line_start = True
            i += 1
            continue

        # Quoted strings
        if ch in ("'", '"'):
            q = ch
            buf = [ch]
            i += 1
            while i < n:
                c = src[i]
                buf.append(c)
                if c == "\\" and i + 1 < n:
                    buf.append(src[i + 1])
                    i += 2
                    continue
                i += 1
                if c == q:
                    break
            out.append("".join(buf))
            last_tok = q
            at_line_start = False
            continue

        # Template literal start
        if ch == "`":
            out.append("`")
            mode = "template"
            at_line_start = False
            i += 1
            continue

        # Comments or regex literal or division
        if ch == "/":
            if i + 1 < n and src[i + 1] == "/":
                i += 2
                while i < n and src[i] != "\n":
                    i += 1
                continue
            if i + 1 < n and src[i + 1] == "*":
                i += 2
                has_nl = False
                while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                    if src[i] == "\n":
                        has_nl = True
                    i += 1
                i += 2
                if has_nl:
                    while out and out[-1] in (" ", "\t", "\r"):
                        out.pop()
                    if out and out[-1] != "\n":
                        out.append("\n")
                    at_line_start = True
                elif not at_line_start and out and out[-1] not in (" ", "\t", "\n"):
                    out.append(" ")
                continue
            # Regex literal vs division
            if last_tok == "" or last_tok in _REGEX_PREV_PUNCT or last_tok in _REGEX_PREV_KEYWORDS:
                buf = ["/"]
                i += 1
                in_cls = False
                while i < n:
                    c = src[i]
                    buf.append(c)
                    if c == "\\" and i + 1 < n:
                        buf.append(src[i + 1])
                        i += 2
                        continue
                    if c == "[":
                        in_cls = True
                    elif c == "]":
                        in_cls = False
                    elif c == "/" and not in_cls:
                        i += 1
                        while i < n and src[i].isalpha():
                            buf.append(src[i])
                            i += 1
                        break
                    i += 1
                out.append("".join(buf))
                last_tok = "REGEX"
                at_line_start = False
                continue

        # Nested braces inside template expressions `${ ... }`
        if ch == "{":
            if tpl_braces:
                tpl_braces[-1] += 1
            out.append("{")
            last_tok = "{"
            at_line_start = False
            i += 1
            continue
        if ch == "}":
            if tpl_braces:
                if tpl_braces[-1] == 0:
                    tpl_braces.pop()
                    out.append("}")
                    mode = "template"
                    at_line_start = False
                    i += 1
                    continue
                tpl_braces[-1] -= 1
            out.append("}")
            last_tok = "}"
            at_line_start = False
            i += 1
            continue

        # Identifiers / keywords
        if ch.isalpha() or ch in ("_", "$"):
            j = i + 1
            while j < n and (src[j].isalnum() or src[j] in ("_", "$")):
                j += 1
            word = src[i:j]
            out.append(word)
            last_tok = word
            at_line_start = False
            i = j
            continue

        out.append(ch)
        last_tok = ch
        at_line_start = False
        i += 1

    res = "".join(out)
    return res.strip()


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
        wasm_strings = "\n".join(
            s.decode("ascii", errors="ignore") for s in re.findall(rb"[ -~]{6,}", wasm_bytes)
        )
        for name, pat in checks:
            hits = re.findall(pat, wasm_strings, flags=re.IGNORECASE)
            if hits:
                issues.append(f"wasm_{name}: {hits[:5]}")
    return issues


_N0_DOMAIN_RE = re.compile(r"^([a-z0-9-]+\.)*iroh\.link\.?$", re.IGNORECASE)
_LOOPBACK_WS_RE = re.compile(
    r"^ws://127\.0\.0\.1(?::(?:\d{1,5}|\$\{[A-Za-z0-9_.]+\}?))?(?:/[^?#\s]*)?(?:#[A-Za-z0-9_=.&%-]*)?$",
    re.IGNORECASE,
)
_NET_URL_SCAN_RE = re.compile(r"(?:https?|wss?)://[^\s\"'<>`)\]}\\]+", re.IGNORECASE)


def audit_wasm_no_custom_sections(wasm_bytes: bytes) -> List[str]:
    """Verify valid WASM magic and zero custom sections (sid == 0), allowing Emscripten imports (sid == 2)."""
    issues: List[str] = []
    if len(wasm_bytes) < 8 or wasm_bytes[:4] != b"\x00asm":
        return ["Invalid WASM magic"]

    def read_uleb(p: int) -> Tuple[int, int]:
        v, sh = 0, 0
        while True:
            if p >= len(wasm_bytes):
                raise ValueError("Truncated ULEB128 in WASM section header")
            b = wasm_bytes[p]
            p += 1
            v |= (b & 0x7F) << sh
            if not (b & 0x80):
                return v, p
            sh += 7

    pos = 8
    try:
        while pos < len(wasm_bytes):
            sid = wasm_bytes[pos]
            pos += 1
            slen, pos = read_uleb(pos)
            if pos + slen > len(wasm_bytes):
                issues.append(f"Truncated WASM section id={sid} len={slen}")
                break
            if sid == 0:
                issues.append(f"WASM contains custom section (len={slen})")
            pos += slen
    except ValueError as exc:
        issues.append(str(exc))
    return issues


def _is_allowed_n0_companion_url(raw_url: str, *, allow_js_template: bool) -> bool:
    u = raw_url.rstrip(".,;:")
    low = u.lower()
    if low.startswith("http://"):
        return False
    if low.startswith("ws://"):
        if not allow_js_template:
            return False
        if not _LOOPBACK_WS_RE.match(u):
            return False
        port_m = re.match(r"^ws://127\.0\.0\.1:(\d{1,5})(?:[/?#]|$)", low)
        if port_m:
            port_num = int(port_m.group(1))
            if port_num < 1024 or port_num > 65535:
                return False
        return True
    if allow_js_template and (u.startswith("https://${") or u.startswith("wss://${")):
        return True
    try:
        parsed = urllib.parse.urlsplit(u)
    except ValueError:
        return False
    if parsed.scheme.lower() not in ("https", "wss"):
        return False
    if parsed.username is not None or parsed.password is not None:
        return False
    host = parsed.hostname or ""
    if not host or ".." in host or host.startswith("."):
        return False
    return bool(_N0_DOMAIN_RE.match(host))


def audit_net_companion(files: Sequence[Path | str]) -> List[str]:
    """Audit lazy-loaded online companion JS/WASM assets for zero PII, zero custom WASM
    sections, and strict official n0 (`*.iroh.link`) URL allowlisting."""
    issues: List[str] = []
    base_checks = [
        ("local_home_path", r"(?:[A-Za-z]:[/\\]Users[/\\]|/Users/|/home/(?!web_user\b))"),
        ("win_abs_path", r"(?:[A-Za-z]:\\[A-Za-z0-9_.\-\\]{2,})"),
        ("email", r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}"),
    ]
    cur_user = os.environ.get("USERNAME") or os.environ.get("USER") or ""
    check_user = len(cur_user) >= 3 and cur_user.lower() not in (
        "root",
        "user",
        "admin",
        "runner",
        "builder",
    )
    cur_host = socket.gethostname() or ""
    check_host = len(cur_host) >= 4 and cur_host.lower() not in (
        "localhost",
        "runner",
        "builder",
    )

    for item in files:
        path = Path(item)
        label = path.name
        if not path.exists():
            issues.append(f"{label}: missing companion file")
            continue
        raw = path.read_bytes()
        if not raw:
            issues.append(f"{label}: empty companion file")
            continue

        is_wasm = path.suffix.lower() == ".wasm"
        if is_wasm:
            for sec_issue in audit_wasm_no_custom_sections(raw):
                issues.append(f"{label}: {sec_issue}")
            scan_text = "\n".join(
                s.decode("ascii", errors="ignore") for s in re.findall(rb"[ -~]{6,}", raw)
            )
        else:
            try:
                scan_text = raw.decode("utf-8")
            except UnicodeDecodeError as exc:
                issues.append(f"{label}: invalid UTF-8 ({exc})")
                continue

        checks = list(base_checks)
        if check_user:
            if is_wasm or label.endswith("iroh_wasm.js"):
                # Avoid false positives on short OpenSSL/minified identifiers (e.g. 'max', 'key')
                # while still catching path-embedded or >=5-char username leaks.
                if len(cur_user) >= 5:
                    checks.append(("host_username", r"(?:[/\\]|\b)" + re.escape(cur_user) + r"\b"))
                else:
                    checks.append(("host_username", r"[/\\]" + re.escape(cur_user) + r"(?:[/\\]|\b)"))
            else:
                checks.append(("host_username", r"\b" + re.escape(cur_user) + r"\b"))
        if check_host:
            checks.append(("host_name", r"\b" + re.escape(cur_host) + r"\b"))

        for name, pat in checks:
            hits = re.findall(pat, scan_text, flags=re.IGNORECASE)
            if hits:
                issues.append(f"{label}:{name}: {hits[:5]}")

        bad_urls = [
            u
            for u in _NET_URL_SCAN_RE.findall(scan_text)
            if not _is_allowed_n0_companion_url(u, allow_js_template=not is_wasm)
        ]
        if bad_urls:
            issues.append(f"{label}:disallowed_url: {bad_urls[:5]}")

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
    extra_blobs: Sequence[Tuple[bytes, bytes]] = (),
    favicon_svg: str | None = None,
) -> Tuple[str, Dict[str, Any]]:
    """Pack CSS, HTML, JS, JSON config, WASM, and weights (plus optional extra engines)
    into a single deflate-raw Base64 HTML.

    Bundle binary format:
      [6x uint32 LE lengths: css, html, js, cfg_json, wasm0, weights0]
      + css + html + js + cfg_json + wasm0 + weights0 [+ wasm_i + weights_i ...]
    """
    css_b = minify_css(css_src).encode("utf-8")
    htm_b = minify_html(body_html).encode("utf-8")
    js_b = safe_strip_js(js_src).encode("utf-8")

    cfg_pack = dict(config)
    extra_raw = bytearray()
    if extra_blobs:
        cfg_pack["extraBlobSizes"] = [[len(ew), len(ep)] for ew, ep in extra_blobs]
        for ew, ep in extra_blobs:
            extra_raw.extend(ew)
            extra_raw.extend(ep)
    cfg_b = json.dumps(cfg_pack, separators=(",", ":"), ensure_ascii=False).encode("utf-8")

    # Audit unpacked text + primary & extra WASM binaries before packing
    issues = audit_pii((css_b + b"\n" + htm_b + b"\n" + js_b + b"\n" + cfg_b).decode("utf-8"), wasm_bytes)
    for idx, (ew, _) in enumerate(extra_blobs):
        for iss in audit_pii("", ew):
            issues.append(f"extra_wasm[{idx}]: {iss}")
    if issues:
        raise ValueError(f"PII / metadata audit failed before packing: {issues}")

    raw_bundle = (
        struct.pack("<6I", len(css_b), len(htm_b), len(js_b), len(cfg_b), len(wasm_bytes), len(weights_bytes))
        + css_b + htm_b + js_b + cfg_b + wasm_bytes + weights_bytes + bytes(extra_raw)
    )
    comp = zlib.compressobj(level=9, method=zlib.DEFLATED, wbits=-15, memLevel=9)
    def_bytes = comp.compress(raw_bundle) + comp.flush()
    assert zlib.decompress(def_bytes, -15) == raw_bundle
    pack_b64 = base64.b64encode(def_bytes).decode("ascii")

    # Ultra-compact self-unpacking loader (native DecompressionStream('deflate-raw'), zero white flash)
    safe_title = html.escape(title, quote=True)
    fav_tag = ""
    if favicon_svg:
        fav_b64 = base64.b64encode(minify_html(favicon_svg).encode("utf-8")).decode("ascii")
        fav_tag = f'<link rel="icon" type="image/svg+xml" href="data:image/svg+xml;base64,{fav_b64}">'
    html_out = (
        f'<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">'
        f'<meta name="viewport" content="width=device-width,initial-scale=1">'
        f'<meta name="referrer" content="no-referrer">'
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
        f'const eb=(cfg.extraBlobSizes||[]).map(([ew,ep])=>({{wasmBytes:r.slice(o,o+=ew),weightsBytes:r.slice(o,o+=ep)}}));'
        f'window.__BP_BOOT={{cfg,wasmBytes:wb,weightsBytes:wp,extraBlobs:eb}};'
        f'const st=document.createElement("style");st.textContent=css;document.head.appendChild(st);'
        f'document.body.innerHTML=htm;await (0,eval)(js);'
        f'}}catch(e){{const p=document.createElement("pre");p.style.cssText="padding:24px;color:#f2cf88;white-space:pre-wrap";'
        f'p.textContent="Boot error: "+(e&&e.stack?e.stack:e);document.body.replaceChildren(p);}}}})();</script></body></html>\n'
    )

    outer_issues = audit_pii(html_out)
    if outer_issues:
        raise ValueError(f"PII audit failed on outer HTML: {outer_issues}")

    stats = {
        "css_bytes": len(css_b),
        "html_bytes": len(htm_b),
        "js_bytes": len(js_b),
        "cfg_bytes": len(cfg_b),
        "wasm_bytes": len(wasm_bytes) + sum(len(ew) for ew, _ in extra_blobs),
        "weights_bytes": len(weights_bytes) + sum(len(ep) for _, ep in extra_blobs),
        "raw_bundle_bytes": len(raw_bundle),
        "deflate_bytes": len(def_bytes),
        "final_html_bytes": len(html_out.encode("utf-8")),
    }
    return html_out, stats
