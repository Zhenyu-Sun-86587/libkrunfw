#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 2 ]]; then
    echo "usage: $0 PATCHED_LINUX_SOURCE OUTPUT_DIRECTORY" >&2
    exit 2
fi

src=$(cd "$(dirname "$0")" && pwd)
header="$1/include/uapi/linux/smolvm_guest_gate_poc.h"
out=$2
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
mkdir -p "$scratch/linux" "$out"
cp "$header" "$scratch/linux/"

compiler=${CC:-cc}
flags=(-std=c11 -O2 -Wall -Wextra -Werror -static -I "$scratch")
"$compiler" "${flags[@]}" "$src/helper.c" -o "$out/smolvm-guest-gate-poc-helper"
"$compiler" "${flags[@]}" "$src/smoke.c" "$src/fuse.c" -o "$out/smolvm-guest-gate-poc-test"
