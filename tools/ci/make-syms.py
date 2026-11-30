#!/usr/bin/env python3
# (AI-assisted) Writes the eboot's function table for the on-console CPU sampler (ps4/core/CPUSamplerPS4.cpp):
# "PS4SX2SYMS 1 anchor=<ELF address of PS4CPUSamplerAnchor>", then "<address> <size> <name>" (hex, sorted),
# from the linked ELF's symbol table. The sampler finds the load offset from the anchor and names each sample.
# Usage: make-syms.py <llvm-nm> <elf> <output>
import subprocess
import sys


def main():
    nm, elf, out = sys.argv[1:4]
    listing = subprocess.run([nm, '--defined-only', '-n', '-S', '-C', elf],
                             capture_output=True, text=True, check=True).stdout.splitlines()
    by_address = {}
    anchor = None
    for line in listing:
        parts = line.split(' ', 3)
        if len(parts) < 3:
            continue
        if len(parts[1]) == 1:  # no size column: "address type name"
            address, kind = parts[0], parts[1]
            name = line.split(' ', 2)[2]
            size = 0
        elif len(parts) == 4:
            address, size_text, kind, name = parts
            size = int(size_text, 16)
        else:
            continue
        if kind not in ('t', 'T', 'w', 'W'):
            continue
        value = int(address, 16)
        if name.startswith('PS4CPUSamplerAnchor'):
            anchor = value
        name = name[:160]
        previous = by_address.get(value)
        if previous is None or (previous[0] == 0 and size != 0):
            by_address[value] = (size, name)
    with open(out, 'w', encoding='utf-8') as f:
        f.write('PS4SX2SYMS 1 anchor=%x\n' % (anchor or 0))
        for value in sorted(by_address):
            size, name = by_address[value]
            f.write('%x %x %s\n' % (value, size, name))
    print('make-syms: %d functions, anchor=%s' % (len(by_address), hex(anchor) if anchor is not None else 'MISSING'))


if __name__ == '__main__':
    main()
