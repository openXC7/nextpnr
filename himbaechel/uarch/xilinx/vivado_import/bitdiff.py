#!/usr/bin/env python3
"""Attribute bitstream bits to the nets unrouted one by one (a differential fuzz).

    bitdiff.py <tilegrid.json> <steps.txt> <step01.diff> <step02.diff> ... > report

Each .diff has "-bit_<frame>_<word>_<bit>" for a bit set before step k and clear after it, "+bit_..." for the
reverse: comm of consecutive bitread -y -z dumps (fixed-width, so sorted text is sorted bits).
steps.txt (from fuzz.tcl) has "<k>\\t<net>\\t<pips of the net in the tiles of interest>" per step.
For step k it prints the bits that differ between step k-1 and step k (cleared: the net's route used them;
set: a default its route had cleared), each as <tile>:<frame offset>_<bit offset> for every tile whose
frame range holds it, so a bit outside any listed tile shows which neighbour carries it.
"""
import json
import sys
from collections import defaultdict


def main():
    grid = json.load(open(sys.argv[1]))
    steps = [l.rstrip("\n").split("\t") for l in open(sys.argv[2]) if l.strip()]
    files = sys.argv[3:]
    # frame base -> [(tile, frames, word offset, words)]
    by_base = defaultdict(list)
    for name, t in grid.items():
        for blk, b in t.get("bits", {}).items():
            if blk != "CLB_IO_CLK":
                continue
            by_base[int(b["baseaddr"], 16)].append((name, b["frames"], b["offset"], b["words"]))
    bases = sorted(by_base)

    def where(fr, w, b):
        hits = []
        for base in bases:
            if base > fr:
                break
            for name, frames, off, words in by_base[base]:
                if base <= fr < base + frames and off <= w < off + words:
                    hits.append(f"{name}:{fr - base:02d}_{(w - off) * 32 + b}")
        return hits or [f"(no tile) {fr:08x}_{w}_{b}"]

    for k, path in enumerate(files, 1):
        step = steps[k - 1] if k - 1 < len(steps) else [str(k), "?", ""]
        print(f"== step {step[0]} {step[1]}")
        print(f"   pips: {step[2] if len(step) > 2 else ''}")
        for line in open(path):
            line = line.strip()
            if not line:
                continue
            sign, bit = line[0], line[1:]
            _, fr, w, b = bit.split("_")
            print(f"   {sign} {' '.join(where(int(fr, 16), int(w), int(b)))}")

if __name__ == "__main__":
    main()
