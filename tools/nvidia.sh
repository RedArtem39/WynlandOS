#!/bin/bash
# WynlandOS - build/devhost/nvidia.ko: NVIDIA's open driver core with our
# layer under it (modules/nvidia). In WSL, needs git, gcc and binutils.
#
# NVIDIA's part is not in the repository: it is fetched at the release below
# and linked unchanged. The firmware and the libraries the programs use must
# be of the very same release.
set -e
cd "$(dirname "$0")/.."
V=620.73.04
COMMIT=a4b95f6a2db0bba10ccaccef79190a3c18dcf14a
C=~/.cache/wynland-nv; N=$C/src; O=$C/obj; OUT=build/devhost/nvidia.ko
mkdir -p "$O" build/devhost
[ -d "$N" ] || git clone -q --depth 1 --branch $V https://github.com/NVIDIA/open-gpu-kernel-modules "$N"
[ "$(git -C "$N" rev-parse HEAD)" = $COMMIT ] || { echo "$N is not $V" >&2; exit 1; }
RM=$N/src/nvidia/_out/Linux_x86_64/nv-kernel.o
[ -f "$RM" ] || make -C "$N/src/nvidia" -j"$(nproc)" NV_BUILD_USER=wynland NV_BUILD_HOST=wynland > "$C/rm.log" 2>&1 || { tail "$C/rm.log"; exit 1; }

INC="-Iinclude -Imodules/nvidia -I$N/kernel-open/common/inc -I$N/src/common/sdk/nvidia/inc -I$N/src/common/inc \
     -I$N/src/common/shared/inc -Imodules/nvidia/inc"
F="-ffreestanding -fno-stack-protector -fno-exceptions -mno-red-zone -mcmodel=large -fno-pie -fno-pic -fno-jump-tables \
   -fno-common -nostdinc -std=gnu11 -O2 -g0 -Wall -Wextra -Werror -Wno-missing-field-initializers -DNVRM -DNV_DRM_FREEBSD_LKPI -DNV_VERSION=\"$V\" -DNV_LINUX -D__linux__"
objs=()
for s in modules/nvidia/*.c; do
    o=$O/$(basename "$s" .c).o; objs+=("$o")
    echo "  CC(NV)     $s"
    gcc $F $INC -c "$s" -o "$o" &
done
for j in $(jobs -p); do wait "$j"; done
gcc -c modules/nvidia/thunks.S -o "$O/thunks.o"; objs+=("$O/thunks.o")

# a stub for each function the core wants and nobody has: it says its name
nm -g --defined-only "${objs[@]}" | awk 'NF==3{print $3}' | sort -u > "$O/have"
nm -u "$RM" | awk '{print $2}' | sort -u | comm -23 - "$O/have" > "$O/missing"
{ echo '.text'; i=0; while read -r s; do i=$((i+1))
    printf '.globl %s\n%s: lea .Ln%d(%%rip), %%rdi\n movabs $nv_missing, %%rax\n jmp *%%rax\n.section .rodata\n.Ln%d: .asciz "%s"\n.text\n' "$s" "$s" $i $i "$s"
  done < "$O/missing"; echo '.section .note.GNU-stack,"",@progbits'; } > "$O/stubs.S"
gcc -c "$O/stubs.S" -o "$O/stubs.o"
ld -r -d -o "$OUT" "${objs[@]}" "$O/stubs.o" "$RM"
strip --strip-unneeded "$OUT"
echo "  $OUT: $(stat -c %s "$OUT") bytes, $(wc -l < "$O/missing") functions still missing"
