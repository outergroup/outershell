#!/bin/sh
# Runs Scripts/macos_containers_scenario.py against this Mac's real container
# runtimes: Docker by default, and Apple container too when its name is given
# (Scripts/test_macos_containers.sh docker apple.container). Builds outershelld
# as the agent runs it, with a standalone main, and the Linux tools of the
# support image in an Alpine container.
set -eu
repo_root="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
work=$(mktemp -d "${TMPDIR:-/tmp}/outershell-macos.XXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/daemon" "$work/linux"
clang -std=gnu17 -O1 -g -w -DOUTER_SHELL_BACKEND_LIBRARY=1 -DOUTER_SHELL_BACKEND_STANDALONE=1 -o "$work/daemon/outershelld" \
  "$repo_root/Backend/OuterShellBuffer.c" "$repo_root/Backend/OuterShellAPI.c" "$repo_root/Backend/OuterShellImage.c" \
  "$repo_root/Backend/OuterShellPlatform.c" "$repo_root/outershelld/OuterService.c" "$repo_root/outershelld/outershelld.c" \
  -framework CoreFoundation -framework Security -framework ImageIO -framework CoreGraphics -framework CoreServices
c++ -std=c++17 -O1 -w -I "$repo_root/Resources" -o "$work/daemon/outerctl" "$repo_root/Resources/outerctl.cpp"
docker run --rm -v "$repo_root:/src:ro" -v "$work/linux:/out" alpine:3.22 sh -c '
  apk add --no-cache build-base libpng-dev libpng-static zlib-dev zlib-static linux-headers >/dev/null
  cd /tmp
  cc -std=gnu17 -O2 -static -w -o /out/outershelld /src/Backend/OuterShellBuffer.c /src/Backend/OuterShellAPI.c \
    /src/Backend/OuterShellImage.c /src/Backend/OuterShellPlatform.c /src/outershelld/OuterService.c \
    /src/outershelld/outershelld.c -lpng -lz -lpthread -lm
  c++ -std=c++17 -O2 -static -w -I /src/Resources -o /out/outerctl /src/Resources/outerctl.cpp
  cc -std=gnu17 -O2 -static -w -o /out/outershell-socket-bridge /src/SocketBridge/outershell-socket-bridge.c'
architecture=$(docker run --rm alpine:3.22 uname -m)
cp -R "$repo_root/Container/Support" "$work/daemon/container-bootstrap"
mkdir -p "$work/daemon/container-bootstrap/bin/$architecture"
cp "$work/linux/outershelld" "$work/linux/outerctl" "$work/linux/outershell-socket-bridge" \
   "$work/daemon/container-bootstrap/bin/$architecture/"
python3 "$repo_root/Scripts/macos_containers_scenario.py" "$work/daemon" "$@"
