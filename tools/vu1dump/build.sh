#!/bin/sh
# (AI-assisted) Builds the host VU1 disassembler vu1dump.py uses, from PCSX2's own tables
# (pcsx2/DebugTools/DisVU1Micro.cpp, copied next to stub headers so they replace PCSX2's).
set -e
here=$(cd "$(dirname "$0")" && pwd)
src="$here/../../pcsx2/DebugTools"
work=$(mktemp -d)
cp "$src/DisVU1Micro.cpp" "$src/DisVUmicro.h" "$src/DisVUops.h" "$here/stub/Debug.h" "$here/stub/VUmicro.h" "$work/"
${CXX:-g++} -O1 -std=c++20 -w -include cstring -I"$work" -o "$here/vu1dis" "$here/vu1dis.cpp" "$work/DisVU1Micro.cpp"
rm -rf "$work"
echo "built $here/vu1dis"
