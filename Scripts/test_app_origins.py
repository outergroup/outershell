#!/usr/bin/env python3
"""OUTERSHELL_APP_ORIGIN(S): the encoder matches Outer Loop's, and services started by outershelld receive the variables."""
import base64
import os
import pathlib
import platform
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
OUTER_LOOP_HEADER = ROOT.parent / "Outer-Loop" / "OuterLoop" / "OuterSSH" / "include" / "OuterSSH" / "SSHProxyAddress.h"
PATHS = [
    "/private/tmp/outershell-501/container-relays/2395ecf9/3d81d72531c0d1ae.sock",
    "/run/user/1000/outershell-relays/46a57781/061dbbf5f9e8ae34.sock",
    "/a",
    "/run/user/0/org.outershell.image.openclaw",
    "/" + "x" * 139,
    "\\\\.\\pipe\\org.outershell.docker.0123456789abcdef0123456789abcdef.s-1-5-21-1111111111-2222222222-3333333333-1001",
]

ENCODER_HARNESS = r"""
#include <stdio.h>
#include "OuterShellAppOrigin.h"
int main(int argc, char **argv) {
    char origin[512];
    for (int index = 1; index < argc; index++) {
        if (!outer_shell_address_origin(argv[index], false, origin, sizeof(origin))) return 1;
        puts(origin);
    }
    return 0;
}
"""

OUTER_LOOP_HARNESS = r"""
#include <stdio.h>
#include <string.h>
#include "SSHProxyAddress.h"
int main(int argc, char **argv) {
    char host[1024];
    for (int index = 1; index < argc; index++) {
        size_t length = 0;
        if (!outerssh_proxy_encode_unix_socket_host(argv[index], strlen(argv[index]), host, sizeof(host), &length) &&
            !outerssh_proxy_encode_named_pipe_host(argv[index], strlen(argv[index]), host, sizeof(host), &length)) return 1;
        printf("http://%s\n", host);
    }
    return 0;
}
"""


def expected_origin(path):
    encoded = base64.b32encode(path.encode()).decode().rstrip("=").lower()
    return "http://" + ".".join(encoded[i:i + 50] for i in range(0, len(encoded), 50)) + \
        (".pipe" if path.startswith("\\\\") else ".unix") + ".outerssh.localhost"


def build(directory):
    libraries = ["-framework", "ImageIO", "-framework", "CoreGraphics", "-framework", "CoreFoundation"] \
        if platform.system() == "Darwin" else ["-lpng", "-lz"]
    subprocess.run(["cc", "-std=gnu17", "-O1", "-w", "-o", str(directory / "outershelld"),
                    *(str(ROOT / name) for name in ("Backend/OuterShellBuffer.c", "Backend/OuterShellAPI.c",
                                                    "Backend/OuterShellImage.c", "Backend/OuterShellPlatform.c",
                                                    "outershelld/OuterService.c", "outershelld/outershelld.c")),
                    "-ldl", "-lpthread", "-lm", *libraries], check=True)
    subprocess.run(["c++", "-std=c++17", "-O1", "-I", str(ROOT / "Resources"), "-o", str(directory / "outerctl"),
                    str(ROOT / "Resources" / "outerctl.cpp")], check=True)
    (directory / "encoder.c").write_text(ENCODER_HARNESS)
    subprocess.run(["cc", "-std=gnu17", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "Backend"),
                    "-o", str(directory / "encoder"), str(directory / "encoder.c")], check=True)


