#!/usr/bin/env python3
"""Deterministic mock Go GTP bot for bridge protocol testing."""

import argparse
import sys

COLS = "ABCDEFGHJKLMNOPQRST"
PREFERRED = [
    "C3", "D4", "C4", "D3", "E5", "F6", "G7",
    "E3", "F3", "C5", "D5", "E4", "F4", "C6", "D6", "E6", "F5",
]
SUPPORTED_COMMANDS = [
    "protocol_version",
    "name",
    "version",
    "known_command",
    "list_commands",
    "boardsize",
    "clear_board",
    "komi",
    "kgs-rules",
    "time_settings",
    "time_left",
    "play",
    "genmove",
    "undo",
    "quit",
]


def respond(cmd_id, text=""):
    prefix = f"={cmd_id}" if cmd_id is not None else "="
    if text:
        sys.stdout.write(f"{prefix} {text}\n\n")
    else:
        sys.stdout.write(f"{prefix}\n\n")
    sys.stdout.flush()


def error(cmd_id, text):
    prefix = f"?{cmd_id}" if cmd_id is not None else "?"
    sys.stdout.write(f"{prefix} {text}\n\n")
    sys.stdout.flush()


def in_bounds(vertex, size):
    if len(vertex) < 2:
        return False
    col_ch = vertex[0].upper()
    if col_ch not in COLS[:size]:
        return False
    try:
        rank = int(vertex[1:])
    except ValueError:
        return False
    return 1 <= rank <= size


def pick_move(size, occupied):
    for v in PREFERRED:
        if in_bounds(v, size) and v not in occupied:
            return v
    for r in range(1, size + 1):
        for c in range(size):
            v = f"{COLS[c]}{r}"
            if v not in occupied:
                return v
    return "pass"


def rebuild_occupied(history):
    occ = set()
    for _, v in history:
        vu = v.upper()
        if vu not in ("PASS", "RESIGN"):
            occ.add(vu)
    return occ


def main():
    parser = argparse.ArgumentParser(description="Mock Go GTP bot")
    parser.add_argument("--move", default=None, help="Override genmove vertex")
    parser.add_argument("--pass-after", type=int, default=None, help="Return pass once N moves have been played")
    args = parser.parse_args()

    size = 9
    komi = 7.5
    rules = "chinese"
    history = []
    occupied = set()

    for raw in sys.stdin:
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        cmd_id = None
        if parts[0].isdigit():
            cmd_id = parts[0]
            parts = parts[1:]
        if not parts:
            continue

        cmd = parts[0].lower()
        cargs = parts[1:]

        if cmd == "protocol_version":
            respond(cmd_id, "2")
        elif cmd == "name":
            respond(cmd_id, "MockGTP")
        elif cmd == "version":
            respond(cmd_id, "1.0")
        elif cmd == "list_commands":
            respond(cmd_id, "\n".join(SUPPORTED_COMMANDS))
        elif cmd == "known_command":
            known = "true" if (cargs and cargs[0].lower() in SUPPORTED_COMMANDS) else "false"
            respond(cmd_id, known)
        elif cmd == "boardsize":
            if cargs and cargs[0].isdigit():
                size = max(1, min(19, int(cargs[0])))
                history = []
                occupied = set()
                respond(cmd_id)
            else:
                error(cmd_id, "unacceptable size")
        elif cmd == "clear_board":
            history = []
            occupied = set()
            respond(cmd_id)
        elif cmd == "komi":
            if cargs:
                try:
                    komi = float(cargs[0])
                except ValueError:
                    error(cmd_id, "komi not a float")
                    continue
            respond(cmd_id)
        elif cmd == "kgs-rules":
            if cargs:
                rules = cargs[0].lower()
            respond(cmd_id)
        elif cmd in ("time_settings", "time_left"):
            respond(cmd_id)
        elif cmd == "play":
            if len(cargs) >= 2:
                color, vertex = cargs[0].upper(), cargs[1].upper()
                history.append((color, vertex))
                if vertex not in ("PASS", "RESIGN"):
                    occupied.add(vertex)
                respond(cmd_id)
            else:
                error(cmd_id, "invalid syntax")
        elif cmd == "genmove":
            color = cargs[0].upper() if cargs else "B"
            if args.move is not None:
                move = args.move
            elif args.pass_after is not None and len(history) >= args.pass_after:
                move = "pass"
            else:
                move = pick_move(size, occupied)
            history.append((color, move.upper()))
            if move.upper() not in ("PASS", "RESIGN"):
                occupied.add(move.upper())
            respond(cmd_id, move)
        elif cmd == "undo":
            if history:
                history.pop()
                occupied = rebuild_occupied(history)
                respond(cmd_id)
            else:
                error(cmd_id, "cannot undo")
        elif cmd == "quit":
            respond(cmd_id)
            break
        else:
            error(cmd_id, "unknown command")


if __name__ == "__main__":
    main()
