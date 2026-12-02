"""Containers through outershelld on macOS, against this Mac's real runtimes.

Scripts/test_macos_containers.sh builds outershelld as the agent runs it, with a
standalone main, and runs this with the folder that holds it. The daemon gets a
home of its own, so the socket allowlist, endpoint names, and registry it writes
are temporary; Docker builds use a test-only support image instead of
outershell/support. Apple container builds can't substitute it, so the scenario
runs Apple container only when its image store has no outershell/support, and
removes the one it builds. Everything the scenario creates in the runtimes is
removed at the end, and nothing else is touched.

Usage: macos_containers_scenario.py DAEMON_FOLDER [docker] [apple.container]
"""
import base64
import http.client
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from container_messages import api_reference, container_request  # noqa: E402
from offset_archive import offset_archive_decode  # noqa: E402

DAEMON = os.path.abspath(sys.argv[1])
RUNTIMES = sys.argv[2:] or ["docker"]
TOOLS = {"docker": "docker", "apple.container": "container"}
SUPPORT = f"outershell-test/support:{os.getpid()}"
W = tempfile.mkdtemp(prefix="osc.", dir="/tmp")
HOME = os.path.join(W, "home")
for folder in ("state", "services", "data"):
    os.makedirs(os.path.join(HOME, folder))
environment = dict(os.environ, HOME=HOME, OUTERSHELL_HOME=HOME + "/state", OUTERSHELLD_API_SOCKET=W + "/api",
                   DOCKER_CONFIG=os.path.expanduser("~/.docker"), OUTER_SHELL_CONTAINER_SUPPORT_IMAGE=SUPPORT,
                   PATH=os.path.expanduser("~/.docker/bin") + ":/usr/local/bin:/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin")
log = open(W + "/outershelld.log", "ab")
daemon = subprocess.Popen([DAEMON + "/outershelld", "--service-manager", "internal", "--services-dir", HOME + "/services",
                           "--api-socket-path", W + "/api", "--stay-alive"], env=environment, stdout=log, stderr=log)
for _ in range(100):
    if os.path.exists(W + "/api"):
        break
    time.sleep(0.1)
created = []
relays = f"/private/tmp/outershell-{os.getuid()}/container-relays"


def exchange(data):
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(900)
        connection.connect(W + "/api")
        connection.sendall(struct.pack("<I", len(data)) + data)

        def exact(count):
            received = b""
            while len(received) < count:
                part = connection.recv(count - len(received))
                assert part
                received += part
            return received
        return exact(struct.unpack("<I", exact(4))[0])


def request(operation, workspace_id="", arguments=None):
    reply = exchange(container_request(operation, workspace_id, arguments))
    error = api_reference(reply, 6).decode() if struct.unpack_from("<I", reply, 2)[0] else None
    result, snapshot = api_reference(reply, 14), api_reference(reply, 22)
    return error, offset_archive_decode(result) if result else {}, offset_archive_decode(snapshot) if snapshot else {}


def workspace(identifier):
    return next((item for item in request("list")[2]["workspaces"] if item["id"] == identifier), None)


def wait(identifier, seconds=900):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        current = workspace(identifier)
        if current and current["state"] not in ("creating", "rebuilding"):
            return current
        time.sleep(2)
    raise AssertionError("still building")


def tool(runtime, *arguments):
    return subprocess.run([TOOLS[runtime], *arguments], capture_output=True, text=True, env=environment, timeout=600)


def check(label, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + label, "" if condition else str(detail)[:3000], flush=True)
    if not condition:
        check.failed = True


check.failed = False


def outerctl(*arguments):
    result = subprocess.run([DAEMON + "/outerctl", *arguments], env=environment, capture_output=True, text=True, timeout=600)
    return result.returncode, result.stdout.strip(), result.stderr.strip()


def environments():
    reply = exchange(struct.pack("<H", 34))
    count, row_size, rows = struct.unpack_from("<III", reply, 12)

    def text(offset):
        start, length = struct.unpack_from("<II", reply, offset)
        return reply[start:start + length].decode()
    return [[text(rows + index * row_size + field * 8) for field in range(9)] for index in range(count)]


def http_get(socket_path, path="/index.html"):
    connection = http.client.HTTPConnection("localhost", timeout=10)
    connection.sock = socket.socket(socket.AF_UNIX)
    connection.sock.settimeout(10)
    connection.sock.connect(socket_path)
    connection.request("GET", path)
    return connection.getresponse().read()


