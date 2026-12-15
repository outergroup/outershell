#!/bin/bash

set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
test_root="$(mktemp -d)"
trap 'rm -rf "${test_root}"' EXIT

c++ -std=c++17 -Wall -Wextra -Werror \
    -o "${test_root}/outerctl" \
    "${repo_root}/Resources/outerctl.cpp"

native_root="${test_root}/native"
OUTERCTL_IMAGE_ROOT="${native_root}" "${test_root}/outerctl" image add-endpoint \
    --id jupyter-work \
    --name "JupyterLab: work" \
    --url /lab \
    --working-directory /work \
    --socket-argument=--ServerApp.sock \
    -- /opt/venvs/default/bin/jupyter-lab --no-browser

native_service="${native_root}/var/lib/outershell/services/org.outershell.image.jupyter-work.outerservice"
native_registration="${native_root}/etc/outershell/registrations.d/org.outershell.image.jupyter-work.outerregistration"
grep -Fx 'Start=manual' "${native_service}"
grep -Fx 'Executable=/opt/venvs/default/bin/jupyter-lab' "${native_service}"
grep -Fx 'Argument=--ServerApp.sock=/run/user/0/org.outershell.image.jupyter-work' "${native_service}"
grep -Fx 'ReadySocket=/run/user/0/org.outershell.image.jupyter-work' "${native_service}"
grep -Fx 'ForwardSocket=/run/user/0/outershell/org.outershell.image.jupyter-work' "${native_service}"
grep -Fx 'Ready=http' "${native_service}"
grep -Fx -- 'Argument=/lab' "${native_registration}"
grep -Fx -- 'Argument=/run/user/0/outershell/org.outershell.image.jupyter-work' "${native_registration}"
if grep -Fx -- 'Argument=/run/user/0/org.outershell.image.jupyter-work' "${native_registration}"; then
    echo "error: the endpoint was recorded at the server's own socket instead of the forwarded one" >&2
    exit 1
fi
test -d "${native_root}/work"
test ! -e "${native_root}/etc/outershell/apps.d"

tcp_root="${test_root}/tcp"
OUTERCTL_IMAGE_ROOT="${tcp_root}" "${test_root}/outerctl" image add-endpoint \
    --id rstudio \
    --name "RStudio Server" \
    --port 8787 \
    -- /usr/lib/rstudio-server/bin/rserver --server-daemonize=0

tcp_service="${tcp_root}/var/lib/outershell/services/org.outershell.image.rstudio.outerservice"
grep -Fx 'Executable=/usr/lib/rstudio-server/bin/rserver' "${tcp_service}"
grep -Fx 'Argument=--server-daemonize=0' "${tcp_service}"
grep -Fx 'Start=manual' "${tcp_service}"
grep -Fx 'TcpPort=8787' "${tcp_service}"
grep -Fx 'ForwardSocket=/run/user/0/outershell/org.outershell.image.rstudio' "${tcp_service}"
grep -Fx 'Ready=http' "${tcp_service}"
grep -Fx 'EnvironmentPolicy=inherit' "${tcp_service}"
if grep -E '^Environment=PATH=|^EnvironmentPolicy=clean' "${tcp_service}"; then
    echo "error: an image server doesn't start with the image's environment" >&2
    exit 1
fi
test ! -e "${tcp_root}/opt/outershell/image-apps"

alias_root="${test_root}/alias"
OUTERCTL_IMAGE_ROOT="${alias_root}" "${test_root}/outerctl" image add-app \
    --id rstudio --name "RStudio Server" --tcp-port 8787 \
    -- /usr/lib/rstudio-server/bin/rserver --server-daemonize=0
cmp "${alias_root}/var/lib/outershell/services/org.outershell.image.rstudio.outerservice" "${tcp_service}"
diff -r "${alias_root}" "${tcp_root}"

# The pair that add-endpoint is shorthand for records the same thing.
pair_root="${test_root}/pair"
OUTERCTL_IMAGE_ROOT="${pair_root}" "${test_root}/outerctl" image backend upsert \
    --backend org.outershell.image.rstudio --name "RStudio Server" \
    -- /usr/lib/rstudio-server/bin/rserver --server-daemonize=0
OUTERCTL_IMAGE_ROOT="${pair_root}" "${test_root}/outerctl" image endpoint upsert \
    --backend org.outershell.image.rstudio --endpoint-id org.outershell.image.rstudio:main \
    --name "RStudio Server" --url / --port 8787
