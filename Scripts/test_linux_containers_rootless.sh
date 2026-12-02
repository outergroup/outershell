#!/bin/sh
# Runs Scripts/linux_containers_rootless_scenario.py against a real rootless Docker
# engine: a privileged docker:dind-rootless container, which pulls images from
# Docker Hub. Builds static outershelld, outerctl and socket bridge binaries first.
set -eu
repo_root="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
work=$(mktemp -d "${TMPDIR:-/tmp}/outershell-rootless.XXXXXX")
name="outershell-rootless-test-$$"
trap 'docker rm -f -v "$name" >/dev/null 2>&1 || true; rm -rf "$work"' EXIT
docker run --rm -v "$repo_root:/src:ro" -v "$work:/out" alpine:3.22 sh -c '
  apk add --no-cache build-base libpng-dev libpng-static zlib-dev zlib-static linux-headers >/dev/null
  cd /tmp
  cc -std=gnu17 -O2 -static -w -o /out/outershelld /src/Backend/OuterShellBuffer.c /src/Backend/OuterShellAPI.c \
    /src/Backend/OuterShellImage.c /src/Backend/OuterShellPlatform.c /src/outershelld/OuterService.c \
    /src/outershelld/outershelld.c -lpng -lz -lpthread -lm
  c++ -std=c++17 -O2 -static -w -I /src/Resources -o /out/outerctl /src/Resources/outerctl.cpp
  cc -std=gnu17 -O2 -static -w -o /out/outershell-socket-bridge /src/SocketBridge/outershell-socket-bridge.c'
architecture=$(docker run --rm alpine:3.22 uname -m)
mkdir -p "$work/daemon"
cp "$work/outershelld" "$work/outerctl" "$work/daemon/"
cp -R "$repo_root/Container/Support" "$work/daemon/container-bootstrap"
mkdir -p "$work/daemon/container-bootstrap/bin/$architecture"
cp "$work/outershelld" "$work/outerctl" "$work/outershell-socket-bridge" "$work/daemon/container-bootstrap/bin/$architecture/"
cp "$repo_root/Scripts/linux_containers_rootless_scenario.py" "$repo_root/Scripts/container_messages.py" \
   "$repo_root/Scripts/offset_archive.py" "$work/"
chmod -R a+rwX "$work"
docker run -d --privileged --name "$name" -v "$work:/work:ro" docker:dind-rootless >/dev/null
for attempt in $(seq 1 60); do
  docker exec -e DOCKER_HOST=unix:///run/user/1000/docker.sock "$name" docker info >/dev/null 2>&1 && break
  sleep 2
done
docker exec -u root "$name" apk add --no-cache python3 >/dev/null
docker exec -u rootless "$name" sh -c 'cp -R /work/daemon /tmp/daemon && cp /work/*.py /tmp/ && cd /tmp && python3 /tmp/linux_containers_rootless_scenario.py' || {
  docker exec "$name" tail -40 /tmp/real/outershelld.log >&2
  exit 1
}
