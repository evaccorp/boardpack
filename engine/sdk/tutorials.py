"""BoardPack SDK :: Illustrated, Pedagogical 4-Step 'How to Play' Guides for Built-in Games."""
from __future__ import annotations

import math
from typing import Any, Dict, List, Optional


# ---------------------------------------------------------------------------
# SVG Geometry & Piece Helpers (clean inline SVGs — zero external URLs)
# ---------------------------------------------------------------------------
def _disc(cx: float, cy: float, r: float, color: str, glow: bool = False) -> str:
    if color == "b":
        fill, stroke, hi = "#181b20", "#58606d", "#5d6572"
    elif color == "w":
        fill, stroke, hi = "#f7f0e2", "#b3a388", "#ffffff"
    elif color == "r":
        fill, stroke, hi = "#d8383f", "#6e1318", "#ff9e9e"
    elif color == "u":
        fill, stroke, hi = "#2e72e2", "#143578", "#9fd0ff"
    else:
        fill, stroke, hi = "#e5b84b", "#8a6214", "#fff0ad"
    ring = f'<circle cx="{cx:.1f}" cy="{cy:.1f}" r="{r + 3.0:.1f}" fill="none" stroke="#f4d48c" stroke-width="2.1"/>' if glow else ""
    return (
        ring
        + f'<circle cx="{cx:.1f}" cy="{cy + 1.3:.1f}" r="{r:.1f}" fill="rgba(0,0,0,0.45)"/>'
        + f'<circle cx="{cx:.1f}" cy="{cy:.1f}" r="{r:.1f}" fill="{fill}" stroke="{stroke}" stroke-width="1.3"/>'
        + f'<circle cx="{cx - r * 0.28:.1f}" cy="{cy - r * 0.28:.1f}" r="{r * 0.28:.1f}" fill="{hi}" opacity="0.48"/>'
    )


def _hex_pts(cx: float, cy: float, rad: float) -> str:
    pts = []
    for k in range(6):
        ang = math.radians(60 * k - 30)
        pts.append(f"{cx + rad * math.cos(ang):.1f},{cy + rad * math.sin(ang):.1f}")
    return " ".join(pts)


def _chess_piece(cx: float, cy: float, size: float, kind: str, is_white: bool) -> str:
    """Render a crisp filled Staunton vector silhouette with paint-order='stroke' so thin features stay bright."""
    fill = "#faf3e4" if is_white else "#19181b"
    stroke = "#241910" if is_white else "#e8c682"
    sw = "1.7" if is_white else "1.8"
    s = size / 45.0
    tx = cx - size * 0.5
    ty = cy - size * 0.5
    po = 'paint-order="stroke"'
    if kind == "P":
        d = (
            f'<path {po} d="M22.5 9c-2.2 0-4 1.8-4 4 0 .9.3 1.7.8 2.4-2 .9-3.3 2.9-3.3 5.1 '
            f'0 2 1 3.8 2.6 4.9-3 1.1-7.1 5.6-7.1 13.1h22c0-7.5-4.1-12-7.1-13.1 '
            f'1.6-1.1 2.6-2.9 2.6-4.9 0-2.2-1.3-4.2-3.3-5.1.5-.7.8-1.5.8-2.4 0-2.2-1.8-4-4-4z" '
            f'fill="{fill}" stroke="{stroke}" stroke-width="{sw}" stroke-linejoin="round"/>'
        )
    elif kind == "N":
        d = (
            f'<path {po} d="M22 10c10.5 1 16.5 8 16 29H15c0-9 10-6.5 8-21" fill="{fill}" stroke="{stroke}" stroke-width="{sw}" stroke-linejoin="round"/>'
            f'<path {po} d="M24 18c.38 2.91-5.55 7.37-8 9-3 2-2.82 4.34-5 4-1.04-.94 1.41-3.04 0-3-1 0 .19 1.23-1 2-1 0-4 1-4-4 0-2 6-12 6-12s1.89-1.9 2-3.5c-.73-.99-.5-2-.5-3 1-1 3 2.5 3 2.5h2s.78-1.99 2.5-3c1 0 1 3 1 3" fill="{fill}" stroke="{stroke}" stroke-width="{sw}" stroke-linejoin="round"/>'
            f'<circle cx="15" cy="15.5" r="1.4" fill="{stroke}"/>'
        )
    elif kind == "B":
        d = (
            f'<g {po} fill="{fill}" stroke="{stroke}" stroke-width="{sw}" stroke-linejoin="round">'
            f'<path d="M9 36c3.4-1 10.1.4 13.5-2 3.4 2.4 10.1 1 13.5 2 0 0 1.6.5 3 2-.7 1-1.6 1-3 .5-3.4-1-10.1.5-13.5-1-3.4 1.5-10.1 0-13.5 1-1.4.5-2.3.5-3-.5 1.4-1.5 3-2 3-2z"/>'
            f'<path d="M15 32c2.5 2.5 12.5 2.5 15 0 .5-1.5 0-2 0-2 0-2.5-2.5-4-2.5-4 5.5-1.5 6-11.5-5-15.5-11 4-10.5 14-5 15.5 0 0-2.5 1.5-2.5 4 0 0-.5.5 0 2z"/>'
            f'<circle cx="22.5" cy="8" r="2.6"/></g>'
        )
    elif kind == "R":
        d = (
            f'<g {po} fill="{fill}" stroke="{stroke}" stroke-width="{sw}" stroke-linejoin="round">'
            f'<path d="M9 39h27v-3H9v3zM12 36v-4h21v4H12zM11 14V9h4v2h5V9h5v2h5V9h4v5l-3 3H14l-3-3z"/>'
            f'<path d="M31 17v12.5H14V17zM31 29.5l1.5 2.5h-20l1.5-2.5z"/></g>'
        )
    elif kind == "Q":
        d = (
            f'<g {po} fill="{fill}" stroke="{stroke}" stroke-width="{sw}" stroke-linejoin="round">'
            f'<path d="M9 26c8.5-1.5 21-1.5 27 0l2.5-12.5L31 25l-.3-14.1-5.2 13.6-3-14.5-3 14.5-5.2-13.6L14 25 6.5 13.5 9 26z"/>'
            f'<circle cx="6.5" cy="12" r="2.3"/><circle cx="14" cy="9" r="2.3"/><circle cx="22.5" cy="8" r="2.3"/><circle cx="31" cy="9" r="2.3"/><circle cx="38.5" cy="12" r="2.3"/>'
            f'<path d="M9 26c0 2 1.5 2 2.5 4 1 1.5 1 1 .5 3.5-1.5 1-1.5 2.5-1.5 2.5-1.5 1.5.5 2.5.5 2.5 6.5 1 16.5 1 23 0 0 0 1.5-1 0-2.5 0 0 .5-1.5-1-2.5-.5-2.5-.5-2 .5-3.5 1-2 2.5-2 2.5-4-8.5-1.5-18.5-1.5-27 0z"/></g>'
        )
    else:  # King: render filled cross with crisp outer halo so it pops on BOTH dark cards & light squares!
        cross_fill = "#faf3e4" if is_white else "#e8c682"
        cross_halo = "#241910" if is_white else "#19181b"
        d = (
            f'<g {po} fill="{fill}" stroke="{stroke}" stroke-width="{sw}" stroke-linejoin="round">'
            f'<path d="M22.5 12.2V5.4M19.2 8.2h6.6" fill="none" stroke="{cross_halo}" stroke-width="4.2" stroke-linecap="round"/>'
            f'<path d="M22.5 12.2V5.4M19.2 8.2h6.6" fill="none" stroke="{cross_fill}" stroke-width="2.1" stroke-linecap="round"/>'
            f'<path d="M22.5 25s4.5-7.5 3-10.5c0 0-1-2.5-3-2.5s-3 2.5-3 2.5c-1.5 3 3 10.5 3 10.5"/>'
            f'<path d="M11.5 37c5.5 3.5 15.5 3.5 21 0v-7s9-4.5 6-10.5c-4-6.5-13.5-3.5-16 4V27v-3.5c-3.5-7.5-13-10.5-16-4-3 6 5 10 5 10V37z"/></g>'
        )
    return f'<g transform="translate({tx:.1f},{ty:.1f}) scale({s:.3f})">{d}</g>'


