#!/bin/sh
# tools/dhry/build.sh [OUT.bin]: Dhrystone 2.1 (Weicker's, netlib.org's
# dhry-c) as a program for BASIC's CALL &40000 under RISC OS, on any ARM
# from the ARM2 on: ARMv4 code without the ARM2's missing instructions
# (checked), linked at &40000, with rt.c's runtime (its own stack, the
# clock and output through SWIs, the results in the words after _start).
# The host build loads it (`load 40000 dhry.bin` in an ARC_SCRIPT, after
# BASIC's HIMEM=&40000), then `CALL &40000`; see esp32arc's CLAUDE.md, "The
# ARM3". Needs Homebrew's llvm and lld (LLVM to their bin folder if not
# /opt/homebrew/opt/llvm/bin and /opt/homebrew/bin).
set -e
L=${LLVM:-/opt/homebrew/opt/llvm/bin}
LD=${LLD:-/opt/homebrew/bin/ld.lld}
D=$(cd "$(dirname "$0")" && pwd)
OUT=$(cd "$(dirname "${1:-dhry.bin}")" && pwd)/$(basename "${1:-dhry.bin}")
T=$(mktemp -d)
curl -sfL -o "$T/dhry-c" https://netlib.org/benchmark/dhry-c
# the shell archive unpacked without running it: each file's lines, less
# the leading '-'
python3 -I - "$T/dhry-c" "$T" <<'P'
import os, re, sys
lines = open(sys.argv[1], encoding="latin-1").read().split("\n")
i = 0
while i < len(lines):
    m = re.match(r"sed >(\S+) <<'(//GO\.SYSIN DD \S+)' 's/\^-//'", lines[i])
    if m and "/" not in m.group(1):
        body, i = [], i + 1
        while lines[i] != m.group(2):
            body.append(lines[i][1:] if lines[i].startswith("-") else lines[i])
            i += 1
        open(os.path.join(sys.argv[2], m.group(1)), "w").write("\n".join(body) + "\n")
    i += 1
# the runs fixed, the float report (soft floats) left to rt.c's report()
p = os.path.join(sys.argv[2], "dhry_1.c")
s = open(p, encoding="latin-1").read()
a = s.index('  printf ("Please give the number of runs through the benchmark: ");')
s = s[:a] + "  Number_Of_Runs = RUNS;\n" + s[s.index('  printf ("\\n");', a):]
a = s.index("  if (User_Time < Too_Small_Time)")
s = s[:a] + "  report (User_Time, Number_Of_Runs);\n" + s[s.index("\n}", a):]
s = s.replace("float           Microseconds,\n                Dhrystones_Per_Second;\n", "")
open(p, "w").write(s)
P
F="--target=armv4-none-eabi -march=armv4 -marm -mfloat-abi=soft -O2 -ffreestanding -fno-builtin -fno-pic
   -fno-stack-protector -mno-unaligned-access -std=gnu89 -I$D/inc -I$T -DTIMES -DHZ=100 -DRUNS=${RUNS:-100000} -w"
for f in "$T/dhry_1.c" "$T/dhry_2.c" "$D/rt.c"; do
    "$L/clang" $F -c "$f" -o "$T/$(basename "$f" .c).o"
done
"$LD" -T "$D/link.ld" "$T/dhry_1.o" "$T/dhry_2.o" "$T/rt.o" -o "$T/dhry.elf"
# none of what the ARM2 hasn't got
if "$L/llvm-objdump" -d "$T/dhry.elf" | grep -E -i '\s(ldrh|strh|ldrsb|ldrsh|umull|smull|umlal|smlal|bx|blx|mrs|msr|clz)\s'; then
    echo "instructions the ARM2 hasn't got" >&2
    exit 1
fi
"$L/llvm-objcopy" -O binary "$T/dhry.elf" "$OUT"
rm -r "$T"
echo "$OUT"