diff -r "${pair_root}" "${tcp_root}"
socket_pair_root="${test_root}/socket-pair"
OUTERCTL_IMAGE_ROOT="${socket_pair_root}" "${test_root}/outerctl" image backend upsert \
    --backend org.outershell.image.jupyter-work --name "JupyterLab: work" --working-directory /work \
    -- /opt/venvs/default/bin/jupyter-lab --no-browser \
    --ServerApp.sock=/run/user/0/org.outershell.image.jupyter-work
OUTERCTL_IMAGE_ROOT="${socket_pair_root}" "${test_root}/outerctl" image endpoint upsert \
    --backend org.outershell.image.jupyter-work --endpoint-id org.outershell.image.jupyter-work:main \
    --name "JupyterLab: work" --url /lab --socket-path /run/user/0/org.outershell.image.jupyter-work
diff -r "${socket_pair_root}" "${native_root}"

# Any backend name; a second endpoint and a log; declaring again replaces.
named_root="${test_root}/named"
named() { OUTERCTL_IMAGE_ROOT="${named_root}" "${test_root}/outerctl" image "$@"; }
named backend upsert --backend notebook --name Notebook --start eager --ready connect -- /usr/bin/notebook --port 8888
named endpoint upsert --backend notebook --endpoint-id notebook:main --name Notebook --port 8888
named endpoint upsert --backend notebook --endpoint-id notebook:docs --name Docs --url /docs --port 8888
named log add --backend notebook --path /var/log/notebook-extra.log
named backend upsert --backend notebook --name "Notebook 2" --start eager --ready connect -- /usr/bin/notebook --port 8888
named_service="${named_root}/var/lib/outershell/services/notebook.outerservice"
named_registration="${named_root}/etc/outershell/registrations.d/notebook.outerregistration"
grep -Fx 'Name=Notebook 2' "${named_service}"
grep -Fx 'TcpPort=8888' "${named_service}"
grep -Fx 'ForwardSocket=/run/user/0/outershell/notebook' "${named_service}"
grep -Fx 'Start=eager' "${named_service}"
grep -Fx 'Ready=connect' "${named_service}"
[ "$(grep -c '^\[Command\]$' "${named_registration}")" -eq 6 ]
[ "$(grep -c '^Argument=Notebook 2$' "${named_registration}")" -eq 1 ]
grep -Fx 'Argument=/var/log/notebook-extra.log' "${named_registration}"
grep -Fx 'Argument=/var/lib/outershell/apps/notebook/backend.log' "${named_registration}"
if grep -F -- '--port' "${named_registration}"; then
    echo "error: --port was recorded instead of the forwarded socket" >&2
    exit 1
fi
for invalid in \
    "endpoint upsert --backend missing --endpoint-id missing:main --name Missing --port 80" \
    "endpoint upsert --backend notebook --endpoint-id notebook:other --name Other --port 9999" \
    "backend upsert --backend bad/name --name Bad" \
    "backend upsert --backend idle --start eager" \
    "backend upsert --backend relative --name Relative -- bin/server" \
    "log add --backend notebook"; do
    # shellcheck disable=SC2086
    if named ${invalid} >/dev/null 2>&1; then
        echo "error: invalid image registration was accepted: ${invalid}" >&2
        exit 1
    fi
done

OUTERCTL_IMAGE_ROOT="${test_root}/connect" "${test_root}/outerctl" image add-endpoint \
    --id raw --name Raw --port 9000 --ready connect -- /bin/true
grep -Fx 'Ready=connect' "${test_root}/connect/var/lib/outershell/services/org.outershell.image.raw.outerservice"
for invalid in "--socket-argument=--socket --port 8000" "--port 8000 --tcp-port 8001" "--port 8000 --ready maybe" "--port 0"; do
    # shellcheck disable=SC2086
    if OUTERCTL_IMAGE_ROOT="${test_root}/invalid" "${test_root}/outerctl" image add-endpoint \
        --id invalid --name Invalid ${invalid} -- /bin/true >/dev/null 2>&1; then
        echo "error: invalid endpoint options were accepted: ${invalid}" >&2
        exit 1
    fi
done
usage="$("${test_root}/outerctl" image add-endpoint 2>&1 || true)"
grep -F 'Older shorthand for outerctl image backend upsert + outerctl image endpoint upsert' <<<"${usage}" >/dev/null

command_root="${test_root}/commands"
mkdir -p "${command_root}/icons"
cp "${repo_root}/app-icon.png" "${command_root}/icons/codex.png"
OUTERCTL_IMAGE_ROOT="${command_root}" "${test_root}/outerctl" image add-command \
    --id codex \
    --name "Codex CLI" \
    --working-directory /work \
    --user scientist \
    --icon-path /icons/codex.png \
    -- /usr/local/bin/codex --search