# ===========================================================================
# 1. OTHELLO (8x8)
# ===========================================================================
def _othello_tutorial() -> Dict[str, Any]:
    # Page 1: Opening 4 center discs + goal scoreboard
    p1_cells = []
    for r in range(4):
        for c in range(4):
            x, y = 36 + c * 32, 16 + r * 30
            p1_cells.append(f'<rect x="{x}" y="{y}" width="32" height="30" fill="#18683e" stroke="#0c3c22" stroke-width="1"/>')
    p1_svg = (
        '<svg viewBox="0 0 420 148" role="img" aria-label="Othello opening center and winning disc count">'
        '<rect x="30" y="10" width="140" height="132" rx="8" fill="#3a2518" stroke="#dfb66b" stroke-width="1.4"/>'
        + "".join(p1_cells)
        + _disc(36 + 1.5 * 32, 16 + 1.5 * 30, 11, "w")
        + _disc(36 + 2.5 * 32, 16 + 1.5 * 30, 11, "b")
        + _disc(36 + 1.5 * 32, 16 + 2.5 * 30, 11, "b")
        + _disc(36 + 2.5 * 32, 16 + 2.5 * 30, 11, "w")
        + '<circle cx="84" cy="31" r="4" fill="#f4d48c" opacity="0.88"/>'
        + '<circle cx="52" cy="61" r="4" fill="#f4d48c" opacity="0.88"/>'
        + '<circle cx="148" cy="91" r="4" fill="#f4d48c" opacity="0.88"/>'
        + '<circle cx="116" cy="121" r="4" fill="#f4d48c" opacity="0.88"/>'
        + '<rect x="190" y="16" width="212" height="118" rx="12" fill="#231a13" stroke="rgba(223,182,107,0.4)"/>'
        + '<text x="296" y="42" text-anchor="middle" fill="#f4d48c" font-family="serif" font-size="14" font-weight="700">Finish With More Discs</text>'
        + _disc(240, 76, 14, "b")
        + '<text x="262" y="81" fill="#f3eadc" font-family="monospace" font-size="14" font-weight="700">38</text>'
        + '<text x="296" y="81" text-anchor="middle" fill="#9b8c78" font-size="12">vs</text>'
        + _disc(330, 76, 14, "w")
        + '<text x="352" y="81" fill="#f3eadc" font-family="monospace" font-size="14" font-weight="700">26</text>'
        + '<text x="296" y="114" text-anchor="middle" fill="#9bf2c3" font-size="11" font-weight="600">Black moves first · 64 squares</text>'
        + "</svg>"
    )

    # Page 2: Sandwich & Flip (Before -> After)
    def _strip(ox: float, oy: float, pieces: List[str], flip_idxs: List[int] = []) -> str:
        out = [f'<rect x="{ox - 4}" y="{oy - 4}" width="168" height="44" rx="6" fill="#3a2518" stroke="#dfb66b" stroke-width="1.2"/>']
        for i, p in enumerate(pieces):
            x = ox + i * 32
            out.append(f'<rect x="{x}" y="{oy}" width="32" height="36" fill="#18683e" stroke="#0c3c22" stroke-width="1"/>')
            if p in ("b", "w"):
                out.append(_disc(x + 16, oy + 18, 11.5, p, glow=(i in flip_idxs)))
            elif p == "+":
                out.append(f'<circle cx="{x + 16}" cy="{oy + 18}" r="10.5" fill="rgba(16,58,34,0.75)" stroke="#5ae098" stroke-width="2" stroke-dasharray="3 2"/>')
                out.append(f'<text x="{x + 16}" y="{oy + 22}" text-anchor="middle" fill="#a8f7c8" font-size="13" font-weight="700">+</text>')
        return "".join(out)

    p2_svg = (
        '<svg viewBox="0 0 420 144" role="img" aria-label="Outflanking white discs flips them to black">'
        + '<text x="102" y="23" text-anchor="middle" fill="#f4d48c" font-size="11.5" font-weight="700">1. Bracket Enemy Discs</text>'
        + _strip(22, 36, ["b", "w", "w", "+", "."])
        + '<text x="102" y="100" text-anchor="middle" fill="#e4d8c4" font-size="10.2">Black drops on + to trap 2 discs</text>'
        + '<path d="M196 54 L224 54" stroke="#5ae098" stroke-width="3" stroke-linecap="round"/>'
        + '<polygon points="222,48 234,54 222,60" fill="#5ae098"/>'
        + '<text x="320" y="23" text-anchor="middle" fill="#9bf2c3" font-size="11.5" font-weight="700">2. Trapped Discs Flip!</text>'
        + _strip(240, 36, ["b", "b", "b", "b", "."], flip_idxs=[1, 2])
        + '<text x="320" y="100" text-anchor="middle" fill="#e4d8c4" font-size="10.2">Both trapped discs flip to Black</text>'
        + '<text x="210" y="128" text-anchor="middle" fill="#cbbba4" font-size="10.3">Flips horizontally, vertically, or diagonally — even multiple lines!</text>'
        + "</svg>"
    )

    # Page 3: Corners vs C & X-Squares
    p3_grid = []
    for r in range(4):
        for c in range(4):
            x, y = 22 + c * 31, 16 + r * 29
            if r == 0 and c == 0:
                fill = "#2d8c57"
            elif (r == 1 and c == 1) or (r == 0 and c == 1) or (r == 1 and c == 0):
                fill = "#6e2e24"
            else:
                fill = "#18683e"
            p3_grid.append(f'<rect x="{x}" y="{y}" width="31" height="29" fill="{fill}" stroke="#0c3c22" stroke-width="1"/>')
    p3_svg = (
        '<svg viewBox="0 0 420 148" role="img" aria-label="Corner stability and C-square and X-square danger zones in Othello">'
        '<rect x="16" y="10" width="136" height="128" rx="8" fill="#3a2518" stroke="#dfb66b" stroke-width="1.3"/>'
        + "".join(p3_grid)
        + '<rect x="23" y="17" width="29" height="27" fill="none" stroke="#f4d48c" stroke-width="1.8" stroke-dasharray="3 2"/>'
        + '<text x="37.5" y="34.5" text-anchor="middle" fill="#f4d48c" font-size="13" font-weight="700">★</text>'
        + '<text x="68.5" y="34" text-anchor="middle" fill="#ffb8a8" font-size="11" font-weight="700">C</text>'
        + '<text x="37.5" y="63" text-anchor="middle" fill="#ffb8a8" font-size="11" font-weight="700">C</text>'
        + '<text x="68.5" y="63" text-anchor="middle" fill="#ff9e8a" font-size="12" font-weight="700">X</text>'
        + '<rect x="168" y="12" width="238" height="58" rx="10" fill="#1e3828" stroke="#5ae098" stroke-width="1.2"/>'
        + '<text x="182" y="31" fill="#9bf2c3" font-size="11.5" font-weight="700">★ Corners Are Permanent</text>'
        + '<text x="182" y="47" fill="#e4d8c4" font-size="10.2">A corner disc can NEVER be</text>'
        + '<text x="182" y="61" fill="#e4d8c4" font-size="10.2">flanked or flipped back.</text>'
        + '<rect x="168" y="78" width="238" height="58" rx="10" fill="#3a1f1a" stroke="#e58868" stroke-width="1.2"/>'
        + '<text x="182" y="97" fill="#ffb899" font-size="11.5" font-weight="700">⚠ Avoid C &amp; X Squares Early</text>'
        + '<text x="182" y="113" fill="#e4d8c4" font-size="10.2">Playing next to an empty corner</text>'
        + '<text x="182" y="127" fill="#e4d8c4" font-size="10.2">hands that corner to your foe!</text>'
        + "</svg>"
    )

    # Page 4: Strategy & Controls
    p4_svg = (
        '<svg viewBox="0 0 420 116" role="img" aria-label="Othello tabletop controls and hover flip preview">'
        + '<rect x="14" y="12" width="124" height="90" rx="11" fill="#231a13" stroke="#dfb66b" stroke-width="1.2"/>'
        + '<circle cx="76" cy="42" r="14" fill="#18683e" stroke="#f4d48c" stroke-width="1.8"/>'
        + '<circle cx="76" cy="42" r="4" fill="#f4d48c"/>'
        + '<text x="76" y="74" text-anchor="middle" fill="#f4d48c" font-size="11.2" font-weight="700">Hover to Preview</text>'
        + '<text x="76" y="90" text-anchor="middle" fill="#cbbba4" font-size="10">Gold rings show flips</text>'
        + '<rect x="148" y="12" width="124" height="90" rx="11" fill="#231a13" stroke="#5ae098" stroke-width="1.2"/>'
        + '<text x="210" y="46" text-anchor="middle" fill="#8df0b8" font-size="18" font-weight="700">✦</text>'
        + '<text x="210" y="74" text-anchor="middle" fill="#9bf2c3" font-size="11.2" font-weight="700">Spinor Mind</text>'
        + '<text x="210" y="90" text-anchor="middle" fill="#cbbba4" font-size="10">Live move odds overlay</text>'
        + '<rect x="282" y="12" width="124" height="90" rx="11" fill="#231a13" stroke="#dfb66b" stroke-width="1.2"/>'
        + '<text x="344" y="46" text-anchor="middle" fill="#f4d48c" font-size="15.5" font-weight="700">L1 → L20</text>'
        + '<text x="344" y="74" text-anchor="middle" fill="#f4d48c" font-size="11.2" font-weight="700">Difficulty Curve</text>'
        + '<text x="344" y="90" text-anchor="middle" fill="#cbbba4" font-size="10">Casual to Champion</text>'
        + "</svg>"
    )

    return {
        "pages": [
            {
                "tab": "Goal",
                "eyebrow": "How to Play Othello · Step 1 of 4",
                "title": "Outflank & Finish With More Discs",
                "diagram": p1_svg,
                "caption": "Every game starts with 4 center discs. Gold dots mark your legal moves.",
                "lead": "Othello is played on an 8×8 grid with two-sided Black and White discs. Whoever has <strong>more discs of their color</strong> when the game ends wins (equal discs = Draw).",
                "bullets": [
                    "<strong>Black always moves first</strong>, choosing one of the 4 highlighted squares around the center.",
                    "<strong>Every disc can change sides:</strong> Lead swings happen fast — only the final disc count matters.",
                    "<strong>Game Over:</strong> The match ends when all 64 squares fill up or neither player has a legal move.",
                ],
                "tipLabel": "✦ Key Insight:",
                "tip": "Don't chase a huge disc count early! Having fewer discs in the opening often gives you more safe moves later.",
            },
            {
                "tab": "Flipping",
                "eyebrow": "How to Play Othello · Step 2 of 4",
                "title": "Sandwich Opponent Discs to Flip Them",
                "diagram": p2_svg,
                "caption": "Bracket one or more enemy discs in a straight line to flip them all to your color.",
                "lead": "To make a legal move, place a disc so that it <strong>brackets (outflanks)</strong> at least one unbroken line of opponent discs between your new disc and another disc you already own.",
                "bullets": [
                    "<strong>All 8 directions count:</strong> A single move can flip discs horizontally, vertically, and diagonally at the same time.",
                    "<strong>Must flip at least one:</strong> You may never place a disc unless it flips at least one opponent disc.",
                    "<strong>Automatic Pass:</strong> If you have zero legal moves, your turn passes automatically and your opponent moves again.",
                ],
                "tipLabel": "✦ Hover Preview:",
                "tip": "Hover over any legal square on this board — golden halos light up every disc that move will flip before you click!",
            },
            {
                "tab": "Corners",
                "eyebrow": "How to Play Othello · Step 3 of 4",
                "title": "Guard the Corners & Beware C/X Squares",
                "diagram": p3_svg,
                "caption": "Corners can never be flipped. The red-tinted C and X squares next to an empty corner are traps.",
                "lead": "Because discs only flip when sandwiched on both sides, <strong>corner squares are completely permanent</strong> and anchor whole edges of un-flippable discs.",
                "bullets": [
                    "<strong>Anchor from corners:</strong> Once you claim a corner, discs built outward along the edges next to it become permanent too.",
                    "<strong>Danger zones (C &amp; X squares):</strong> The edge squares beside an empty corner (<em>C-squares</em>, like B1/A2) and the diagonal square inside it (<em>X-square</em>, like B2) often hand that corner straight to your opponent.",
                    "<strong>Mobility beats greed:</strong> Keep plenty of legal moves open while shrinking your opponent's choices.",
                ],
                "tipKind": "warn",
                "tipLabel": "⚠ Watch Out:",
                "tip": "Flipping a giant row early builds a wide exposed outer ring of discs — making it easier for your opponent to surround you and force you into a C or X square!",
            },
            {
                "tab": "Tips & UI",
                "eyebrow": "How to Play Othello · Step 4 of 4",
                "title": "First-Game Plan & Tabletop Tools",
                "diagram": p4_svg,
                "caption": "Use Hint, Spinor Mind, and Undo anytime to explore positions risk-free.",
                "lead": "Start on <strong>Casual</strong> or <strong>Club</strong> difficulty (default is <em>Expert</em>), aim for quiet 1–2 disc flips near the center, and save the big flips for the final 15 moves.",
                "bullets": [
                    "<strong>Hint &amp; Undo:</strong> Click <em>Hint</em> to highlight the engine's top choice, or <em>Undo</em> to rewind and test a different line.",
                    "<strong>✦ Spinor Mind:</strong> Toggle it in the top bar to display MarsV4's live AI move preferences and win odds on every legal square.",
                    "<strong>Exact Endgame Solver:</strong> In the final 10–18 empty squares (<em>Ex10</em>–<em>Ex16+W18</em>), the endgame solver plays perfectly — exact disc margins up to 16 empty squares, and exact Win/Draw/Loss at 18.",
                ],
                "tipLabel": "✦ First Move Idea:",
                "tip": "All 4 opening moves for Black (D3, C4, F5, E6) are symmetrically identical — click any glowing dot to begin!",
            },
        ]
    }


