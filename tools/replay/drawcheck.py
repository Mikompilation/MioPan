#!/usr/bin/env python3
"""Name what MIOPAN_DRAW_CHECK found, and leave out what is meant to change.

    drawcheck.py report.txt [more.txt ...] --exe build/MioPan/MioPan.exe

Variables are listed by symbol with how many ticks they changed in, out of how
many were checked.  Exit code 1 if anything is left.  Needs nm on the path.
"""

import argparse
import bisect
import collections
import re
import subprocess
import sys

# Written afresh by everything drawn, or the host's own: not the game's state.
SCRATCH = [
    r"^\(anonymous namespace\)::", r"^guard variable", r"^SDL_", r"^g_ahead", r"^(ene|fly)_forecast", r"^mot_held",  # the port's own
    r"^s_(field|vblank)_", r"^g_(sceScratchpad|gs_frame_metrics)",
    # packets being built, and the registers they are built for
    r"^draw_env_", r"^s_(fallbackPacketBuffer|DefaultPacketBuffer|pPacketCurrent)",
    r"^s_(iRefTagCount|packetSetRegister|RenderTarget|blend_matrix[01])",
    r"^g2d_screen_page", r"^old_tag_buf", r"^LocalCopyLto[BL]\(", r"^pk2d_wrk",
    # graph3d: set up again for every model
    r"^s_(Camera|avBB|matCull|matIP|aLight|Light|vDirection|Vu1\w+|lm\w+)",
    r"^s_(matVu0_4567|pPostVUVN\w*|ppuhVUVN|pSGDTop|pCoordBase|pMatOld)",
    r"^s_(stackpProjectModel|pHostReceiverLocalWorld|LightManage|cachedPost\w+)",
    r"^(ccahe|save_tri2_pointer|m_start|m_end|MapPutNowDraw)",
    # arrays a function fills before it reads them
    r"^MakePartsDeformPacket\(", r"^MapSkyBlockPoly\(", r"::efzsort$",
    # the C library's number formatting, and two one-time notes
    r"^(freelist|private_mem|pmem_next)$", r"^previous_tri2_prim$", r"::s_iLines$",
]

# The two 2D packet buffers (g2d_draw.c, idx_now).  What follows them are the
# effect work areas, which hold pictures kept for later and must not change.
# Before them, what a 3D packet points at: matrices written for each draw
# (PRE_PACKET3D_ADDR, system.h).
SCRATCH_RAM = ((0x01E79B00, 0x01E89B00), (0x01A91B00, 0x01AA1500))


def symbols(exe):
    table = []
    out = subprocess.run(["nm", "-n", "-C", exe], capture_output=True, text=True,
                         check=True).stdout
    base = None
    for line in out.splitlines():
        found = re.match(r"([0-9a-f]+) (\w) (.+)", line)
        if not found:
            continue
        address, kind, name = int(found[1], 16), found[2], found[3]
        if name == "__ImageBase" or name == "__image_base__":
            base = address
        if kind in "bBdD" and not name.startswith("."):
            table.append((address, name))
    base = base if base is not None else 0x140000000
    return [(address - base, name) for address, name in table]


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("reports", nargs="+")
    parser.add_argument("--exe", required=True)
    parser.add_argument("--scratch", help="file of more patterns to leave out")
    args = parser.parse_args()

    patterns = list(SCRATCH)
    if args.scratch:
        with open(args.scratch, encoding="utf-8") as extra:
            for line in extra:
                line = line.split("#")[0].strip()
                if line:
                    patterns.append(line)
    skip = re.compile("|".join(patterns))

    table = symbols(args.exe)
    starts = [address for address, _ in table]
    ticks = 0
    memory = collections.defaultdict(lambda: [0, 0, set()])
    draws = collections.Counter()
    ram = collections.Counter()
    for path in args.reports:
        with open(path, encoding="utf-8") as report:
            for line in report:
                cells = line.rstrip("\n").split("\t")
                if cells[0] == "ticks":
                    ticks += int(cells[1])
                elif cells[0] == "mem":
                    at = bisect.bisect_right(starts, int(cells[1], 16)) - 1
                    start, name = table[at]
                    if skip.search(name):
                        continue
                    entry = memory[name]
                    entry[0] = max(entry[0], int(cells[2]))
                    entry[1] += 1
                    entry[2].add(int(cells[1], 16) - start)
                elif cells[0] == "ram":
                    if not any(low <= int(cells[1], 16) < high for low, high in SCRATCH_RAM):
                        ram[int(cells[1], 16)] += int(cells[2])
                elif cells[0] == "draw":
                    draws[cells[1]] += int(cells[2])

    print(f"{ticks} ticks in between checked")
    print(f"{len(memory)} variables changed by drawing")
    for name, (count, _, offsets) in sorted(memory.items(), key=lambda e: -e[1][0]):
        where = ",".join(hex(o) for o in sorted(offsets)[:6])
        print(f"  {count:6}  {name}  +{where}{'...' if len(offsets) > 6 else ''}")
    # Runs of neighbouring 256-byte lines, as one.
    print(f"{len(ram)} lines of emulated RAM changed")
    runs = []
    for address in sorted(ram):
        if runs and address - runs[-1][1] <= 0x1000:
            runs[-1][1] = address
            runs[-1][2] += ram[address]
        else:
            runs.append([address, address, ram[address]])
    for first, last, count in sorted(runs, key=lambda run: -run[2])[:30]:
        print(f"  {count:6}  {first:#010x}..{last + 0xff:#010x}")
    print(f"{len(draws)} kinds of draw differ")
    for what, count in draws.most_common(60):
        print(f"  {count:6}  {what}")
    return 1 if memory or draws or ram else 0


if __name__ == "__main__":
    sys.exit(main())
