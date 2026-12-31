#!/usr/bin/env python3
"""Deterministic mock Othello GTP bot for bridge protocol testing."""

import argparse
import sys

COLS = "abcdefgh"
DIRS = [(-1, -1), (-1, 0), (-1, 1), (0, -1), (0, 1), (1, -1), (1, 0), (1, 1)]
PREFERRED = ["d3", "c4", "f5", "e6"]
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


def initial_board():
    board = [[0] * 8 for _ in range(8)]
    board[3][3] = 2  # d4 white
    board[3][4] = 1  # e4 black
    board[4][3] = 1  # d5 black
    board[4][4] = 2  # e5 white
    return board


def copy_board(board):
    return [row[:] for row in board]


def parse_color(token):
    t = token.lower()
    if t in ("b", "black"):
        return 1
    if t in ("w", "white"):
        return 2
    return None


def parse_coord(coord):
    s = coord.lower()
    if len(s) != 2 or s[0] not in COLS or s[1] not in "12345678":
        return None
    return int(s[1]) - 1, ord(s[0]) - ord("a")


def format_coord(r, c):
    return f"{COLS[c]}{r + 1}"


def flips_for_move(board, r, c, player):
    if board[r][c] != 0:
        return []
    opp = 3 - player
    total = []
    for dr, dc in DIRS:
        line = []
        nr, nc = r + dr, c + dc
        while 0 <= nr < 8 and 0 <= nc < 8 and board[nr][nc] == opp:
            line.append((nr, nc))
            nr += dr
            nc += dc
        if line and 0 <= nr < 8 and 0 <= nc < 8 and board[nr][nc] == player:
            total.extend(line)
    return total


def apply_move(board, r, c, player):
    flipped = flips_for_move(board, r, c, player)
    board[r][c] = player
    for fr, fc in flipped:
        board[fr][fc] = player


def pick_move(board, player):
    for coord in PREFERRED:
        rc = parse_coord(coord)
        if rc is not None and flips_for_move(board, rc[0], rc[1], player):
            return coord
    for r in range(8):
        for c in range(8):
            if flips_for_move(board, r, c, player):
                return format_coord(r, c)
    return "pass"


def main():
    parser = argparse.ArgumentParser(description="Mock Othello GTP bot")
    parser.add_argument("--move", default=None, help="Override genmove coordinate")
    args = parser.parse_args()

    board = initial_board()
    snapshots = []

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
            respond(cmd_id, "MockOthelloGTP")
        elif cmd == "version":
            respond(cmd_id, "1.0")
        elif cmd == "list_commands":
            respond(cmd_id, "\n".join(SUPPORTED_COMMANDS))
        elif cmd == "known_command":
            known = "true" if (cargs and cargs[0].lower() in SUPPORTED_COMMANDS) else "false"
            respond(cmd_id, known)
        elif cmd == "boardsize":
            if cargs and cargs[0] == "8":
                board = initial_board()
                snapshots = []
                respond(cmd_id)
            else:
                error(cmd_id, "unacceptable size")
        elif cmd == "clear_board":
            board = initial_board()
            snapshots = []
            respond(cmd_id)
        elif cmd == "play":
            if len(cargs) >= 2:
                player = parse_color(cargs[0])
                coord = cargs[1].lower()
                if player is None:
                    error(cmd_id, "invalid color")
                    continue
                snapshots.append(copy_board(board))
                if coord not in ("pass", "ps", "resign"):
                    rc = parse_coord(coord)
                    if rc is not None:
                        apply_move(board, rc[0], rc[1], player)
                respond(cmd_id)
            else:
                error(cmd_id, "invalid syntax")
        elif cmd == "genmove":
            player = parse_color(cargs[0]) if cargs else 1
            if player is None:
                error(cmd_id, "invalid color")
                continue
            snapshots.append(copy_board(board))
            if args.move is not None:
                move = args.move
            else:
                move = pick_move(board, player)
            mv_low = move.lower()
            if mv_low not in ("pass", "ps", "resign"):
                rc = parse_coord(mv_low)
                if rc is not None:
                    apply_move(board, rc[0], rc[1], player)
            respond(cmd_id, move)
        elif cmd == "undo":
            if snapshots:
                board = snapshots.pop()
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