# ===========================================================================
# 2. CHESS (8x8)
# ===========================================================================
def _chess_tutorial() -> Dict[str, Any]:
    # Page 1: Back-rank Checkmate diagram with true filled Staunton silhouettes!
    p1_sq = []
    for r in range(3):
        for c in range(4):
            x, y = 20 + c * 34, 16 + r * 36
            fill = "#ead7b7" if (r + c) % 2 == 0 else "#926640"
            if r == 0 and c == 3:
                fill = "#b8282e"  # Checkmated Black King
            p1_sq.append(f'<rect x="{x}" y="{y}" width="34" height="36" fill="{fill}"/>')
    p1_svg = (
        '<svg viewBox="0 0 420 142" role="img" aria-label="Checkmate: White Rook attacks Black King trapped behind Black pawns">'
        '<rect x="14" y="10" width="148" height="120" rx="8" fill="#3a2518" stroke="#dfb66b" stroke-width="1.4"/>'
        + "".join(p1_sq)
        + '<line x1="48" y1="34" x2="124" y2="34" stroke="#ffe17d" stroke-width="3" stroke-dasharray="4 3"/>'
        + _chess_piece(37, 34, 28, "R", is_white=True)
        + _chess_piece(139, 34, 28, "K", is_white=False)
        + _chess_piece(105, 70, 26, "P", is_white=False)
        + _chess_piece(139, 70, 26, "P", is_white=False)
        + '<rect x="174" y="12" width="234" height="118" rx="11" fill="#231a13" stroke="rgba(223,182,107,0.4)"/>'
        + '<text x="291" y="34" text-anchor="middle" fill="#f4d48c" font-family="serif" font-size="13.5" font-weight="700">Check vs. Checkmate</text>'
        + '<text x="188" y="54" fill="#e4d8c4" font-size="10.4"><tspan fill="#ff8f8f" font-weight="700">Check:</tspan> King is attacked —</text>'
        + '<text x="198" y="69" fill="#cbbba4" font-size="10.2">you must escape right away.</text>'
        + '<text x="188" y="88" fill="#e4d8c4" font-size="10.4"><tspan fill="#9bf2c3" font-weight="700">Checkmate:</tspan> No safe move,</text>'
        + '<text x="198" y="103" fill="#cbbba4" font-size="10.2">block, or capture → Game Over!</text>'
        + '<text x="188" y="121" fill="#f4d48c" font-size="10">White moves first · Land on foes to capture.</text>'
        + "</svg>"
    )

    # Page 2: Roomy 2x3 Piece Cheat-Sheet with crisp Staunton vector silhouettes
    pieces_info = [
        ("P", "Pawn (1 pt)", "Forward 1–2 · captures diag."),
        ("N", "Knight (3 pts)", "L-shape (2+1) · jumps pieces!"),
        ("B", "Bishop (3 pts)", "Any distance diagonally"),
        ("R", "Rook (5 pts)", "Straight lines · rows &amp; cols"),
        ("Q", "Queen (9 pts)", "Straight OR diagonal · best!"),
        ("K", "King (∞)", "1 square any way · stay safe"),
    ]
    cards = []
    for idx, (kind, name, desc) in enumerate(pieces_info):
        col = idx % 2
        row = idx // 2
        x = 10 + col * 204
        y = 8 + row * 48
        cards.append(
            f'<rect x="{x}" y="{y}" width="196" height="42" rx="9" fill="#231a13" stroke="rgba(223,182,107,0.34)"/>'
            + _chess_piece(x + 21, y + 21, 28, kind, is_white=True)
            + f'<text x="{x + 41}" y="{y + 18}" fill="#f4d48c" font-size="11" font-weight="700">{name}</text>'
            + f'<text x="{x + 41}" y="{y + 33}" fill="#e4d8c4" font-size="9.5">{desc}</text>'
        )
    p2_svg = '<svg viewBox="0 0 420 156" role="img" aria-label="Movement patterns and point values for all 6 chess pieces">' + "".join(cards) + "</svg>"

    # Page 3: Special Moves — Fixed Castling board colors (e1 dark, f1 light, g1 dark, h1 light) + Rook arc + En Passant arrow!
    p3_svg = (
        '<svg viewBox="0 0 420 144" role="img" aria-label="Chess special moves: Castling, Pawn Promotion, and En Passant">'
        # Castling box
        + '<rect x="8" y="8" width="132" height="128" rx="10" fill="#231a13" stroke="#dfb66b" stroke-width="1.2"/>'
        + '<text x="74" y="26" text-anchor="middle" fill="#f4d48c" font-size="11.5" font-weight="700">Castling (O-O)</text>'
        + '<rect x="18" y="42" width="28" height="28" fill="#926640"/>'
        + '<rect x="46" y="42" width="28" height="28" fill="#ead7b7"/>'
        + '<rect x="74" y="42" width="28" height="28" fill="#926640"/>'
        + '<rect x="102" y="42" width="28" height="28" fill="#ead7b7"/>'
        + _chess_piece(32, 56, 22, "K", is_white=True)
        + _chess_piece(116, 56, 22, "R", is_white=True)
        # King arc (bottom) e1 -> g1
        + '<path d="M34 73 Q60 88 86 73" fill="none" stroke="#5ae098" stroke-width="2.2"/>'
        + '<polygon points="82,70 90,72 86,78" fill="#5ae098"/>'
        # Rook hop arc (top) h1 -> f1
        + '<path d="M114 40 Q88 29 62 40" fill="none" stroke="#f4d48c" stroke-width="2"/>'
        + '<polygon points="65,36 58,41 66,43" fill="#f4d48c"/>'
        + '<text x="74" y="106" text-anchor="middle" fill="#e4d8c4" font-size="9.8">King moves 2 squares,</text>'
        + '<text x="74" y="121" text-anchor="middle" fill="#cbbba4" font-size="9.5">Rook hops right over!</text>'
        # Promotion box
        + '<rect x="146" y="8" width="128" height="128" rx="10" fill="#231a13" stroke="#5ae098" stroke-width="1.2"/>'
        + '<text x="210" y="26" text-anchor="middle" fill="#9bf2c3" font-size="11.5" font-weight="700">Promotion</text>'
        + _chess_piece(175, 62, 30, "P", is_white=True)
        + '<path d="M196 62 L220 62" stroke="#f4d48c" stroke-width="2.4"/>'
        + '<polygon points="218,57 227,62 218,67" fill="#f4d48c"/>'
        + _chess_piece(248, 62, 32, "Q", is_white=True)
        + '<text x="210" y="106" text-anchor="middle" fill="#e4d8c4" font-size="9.8">Reach the far rank</text>'
        + '<text x="210" y="121" text-anchor="middle" fill="#cbbba4" font-size="9.5">Upgrade to Q, R, B, or N</text>'
        # En Passant box with 2x2 grid & diagonal capture arrow!
        + '<rect x="280" y="8" width="132" height="128" rx="10" fill="#231a13" stroke="#dfb66b" stroke-width="1.2"/>'
        + '<text x="346" y="26" text-anchor="middle" fill="#f4d48c" font-size="11.5" font-weight="700">En Passant</text>'
        + '<rect x="314" y="34" width="32" height="28" fill="#926640"/><rect x="346" y="34" width="32" height="28" fill="#ead7b7"/>'
        + '<rect x="314" y="62" width="32" height="28" fill="#ead7b7"/><rect x="346" y="62" width="32" height="28" fill="#926640"/>'
        + _chess_piece(330, 76, 22, "P", is_white=True)
        + _chess_piece(362, 76, 22, "P", is_white=False)
        + '<circle cx="371" cy="68" r="5" fill="#b8282e" stroke="#fff4e0" stroke-width="0.8"/>'
        + '<text x="371" y="71" text-anchor="middle" fill="#ffffff" font-size="7.5" font-weight="700">✕</text>'
        + '<circle cx="362" cy="48" r="6" fill="rgba(16,66,38,0.85)" stroke="#5ae098" stroke-width="1.6"/>'
        + '<path d="M337 69 L356 53" stroke="#5ae098" stroke-width="2.2"/>'
        + '<polygon points="352,51 360,50 357,57" fill="#5ae098"/>'
        + '<text x="346" y="106" text-anchor="middle" fill="#e4d8c4" font-size="9.5">Capture a double-step</text>'
        + '<text x="346" y="121" text-anchor="middle" fill="#cbbba4" font-size="9.2">pawn on skipped square</text>'
        + "</svg>"
    )

    # Page 4: Opening Principles & Controls (generous right margins)
    p4_svg = (
        '<svg viewBox="0 0 420 122" role="img" aria-label="Chess center control and three golden opening habits">'
        + '<rect x="14" y="11" width="112" height="100" rx="8" fill="#3a2518" stroke="#dfb66b" stroke-width="1.3"/>'
        + "".join(
            f'<rect x="{20 + c * 25}" y="{17 + r * 22}" width="25" height="22" fill="{"#d9b468" if (r in (1,2) and c in (1,2)) else ("#ead7b7" if (r+c)%2==0 else "#926640")}"/>'
            for r in range(4) for c in range(4)
        )
        + '<text x="70" y="65" text-anchor="middle" fill="#23160c" font-size="11" font-weight="700">CENTER</text>'
        + '<rect x="138" y="11" width="270" height="100" rx="11" fill="#231a13" stroke="rgba(90,214,146,0.4)"/>'
        + '<text x="152" y="33" fill="#9bf2c3" font-size="12" font-weight="700">3 Golden Opening Habits</text>'
        + '<text x="152" y="55" fill="#f3eadc" font-size="10.4">1. Claim the center squares (e4, d4, e5, d5)</text>'
        + '<text x="152" y="75" fill="#f3eadc" font-size="10.4">2. Bring out Knights &amp; Bishops early</text>'
        + '<text x="152" y="95" fill="#f3eadc" font-size="10.4">3. Castle early to shelter your King</text>'
        + "</svg>"
    )

    return {
        "pages": [
            {
                "tab": "Goal",
                "eyebrow": "How to Play Chess · Step 1 of 4",
                "title": "Trap the Enemy King in Checkmate",
                "diagram": p1_svg,
                "caption": "White's Rook attacks the Black King, while Black's own pawns block every escape — Checkmate!",
                "lead": "Two armies of 16 pieces battle across an 8×8 board. Win by placing the enemy King in <strong>Checkmate</strong> — attacked with no legal way to escape.",
                "bullets": [
                    "<strong>Answering Check:</strong> Whenever your King is attacked (glowing red), you <em>must</em> move it to safety, block the attack, or capture the attacker.",
                    "<strong>Draws &amp; Stalemate:</strong> If a player has <em>no legal move</em> and is NOT in check, it's a Stalemate (draw). Threefold repetition, 50 moves with no capture or pawn move, or insufficient material also draw.",
                    "<strong>Click to Move:</strong> Click any of your pieces to see dots on legal squares and rings around captures.",
                ],
                "tipLabel": "✦ Key Insight:",
                "tip": "You can never leave your own King in check — this board automatically filters every illegal move so you can learn safely.",
            },
            {
                "tab": "Pieces",
                "eyebrow": "How to Play Chess · Step 2 of 4",
                "title": "Meet the Six Chess Pieces",
                "diagram": p2_svg,
                "caption": "Point values in parentheses help you judge whether a piece trade is favorable.",
                "lead": "Each piece moves in its own geometric pattern. Only the <strong>Knight</strong> can jump over other pieces; all other pieces stop if another piece blocks their path.",
                "bullets": [
                    "<strong>Pawns move forward, capture diagonally:</strong> On a pawn's very first move, it may advance 1 or 2 squares.",
                    "<strong>Trade wisely:</strong> Trading a Rook (5) for a Knight (3) loses material, while Bishop (3) for Knight (3) is roughly even — the <em>+3 / =</em> score above the board tracks your live point lead!",
                    "<strong>Protect your Queen (9):</strong> She's your strongest attacker, so avoid bringing her out too early where Knights and Bishops can chase her.",
                ],
                "tipLabel": "✦ Memory Trick:",
                "tip": "Rooks patrol straight (+) lanes, Bishops slice diagonal (×) lanes, and the Queen combines both (+ and ×)!",
            },
            {
                "tab": "Special",
                "eyebrow": "How to Play Chess · Step 3 of 4",
                "title": "Three Special Moves Every Player Needs",
                "diagram": p3_svg,
                "caption": "Castling shelters your King, Promotion crowns a pawn, and En Passant catches pawn dodges.",
                "lead": "Chess has three famous special rules that often surprise beginners — and all three work smoothly right on this board:",
                "bullets": [
                    "<strong>Castling:</strong> If neither your King nor Rook has moved, squares between them are empty, and your King isn't moving out of, through, or into check, move your King <strong>2 squares</strong> toward the Rook.",
                    "<strong>Pawn Promotion:</strong> When a pawn reaches the far edge of the board, a picker pops up so you can upgrade it (almost always to a Queen!).",
                    "<strong>En Passant:</strong> If an enemy pawn double-steps right next to yours, you may capture it on the <em>immediately following</em> turn by moving diagonally onto the empty square it skipped over.",
                ],
                "tipKind": "warn",
                "tipLabel": "⚠ Watch Out:",
                "tip": "You cannot castle out of, through, or into check. If the 2-square dot doesn't appear, check whether an enemy piece attacks a square in between!",
            },
            {
                "tab": "Tips & UI",
                "eyebrow": "How to Play Chess · Step 4 of 4",
                "title": "Play Stronger Right Away",
                "diagram": p4_svg,
                "caption": "Controlling the center gives your pieces maximum reach across both sides of the board.",
                "lead": "Before every move, ask one question: <em>\"What is my opponent threatening, and are all my pieces defended?\"</em>",
                "bullets": [
                    "<strong>Play Black flips the board:</strong> Pick <em>Play White</em>, <em>Play Black</em>, or watch <em>AI vs AI</em> in Table Setup.",
                    "<strong>✦ Spinor Mind Arrows:</strong> Toggle Spinor Mind in the top bar to display Poincaré H3's live gold &amp; emerald candidate move arrows.",
                    "<strong>Tune the Challenge:</strong> Even <em>Casual</em> plays around ~1,600 Elo (the default <em>Master</em> preset is ~2,550 Elo!) — drop the difficulty preset when learning!",
                ],
                "tipLabel": "✦ Easy Opening:",
                "tip": "As White, push your King's pawn two squares (e2 → e4), bring out your Knights and Bishops, then castle toward the right (kingside)!",
            },
        ]
    }


