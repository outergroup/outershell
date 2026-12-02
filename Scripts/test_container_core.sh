#!/bin/sh
set -eu
repo_root="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/outershell-container-core.XXXXXX")
trap 'rm -rf "$build_dir"' EXIT
sanitize="-fsanitize=address,undefined"
printf "int main(void) { return 0; }\n" > "$build_dir/probe.c"
cc $sanitize -o "$build_dir/probe" "$build_dir/probe.c" 2>/dev/null || sanitize=""
for test in ContainerCoreTest ContainerLinkTest ContainerOperationsTest; do
  cc -std=gnu17 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $sanitize -o "$build_dir/$test" \
    "$repo_root/Tests/$test.c" "$repo_root/Backend/OuterShellBuffer.c" -lm
  "$build_dir/$test"
done
