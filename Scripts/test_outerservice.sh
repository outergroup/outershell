#!/bin/sh
set -eu

repo_root="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
build_dir="${TMPDIR:-/tmp}/outerservice-test-$$"
home_dir="$build_dir/home"
services_dir="$home_dir/services"
api_socket="$build_dir/api.socket"
http_socket="$build_dir/http.socket"
start_log="$build_dir/starts.log"
fail_once="$build_dir/fail-once"
daemon_log="$build_dir/outershelld.log"
cc_command="${CC:-cc}"
test_cflags="${OUTERSERVICE_TEST_CFLAGS:--O2}"
image_libraries="-lpng -lz"
if [ "$(uname -s)" = "Darwin" ]; then
    image_libraries="-framework ImageIO -framework CoreGraphics -framework CoreFoundation"
fi

cleanup() {
    if [ -n "${daemon_pid:-}" ]; then
        kill -TERM "$daemon_pid" >/dev/null 2>&1 || true
        wait "$daemon_pid" >/dev/null 2>&1 || true
    fi
    rm -rf "$build_dir"
}
trap cleanup EXIT INT TERM

mkdir -p "$services_dir"
"$cc_command" -std=gnu17 $test_cflags -o "$build_dir/fixture" "$repo_root/Tests/OuterServiceFixture.c"
"$cc_command" -std=gnu17 $test_cflags -o "$build_dir/dynamic-test" \
    "$repo_root/Tests/OuterServiceDynamicTest.c" \
    "$repo_root/outershelld/OuterService.c" \
    -lpthread
"$build_dir/dynamic-test" "$build_dir/dynamic" "$build_dir/fixture"
"$cc_command" -std=gnu17 $test_cflags -o "$build_dir/forward-test" \
    "$repo_root/Tests/OuterServiceForwardTest.c" \
    "$repo_root/outershelld/OuterService.c" \
    -lpthread
"$build_dir/forward-test" "$build_dir/forward"
"$cc_command" -std=gnu17 $test_cflags -o "$build_dir/outershelld" \
    "$repo_root/Backend/OuterShellBuffer.c" \
    "$repo_root/Backend/OuterShellAPI.c" \
    "$repo_root/Backend/OuterShellImage.c" \
    "$repo_root/Backend/OuterShellPlatform.c" \
    "$repo_root/outershelld/OuterService.c" \
    "$repo_root/outershelld/outershelld.c" \
    -ldl -lpthread -lm $image_libraries

cat > "$services_dir/test.http.outerservice" <<EOF
[Service]
Format=1
Name=Socket test
Executable=$build_dir/fixture
WorkingDirectory=$build_dir
Environment=FIXTURE_START_LOG=$start_log
Environment=FIXTURE_FAIL_ONCE=$fail_once
Start=socket
Restart=on-failure
RestartDelayMilliseconds=25
StopTimeoutMilliseconds=500
LogPath=$build_dir/fixture.log

[Socket.http]
Type=unix
Path=$http_socket
Mode=0600
Backlog=8
EOF

OUTERSHELL_HOME="$home_dir" "$build_dir/outershelld" \
    --service-manager internal \
    --services-dir "$services_dir" \
    --api-socket-path "$api_socket" \
    --stay-alive >"$daemon_log" 2>&1 &
daemon_pid=$!

attempts=100
while [ "$attempts" -gt 0 ] && { [ ! -S "$api_socket" ] || [ ! -S "$http_socket" ]; }; do
    sleep 0.05
    attempts=$((attempts - 1))
done
[ -S "$api_socket" ]
[ -S "$http_socket" ]
[ ! -e "$start_log" ]

response="$(curl --silent --show-error --max-time 5 --unix-socket "$http_socket" http://localhost/)"
[ "$response" = "outerservice works" ]
[ "$(wc -l < "$start_log" | tr -d ' ')" -eq 2 ]

kill -TERM "$daemon_pid"
wait "$daemon_pid"
daemon_pid=""
[ ! -e "$http_socket" ]

cat > "$services_dir/bad.outerservice" <<EOF
[Service]
Format=1
Executable=relative/path
EOF
if OUTERSHELL_HOME="$home_dir" "$build_dir/outershelld" \
    --service-manager internal \
    --services-dir "$services_dir" \
    --api-socket-path "$api_socket" \
    --stay-alive >"$daemon_log.bad" 2>&1; then
    echo "invalid service file was accepted" >&2
    exit 1
fi
grep -q "invalid, duplicate, or unknown key Executable" "$daemon_log.bad"

rm -f "$services_dir/bad.outerservice"
cat > "$services_dir/essential.outerservice" <<EOF
[Service]
Format=1
Executable=/bin/sh
Argument=-c
Argument=exit 7
Start=eager
Restart=never
Essential=true
EOF
set +e
OUTERSHELL_HOME="$home_dir" "$build_dir/outershelld" \
    --service-manager internal \
    --services-dir "$services_dir" \
    --api-socket-path "$api_socket" \
    --stay-alive >"$daemon_log.essential" 2>&1
essential_status=$?
set -e
[ "$essential_status" -eq 7 ]

# An inherited environment, with the service's own variables in place of
# inherited ones of the same name.
inherit_dir="$build_dir/inherit"
mkdir -p "$inherit_dir/services"
cat > "$inherit_dir/services/env.outerservice" <<EOF
[Service]
Format=1
Executable=/bin/sh
Argument=-c
Argument=env > "\$ENV_OUT.tmp" && mv "\$ENV_OUT.tmp" "\$ENV_OUT"; exec sleep 30
Environment=HOME=/service-home
Environment=ENV_OUT=$inherit_dir/env
EnvironmentPolicy=inherit
Start=eager
Restart=never
EOF
HOME=/inherited-home INHERITED_ONLY=kept OUTERSHELLD_API_SOCKET=/inherited.socket LISTEN_PID=1 LISTEN_FDS=1 \
    OUTERSHELL_HOME="$home_dir" "$build_dir/outershelld" \
    --service-manager internal \
    --services-dir "$inherit_dir/services" \
    --api-socket-path "$inherit_dir/api" \
    --stay-alive >"$daemon_log.inherit" 2>&1 &
daemon_pid=$!
attempts=100
while [ "$attempts" -gt 0 ] && [ ! -e "$inherit_dir/env" ]; do
    sleep 0.05
    attempts=$((attempts - 1))
done
grep -Fx 'INHERITED_ONLY=kept' "$inherit_dir/env" >/dev/null
[ "$(grep -c '^HOME=' "$inherit_dir/env")" -eq 1 ]
grep -Fx 'HOME=/service-home' "$inherit_dir/env" >/dev/null
[ "$(grep -c '^OUTERSHELLD_API_SOCKET=' "$inherit_dir/env")" -eq 1 ]
grep -Fx "OUTERSHELLD_API_SOCKET=$inherit_dir/api" "$inherit_dir/env" >/dev/null
if grep -qx -e 'LISTEN_PID=1' -e 'LISTEN_FDS=.*' "$inherit_dir/env"; then
    echo "the manager's socket activation variables were inherited" >&2
    exit 1
fi
kill -TERM "$daemon_pid"
wait "$daemon_pid" || true
daemon_pid=""

printf 'outerservice parser, live add/remove, socket activation, restart, readiness, forwarding, inherited environment, essential exit, and shutdown tests passed\n'