# ===========================================================================
# 3. GO 9x9 (Chinese / Tromp-Taylor, 7.5 Komi)
# ===========================================================================
def _go9_tutorial() -> Dict[str, Any]:
    def _mini_goban(ox: float, oy: float, n: int, step: float) -> str:
        w = (n - 1) * step + 22
        h = (n - 1) * step + 22
        parts = [f'<rect x="{ox}" y="{oy}" width="{w}" height="{h}" rx="7" fill="#d9aa5b" stroke="#5e3a12" stroke-width="1.5"/>']
        for i in range(n):
            p = ox + 11 + i * step
            q = oy + 11 + i * step
            parts.append(f'<line x1="{p}" y1="{oy + 11}" x2="{p}" y2="{oy + h - 11}" stroke="#3b230b" stroke-width="1.2"/>')
            parts.append(f'<line x1="{ox + 11}" y1="{q}" x2="{ox + w - 11}" y2="{q}" stroke="#3b230b" stroke-width="1.2"/>')
        return "".join(parts)

    # Page 1: Surround Territory on Intersections (compact right card lines <= 38 chars)
    p1_svg = (
        '<svg viewBox="0 0 420 146" role="img" aria-label="Go stones sit on intersections to surround territory">'
        + _mini_goban(14, 12, 5, 24)
        + "".join(
            f'<rect x="{25 + c * 24 - 5}" y="{23 + r * 24 - 5}" width="10" height="10" rx="2" fill="#181b20" opacity="0.68"/>'
            for r in (0, 1) for c in (0, 1)
        )
        + _disc(25 + 2 * 24, 23 + 0 * 24, 9.5, "b")
        + _disc(25 + 2 * 24, 23 + 1 * 24, 9.5, "b")
        + _disc(25 + 2 * 24, 23 + 2 * 24, 9.5, "b")
        + _disc(25 + 1 * 24, 23 + 2 * 24, 9.5, "b")
        + _disc(25 + 0 * 24, 23 + 2 * 24, 9.5, "b")
        + f'<rect x="{25 + 4 * 24 - 5}" y="{23 + 4 * 24 - 5}" width="10" height="10" rx="2" fill="#fffaf0" stroke="#7a6448" stroke-width="0.9"/>'
        + _disc(25 + 3 * 24, 23 + 4 * 24, 9.5, "w")
        + _disc(25 + 3 * 24, 23 + 3 * 24, 9.5, "w")
        + _disc(25 + 4 * 24, 23 + 3 * 24, 9.5, "w")
        + '<rect x="150" y="12" width="258" height="120" rx="11" fill="#231a13" stroke="rgba(223,182,107,0.4)"/>'
        + '<text x="279" y="34" text-anchor="middle" fill="#f4d48c" font-family="serif" font-size="14" font-weight="700">Surround More Area</text>'
        + '<text x="162" y="56" fill="#e4d8c4" font-size="10.4">• Play on <tspan fill="#f4d48c" font-weight="700">line crossings</tspan>, not squares.</text>'
        + '<text x="162" y="76" fill="#e4d8c4" font-size="10.1">• Score = <tspan fill="#9bf2c3" font-weight="700">stones + enclosed empty points</tspan>.</text>'
        + '<text x="162" y="96" fill="#e4d8c4" font-size="10.4">• Black goes first; White gets <tspan fill="#f4d48c" font-weight="700">+7.5 Komi</tspan></text>'
        + '<text x="172" y="112" fill="#cbbba4" font-size="10">to balance going second (no ties!).</text>'
        + "</svg>"
    )

    # Page 2: Liberties & Capturing — Exact centered titles/captions + dark high-contrast liberty badge!
    p2_svg = (
        '<svg viewBox="0 0 420 152" role="img" aria-label="Filling a stone group last liberty captures it">'
        # Left goban: x=30..130 (center=80), y=26..126
        + '<text x="80" y="18" text-anchor="middle" fill="#f4d48c" font-size="11.5" font-weight="700">1. One Breath (Atari)</text>'
        + _mini_goban(30, 26, 4, 26)
        + _disc(41 + 1 * 26, 37 + 1 * 26, 10, "w")
        + _disc(41 + 1 * 26, 37 + 0 * 26, 10, "b")
        + _disc(41 + 0 * 26, 37 + 1 * 26, 10, "b")
        + _disc(41 + 2 * 26, 37 + 1 * 26, 10, "b")
        + f'<circle cx="{41 + 1 * 26}" cy="{37 + 2 * 26}" r="9" fill="#124e2d" stroke="#8df0b8" stroke-width="2" stroke-dasharray="3 2"/>'
        + f'<text x="{41 + 1 * 26}" y="{37 + 2 * 26 + 4}" text-anchor="middle" fill="#ffffff" font-size="12" font-weight="700">+</text>'
        + '<text x="80" y="144" text-anchor="middle" fill="#cbbba4" font-size="10.2">White has 1 open line left</text>'
        # Centered arrow between x=130 and x=266
        + '<path d="M162 76 L224 76" stroke="#5ae098" stroke-width="3" stroke-linecap="round"/>'
        + '<polygon points="222,70 234,76 222,82" fill="#5ae098"/>'
        # Right goban: x=266..366 (center=316), y=26..126
        + '<text x="316" y="18" text-anchor="middle" fill="#9bf2c3" font-size="11.5" font-weight="700">2. Captured &amp; Removed!</text>'
        + _mini_goban(266, 26, 4, 26)
        + _disc(277 + 1 * 26, 37 + 0 * 26, 10, "b")
        + _disc(277 + 0 * 26, 37 + 1 * 26, 10, "b")
        + _disc(277 + 2 * 26, 37 + 1 * 26, 10, "b")
        + _disc(277 + 1 * 26, 37 + 2 * 26, 10, "b", glow=True)
        + f'<circle cx="{277 + 1 * 26}" cy="{37 + 1 * 26}" r="8.5" fill="#9e2026" stroke="#f7e2b6" stroke-width="1.3"/>'
        + f'<text x="{277 + 1 * 26}" y="{37 + 1 * 26 + 4}" text-anchor="middle" fill="#ffffff" font-size="11.5" font-weight="700">✕</text>'
        + '<text x="316" y="144" text-anchor="middle" fill="#cbbba4" font-size="10.2">0 liberties → lifted off board</text>'
        + "</svg>"
    )

    # Page 3: Two Eyes (Alive!) & Ko Rule — Centered goban x=40..142 (center=91), bottom=126, caption y=143 (ZERO collision!)
    p3_svg = (
        '<svg viewBox="0 0 420 150" role="img" aria-label="Two separate eyes make a Go group immortal; Ko prevents endless loops">'
        + '<text x="91" y="17" text-anchor="middle" fill="#9bf2c3" font-size="11.5" font-weight="700">Two Eyes = Immortal!</text>'
        + _mini_goban(40, 24, 5, 20)
        + _disc(51 + 0 * 20, 35 + 0 * 20, 7.8, "b")
        + _disc(51 + 2 * 20, 35 + 0 * 20, 7.8, "b")
        + _disc(51 + 4 * 20, 35 + 0 * 20, 7.8, "b")
        + "".join(_disc(51 + c * 20, 35 + 1 * 20, 7.8, "b") for c in range(5))
        + f'<circle cx="{51 + 1 * 20}" cy="35" r="6.5" fill="#124e2d" stroke="#8df0b8" stroke-width="1.8"/>'
        + f'<circle cx="{51 + 3 * 20}" cy="35" r="6.5" fill="#124e2d" stroke="#8df0b8" stroke-width="1.8"/>'
        + '<text x="91" y="143" text-anchor="middle" fill="#cbbba4" font-size="9.8">White can\'t fill both eyes at once</text>'
        # Right Ko rule card: x=196..408
        + '<rect x="196" y="22" width="212" height="108" rx="11" fill="#231a13" stroke="#e58868" stroke-width="1.2"/>'
        + '<text x="302" y="44" text-anchor="middle" fill="#ffb899" font-size="11.8" font-weight="700">No Suicide &amp; The Ko Rule</text>'
        + '<rect x="212" y="57" width="15" height="15" fill="none" stroke="#e03e3e" stroke-width="2.2"/>'
        + '<text x="235" y="69" fill="#ff9e8a" font-size="10.6" font-weight="700">Red square = Ko:</text>'
        + '<text x="212" y="88" fill="#e4d8c4" font-size="10.2">Play elsewhere for 1 turn before</text>'
        + '<text x="212" y="102" fill="#e4d8c4" font-size="10.2">recapturing a single stone back.</text>'
        + '<text x="212" y="120" fill="#cbbba4" font-size="9.6">Suicide is illegal unless it captures.</text>'
        + "</svg>"
    )

    # Page 4: Finishing & First-Game Tips
    p4_svg = (
        '<svg viewBox="0 0 420 116" role="img" aria-label="Go 9x9 opening star points and Pass Turn control">'
        + '<rect x="14" y="12" width="124" height="90" rx="11" fill="#231a13" stroke="#dfb66b" stroke-width="1.2"/>'
        + '<circle cx="76" cy="42" r="14" fill="#d9aa5b" stroke="#5e3a12" stroke-width="1.4"/>'
        + '<circle cx="76" cy="42" r="4" fill="#221406"/>'
        + '<text x="76" y="74" text-anchor="middle" fill="#f4d48c" font-size="11.2" font-weight="700">Play Near Center</text>'
        + '<text x="76" y="90" text-anchor="middle" fill="#cbbba4" font-size="10">E5 or 3rd/4th lines</text>'
        + '<rect x="148" y="12" width="124" height="90" rx="11" fill="#231a13" stroke="#5ae098" stroke-width="1.2"/>'
        + '<rect x="172" y="29" width="76" height="24" rx="7" fill="#35271d" stroke="#dfb66b"/>'
        + '<text x="210" y="45" text-anchor="middle" fill="#f4d48c" font-size="10.4" font-weight="700">Pass Turn</text>'
        + '<text x="210" y="74" text-anchor="middle" fill="#9bf2c3" font-size="11.2" font-weight="700">2 Passes End It</text>'
        + '<text x="210" y="90" text-anchor="middle" fill="#cbbba4" font-size="10">Capture dead stones first</text>'
        + '<rect x="282" y="12" width="124" height="90" rx="11" fill="#231a13" stroke="#dfb66b" stroke-width="1.2"/>'
        + '<text x="344" y="46" text-anchor="middle" fill="#f4d48c" font-size="18" font-weight="700">✦</text>'
        + '<text x="344" y="74" text-anchor="middle" fill="#f4d48c" font-size="11.2" font-weight="700">Spinor Mind</text>'
        + '<text x="344" y="90" text-anchor="middle" fill="#cbbba4" font-size="10">Shows strong shapes</text>'
        + "</svg>"
    )

    return {
        "pages": [
            {
                "tab": "Goal",
                "eyebrow": "How to Play Go 9×9 · Step 1 of 4",
                "title": "Claim More Territory Than Your Opponent",
                "diagram": p1_svg,
                "caption": "Stones sit on the line crossings. Enclose empty intersections with walls of your stones.",
                "lead": "Go is a contest of peaceful encirclement. Alternate placing Black and White stones on empty <strong>grid intersections</strong> to wall off more territory than your opponent.",
                "bullets": [
                    "<strong>Stones never move:</strong> Once placed, a stone stays put unless completely surrounded and captured.",
                    "<strong>Chinese (7.5 Komi) vs. Japanese (6.5 Komi):</strong> Switch rules live above the board! <em>Chinese</em> counts live stones + enclosed empty territory; <em>Japanese</em> counts empty territory + captured/dead prisoners.",
                    "<strong>Komi balances first move:</strong> White starts with <strong>+7.5</strong> (Chinese) or <strong>+6.5</strong> (Japanese) bonus points so games never tie.",
                ],
                "tipLabel": "✦ Key Insight:",
                "tip": "9×9 is the ideal board size for learning Go — full games finish in 3–5 minutes and every move counts!",
            },
            {
                "tab": "Captures",
                "eyebrow": "How to Play Go 9×9 · Step 2 of 4",
                "title": "Liberties: Surround to Capture",
                "diagram": p2_svg,
                "caption": "Connected stones share their empty adjacent intersections ('liberties'). Fill the last one to capture.",
                "lead": "Every stone or connected chain of same-color stones needs open grid lines next to it — called <strong>liberties</strong> (breaths) — to stay on the board.",
                "bullets": [
                    "<strong>Orthogonal connections only:</strong> Stones connected up, down, left, or right form one shared group (diagonals don't connect!).",
                    "<strong>Atari (1 liberty left):</strong> When a group is down to its final breath, one more enemy stone removes the entire group.",
                    "<strong>Keep your stones linked:</strong> Connected stones support each other; scattered single stones are easy to split apart and capture.",
                ],
                "tipLabel": "✦ First Rule of Survival:",
                "tip": "Don't chase captures blindly! Threatening a capture often lets you wall off big territory while your opponent scrambles to defend.",
            },
            {
                "tab": "Life & Ko",
                "eyebrow": "How to Play Go 9×9 · Step 3 of 4",
                "title": "Two Eyes, No Suicide, and the Ko Rule",
                "diagram": p3_svg,
                "caption": "A group with two separate inner spaces ('eyes') can never be captured, even if surrounded.",
                "lead": "Two simple rules prevent deadlocks and create Go's deepest beauty: <strong>no suicide</strong> and <strong>Ko</strong>.",
                "bullets": [
                    "<strong>No Suicide:</strong> You cannot drop a stone onto a point with zero liberties <em>unless</em> that placement immediately captures enemy stones.",
                    "<strong>Two Eyes = Immortal:</strong> Because suicide is forbidden, a group with <strong>two separate empty eyes</strong> can never have both filled at once.",
                    "<strong>The Ko Rule (red square):</strong> If a single stone just captured one stone, you must play elsewhere for 1 turn before recapturing back.",
                ],
                "tipKind": "warn",
                "tipLabel": "⚠ Watch Out:",
                "tip": "Never fill in your own eyes — you could accidentally doom your own group! Playing inside safe territory also wastes a turn while your opponent claims contested points elsewhere.",
            },
            {
                "tab": "Tips & UI",
                "eyebrow": "How to Play Go 9×9 · Step 4 of 4",
                "title": "How to Start & Finish a 9×9 Game",
                "diagram": p4_svg,
                "caption": "Start near the center or 3rd/4th lines, capture dead stones, then pass to score.",
                "lead": "On 9×9, the <strong>center star point (E5)</strong> and the <strong>3rd/4th lines</strong> (counting inward from the edge) balance territory with center power.",
                "bullets": [
                    "<strong>Ending &amp; Dead Stones:</strong> Capture any trapped enemy stones inside your territory <em>before</em> passing — this engine scores the live board immediately once both players click <strong>Pass Turn</strong> / <strong>Pass (End Game)</strong>.",
                    "<strong>Score vs. Captures:</strong> The top scoreboard counts <strong>Captures</strong> (no extra bonus under Chinese rules — removing enemy stones already frees area); check the <strong>Table Setup header</strong> (e.g., <em>7.5 Komi · B +3.5</em>) for the live score.",
                    "<strong>Beginner Difficulty &amp; Mind:</strong> Try <em>10 kyu</em> or <em>5 kyu</em> first (the default is <em>3 dan</em>!), and toggle <em>✦ Spinor Mind</em> to spot vital splits and enclosures.",
                ],
                "tipLabel": "✦ Opening Move Idea:",
                "tip": "E5 (the exact center dot) or C3 / G7 (the 3-3 corner points) are classic, beginner-friendly first moves on 9×9!",
            },
        ]
    }