command_manifest="${command_root}/etc/outershell/commands.d/codex.outercommand"
grep -Fx 'Name=Codex CLI' "${command_manifest}"
grep -Fx 'IconPath=/icons/codex.png' "${command_manifest}"
grep -Fx 'Executable=/usr/local/bin/codex' "${command_manifest}"
grep -Fx 'Argument=--search' "${command_manifest}"
test -d "${command_root}/work"

command_list="$(OUTERCTL_IMAGE_ROOT="${command_root}" "${test_root}/outerctl" image list-commands)"
case "${command_list}" in
    $'1\tcodex\tCodex CLI\t/work\tscientist\t/icons/codex.png\t/usr/local/bin/codex\t--search') ;;
    *)
        echo "error: unexpected command list: ${command_list}" >&2
        exit 1
        ;;
esac

if OUTERCTL_IMAGE_ROOT="${command_root}" "${test_root}/outerctl" image add-command \
    --id missing-icon \
    --name "Missing Icon" \
    --icon-path /icons/missing.png \
    -- /bin/sh >/dev/null 2>&1; then
    echo "error: missing command icon was accepted" >&2
    exit 1
fi


OUTERCTL_IMAGE_ROOT="${test_root}/eager" "${test_root}/outerctl" image add-app \
    --id background --name Background --tcp-port 8080 --start eager -- /bin/true
test -z "$(grep NeedsAddress "${test_root}/eager/var/lib/outershell/services/org.outershell.image.background.outerservice")"
OUTERCTL_IMAGE_ROOT="${test_root}/needs" "${test_root}/outerctl" image add-app \
    --needs-address --id needy --name Needy --tcp-port 8080 -- /bin/true
grep -Fx 'NeedsAddress=true' "${test_root}/needs/var/lib/outershell/services/org.outershell.image.needy.outerservice"
grep -Fx 'Start=eager' "${test_root}/eager/var/lib/outershell/services/org.outershell.image.background.outerservice"
if OUTERCTL_IMAGE_ROOT="${test_root}/invalid-start" "${test_root}/outerctl" image add-app \
    --id invalid --name Invalid --tcp-port 8080 --start invalid -- /bin/true; then
    echo 'error: invalid startup mode accepted' >&2
    exit 1
fi

# The endpoint's id defaults to BACKEND:main, and its name to the backend's.
short_root="${test_root}/short"
short() { OUTERCTL_IMAGE_ROOT="${short_root}" "${test_root}/outerctl" image "$@"; }
short backend upsert --backend my-app -- /usr/bin/python3 -m http.server 8000 --bind 127.0.0.1
short endpoint upsert --backend my-app --name "My App" --port 8000
short_registration="${short_root}/etc/outershell/registrations.d/my-app.outerregistration"
grep -Fx 'Argument=my-app:main' "${short_registration}"
grep -Fx 'ForwardSocket=/run/user/0/outershell/my-app' "${short_root}/var/lib/outershell/services/my-app.outerservice"
if short endpoint upsert --backend my-app --port 8000 2>/dev/null; then
    echo "error: an endpoint with no name, of a backend with no name, was accepted" >&2
    exit 1
fi
note="$(short endpoint upsert --backend my-app --name Docs --url /docs --port 8000 2>&1)"
grep -F 'replaces the endpoint my-app:main' <<<"${note}" >/dev/null
[ "$(grep -c '^Argument=endpoint$' "${short_registration}")" -eq 1 ]
grep -Fx 'Argument=Docs' "${short_registration}"
same="$(short endpoint upsert --backend my-app --name Docs --url /docs --port 8000 2>&1)"
[ -z "${same}" ]
short backend upsert --backend named --name "Named app" -- /bin/true
short endpoint upsert --backend named --port 9000
named_short="${short_root}/etc/outershell/registrations.d/named.outerregistration"
grep -Fx 'Argument=named:main' "${named_short}"
if grep -Fx 'Argument=--name' "${named_short}" | sed -n 2p | grep -q .; then
    echo "error: the endpoint recorded a name of its own" >&2
    exit 1
fi

# outerctl image apply sends the recorded registrations to outershelld, the
# backends first, whatever order they were recorded in.
apply_root="${test_root}/apply"
socket_root="$(mktemp -d /tmp/outerctl-apply.XXXXXX)"
trap 'rm -rf "${test_root}" "${socket_root}"; [ -z "${daemon_pid:-}" ] || kill "${daemon_pid}" 2>/dev/null || true' EXIT
image_libraries=(-lpng -lz)
if [ "$(uname -s)" = Darwin ]; then
    image_libraries=(-framework ImageIO -framework CoreGraphics -framework CoreFoundation)