def check_encoder(directory):
    ours = subprocess.run([str(directory / "encoder"), *PATHS], capture_output=True, text=True, check=True).stdout.split()
    assert ours == [expected_origin(path) for path in PATHS], ours
    assert subprocess.run([str(directory / "encoder"), "/" + "x" * 140]).returncode != 0
    for address, origin in (("tcp://127.0.0.1:6006", "http://127.0.0.1:6006"), ("tcp://127.0.0.1:65535", "http://127.0.0.1:65535")):
        assert subprocess.run([str(directory / "encoder"), address], capture_output=True, text=True, check=True).stdout.strip() == origin
    for address in ("", "x", "tcp://127.0.0.1:", "tcp://127.0.0.1:0", "tcp://127.0.0.1:65536", "tcp://127.0.0.1:99999999999",
                    "tcp://127.0.0.1:80/", "tcp://10.0.0.1:80", "\\\\.\\pipe\\"):
        assert subprocess.run([str(directory / "encoder"), address], capture_output=True).returncode != 0, address
    assert ours[0].startswith("http://f5yhe2lwmf2gkl3unvyc633vorsxe43imvwgy")
    if OUTER_LOOP_HEADER.exists():
        (directory / "outer-loop.c").write_text(OUTER_LOOP_HARNESS)
        subprocess.run(["cc", "-std=gnu17", "-w", "-I", str(OUTER_LOOP_HEADER.parent),
                        "-I", str(OUTER_LOOP_HEADER.parent.parent), "-o", str(directory / "outer-loop"),
                        str(directory / "outer-loop.c")], check=True)
        theirs = subprocess.run([str(directory / "outer-loop"), *PATHS], capture_output=True, text=True,
                                check=True).stdout.split()
        assert theirs == ours, (theirs, ours)
        print("PASS encoder matches Outer Loop's SSHProxyAddress.h")
    else:
        print("SKIP Outer Loop comparison: SSHProxyAddress.h not found next to this repository")
    print("PASS encoder, length limit, pipes, and published ports")


def wait_for(path):
    for _ in range(200):
        if path.exists() and path.read_text():
            return dict(line.split("=", 1) for line in path.read_text().splitlines() if "=" in line)
        time.sleep(0.05)
    raise AssertionError(f"{path} was not written")


def run_daemon(directory, name, environment, *options):
    home = directory / name
    services = home / "services"
    services.mkdir(parents=True, exist_ok=True)
    api = directory / f"{name}.api"
    env = dict(os.environ, OUTERSHELL_HOME=str(home), HOME=str(home), **environment)
    log = open(directory / f"{name}.log", "w")
    process = subprocess.Popen([str(directory / "outershelld"), "--service-manager", "internal",
                                "--services-dir", str(services), "--api-socket-path", str(api), "--stay-alive",
                                "--database", str(home / "registry.orwa"), *options],
                               env=env, stdout=log, stderr=log)
    for _ in range(200):
        if api.exists():
            break
        time.sleep(0.05)
    return process, api, services, dict(env, OUTERSHELLD_API_SOCKET=str(api))


def service_file(path, output, start):
    path.write_text(f"""[Service]
Format=1
Name=Origin test
Executable=/bin/sh
Argument=-c
Argument=env > {output}; exec sleep 60
EnvironmentPolicy=clean
Start={start}
Restart=never
""")


