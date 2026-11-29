#!/usr/bin/env python3
"""(AI-assisted) Offline study of a PS4SX2 VU1 recompiler dump (vu1dump-N.bin, see OrbisVU1Dump in
pcsx2/x86/microVU.cpp) against the hot routines of the same session's log.

For every hot VU1 start PC ("VU1 microcode work item" / "VU1 program work item" lines, or --pc), it
picks the program the dump's micro memory currently matches (else the most recently used one), and
for each of its blocks prints the VU1 instructions next to the x86 code microVU emitted, with counts by
kind of x86 instruction. A summary weighs routines by their share of VU1 cycles.

usage: vu1dump.py DUMP [--log PCSX2-vm-boot.log] [--pc 0238 ...] [--top N] [--out listing.txt]
"""
import argparse
import collections
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
VU1DIS = HERE / "vu1dis"


class Program:
    __slots__ = ("start", "idx", "ranges", "data", "blocks", "order")


def parse(path):
    b = Path(path).read_bytes()
    o = 0

    def take(n):
        nonlocal o
        v = b[o:o + n]
        if len(v) != n:
            raise ValueError("truncated dump at %d" % o)
        o += n
        return v

    def u32():
        return struct.unpack("<I", take(4))[0]

    def s32():
        return struct.unpack("<i", take(4))[0]

    def u64():
        return struct.unpack("<Q", take(8))[0]

    if take(8) != b"VU1DUMP1":
        raise ValueError("not a VU1DUMP1 file")
    version = u32()
    u32()
    cycles, runs = u64(), u64()
    micro = take(0x4000)
    mem = take(0x4000)
    base, used = u64(), u64()
    code = take(used)
    progs = []
    for order in range(u32()):
        p = Program()
        p.start = u32() * 8  # stored as start_pc / 8
        p.idx = u32()
        p.ranges = [(s32(), s32()) for _ in range(u32())]
        p.data = take(0x4000)
        p.blocks = [(u32(), u64()) for _ in range(u32())]
        p.order = order
        progs.append(p)
    return dict(version=version, cycles=cycles, runs=runs, micro=micro, mem=mem, base=base, code=code, progs=progs)


def matches(p, micro):
    return all(p.data[s:e] == micro[s:e] for s, e in p.ranges if 0 <= s < e)


def vu_listing(data):
    out = subprocess.run([str(VU1DIS)], input=data, capture_output=True, check=True).stdout.decode()
    lines = {}
    for line in out.splitlines():
        pc = int(line[:4], 16)
        lines[pc] = line
    return lines


def vu_block_pcs(data, pc, limit=512):
    """PCs of a microVU block: until a branch (plus its delay slot) or an E-bit (plus the next pair)."""
    pcs = []
    stop_after = None
    while pc < 0x4000 and len(pcs) < limit:
        lo, up = struct.unpack_from("<II", data, pc)
        pcs.append(pc)
        if stop_after is not None and pc >= stop_after:
            break
        is_loi = bool(up & 0x80000000)
        op = (lo >> 25) & 0x7F
        branch = not is_loi and op in (0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F)
        if (up & 0x40000000) or branch:
            stop_after = pc + 8
        pc += 8
    return pcs


X86_KINDS = [
    ("nop", re.compile(r"^(nop|xchg\s+ax,\s*ax|data16)")),
    ("clamp", re.compile(r"^v?(min|max)(ps|ss)\s+xmm\d+,.*PTR \[(rip|0x)")),
    ("minmax", re.compile(r"^v?(min|max)(ps|ss)\b")),
    ("fp_math", re.compile(r"^v?(add|sub|mul|div|sqrt|rsqrt|rcp)(ps|ss)\b")),
    ("shuffle", re.compile(r"^v?(shufps|pshufd|insertps|blendps|blendvps|movlhps|movhlps|unpck[lh]ps|pshuflw|pshufhw|palignr|movsldup|movshdup|extractps|pinsrd|pextrd)\b")),
    ("vec_store", re.compile(r"^v?(movaps|movups|movdqa|movdqu|movd|movq|movss|movlps|movhps)\s+\w+ PTR \[.*\],\s*xmm")),
    ("vec_load", re.compile(r"^v?(movaps|movups|movdqa|movdqu|movd|movq|movss|movlps|movhps)\s+xmm\d+,\s*\w+ PTR \[")),
    ("vec_move", re.compile(r"^v?(movaps|movups|movdqa|movss|movd|movq)\s+(xmm\d+|e?r?\w+),\s*(xmm\d+|e?r?\w+)$")),
    ("flags", re.compile(r"^v?(movmskps|pmovmskb|ptest|cmp\w*ps|cmp\w*ss|pcmp\w+|andn?ps|orps|xorps|pand\w*|por|pxor|psrld|pslld|psrad)\b")),
    ("call", re.compile(r"^call\b")),
    ("branch", re.compile(r"^(j\w+|ret)\b")),
    ("gpr_mem", re.compile(r"^\w+\s+.*PTR \[")),
    ("gpr", re.compile(r"^\w+")),
]


def classify(ins):
    for name, rx in X86_KINDS:
        if rx.search(ins):
            return name
    return "other"


