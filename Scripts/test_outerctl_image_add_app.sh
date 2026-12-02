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
native_registration="${native_root}/etc/outershell/apps.d/org.outershell.image.jupyter-work.sh"
grep -Fx 'Start=manual' "${native_service}"
grep -Fx 'Executable=/opt/venvs/default/bin/jupyter-lab' "${native_service}"
grep -Fx 'Argument=--ServerApp.sock=/run/user/0/org.outershell.image.jupyter-work' "${native_service}"
grep -Fx 'ReadySocket=/run/user/0/org.outershell.image.jupyter-work' "${native_service}"
grep -Fx 'Ready=http' "${native_service}"
grep -F -- "--url '/lab'" "${native_registration}"
test -d "${native_root}/work"
/bin/sh -n "${native_registration}"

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
grep -Fx 'ForwardSocket=/run/user/0/org.outershell.image.rstudio' "${tcp_service}"
grep -Fx 'Ready=http' "${tcp_service}"
test ! -e "${tcp_root}/opt/outershell/image-apps"

alias_root="${test_root}/alias"
OUTERCTL_IMAGE_ROOT="${alias_root}" "${test_root}/outerctl" image add-app \
    --id rstudio --name "RStudio Server" --tcp-port 8787 \
    -- /usr/lib/rstudio-server/bin/rserver --server-daemonize=0
cmp "${alias_root}/var/lib/outershell/services/org.outershell.image.rstudio.outerservice" "${tcp_service}"
cmp "${alias_root}/etc/outershell/apps.d/org.outershell.image.rstudio.sh" \
    "${tcp_root}/etc/outershell/apps.d/org.outershell.image.rstudio.sh"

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
grep -F 'add-app is an alias of add-endpoint' <<<"${usage}" >/dev/null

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

echo "outerctl image registration tests passed"
