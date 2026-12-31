#!/usr/bin/env python3
"""Deterministic mock BoardPack NDJSON bot for bridge protocol testing."""

import argparse
import json
import sys
import time


def emit(obj):
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser(description="Mock BoardPack NDJSON bot")
    parser.add_argument("--illegal", action="store_true", help="Emit illegal moveId 999999 on think")
    parser.add_argument("--crash", action="store_true", help="Exit with code 1 on think")
    parser.add_argument("--delay-ms", type=int, default=0, help="Sleep N ms before responding to think")
    parser.add_argument("--resign", action="store_true", help="Emit resign message on think")
    args = parser.parse_args()

    for raw in sys.stdin:
        line = raw.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except json.JSONDecodeError:
            continue
        if not isinstance(msg, dict):
            continue

        msg_type = msg.get("type")
        if msg_type == "quit":
            break
        if msg_type in ("init", "sync", "game_over", "error"):
            continue
        if msg_type == "think":
            if args.delay_ms > 0:
                time.sleep(args.delay_ms / 1000.0)
            if args.crash:
                sys.exit(1)
            req_id = msg.get("reqId")
            if args.resign:
                emit({"type": "resign", "reqId": req_id})
            elif args.illegal:
                emit({"type": "move", "reqId": req_id, "moveId": 999999, "info": "mock illegal"})
            else:
                legal = msg.get("legalMoves") or []
                if legal:
                    emit({"type": "move", "reqId": req_id, "moveId": legal[0], "info": "mock"})
                else:
                    emit({"type": "resign", "reqId": req_id})


if __name__ == "__main__":
    main()