# ===========================================================================
# 4 & 5. HEX (9x9 & 11x11)
# ===========================================================================
def _hex_tutorial(board_n: int = 9) -> Dict[str, Any]:
    # Page 1: Mini 4x4 Diamond Hex with Red N<->S winning chain!
    r_hex = 14.0
    dx = math.sqrt(3) * r_hex
    dy = 1.5 * r_hex
    ox, oy = 42.0, 32.0
    hcells = []
    red_path = {(0, 1), (1, 1), (2, 0), (2, 1), (3, 0)}
    blue_pos = {(1, 0), (1, 2), (2, 2), (3, 2)}
    for r in range(4):
        for c in range(4):
            cx = ox + c * dx + r * (dx * 0.5)
            cy = oy + r * dy
            win = (r, c) in red_path
            hcells.append(
                f'<polygon points="{_hex_pts(cx, cy, r_hex * 0.94)}" '
                f'fill="{"#5e4628" if win else "#312720"}" '
                f'stroke="{"#f4d48c" if win else "rgba(218,178,108,0.42)"}" stroke-width="{1.6 if win else 1}"/>'
            )
            if win:
                hcells.append(_disc(cx, cy, 8.6, "r", glow=True))
            elif (r, c) in blue_pos:
                hcells.append(_disc(cx, cy, 8.6, "u"))

    p1_svg = (
        '<svg viewBox="0 0 420 148" role="img" aria-label="Hex winning chain connecting Crimson North to South rails">'
        + '<line x1="30" y1="14" x2="128" y2="14" stroke="#e0484e" stroke-width="5" stroke-linecap="round"/>'
        + '<line x1="68" y1="118" x2="166" y2="118" stroke="#e0484e" stroke-width="5" stroke-linecap="round"/>'
        + '<line x1="24" y1="22" x2="62" y2="110" stroke="#3c7ee8" stroke-width="5" stroke-linecap="round"/>'
        + '<line x1="134" y1="22" x2="172" y2="110" stroke="#3c7ee8" stroke-width="5" stroke-linecap="round"/>'
        + "".join(hcells)
        + '<text x="100" y="137" text-anchor="middle" fill="#ff9e9e" font-size="10" font-weight="700">Red: Top ↔ Bottom</text>'
        + '<rect x="190" y="14" width="218" height="118" rx="11" fill="#231a13" stroke="rgba(223,182,107,0.4)"/>'
        + f'<text x="299" y="37" text-anchor="middle" fill="#f4d48c" font-family="serif" font-size="14" font-weight="700">Hex {board_n}×{board_n}: Build a Chain</text>'
        + _disc(211, 63, 8.8, "r")
        + '<text x="227" y="67" fill="#f3eadc" font-size="10.6"><tspan fill="#ff9e9e" font-weight="700">Red</tspan> links North ↔ South rails</text>'
        + _disc(211, 90, 8.8, "u")
        + '<text x="227" y="94" fill="#f3eadc" font-size="10.6"><tspan fill="#9ccbff" font-weight="700">Blue</tspan> links West ↔ East rails</text>'
        + '<text x="299" y="119" text-anchor="middle" fill="#9bf2c3" font-size="10.5" font-weight="600">Draws are mathematically impossible!</text>'
        + "</svg>"
    )

    # Page 2: TRUE 2-Cell Virtual Bridge!
    # In pointy-top hex lattice (cx = ox + c*dx + r*dx/2, cy = oy + r*dy):
    # (0,0) and (1,1) are NON-ADJACENT (distance 3*R) with exact shared empty neighbors A=(0,1) and B=(1,0)!
    rb = 19.0
    dxb = math.sqrt(3) * rb
    dyb = 1.5 * rb

    def _bxy(ox2: float, oy2: float, r: int, c: int) -> tuple[float, float]:
        return (ox2 + c * dxb + r * (dxb * 0.5), oy2 + r * dyb)

    def _bridge_cluster(ox2: float, oy2: float, intrude: bool) -> str:
        out = []
        coords = [(0, 0), (0, 1), (1, 0), (1, 1)]
        for r, c in coords:
            cx, cy = _bxy(ox2, oy2, r, c)
            is_car = (r, c) in ((0, 1), (1, 0))
            fill = "#1f4733" if (is_car and not intrude) else "#312720"
            stroke = "#5ae098" if (is_car and not intrude) else "rgba(218,178,108,0.45)"
            out.append(f'<polygon points="{_hex_pts(cx, cy, rb * 0.94)}" fill="{fill}" stroke="{stroke}" stroke-width="{1.8 if is_car else 1.2}"/>')
        c00, c11 = _bxy(ox2, oy2, 0, 0), _bxy(ox2, oy2, 1, 1)
        c01, c10 = _bxy(ox2, oy2, 0, 1), _bxy(ox2, oy2, 1, 0)
        out.append(_disc(c00[0], c00[1], 11.2, "r"))
        out.append(_disc(c11[0], c11[1], 11.2, "r"))
        if not intrude:
            out.append(f'<text x="{c01[0]:.1f}" y="{c01[1] + 4:.1f}" text-anchor="middle" fill="#9bf2c3" font-size="12" font-weight="700">A</text>')
            out.append(f'<text x="{c10[0]:.1f}" y="{c10[1] + 4:.1f}" text-anchor="middle" fill="#9bf2c3" font-size="12" font-weight="700">B</text>')
        else:
            out.append(_disc(c01[0], c01[1], 11.2, "u"))
            out.append(_disc(c10[0], c10[1], 11.2, "r", glow=True))
        return "".join(out)

    p2_svg = (
        '<svg viewBox="0 0 420 140" role="img" aria-label="Hex 2-cell virtual bridge connects two non-adjacent Red stones via A and B">'
        + '<text x="100" y="20" text-anchor="middle" fill="#f4d48c" font-size="11.8" font-weight="700">1. A 2-Cell Bridge</text>'
        + _bridge_cluster(75, 56, intrude=False)
        + '<text x="100" y="130" text-anchor="middle" fill="#cbbba4" font-size="10.2">Red stones don\'t touch — share A &amp; B</text>'
        + '<path d="M174 70 L226 70" stroke="#5ae098" stroke-width="3" stroke-linecap="round"/>'
        + '<polygon points="224,64 236,70 224,76" fill="#5ae098"/>'
        + '<text x="315" y="20" text-anchor="middle" fill="#9bf2c3" font-size="11.8" font-weight="700">2. Unbreakable Response!</text>'
        + _bridge_cluster(290, 56, intrude=True)
        + '<text x="315" y="130" text-anchor="middle" fill="#cbbba4" font-size="10.2">Blue pokes A → Red takes B &amp; links!</text>'
        + "</svg>"
    )

    # Page 3: Pie Rule (Swap) with clear 3x3 mini-rhombus mirror reflection (0,2) -> (2,0)!
    def _mini_swap_board(ox3: float, oy3: float, stone_rc: tuple[int, int], stone_col: str) -> str:
        rs = 10.2
        dxs = math.sqrt(3) * rs
        dys = 1.5 * rs
        out = []
        # Dashed main diagonal through (0,0) -> (2,2)
        x0, y0 = ox3, oy3
        x2, y2 = ox3 + 2 * dxs + 2 * (dxs * 0.5), oy3 + 2 * dys
        for r in range(3):
            for c in range(3):
                cx = ox3 + c * dxs + r * (dxs * 0.5)
                cy = oy3 + r * dys
                out.append(f'<polygon points="{_hex_pts(cx, cy, rs * 0.92)}" fill="#312720" stroke="rgba(218,178,108,0.45)" stroke-width="1"/>')
        out.append(f'<line x1="{x0 - 8:.1f}" y1="{y0 - 5:.1f}" x2="{x2 + 8:.1f}" y2="{y2 + 5:.1f}" stroke="#dfb66b" stroke-width="1.3" stroke-dasharray="3 2" opacity="0.7"/>')
        sr, sc = stone_rc
        sx = ox3 + sc * dxs + sr * (dxs * 0.5)
        sy = oy3 + sr * dys
        out.append(_disc(sx, sy, 6.8, stone_col, glow=(stone_col == "u")))
        return "".join(out)

    p3_svg = (
        '<svg viewBox="0 0 420 134" role="img" aria-label="Hex Pie Rule mirrors Red opening stone across the main diagonal into Blue stone">'
        + '<rect x="14" y="10" width="166" height="114" rx="11" fill="#231a13" stroke="#e0484e" stroke-width="1.2"/>'
        + '<text x="97" y="30" text-anchor="middle" fill="#ff9e9e" font-size="11.5" font-weight="700">Turn 1: Red Opens</text>'
        + _mini_swap_board(71, 52, (0, 2), "r")
        + '<text x="97" y="114" text-anchor="middle" fill="#cbbba4" font-size="9.8">Strong opening move?</text>'
        + '<path d="M186 67 L226 67" stroke="#f4d48c" stroke-width="2.6"/>'
        + '<polygon points="224,61 235,67 224,73" fill="#f4d48c"/>'
        + '<text x="208" y="55" text-anchor="middle" fill="#f4d48c" font-size="10.2" font-weight="700">SWAP</text>'
        + '<rect x="240" y="10" width="166" height="114" rx="11" fill="#231a13" stroke="#3c7ee8" stroke-width="1.2"/>'
        + '<text x="323" y="30" text-anchor="middle" fill="#9ccbff" font-size="11.5" font-weight="700">Turn 2: Blue Swaps!</text>'
        + _mini_swap_board(297, 52, (2, 0), "u")
        + '<text x="323" y="114" text-anchor="middle" fill="#cbbba4" font-size="9.8">Mirrored across diagonal!</text>'
        + "</svg>"
    )

    # Page 4: Strategy & Controls
    p4_svg = (
        '<svg viewBox="0 0 420 116" role="img" aria-label="Hex bridges, Swap button, and Spinor Mind overlay">'
        + '<rect x="14" y="12" width="124" height="90" rx="11" fill="#231a13" stroke="#5ae098" stroke-width="1.2"/>'
        + '<text x="76" y="45" text-anchor="middle" fill="#9bf2c3" font-size="17" font-weight="700">⬡···⬡</text>'
        + '<text x="76" y="73" text-anchor="middle" fill="#9bf2c3" font-size="11.2" font-weight="700">Jump, Don\'t Crawl</text>'
        + '<text x="76" y="89" text-anchor="middle" fill="#cbbba4" font-size="9.8">Leap ahead with bridges</text>'
        + '<rect x="148" y="12" width="124" height="90" rx="11" fill="#231a13" stroke="#dfb66b" stroke-width="1.2"/>'
        + '<rect x="164" y="28" width="92" height="24" rx="7" fill="#35271d" stroke="#dfb66b"/>'
        + '<text x="210" y="44" text-anchor="middle" fill="#f4d48c" font-size="9.6" font-weight="700">Swap (Pie Rule)</text>'
        + '<text x="210" y="73" text-anchor="middle" fill="#f4d48c" font-size="11.2" font-weight="700">Status Bar Button</text>'
        + '<text x="210" y="89" text-anchor="middle" fill="#cbbba4" font-size="9.8">Appears on Turn 2 only</text>'
        + '<rect x="282" y="12" width="124" height="90" rx="11" fill="#231a13" stroke="#dfb66b" stroke-width="1.2"/>'
        + '<text x="344" y="46" text-anchor="middle" fill="#f4d48c" font-size="18" font-weight="700">✦</text>'
        + '<text x="344" y="73" text-anchor="middle" fill="#f4d48c" font-size="11.2" font-weight="700">Spinor Mind</text>'
        + '<text x="344" y="89" text-anchor="middle" fill="#cbbba4" font-size="9.8">Highlights key bridges</text>'
        + "</svg>"
    )

    def_preset = "MoHex+" if board_n == 9 else "Expert"
    size_note = (
        "On 11×11, the wider center rewards long bridge leaps even more than 9×9!"
        if board_n >= 11
        else "On 9×9, sharp fights break out fast — the center is decided in the first 6 moves!"
    )

    return {
        "pages": [
            {
                "tab": "Goal",
                "eyebrow": f"How to Play Hex {board_n}×{board_n} · Step 1 of 4",
                "title": "Connect Your Opposite Colored Rails",
                "diagram": p1_svg,
                "caption": "Red links the top and bottom crimson rails; Blue links the left and right cobalt rails.",
                "lead": f"Hex {board_n}×{board_n} is one of the purest connection games ever invented. Take turns placing one stone on any empty hex — stones never move or get captured.",
                "bullets": [
                    "<strong>Red (First)</strong> wins by forming an unbroken chain of Red stones touching both the <strong>North and South</strong> crimson rails.",
                    "<strong>Blue (Second)</strong> wins by forming an unbroken chain touching both the <strong>West and East</strong> cobalt rails.",
                    "<strong>Zero Draws:</strong> Because your opponent's only way to stop your chain is to cut all the way across, one player is <em>guaranteed</em> to win!",
                ],
                "tipLabel": "✦ Corner Bonus:",
                "tip": "Each of the 4 corner hexes touches one Red rail AND one Blue rail — so both players can use corner cells to finish their chain!",
            },
            {
                "tab": "Bridges",
                "eyebrow": f"How to Play Hex {board_n}×{board_n} · Step 2 of 4",
                "title": "The 2-Cell Bridge: Hex's Secret Weapon",
                "diagram": p2_svg,
                "caption": "Two non-adjacent stones sharing two empty links (A & B) can never be cut apart.",
                "lead": "Beginners often place stones directly touching each other. Stronger players leap forward with <strong>bridges</strong> — two non-adjacent stones linked by two shared empty hexes.",
                "bullets": [
                    "<strong>Virtually connected:</strong> If your opponent plays inside one connecting empty hex (A), you immediately play the other (B) and seal the chain.",
                    "<strong>Faster reach:</strong> Bridges let you claim space across the center twice as fast while staying unbreakable.",
                    "<strong>Edge bridge:</strong> A stone on the 2nd row from your rail is already bridged to that rail through two empty edge hexes!",
                ],
                "tipLabel": "✦ Key Insight:",
                "tip": "Only fill in your own bridge when your opponent actually pokes one of its two empty hexes — otherwise keep leaping forward!",
            },
            {
                "tab": "Pie Rule",
                "eyebrow": f"How to Play Hex {board_n}×{board_n} · Step 3 of 4",
                "title": "The Pie Rule (Swap) Keeps Turn 1 Fair",
                "diagram": p3_svg,
                "caption": "Like splitting a pie: Red picks the first move, and Blue decides whether to claim it!",
                "lead": "Going first in Hex is a major advantage — especially near the center. To balance Turn 1, Hex includes the <strong>Pie Rule (Swap)</strong> on Turn 2.",
                "bullets": [
                    "<strong>How Swap works:</strong> Right after Red's first stone, Blue may either play normally OR click <strong>Swap (Pie Rule)</strong> in the status bar.",
                    "<strong>Mirror reflection:</strong> Clicking Swap reflects Red's opening stone across the main diagonal into Blue's color and hands the turn back to Red.",
                    "<strong>Play Blue to try it:</strong> Switch to <em>Play Blue</em> in Table Setup — whenever the AI opens strongly near the center, you can steal that move!",
                ],
                "tipLabel": "✦ Tournament Note:",
                "tip": "When playing Blue (Second), if the AI opens right near the center, click Swap (Pie Rule) to steal that opening! (In human tournaments, Red avoids dead center for the same reason.)",
            },
            {
                "tab": "Tips & UI",
                "eyebrow": f"How to Play Hex {board_n}×{board_n} · Step 4 of 4",
                "title": "Strategy & Tabletop Controls",
                "diagram": p4_svg,
                "caption": "Every strong move in Hex blocks your opponent's bridge while extending your own.",
                "lead": f"Think of Hex as a tug-of-war across the center: <strong>blocking your opponent and building your own path are the same move</strong>. {size_note}",
                "bullets": [
                    "<strong>Fight near the center first:</strong> Central stones steer both players' bridges; push toward the edges once the center is settled.",
                    "<strong>Tactical Check (+Win1/Br):</strong> Enable the <em>+Win1/Br</em> pill in Difficulty so the engine spots immediate 1-move winning connections and forced last-move blocks.",
                    f"<strong>Start Comfy &amp; Explore:</strong> Try <em>Casual</em> or <em>Amateur</em> first (default is <em>{def_preset}</em>), and toggle <em>✦ Spinor Mind</em> to see candidate percentages inside the hexes.",
                ],
                "tipLabel": "✦ Beginner Tip:",
                "tip": "Notice the two sharp (acute) corners vs. wide (obtuse) corners: fighting along the shorter diagonal connecting the wide corners (top-right to bottom-left) gives you strong leverage!",
            },
        ]
    }


