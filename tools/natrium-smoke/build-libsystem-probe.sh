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
for library in /usr/lib/dyld /usr/lib/libSystem.B.dylib; do
	if ! grep -Fq "$library" <<< "$commands"; then
		printf 'Missing %s in Mach-O load commands:\n%s\n' "$library" "$commands" >&2
		exit 1
	fi
done
symbols=$("$llvm/llvm-nm" --undefined-only "$out")
for symbol in _open _write _close; do
	if ! grep -Eq "(^|[[:space:]])$symbol([[:space:]]|\\$|$)" <<< "$symbols"; then
		printf 'Missing import %s in:\n%s\n' "$symbol" "$symbols" >&2
		exit 1
	fi
done
