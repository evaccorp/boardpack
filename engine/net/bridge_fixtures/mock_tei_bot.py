#!/usr/bin/env python3
"""Deterministic mock Tak TEI bot for bridge protocol testing."""

import argparse
import re
import sys

FILES = "abcdefgh"
PLACE_RE = re.compile(r"^[FSC]?([a-h][1-8])$")
SLIDE_RE = re.compile(r"^(\d*)([a-h][1-8])([+\-<>])(\d*)$")


def emit(line):
    sys.stdout.write(line + "\n")
    sys.stdout.flush()


def track_occupied(moves, size):
    occ = set()
    for mv in moves:
        m = PLACE_RE.match(mv)
        if m:
            occ.add(m.group(1))
            continue
        sm = SLIDE_RE.match(mv)
        if sm:
            sq = sm.group(2)
            direction = sm.group(3)
            drops_str = sm.group(4)
            col = ord(sq[0]) - ord("a")
            row = int(sq[1]) - 1
            dx, dy = {"+": (0, 1), "-": (0, -1), ">": (1, 0), "<": (-1, 0)}[direction]
            steps = len(drops_str) if drops_str else 1
            for s in range(1, steps + 1):
                nc, nr = col + dx * s, row + dy * s
                if 0 <= nc < size and 0 <= nr < size:
                    occ.add(f"{FILES[nc]}{nr + 1}")
    return occ


def pick_move(size, occupied):
    for r in range(1, size + 1):
        for c in range(size):
            sq = f"{FILES[c]}{r}"
            if sq not in occupied:
                return sq
    return "a1"


def main():
    parser = argparse.ArgumentParser(description="Mock Tak TEI bot")
    parser.add_argument("--move", default=None, help="Override bestmove with this PTN move")
    args = parser.parse_args()

    size = 5
    moves = []

    for raw in sys.stdin:
        line = raw.strip()
        if not line:
            continue
        parts = line.split()
        cmd = parts[0]

        if cmd == "tei":
            emit("id name MockTEI")
            emit("id author BoardPack")
            emit("teiok")
        elif cmd == "isready":
            emit("readyok")
        elif cmd == "teinewgame":
            if len(parts) >= 2 and parts[1].isdigit():
                size = max(3, min(8, int(parts[1])))
            moves = []
        elif cmd == "position":
            moves = []
            if "moves" in parts:
                idx = parts.index("moves")
                moves = parts[idx + 1 :]
        elif cmd == "go":
            if args.move is not None:
                best = args.move
            else:
                occupied = track_occupied(moves, size)
                best = pick_move(size, occupied)
            emit(f"info depth 1 pv {best}")
            emit(f"bestmove {best}")
        elif cmd == "stop":
            pass
        elif cmd == "setoption":
            pass
        elif cmd == "quit":
            break


if __name__ == "__main__":
    main()