def check_container_service(directory):
    process, api, services, env = run_daemon(directory, "guest", {"OUTERSHELL_RELAY_DIRECTORY": "/ignored"}, "--container-guest")
    try:
        ctl = lambda *args: subprocess.run([str(directory / "outerctl"), *args], env=env, check=True,
                                           stdout=subprocess.DEVNULL)

        def upsert(app, endpoint="main"):
            ctl("app", "upsert", "--backend", app, "--frontend-id", f"{app}:{endpoint}",
                "--socket-path", f"/run/user/0/{app}.{endpoint}", "--name", app, "--url", "/")

        def assign(app, address, endpoint="main"):
            ctl("app", "upsert", "--backend", app, "--frontend-id", f"{app}:{endpoint}", "--external-socket-path", address)

        def register(app, *endpoints, start="eager", needs=False):
            output = directory / f"{app}.env"
            service = services / f"{app}.outerservice"
            service_file(service, output, start)
            if needs:
                service.write_text(service.read_text() + "NeedsAddress=true\n")
            ctl("backend", "upsert", "--backend", app, "--name", app)
            for endpoint in endpoints or ("main",):
                upsert(app, endpoint)
            ctl("backend", "upsert", "--backend", app, "--name", app, "--service-file", str(service), "--outershell-owns", "true")
            return output

        def again(output):
            output.unlink()
            return wait_for(output)

        relay = "/private/tmp/outershell-501/container-relays/2395ecf9/3d81d72531c0d1ae.sock"
        values = wait_for(register("plain"))
        assert not any(name.startswith("OUTERSHELL_APP_ORIGIN") for name in values), values
        print("PASS a container app without an address isn't given one")

        waiting = register("waiting", needs=True)
        time.sleep(1)
        assert not waiting.exists()
        upsert("waiting")
        time.sleep(0.5)
        assert not waiting.exists()
        assign("waiting", relay)
        values = wait_for(waiting)
        assert values["OUTERSHELL_APP_ORIGIN"] == values["OUTERSHELL_APP_ORIGINS"] == expected_origin(relay), values
        print("PASS an app that needs its address starts when it is assigned")

        waiting.unlink()
        assign("waiting", relay)
        upsert("waiting")
        time.sleep(1)
        assert not waiting.exists(), "restarted without a change"
        assign("waiting", "tcp://127.0.0.1:6006")
        assert wait_for(waiting)["OUTERSHELL_APP_ORIGIN"] == "http://127.0.0.1:6006"
        pipe = "\\\\.\\pipe\\org.outershell.docker.abc"
        waiting.unlink()
        assign("waiting", pipe)
        assert wait_for(waiting)["OUTERSHELL_APP_ORIGIN"] == expected_origin(pipe)
        print("PASS it restarts when its address changes, and only then")

        two = register("two", "first", "second", needs=True)
        assign("two", "/a", "first")
        time.sleep(1)
        assert not two.exists()
        assign("two", "/b", "second")
        values = wait_for(two)
        assert values["OUTERSHELL_APP_ORIGINS"].split() == [expected_origin("/a"), expected_origin("/b")], values
        assert "OUTERSHELL_APP_ORIGIN" not in values
        print("PASS it waits for all of its endpoints")

        manual = register("manual", start="manual", needs=True)
        assign("manual", relay)
        time.sleep(1)
        assert not manual.exists(), "a manual app must not be started by its address"
        plain = directory / "plain.env"
        plain.unlink()
        assign("plain", relay)
        time.sleep(1)
        assert not plain.exists(), "an app that doesn't need its address must not be restarted"
        print("PASS an address doesn't start or restart any other app")
        assert subprocess.run([str(directory / "outerctl"), "app", "upsert", "--backend", "plain", "--frontend-id", "plain:main",
                               "--external-socket-path", "tcp://10.0.0.1:80"], env=env, capture_output=True).returncode != 0
    finally:
        process.terminate()
        process.wait(timeout=10)
    process, api, services, env = run_daemon(directory, "guest", {}, "--container-guest")
    try:
        output = directory / "waiting.env"
        output.unlink()
        assert wait_for(output)["OUTERSHELL_APP_ORIGIN"] == expected_origin(pipe)
        print("PASS an assigned address survives a container restart")
    finally:
        process.terminate()
        process.wait(timeout=10)


def check_host_service(directory):
    process, api, services, env = run_daemon(directory, "host", {})
    try:
        ctl = lambda *args: subprocess.run([str(directory / "outerctl"), *args], env=env, check=True,
                                           stdout=subprocess.DEVNULL)
        output = directory / "host.env"
        service = services / "com.example.two.outerservice"
        service_file(service, output, "eager")
        ctl("backend", "upsert", "--backend", "com.example.two", "--name", "Two endpoints")
        for name in ("first", "second"):
            ctl("app", "upsert", "--backend", "com.example.two", "--frontend-id", f"com.example.two:{name}",
                "--socket-path", f"/tmp/example-{name}.sock", "--name", name, "--url", "/")
        ctl("backend", "upsert", "--backend", "com.example.two", "--name", "Two endpoints",
            "--service-file", str(service), "--outershell-owns", "true")
        values = wait_for(output)
        assert values.get("OUTERSHELL_APP_ORIGINS", "").split() == [
            expected_origin("/tmp/example-first.sock"), expected_origin("/tmp/example-second.sock")], values
        assert "OUTERSHELL_APP_ORIGIN" not in values, values
        print("PASS a host app with two endpoints gets both origins and no single origin")
    finally:
        process.terminate()
        process.wait(timeout=10)


def main():
    with tempfile.TemporaryDirectory(prefix="origins-", dir="/tmp") as temporary:
        directory = pathlib.Path(temporary)
        build(directory)
        check_encoder(directory)
        check_container_service(directory)
        check_host_service(directory)
    print("PASS app origins")


if __name__ == "__main__":
    sys.exit(main())
