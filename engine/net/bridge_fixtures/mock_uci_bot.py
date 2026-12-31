#!/usr/bin/env python3
"""Deterministic mock Chess UCI bot for bridge protocol testing."""

import argparse
import sys

OPENING_MOVES = ["e2e4", "e7e5", "g1f3", "b8c6", "f1b5", "a7a6", "e1g1"]


def emit(line):
    sys.stdout.write(line + "\n")
    sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser(description="Mock Chess UCI bot")
    parser.add_argument("--move", default=None, help="Override bestmove with this UCI move")
    args = parser.parse_args()

    moves = []

    for raw in sys.stdin:
        line = raw.strip()
        if not line:
            continue
        parts = line.split()
        cmd = parts[0]

        if cmd == "uci":
            emit("id name MockUCI")
            emit("id author BoardPack")
            emit("uciok")
        elif cmd == "isready":
            emit("readyok")
        elif cmd == "ucinewgame":
            moves = []
        elif cmd == "position":
            moves = []
            if "moves" in parts:
                idx = parts.index("moves")
                moves = parts[idx + 1 :]
        elif cmd == "go":
            if args.move is not None:
                best = args.move
            elif len(moves) < len(OPENING_MOVES):
                best = OPENING_MOVES[len(moves)]
            else:
                best = "0000"
            emit(f"info depth 1 score cp 15 pv {best}")
            emit(f"bestmove {best}")
        elif cmd == "stop":
            pass
        elif cmd == "setoption":
            pass
        elif cmd == "quit":
            break


if __name__ == "__main__":
    main()
