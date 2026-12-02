#!/bin/sh
# Runs Scripts/test_linux_containers.py in an Alpine container, for systems other than Linux.
set -eu
repo_root="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
docker run --rm -v "$repo_root:/src:ro" alpine:3.22 sh -c \
  'apk add --no-cache build-base libpng-dev zlib-dev linux-headers python3 tar >/dev/null && python3 /src/Scripts/test_linux_containers.py "$@"' \
  sh "$@"