# A server that answers with its environment.
ENVIRONMENT_SERVER = base64.b64encode(b"""import http.server, os
class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = "".join(f"{k}={v}\\n" for k, v in sorted(os.environ.items())).encode()
        self.send_response(200); self.send_header("Content-Length", str(len(body))); self.end_headers(); self.wfile.write(body)
http.server.HTTPServer(("127.0.0.1", 8002), Handler).serve_forever()
""").decode()

DOCKERFILE = ("FROM alpine:3.22\nCOPY --from=outershell/support /outershell-rootfs/ /\n"
              "RUN apk add --no-cache python3 && mkdir -p /srv/t && echo hello-from-{runtime} > /srv/t/index.html\n"
              "VOLUME /data\n"
              "RUN outerctl image add-endpoint --id test --name Test --port 8000 -- /usr/bin/python3 -m http.server 8000 "
              "--bind 127.0.0.1 --directory /srv/t\n"
              "RUN outerctl image backend upsert --backend org.example.pair --name Pair "
              "-- /usr/bin/python3 -m http.server 8001 --bind 127.0.0.1 --directory /srv/t "
              "&& outerctl image endpoint upsert --backend org.example.pair --endpoint-id org.example.pair:main "
              "--name Pair --port 8001\n"
              "RUN echo " + ENVIRONMENT_SERVER + " | base64 -d > /srv/environment.py\n"
              "ENV BEFORE_DECLARATION=before\n"
              "RUN outerctl image add-endpoint --id environment --name Environment --port 8002 "
              "-- /usr/bin/python3 /srv/environment.py\n"
              "ENV AFTER_DECLARATION=after HOME=/image-home\n")


def running_app(identifier, seconds=120):
    deadline = time.monotonic() + seconds
    current = None
    while time.monotonic() < deadline:
        current = workspace(identifier)
        app = next((a for a in current["apps"] if a["serviceID"].endswith("test") and a.get("externalSocketPath")), None)
        if app and app.get("isRunning"):
            return app
        time.sleep(2)
    return None


