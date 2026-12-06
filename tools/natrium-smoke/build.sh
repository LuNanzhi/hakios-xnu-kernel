#!/bin/bash
set -euo pipefail
src="$1"
llvm="$2"
work="$3"
root="$work/root"
mkdir -p "$root/bin" "$root/usr/lib"
touch "$root/etc/natrium-smoke"

link_options=(-arch arm64 -platform_version 2 16.5 16.5 -e _start
	-no_adhoc_codesign -no_fixup_chains)
for fixture in main loader; do
	status=38
	if [ "$fixture" = loader ]; then
		status=42
	fi
	IPHONEOS_DEPLOYMENT_TARGET=16.5 "$llvm/clang" -target arm64-apple-darwin \
		-DPROBE_EXIT="$status" -c "$src/tools/natrium-smoke/entry.S" -o "$work/$fixture.o"
done
"$llvm/ld64.lld" "${link_options[@]}" -pie -o "$root/bin/natrium-dyld-probe" "$work/main.o"
"$llvm/ld64.lld" "${link_options[@]}" -pagezero_size 0 -headerpad 400 \
	-o "$work/loader.lld" "$work/loader.o"
python3 "$src/kernel/host/llvm/place-kernel.py" --program \
	"$work/loader.lld" "$root/usr/lib/dyld" > /dev/null
python3 - "$root" <<'PY'
from pathlib import Path
import struct
import sys

root = Path(sys.argv[1])
magic_arm64 = (0xfeedfacf, 0x0100000c)


def commands(data):
    offset = 32
    for _ in range(struct.unpack_from("<I", data, 16)[0]):
        command, size = struct.unpack_from("<II", data, offset)
        if size < 8 or offset + size > len(data):
            raise SystemExit("invalid Mach-O load command size")
        yield command, data[offset:offset + size]
        offset += size


main = (root / "bin/natrium-dyld-probe").read_bytes()
magic, cpu, _, kind, _, _, flags, _ = struct.unpack_from("<8I", main)
if (magic, cpu) != magic_arm64 or kind != 2 or (flags & 0x200004) != 0x200004:
    raise SystemExit("expected a dynamically linked ARM64 PIE")
if not any(command == 0xe and data[12:].split(b"\0", 1)[0] == b"/usr/lib/dyld"
           for command, data in commands(main)):
    raise SystemExit("expected LC_LOAD_DYLINKER /usr/lib/dyld")
loader_path = root / "usr/lib/dyld"
loader = bytearray(loader_path.read_bytes())
if struct.unpack_from("<2I", loader) != magic_arm64 or not any(
        command == 0x5 for command, _ in commands(loader)):
    raise SystemExit("expected an ARM64 LC_UNIXTHREAD entry in the diagnostic dylinker")
if any(command == 0x19 and data[8:24].rstrip(b"\0") == b"__PAGEZERO"
       for command, data in commands(loader)):
    raise SystemExit("unexpected __PAGEZERO in the diagnostic dylinker")
struct.pack_into("<I", loader, 12, 7)  # MH_DYLINKER
loader_path.write_bytes(loader)
PY
chmod 755 "$root/bin/natrium-dyld-probe" "$root/usr/lib/dyld"