def x86_listing(code, base, start, end):
    with tempfile.NamedTemporaryFile(suffix=".bin") as f:
        f.write(code)
        f.flush()
        out = subprocess.run(["objdump", "-D", "-b", "binary", "-mi386:x86-64", "-M", "intel",
                              "--adjust-vma=0x%x" % base, "--start-address=0x%x" % start, "--stop-address=0x%x" % end,
                              f.name], capture_output=True, check=True).stdout.decode()
    ins = []
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\t(?:[0-9a-f]{2} )+\s*\t(.*)", line)
        if m:
            ins.append((int(m.group(1), 16), m.group(2).strip()))
    return ins


def hot_pcs_from_log(log):
    """Cycle share per start PC, from the busiest 5-second report of the log."""
    best, cur, cur_total = {}, {}, 0
    best_total = 0
    for line in open(log, errors="replace"):
        if line.startswith("VU1 microcode segment profile:"):
            if cur_total > best_total:
                best, best_total = cur, cur_total
            cur = {}
            m = re.search(r"cycles=(\d+)", line)
            cur_total = int(m.group(1)) if m else 0
        m = re.match(r"VU1 microcode work item: pc=([0-9a-f]+) .*cycle_share_pct=([\d.]+)", line)
        if m:
            cur[int(m.group(1), 16)] = float(m.group(2))
    if cur_total > best_total:
        best = cur
    return best


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dump")
    ap.add_argument("--log")
    ap.add_argument("--pc", nargs="*", default=[])
    ap.add_argument("--top", type=int, default=12)
    ap.add_argument("--out")
    a = ap.parse_args()

    d = parse(a.dump)
    progs = d["progs"]
    print("dump: VU1 cycles %d, runs %d, code %#x bytes at %#x, %d programs, %d blocks" % (
        d["cycles"], d["runs"], len(d["code"]), d["base"], len(progs), sum(len(p.blocks) for p in progs)))

    shares = {}
    if a.log:
        shares = hot_pcs_from_log(a.log)
    for pc in a.pc:
        shares.setdefault(int(pc, 16), 0.0)
    if not shares:
        starts = collections.Counter(p.start for p in progs)
        shares = {pc: 0.0 for pc, _ in starts.most_common(a.top)}
    hot = sorted(shares.items(), key=lambda kv: -kv[1])[:a.top]

    entries = sorted({e for p in progs for _, e in p.blocks})
    code_end = d["base"] + len(d["code"])

    def block_end(entry):
        import bisect
        i = bisect.bisect_right(entries, entry)
        return entries[i] if i < len(entries) else code_end

    out = open(a.out, "w") if a.out else sys.stdout
    total_kinds = collections.Counter()
    weighted = []
    for pc, share in hot:
        cands = [p for p in progs if p.start == pc]
        if not cands:
            print("pc %04x: no program in the dump" % pc)
            continue
        live = [p for p in cands if matches(p, d["micro"])]
        prog = live[0] if live else cands[0]
        vu = vu_listing(prog.data)
        blocks = sorted(prog.blocks)
        kinds = collections.Counter()
        vu_pairs = 0
        x86_count = 0
        print("\n==== pc %04x  share %.1f%%  program #%d (%s, %d of %d with this start)  %d blocks" % (
            pc, share, prog.idx, "matches micro memory" if live else "most recently used", cands.index(prog) + 1,
            len(cands), len(blocks)), file=out)
        seen = set()
        for bpc, entry in blocks:
            if entry in seen:
                continue
            seen.add(entry)
            pcs = vu_block_pcs(prog.data, bpc)
            ins = x86_listing(d["code"], d["base"], entry, block_end(entry))
            bk = collections.Counter(classify(i) for _, i in ins)
            kinds += bk
            vu_pairs += len(pcs)
            x86_count += len(ins)
            print("\n-- block %04x..%04x (%d VU pairs) -> x86 %#x (+%d bytes, %d instructions, %.1f per pair)" % (
                pcs[0], pcs[-1], len(pcs), entry, block_end(entry) - entry, len(ins), len(ins) / max(1, len(pcs))), file=out)
            print("   kinds: " + ", ".join("%s %d" % kv for kv in bk.most_common()), file=out)
            for p in pcs:
                print("   VU " + vu.get(p, "%04x ?" % p), file=out)
            for addr, i in ins:
                print("      %x  %-9s %s" % (addr, classify(i), i), file=out)
        total_kinds += kinds
        weighted.append((pc, share, vu_pairs, x86_count, kinds))

    print("\nSummary (x86 instructions per VU instruction pair, all blocks of each routine):")
    for pc, share, pairs, n, kinds in weighted:
        top = ", ".join("%s %.0f%%" % (k, 100.0 * v / max(1, n)) for k, v in kinds.most_common(6))
        print("  %04x share %5.1f%%  pairs %4d  x86 %5d  %.1f/pair  %s" % (pc, share, pairs, n, n / max(1, pairs), top))
    n = sum(total_kinds.values())
    print("  all: " + ", ".join("%s %.1f%%" % (k, 100.0 * v / max(1, n)) for k, v in total_kinds.most_common()))


if __name__ == "__main__":
    main()
