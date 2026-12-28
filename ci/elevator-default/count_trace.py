#!/usr/bin/env python3
"""Count function-graph calls of blk_mq_quiesce_queue under elevator_set_default.

Reads a trace on stdin and prints three lines:

    set_default N
    quiesce_under N
    quiesce_outside N

A call is under elevator_set_default when that function is still open on the
graph stack. A leaf line is "name();" and an open line is "name() {".
"""

from __future__ import annotations

import re
import sys

OPEN = re.compile(r"\|\s*([A-Za-z0-9_.]+)\(\)\s*\{")
LEAF = re.compile(r"\|\s*([A-Za-z0-9_.]+)\(\)\s*;")
CLOSE = re.compile(r"\|\s*\}")


def base_name(symbol: str) -> str:
    return symbol.split(".", 1)[0]


def count_trace(text: str) -> dict[str, int]:
    stack: list[str] = []
    set_default = 0
    under = 0
    outside = 0
    for line in text.splitlines():
        opened = OPEN.search(line)
        if opened:
            name = base_name(opened.group(1))
            if name == "elevator_set_default":
                set_default += 1
            if name == "blk_mq_quiesce_queue":
                if "elevator_set_default" in stack:
                    under += 1
                else:
                    outside += 1
            stack.append(name)
            continue
        leaf = LEAF.search(line)
        if leaf:
            name = base_name(leaf.group(1))
            if name == "elevator_set_default":
                set_default += 1
            if name == "blk_mq_quiesce_queue":
                if "elevator_set_default" in stack:
                    under += 1
                else:
                    outside += 1
            continue
        if CLOSE.search(line) and stack:
            stack.pop()
    return {
        "set_default": set_default,
        "quiesce_under": under,
        "quiesce_outside": outside,
    }


def main() -> int:
    counted = count_trace(sys.stdin.read())
    print(f"set_default {counted['set_default']}")
    print(f"quiesce_under {counted['quiesce_under']}")
    print(f"quiesce_outside {counted['quiesce_outside']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
