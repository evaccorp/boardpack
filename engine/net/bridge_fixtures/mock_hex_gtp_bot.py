#!/usr/bin/env python3
"""Deterministic mock Hex GTP bot for bridge protocol testing."""

import argparse
import sys

COLS = "abcdefghijklmnopqrstuvwxyz"
SUPPORTED_COMMANDS = [
    "protocol_version",
    "name",
    "version",
    "known_command",
    "list_commands",
    "boardsize",
    "clear_board",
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


def parse_coord(coord):
    s = coord.lower()
    if len(s) < 2 or s[0] not in COLS:
        return None
    try:
        r = int(s[1:]) - 1
    except ValueError:
        return None
    c = ord(s[0]) - ord("a")
    return (r, c)


def format_coord(r, c):
    return f"{COLS[c]}{r + 1}"


def rebuild_occupied(history):
    occ = set()
    for _, vertex in history:
        v = vertex.lower()
        if v in ("swap-pieces", "swap"):
            occ = {(c, r) for (r, c) in occ}
        elif v not in ("pass", "resign"):
            rc = parse_coord(v)
            if rc is not None:
                occ.add(rc)
    return occ


def pick_move(size, occupied):
    for i in range(size):
        if (i, i) not in occupied:
            return format_coord(i, i)
    for r in range(size):
        for c in range(size):
            if (r, c) not in occupied:
                return format_coord(r, c)
    return "resign"


def main():
    parser = argparse.ArgumentParser(description="Mock Hex GTP bot")
    parser.add_argument("--swap", action="store_true", help="Return swap-pieces on ply 1")
    parser.add_argument("--move", default=None, help="Override genmove coordinate")
    args = parser.parse_args()

    size = 11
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
            respond(cmd_id, "MockHexGTP")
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
        elif cmd == "play":
            if len(cargs) >= 2:
                color, vertex = cargs[0].lower(), cargs[1].lower()
                history.append((color, vertex))
                if vertex in ("swap-pieces", "swap"):
                    occupied = {(c, r) for (r, c) in occupied}
                elif vertex not in ("pass", "resign"):
                    rc = parse_coord(vertex)
                    if rc is not None:
                        occupied.add(rc)
                respond(cmd_id)
            else:
                error(cmd_id, "invalid syntax")
        elif cmd == "genmove":
            color = cargs[0].lower() if cargs else "black"
            if args.move is not None:
                move = args.move
            elif args.swap and len(history) == 1:
                move = "swap-pieces"
            else:
                move = pick_move(size, occupied)
            mv_low = move.lower()
            history.append((color, mv_low))
            if mv_low in ("swap-pieces", "swap"):
                occupied = {(c, r) for (r, c) in occupied}
            elif mv_low not in ("pass", "resign"):
                rc = parse_coord(mv_low)
                if rc is not None:
                    occupied.add(rc)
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
