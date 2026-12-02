#!/bin/bash
# Tests `outerctl opener query` against an outershelld of its own, with its own
# home folder. Unix socket paths are short, so the sockets live in /tmp.

set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
root="$(mktemp -d /tmp/opener-query.XXXXXX)"
root="$(cd "${root}" && pwd -P)"
daemon_pid=""
cleanup() {
    if [ -n "${daemon_pid}" ]; then
        kill "${daemon_pid}" 2>/dev/null || true
        wait "${daemon_pid}" 2>/dev/null || true
    fi
    rm -rf "${root}"
}
trap cleanup EXIT

image_libraries=(-lpng -lz)
if [ "$(uname -s)" = Darwin ]; then
    image_libraries=(-framework ImageIO -framework CoreGraphics -framework CoreFoundation)
fi
c++ -std=c++17 -Wall -Wextra -Werror -o "${root}/outerctl" "${repo_root}/Resources/outerctl.cpp"
cc -std=gnu17 -O1 -w -o "${root}/outershelld" \
    "${repo_root}/Backend/OuterShellBuffer.c" \
    "${repo_root}/Backend/OuterShellAPI.c" \
    "${repo_root}/Backend/OuterShellImage.c" \
    "${repo_root}/Backend/OuterShellPlatform.c" \
    "${repo_root}/outershelld/OuterService.c" \
    "${repo_root}/outershelld/outershelld.c" \
    -ldl -lpthread -lm "${image_libraries[@]}"

home="${root}/home"
mkdir -p "${home}/services" "${home}/data"
export HOME="${home}" XDG_CONFIG_HOME="${home}/config" XDG_RUNTIME_DIR="${root}" OUTERSHELL_HOME="${home}"
export OUTERSHELLD_API_SOCKET="${root}/api"
"${root}/outershelld" --service-manager internal --services-dir "${home}/services" \
    --api-socket-path "${OUTERSHELLD_API_SOCKET}" --stay-alive >"${root}/outershelld.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 100); do [ -S "${OUTERSHELLD_API_SOCKET}" ] && break; sleep 0.05; done

outerctl() { "${root}/outerctl" "$@"; }
outerctl backend upsert --backend org.example.db --name "DB viewer"
outerctl endpoint upsert --backend org.example.db --socket-path "${root}/db.sock"
outerctl backend upsert --backend org.example.hex --name "Hex"
outerctl endpoint upsert --backend org.example.hex --socket-path "${root}/hex.sock"
outerctl content-type add --backend org.example.db --content-type org.example.sqlite \
    --name "SQLite database" --conforms-to public.data --extensions sqlite,db
outerctl opener upsert --backend org.example.db --content-type org.example.sqlite \
    --url-template '/open?file={file}' --capabilities view,edit
outerctl opener upsert --backend org.example.hex --content-type public.data \
    --url-template '/?path={file}' --capabilities view
printf 'SQLite format 3\0' >"${home}/data/inventory.sqlite"

header=$'content_type\tservice_id\tdisplay_name\tsocket_path\turl\tcapabilities'
db_row() {
    printf 'org.example.sqlite\torg.example.db\tDB viewer\t%s\t%s/open?file=%s\tview,edit' \
        "${root}/db.sock" "${root}/db.sock" "$1"
}
hex_row() {
    printf 'public.data\torg.example.hex\tHex\t%s\t%s/?path=%s\tview' "${root}/hex.sock" "${root}/hex.sock" "$1"
}
encoded() { python3 -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1], safe=""))' "$1"; }
expect() {
    if [ "$2" != "$3" ]; then
        printf 'error: %s\nexpected:\n%s\nactual:\n%s\n' "$1" "$3" "$2" >&2
        exit 1
    fi
}

inventory="$(encoded "${home}/data/inventory.sqlite")"
expect "a file of a custom type, and the type it conforms to" \
    "$(outerctl opener query --file "${home}/data/inventory.sqlite")" \
    "${header}"$'\n'"$(db_row "${inventory}")"$'\n'"$(hex_row "${inventory}")"
expect "~ is the home folder" "$(outerctl opener query --file '~/data/inventory.sqlite')" \
    "$(outerctl opener query --file "${home}/data/inventory.sqlite")"
expect "a relative path is relative to the current folder" \
    "$(cd "${home}/data" && outerctl opener query --file inventory.sqlite)" \
    "$(outerctl opener query --file "${home}/data/inventory.sqlite")"

unknown="$(encoded "${home}/data/notes.zzzunknown")"
printf 'notes\n' >"${home}/data/notes.zzzunknown"
expect "an unknown extension gets only the openers of every file" \
    "$(outerctl opener query --file "${home}/data/notes.zzzunknown")" \
    "${header}"$'\n'"$(hex_row "${unknown}")"

missing="$(encoded "${home}/data/missing.db")"
expect "a file that doesn't exist is known by its name" \
    "$(outerctl opener query --file "${home}/data/missing.db")" \
    "${header}"$'\n'"$(db_row "${missing}")"$'\n'"$(hex_row "${missing}")"

nothing="$(encoded "${home}/data/nothing.zzzunknown")"
expect "a file that doesn't exist, of an unknown type, is still data" \
    "$(outerctl opener query --file "${home}/data/nothing.zzzunknown")" \
    "${header}"$'\n'"$(hex_row "${nothing}")"

expect "a content type alone, with its conformance" \
    "$(outerctl opener query --content-type org.example.sqlite)" \
    "${header}"$'\n'"$(db_row "")"$'\n'"$(hex_row "")"
expect "an explicit content type decides for a file" \
    "$(outerctl opener query --file "${home}/data/notes.zzzunknown" --content-type org.example.sqlite)" \
    "${header}"$'\n'"$(db_row "${unknown}")"$'\n'"$(hex_row "${unknown}")"

if outerctl opener query >/dev/null 2>&1; then
    echo "error: a query without --file or --content-type was accepted" >&2
    exit 1
fi
if outerctl opener query --content-type 'not a type!' 2>/dev/null; then
    echo "error: an invalid content type was accepted" >&2
    exit 1
fi

echo "outerctl opener query tests passed"
