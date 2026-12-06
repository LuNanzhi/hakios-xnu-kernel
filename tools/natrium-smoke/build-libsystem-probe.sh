#!/bin/bash
set -euo pipefail
sdk="${1:?expected an iPhoneOS SDK path}"
out="${2:?expected an output path}"
llvm=${XNU_CLANG_DIR:-/usr/lib/llvm-20/bin}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
object=$(mktemp)
trap 'rm -f "$object"' EXIT

"$llvm/clang" -target arm64-apple-ios16.5 -isysroot "$sdk" -Wall -Wextra -Werror \
	-O2 -c "$here/libsystem_probe.c" -o "$object"
"$llvm/ld64.lld" -arch arm64 -platform_version 2 16.5 16.5 -syslibroot "$sdk" \
	-lSystem -e _main -pie -no_adhoc_codesign -o "$out" "$object"
commands=$("$llvm/llvm-objdump" --macho --private-headers "$out")
grep -q '/usr/lib/dyld' <<< "$commands"
grep -q '/usr/lib/libSystem.B.dylib' <<< "$commands"
symbols=$("$llvm/llvm-nm" --undefined-only "$out")
for symbol in _open _write _close; do
	grep -q " $symbol$" <<< "$symbols"
done