def scenario(runtime, others):
    name = runtime.split(".")[0]
    error, result, _ = request("supportImage", arguments={"runtimeProviderID": runtime})
    check(f"{name}: test support image built", error is None, error)
    error, _, snapshot = request("create", arguments={"name": f"Overnight {name}", "runtimeProviderID": runtime,
                                                      "dockerfile": DOCKERFILE.format(runtime=name), "cpus": 2,
                                                      "memoryInMB": 1024})
    check(f"{name}: create accepted", error is None, error)
    if error:
        return
    identifier = next(w["id"] for w in snapshot["workspaces"] if w["name"] == f"Overnight {name}")
    created.append((runtime, identifier))
    current = wait(identifier)
    check(f"{name}: container runs", current["state"] == "running", current.get("buildProgress", {}).get("log", "")[-3000:])
    check(f"{name}: runtime recorded", current["runtime"]["providerID"] == runtime, current["runtime"])
    check(f"{name}: support available", current["outerShellSupport"]["status"] == "available", current["outerShellSupport"])
    runtime_name = current["runtimeName"]
    listed = next((a for a in current["apps"] if a["serviceID"].endswith("test")), None)
    error, _, _ = request("startApp", identifier, {"serviceID": listed["serviceID"] if listed else ""})
    check(f"{name}: startApp", error is None, error)
    app = running_app(identifier)
    check(f"{name}: app runs behind a relay", app and app["externalSocketPath"].startswith(f"{relays}/{identifier[:8]}/"), app)
    if app:
        body = http_get(app["externalSocketPath"])
        check(f"{name}: HTTP through the relay reaches the app", f"hello-from-{name}".encode() in body, body[:200])
        tools = tool(runtime, "exec", runtime_name, "sh", "-c", "command -v bash curl socat || true")
        check(f"{name}: the image has no bash, curl or socat", tools.returncode == 0 and tools.stdout.strip() == "",
              (tools.stdout, tools.stderr))
        allowlist = open(HOME + "/Library/Application Support/org.outerssh/http-unix.allow").read()
        check(f"{name}: relay is in the (temporary) allowlist", app["externalSocketPath"] in allowlist, allowlist)
        endpoints = open(HOME + "/Library/Application Support/org.outerssh/endpoints.d/outershell-containers").read()
        check(f"{name}: endpoint name published", app["externalSocketPath"] in endpoints, endpoints)
        error, result, _ = request("appLogs", identifier, {"serviceID": app["serviceID"]})
        check(f"{name}: app logs", error is None and "logPayload" in result.get("appLog", {}), error)
    write = tool(runtime, "exec", runtime_name, "/bin/sh", "-c", "echo kept > /data/kept")
    check(f"{name}: write persistent data", write.returncode == 0, write.stderr)
    shared = os.path.join(HOME, "data", name)
    os.makedirs(shared)
    open(os.path.join(shared, "hello"), "w").write("from the mac\n")
    error, _, _ = request("mountFolder", identifier, {"hostPath": shared, "name": "Shared Data", "readOnly": True})
    configured = workspace(identifier)["mounts"]
    mount = next((m for m in configured if m["hostPath"] == shared), None)
    check(f"{name}: mountFolder", error is None and mount and mount["guestPath"] == "/workspaces/mounts/shared-data", (error, configured))
    request("rebuild", identifier)
    current = wait(identifier)
    runtime_name = current["runtimeName"]
    read = tool(runtime, "exec", runtime_name, "cat", "/workspaces/mounts/shared-data/hello", "/data/kept")
    check(f"{name}: rebuilt container sees the folder and keeps its data", read.stdout == "from the mac\nkept\n",
          (read.stdout, read.stderr, current.get("buildProgress")))
    check(f"{name}: the rebuilt container keeps its stable name", runtime_name == f"outershell-container-{identifier}",
          runtime_name)
    error, _, _ = request("startApp", identifier, {"serviceID": "org.example.pair"})
    deadline = time.monotonic() + 60
    pair = None
    while time.monotonic() < deadline and not pair:
        pair = next((a for a in workspace(identifier)["apps"] if a["serviceID"] == "org.example.pair"
                     and a.get("isRunning") and a.get("externalSocketPath")), None)
        time.sleep(1)
    error, _, _ = request("startApp", identifier, {"serviceID": "org.outershell.image.environment"})
    deadline = time.monotonic() + 60
    served = None
    while time.monotonic() < deadline and not served:
        served = next((a for a in workspace(identifier)["apps"] if a["serviceID"] == "org.outershell.image.environment"
                       and a.get("isRunning") and a.get("externalSocketPath")), None)
        time.sleep(1)
    lines = http_get(served["externalSocketPath"], "/").decode(errors="replace").splitlines() if served else []
    names = [line.split("=", 1)[0] for line in lines]
    check(f"{name}: an image server starts with the image's ENV, before and after its declaration, and Outer Shell's on top",
          error is None and "BEFORE_DECLARATION=before" in lines and "AFTER_DECLARATION=after" in lines and
          "HOME=/root" in lines and "PATH" in names and len(names) == len(set(names)),
          (error, lines))
    check(f"{name}: image backend upsert and endpoint upsert, after a rebuild",
          error is None and pair is not None and f"hello-from-{name}".encode() in http_get(pair["externalSocketPath"]),
          (error, pair))
    error, _, _ = request("unmountFolder", identifier, {"mountID": mount["id"] if mount else ""})
    check(f"{name}: unmountFolder", error is None and not any(m["hostPath"] == shared for m in workspace(identifier)["mounts"]), error)
    error, _, _ = request("stop", identifier)
    check(f"{name}: stop", error is None and workspace(identifier)["state"] == "stopped", error)
    request("rebuild", identifier)
    current = wait(identifier)
    check(f"{name}: rebuild keeps it stopped, and its name", current["state"] == "stopped" and
          current["runtimeName"] == f"outershell-container-{identifier}", (current.get("buildProgress"), current["runtimeName"]))
    error, _, _ = request("start", identifier)
    check(f"{name}: start", error is None and workspace(identifier)["state"] == "running", error)
    rows = {row[0]: row for row in environments()}
    row = rows.get(identifier)
    check(f"{name}: environment query", row and row[2] == runtime and row[4] == "running" and row[8] == workspace(identifier)["runtimeName"], row)
    error, _, snapshot = request("duplicate", identifier, {"runtimeProviderID": runtime, "name": f"Copy {name}"})
    check(f"{name}: duplicate accepted", error is None, error)
    copy = next((w["id"] for w in snapshot.get("workspaces", []) if w["name"] == f"Copy {name}"), None)
    if copy:
        created.append((runtime, copy))
        current = wait(copy)
        read = tool(runtime, "exec", current.get("runtimeName", ""), "cat", "/data/kept")
        check(f"{name}: duplicate runs with the source's data, under its own stable name", current["state"] == "running" and
              read.stdout == "kept\n" and current.get("runtimeName") == f"outershell-container-{copy}",
              (read.stdout, read.stderr, {key: value for key, value in current.items() if key not in ("apps", "commands")}))
        check(f"{name}: source runs again", workspace(identifier)["state"] == "running")
    error, result, _ = request("containerStorage", arguments={"runtimeProviderID": runtime})
    references = [image["reference"] for image in result.get("storage", {}).get("images", [])]
    check(f"{name}: storage inventory keeps images in use", error is None and
          not any(identifier in reference for reference in references), (error, references))
    for other in others:
        error, _, _ = request("changeRuntime", identifier, {"runtimeProviderID": other})
        check(f"{name}: changeRuntime to {other} accepted", error is None, error)
        current = wait(identifier)
        read = tool(other, "exec", current.get("runtimeName", ""), "cat", "/data/kept")
        check(f"{name}: moved to {other} with its data", current["runtime"]["providerID"] == other and
              current["state"] == "running" and read.stdout == "kept\n", (current.get("buildProgress"), read.stderr))
        created.append((other, identifier))


