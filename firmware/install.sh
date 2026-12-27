#!/bin/bash
# Usage: firmware/install.sh FILE.uf2
# Copies a firmware file to a TX16S MK3 that is in its updater, reads it back to
# check it, and ejects both drives. Checks that the bootloader stays the same.
V=/Volumes/EDGETX_UF2; F=$1
[ -f "$F" ] && [ -d "$V" ] || { echo "Usage: install.sh FILE.uf2, with the radio in its updater"; exit 1; }
grep -q 'Board-ID: tx16smk3' "$V/INFO_UF2.TXT" || { echo "This is not a TX16S MK3"; exit 1; }
S=$(dirname "$F")/SHA256.txt
if [ -f "$S" ]; then grep " $(basename "$F")\$" "$S" | (cd "$(dirname "$F")" && shasum -a 256 -c) || { echo "The file is damaged: get it again"; exit 1; }; fi
T=$(mktemp -d); cp -X "$V/CURRENT.UF2" "$T/before.uf2" || exit 1
check() { python3 -I - "$F" "$T/before.uf2" "$@" <<'P'
import sys, struct
def load(p):
    d = open(p, 'rb').read(); m = {}
    for i in range(0, len(d), 512):
        a, b, flags, addr, n, *_ = struct.unpack_from('<8I', d, i); assert (a, b) == (0x0A324655, 0x9E5D5157)
        m[addr] = (flags & 1, d[i + 32:i + 32 + n])
    return m
new, before = load(sys.argv[1]), load(sys.argv[2]); fw = 0x90000000
if any(a < fw and not skip for a, (skip, _) in new.items()):
    sys.exit('This file also replaces the bootloader. Use a file made by make_install.py')
if len(sys.argv) > 3:
    after = load(sys.argv[3])
    want = [a for a in new if a >= fw]; boot = [a for a in before if 0x08000000 <= a < 0x08010000]
    ok = sum(a in after and after[a][1] == new[a][1] for a in want)
    same = sum(a in after and after[a][1] == before[a][1] for a in boot)
    print(f'firmware: {ok} of {len(want)} blocks correct; bootloader: {same} of {len(boot)} unchanged')
    sys.exit(ok != len(want) or same != len(boot))
P
}
check || exit 1
D=$(diskutil info "$V" | awk '/Device Node/{print $3}')
# The storage drive first: ejecting the updater drive stops both
# (Spotlight may keep it busy for a few seconds)
storage_off() { for i in 1 2 3 4 5 6; do [ -d "/Volumes/NO NAME" ] || return 0; diskutil unmount "/Volumes/NO NAME" && return 0; sleep 2; done; return 1; }
storage_off
cp -X "$F" "$V/NEW.UF2" || exit 1
sync; sleep 2
diskutil unmount "$D" && sleep 1 && diskutil mount "$D" && sleep 1 || exit 1
cp -X "$V/CURRENT.UF2" "$T/after.uf2" || exit 1
check "$T/after.uf2" || { echo "CHECK FAILED: do not unplug, copy again"; exit 1; }
diskutil unmount "$D"
if storage_off; then echo "INSTALLED - safe to unplug"; else echo "INSTALLED, but eject NO NAME before unplugging"; exit 1; fi