# ===========================================================================
# Generic Fallback for Custom Third-Party SDK Plugins
# ===========================================================================
def _generic_tutorial(prof: Dict[str, Any]) -> Dict[str, Any]:
    disp = prof.get("gameDisplay", "Board Game")
    p1 = prof.get("p1Label", "Player 1")
    p2 = prof.get("p2Label", "Player 2")
    svg = (
        '<svg viewBox="0 0 420 112" role="img" aria-label="BoardPack tabletop controls">'
        '<rect x="20" y="14" width="380" height="84" rx="12" fill="#231a13" stroke="#dfb66b" stroke-width="1.3"/>'
        f'<text x="210" y="48" text-anchor="middle" fill="#f4d48c" font-family="serif" font-size="16" font-weight="700">{disp}</text>'
        f'<text x="210" y="74" text-anchor="middle" fill="#e4d8c4" font-size="11.5">{p1} vs {p2} · Click any highlighted legal move to play</text>'
        "</svg>"
    )
    return {
        "pages": [
            {
                "tab": "Controls",
                "eyebrow": f"How to Play {disp}",
                "title": f"Welcome to {disp}",
                "diagram": svg,
                "caption": "Use Table Setup, Difficulty, Hint, and Spinor Mind to explore the game.",
                "lead": f"Play <strong>{disp}</strong> against the embedded neural engine, switch sides, or watch AI vs AI.",
                "bullets": [
                    "<strong>Make a Move:</strong> Click any legal square or column on the board.",
                    "<strong>Learn Live:</strong> Click <em>Hint</em> or toggle <em>✦ Spinor Mind</em> to inspect the engine's top choices.",
                    "<strong>Adjust Strength:</strong> Pick a Difficulty preset or drag the MCTS Simulations slider.",
                ],
                "tipLabel": "✦ SDK Author Tip:",
                "tip": "Add a custom \"how_to_play\": \"tutorial.json\" entry to your plugin.json to supply a tailored multi-step guide!",
            }
        ]
    }


def get_game_tutorial(game: str, prof: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
    """Return the structured 4-step illustrated tutorial for any built-in game."""
    g = game.lower()
    if g == "othello":
        return _othello_tutorial()
    if g == "chess":
        return _chess_tutorial()
    if g == "go9":
        return _go9_tutorial()
    if g == "hex9":
        return _hex_tutorial(9)
    if g == "hex11":
        return _hex_tutorial(11)
    return _generic_tutorial(prof or {})
