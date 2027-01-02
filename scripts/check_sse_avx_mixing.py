#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Fails for a loop that goes back and forth between SSE and AVX instructions.

MSVC makes such code of some byte loops, for processors with AVX-512. An Intel processor pays some
hundred cycles for each change: a loop of our tests took 80 times as long on a Xeon, and on an AMD
processor nothing shows.

    dumpbin /disasm /nologo /out:satellite.asm satellite.exe
    python scripts/check_sse_avx_mixing.py satellite.asm
"""
import re
import sys
from bisect import bisect_left
from collections.abc import Iterable, Iterator
from typing import NamedTuple

# "  0000000140013690: 48 8D 50 04        lea         rdx,[rax+4]"
INSTRUCTION = re.compile(r"  ([0-9A-F]{16}): (?:[0-9A-F]{2} )+ *([a-z]\w*) *(.*)")
WIDE = re.compile(r"\b[yz]mm\d")
TARGET = re.compile(r"[0-9A-F]{16}$")


class Step(NamedTuple):
    address: int
    name: str
    operands: str


def functions(listing: Iterable[str]) -> Iterator[tuple[str, list[Step]]]:
    """Each function's name and its instructions."""
    name, steps = "", []
    for line in listing:
        if line.rstrip().endswith(":") and not line[0].isspace():
            if name:
                yield name, steps
            name, steps = line.rstrip()[:-1], []
        elif found := INSTRUCTION.match(line):
            steps.append(Step(int(found[1], 16), found[2], found[3].strip()))
    if name:
        yield name, steps


def mixed(steps: list[Step]) -> set[int]:
    """The SSE instructions that find the registers' upper halves in use, one step after another."""
    upper_in_use = False
    found = set()
    for step in steps:
        # What follows a jump is come to from elsewhere, and from where is not looked into.
        if step.name in {"vzeroupper", "vzeroall", "jmp", "ret"}:
            upper_in_use = False
        elif step.name.startswith("v"):
            upper_in_use = upper_in_use or bool(WIDE.search(step.operands))
        elif upper_in_use and "xmm" in step.operands:
            found.add(step.address)
    return found


def mixed_in_loops(steps: list[Step]) -> int:
    """How many SSE instructions of a loop find the registers' upper halves in use."""
    if not any(WIDE.search(step.operands) for step in steps):
        return 0
    found = set()
    straight = mixed(steps)
    addresses = [step.address for step in steps]
    for i, end in enumerate(steps):
        if end.name.startswith("j") and TARGET.match(end.operands):
            body = steps[bisect_left(addresses, int(end.operands, 16)) : i]
            # Twice around, for what comes first in a loop comes after its end as well.
            found |= mixed(body + body) | straight & {step.address for step in body}
    return len(found)


def check(listing: Iterable[str]) -> list[str]:
    known = dict(functions(listing))
    if not known:
        return ["no function has a name: dumpbin finds them in the program's .pdb"]
    if not any(known.values()):
        return ["no line reads as an instruction: dumpbin writes them in another way"]
    counts = {name: mixed_in_loops(steps) for name, steps in known.items()}
    return [
        f"{name}: {count} SSE instructions in a loop, between AVX ones and without vzeroupper"
        for name, count in counts.items()
        if count
    ]


def self_test() -> None:
    def listing(*lines: str) -> list[str]:
        start = 0x140001000
        return ["f:"] + [f"  {start + 4 * i:016X}: 90 90  {line}" for i, line in enumerate(lines)]

    wide = "vpmullw     ymm1,ymm1,ymm0"
    narrow = "paddb       xmm3,xmm0"
    back = "jb          0000000140001000"
    assert len(check(listing(wide, narrow, back))) == 1
    assert len(check(listing(narrow, wide, back))) == 1  # the second time around
    assert len(check(listing(narrow, wide, back.replace("jb ", "jmp")))) == 1
    assert check(listing(narrow, wide, "vzeroupper", back)) == []
    assert check(listing(narrow, wide, "ret")) == []
    forth = "jb          0000000140001008"  # to the third instruction, a loop without the first two
    assert len(check(listing("nop", wide, narrow, forth))) == 1
    assert check(listing("nop", narrow, wide, forth)) == []
    assert check(listing(wide, "vzeroupper", narrow, back)) == []
    assert check(listing(wide, "vpaddb      xmm3,xmm3,xmm0", back)) == []
    assert check(listing(wide, narrow, "ret")) == []  # once is no loop
    assert check(listing(wide, "jmp         0000000140002000", narrow, back)) == []
    assert check([listing(wide)[1]]) != []  # nothing has a name
    assert check(["f:", "  140001000 C5 F5 D5 C8 vpmullw ymm1,ymm1,ymm0"]) != []  # nothing is read


def main(arguments: list[str]) -> int:
    if arguments == ["--self-test"]:
        self_test()
        print("check_sse_avx_mixing.py --self-test: OK")
        return 0
    if len(arguments) != 1:
        print(__doc__, file=sys.stderr)
        return 2
    with open(arguments[0], encoding="utf-8", errors="replace") as listing:
        errors = check(listing)
    print("\n".join(errors) if errors else "no loop goes back and forth between SSE and AVX")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