apple_support = False
try:
    if "apple.container" in RUNTIMES:
        listed = tool("apple.container", "image", "list", "--format", "json")
        names = [image.get("configuration", {}).get("name", "") for image in json.loads(listed.stdout or "[]")]
        apple_support = any(name.split(":")[0] in ("outershell/support", "docker.io/outershell/support") for name in names)
        check("Apple container has no outershell/support of its own", listed.returncode == 0 and not apple_support, names)
        if apple_support:
            RUNTIMES.remove("apple.container")
    _, _, snapshot = request("list")
    providers = {provider["id"]: provider for provider in snapshot["providers"]}
    check("both runtimes are listed", set(providers) == {"docker", "apple.container"}, providers)
    for runtime in RUNTIMES:
        check(f"{runtime} is usable", providers[runtime]["status"] in ("ready", "stopped"), providers[runtime])
    external = None
    if "docker" in RUNTIMES:
        external = tool("docker", "run", "-d", "--name", f"outershell-overnight-external-{os.getpid()}", "alpine:3.22",
                        "sleep", "3600").stdout.strip()
        status, _, error = outerctl("container", "upsert", "--container", "aaaaaaaa-0000-4000-8000-00000000000e",
                                    "--name", "External", "--provider", "docker", "--runtime-name",
                                    f"outershell-overnight-external-{os.getpid()}")
        check("register an external Docker container", status == 0, error)
        attached = workspace("aaaaaaaa-0000-4000-8000-00000000000e")
        check("external container is attached and running", attached and attached["managementKind"] == "attached" and
              attached["state"] == "running", attached)
        status, _, error = outerctl("container", "stop", "--container", "aaaaaaaa-0000-4000-8000-00000000000e")
        check("stopping an external container is refused", status == 1 and "run outside Outer Shell" in error, error)
    for index, runtime in enumerate(RUNTIMES):
        scenario(runtime, RUNTIMES[index + 1:])
finally:
    for runtime, identifier in reversed(created):
        if workspace(identifier):
            error, _, _ = request("delete", identifier)
            check(f"delete {identifier[:8]}", error is None and workspace(identifier) is None, error)
    for runtime, identifier in created:
        left = tool(runtime, "ps" if runtime == "docker" else "list", "-a" if runtime == "docker" else "--all",
                    "--format", "{{.Names}}" if runtime == "docker" else "json").stdout
        check(f"no {runtime} containers left for {identifier[:8]}", identifier not in left, left)
        images = tool(runtime, "image", "ls" if runtime == "docker" else "list").stdout
        check(f"no {runtime} images left for {identifier[:8]}", identifier not in images, images)
        for owner in TOOLS:
            if owner in RUNTIMES:
                volumes = tool(owner, "volume", "ls" if owner == "docker" else "list").stdout
                check(f"no {owner} volumes left for {identifier[:8]}", identifier not in volumes, volumes)
        shutil.rmtree(f"{relays}/{identifier[:8]}", ignore_errors=True)
    if "docker" in RUNTIMES:
        tool("docker", "rm", "--force", f"outershell-overnight-external-{os.getpid()}")
    if "docker" in RUNTIMES:
        tool("docker", "image", "rm", SUPPORT)
    if "apple.container" in RUNTIMES and not apple_support:
        tool("apple.container", "image", "delete", "outershell/support:latest")
    daemon.terminate()
    daemon.wait()
    log.close()
    if check.failed:
        print(f"outershelld log: {W}/outershelld.log")
    else:
        shutil.rmtree(W, ignore_errors=True)
print("FAILED" if check.failed else "macOS container scenario passed.")
sys.exit(1 if check.failed else 0)