fi
cc -std=gnu17 -O1 -w -o "${test_root}/outershelld" \
    "${repo_root}/Backend/OuterShellBuffer.c" \
    "${repo_root}/Backend/OuterShellAPI.c" \
    "${repo_root}/Backend/OuterShellImage.c" \
    "${repo_root}/Backend/OuterShellPlatform.c" \
    "${repo_root}/outershelld/OuterService.c" \
    "${repo_root}/outershelld/outershelld.c" \
    -ldl -lpthread -lm "${image_libraries[@]}"
applied() { OUTERCTL_IMAGE_ROOT="${apply_root}" "${test_root}/outerctl" image "$@"; }
applied endpoint upsert --backend applied --endpoint-id applied:main --name Applied --url /x \
    --socket-path "${socket_root}/applied.sock"
applied backend upsert --backend applied --name "Applied backend"
applied log add --backend applied --path "${socket_root}/applied.log"
applied backend upsert --backend named --name "Named backend"
applied endpoint upsert --backend named --socket-path "${socket_root}/named.sock"
mkdir -p "${test_root}/home/services"
HOME="${test_root}/home" XDG_CONFIG_HOME="${test_root}/home/config" OUTERSHELL_HOME="${test_root}/home" \
    "${test_root}/outershelld" --service-manager internal \
    --services-dir "${test_root}/home/services" --api-socket-path "${socket_root}/api" \
    --stay-alive >"${test_root}/outershelld.log" 2>&1 &
daemon_pid=$!
for _ in $(seq 100); do [ -S "${socket_root}/api" ] && break; sleep 0.05; done
export OUTERSHELLD_API_SOCKET="${socket_root}/api"
OUTERCTL_IMAGE_ROOT="${apply_root}" "${test_root}/outerctl" image apply
"${test_root}/outerctl" backend list | grep -F 'Applied backend'
"${test_root}/outerctl" endpoint list | grep -F 'applied:main'
"${test_root}/outerctl" log list | grep -F "${socket_root}/applied.log"
"${test_root}/outerctl" endpoint list | grep -F "$(printf 'named:main\tnamed\tNamed backend')"
"${test_root}/outerctl" endpoint upsert --backend named --endpoint-id named:host --socket-path "${socket_root}/host.sock"
"${test_root}/outerctl" endpoint list | grep -F "$(printf 'named:host\tnamed\tNamed backend')"
"${test_root}/outerctl" backend upsert --backend unnamed
if "${test_root}/outerctl" endpoint upsert --backend unnamed --socket-path "${socket_root}/unnamed.sock" 2>/dev/null; then
    echo "error: an endpoint with no name, of a backend with no name, was registered" >&2
    exit 1
fi
OUTERCTL_IMAGE_ROOT="${test_root}/empty" "${test_root}/outerctl" image apply
mkdir -p "${test_root}/broken/etc/outershell/registrations.d"
printf 'Argument=backend\n' >"${test_root}/broken/etc/outershell/registrations.d/broken.outerregistration"
if OUTERCTL_IMAGE_ROOT="${test_root}/broken" "${test_root}/outerctl" image apply 2>/dev/null; then
    echo "error: a malformed registration file was applied" >&2
    exit 1
fi
# Without outershelld, the host command fails; it doesn't record into the image.
OUTERSHELLD_API_SOCKET="${socket_root}/missing" OUTERCTL_IMAGE_ROOT="${test_root}/fallback" \
    "${test_root}/outerctl" endpoint upsert --backend applied --endpoint-id applied:other \
    --name Applied --socket-path /tmp/x.sock 2>/dev/null && exit 1
test ! -e "${test_root}/fallback"

# The documentation teaches only image backend upsert and image endpoint upsert.
if grep -rn -e 'image add-endpoint' -e 'image add-app' \
    "${repo_root}/Docs" "${repo_root}"/*.md "${repo_root}/Container/Support/share" \
    "${repo_root}/Frontend" "${repo_root}/Resources/OuterShellWeb" "${repo_root}/Windows/README.md" \
    "${repo_root}/Windows/test-containers.ps1" "${repo_root}/Scripts/sync_container_docs.py"; then
    echo "error: the documentation still shows image add-endpoint or image add-app" >&2
    exit 1
fi

echo "outerctl image registration tests passed"
