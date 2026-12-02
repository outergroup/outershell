"""A Linux outershelld with a fake rootless Docker, for container tests.

The fake docker keeps its containers, images and volumes in a JSON file and logs
every command. Images built from a Dockerfile that contains FAILBUILD fail to
build; containers of images whose Dockerfile contains FAILSTART exit when they
start. Running containers answer `exec` like Outer Shell's support in a
container, and speak outershell-socket-bridge's frames, so outershelld's relays
reach a fake service manager.
"""
import contextlib
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from offset_archive import offset_archive_decode, offset_archive_encode  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
OPERATIONS = (
    "list", "checkRuntimes", "containerStorage", "cleanContainerStorage", "cleanContainerBuildCache",
    "create", "duplicate", "changeRuntime", "rename", "start", "stop", "restart", "delete",
    "mountFolder", "unmountFolder", "chooseFolder", "updateDockerfile", "updateContainerConfiguration",
    "updateResources", "rebuild", "startApp", "stopApp", "restartApp", "appLogs", "publishSocket",
    "prepareShare", "beginImport", "cancelImport", "finishImport", "supportImage", "configure",
)
INIT = "/usr/local/bin/outershell-container-init"

FAKE_DOCKER = r'''#!/usr/bin/env python3
import fcntl, hashlib, json, os, re, struct, sys
STATE = os.path.join(os.environ["FAKE_STATE"], "docker.json")
LOCK = open(STATE + ".lock", "a")
fcntl.flock(LOCK, fcntl.LOCK_EX)
INIT = "/usr/local/bin/outershell-container-init"
arguments = sys.argv[1:]
def load():
    try:
        with open(STATE) as f: return json.load(f)
    except FileNotFoundError:
        return {"containers": {}, "images": {}, "volumes": [], "log": [], "count": 0}
state = load()
state["log"].append({"arguments": arguments, "host": os.environ.get("DOCKER_HOST"),
                     "context": os.environ.get("DOCKER_CONTEXT"), "buildkit": os.environ.get("DOCKER_BUILDKIT")})
def save():
    with open(STATE + ".tmp", "w") as f: json.dump(state, f)
    os.replace(STATE + ".tmp", STATE)
def finish(code=0, out="", err=""):
    save()
    sys.stdout.write(out); sys.stderr.write(err)
    sys.exit(code)
def find(reference):
    for key, value in state["containers"].items():
        if reference in (key, value["name"]): return key, value
    return None, None
def image_key(reference):
    for key, value in state["images"].items():
        if value["id"] == reference: return key
    return reference if ":" in reference.rsplit("/", 1)[-1] or reference.startswith("sha256:") else reference + ":latest"
def option(name, default=None):
    return arguments[arguments.index(name) + 1] if name in arguments else default
if state.get("down") and arguments[0] not in ("version",):
    finish(1, err="Cannot connect to the Docker daemon at unix:///run/docker.sock. Is the docker daemon running?")
if arguments[0] == "container": arguments.pop(0)
command = arguments[0]
if state.get("slow") and command == "inspect":
    import time
    fcntl.flock(LOCK, fcntl.LOCK_UN)
    time.sleep(state["slow"])
    fcntl.flock(LOCK, fcntl.LOCK_EX)
if command == "info":
    fmt = arguments[2] if len(arguments) > 2 else ""
    if fmt == "{{.Architecture}}": finish(0, "arm64\n")
    options = ["name=seccomp", "name=rootless"] if state.get("rootless", True) else ["name=seccomp"]
    finish(0, json.dumps({"securityOptions": options, "cpus": state.get("cpus", 4), "memoryBytes": state.get("memory", 8 << 30)}) + "\n")
if command == "version": finish(0, state.get("version", "29.0.0") + "\n")
if command == "buildx": finish(0 if state.get("buildx", True) else 1, "github.com/docker/buildx v0.20\n")
if command == "build":
    tag = image_key(option("--tag"))
    text = ""
    path = option("--file") or os.path.join(arguments[-1], "Dockerfile")
    with open(path) as f: text = f.read()
    if "FAILBUILD" in text: finish(1, "#1 building\nerror: FAILBUILD\n")
    labels = {}
    for line in text.splitlines():
        if line.strip().upper().startswith("LABEL "):
            key, _, value = line.strip()[6:].partition("=")
            labels[key] = value
    if option("--label"):
        key, _, value = option("--label").partition("=")
        labels[key] = value
    volumes = {m: {} for line in text.splitlines() for m in re.findall(r"^VOLUME\s+(\S+)", line.strip())}
    entry = INIT if INIT in text else ("/bin/sh" if "ENTRYPOINT" in text else "/bin/sh")
    state["images"][tag] = {"labels": labels, "volumes": volumes, "failstart": "FAILSTART" in text, "entry": entry,
                            "id": "sha256:" + hashlib.sha256((tag + text).encode()).hexdigest(), "dockerfile": text}
    finish(0, "#1 [internal] load build definition\n#2 DONE\n")
if command == "image" and arguments[1] == "inspect":
    image = state["images"].get(image_key(arguments[2]))
    if not image: finish(1, err="Error: No such image: " + arguments[2])
    tags = [k for k, v in state["images"].items() if v["id"] == image["id"] and not v.get("untagged")]
    finish(0, json.dumps([{"Id": image["id"], "RepoTags": tags, "RepoDigests": [], "Size": 1000,
                           "Config": {"Volumes": image["volumes"] or None, "Labels": image["labels"] or None}}]))
if command == "image" and arguments[1] in ("ls", "list"):
    finish(0, "".join(v["id"] + "\n" for v in state["images"].values()))
if command == "image" and arguments[1] == "rm":
    key = image_key(arguments[2])
    if state["images"].pop(key, None) is None: finish(1, err="No such image")
    finish(0, "Untagged: " + key + "\n")
if command == "ps":
    finish(0, "".join(k + "\n" for k in state["containers"]))
if command == "create":
    state["count"] += 1
    key = hashlib.sha256(str(state["count"]).encode()).hexdigest()
    image = image_key(arguments[-1])
    built = state["images"].get(image, {})
    state["containers"][key] = {"name": option("--name"), "state": "created", "image": image, "arguments": arguments,
                                "failstart": built.get("failstart", False), "entry": built.get("entry", "/bin/sh")}
    finish(0, key + "\n")
if command in ("start", "stop", "restart"):
    key, container = find(arguments[-1])
    if not container: finish(1, err="Error: No such container: " + arguments[-1])
    if command == "stop": container["state"] = "exited"
    else:
        container["state"] = "exited" if container.get("failstart") else "running"
    finish(0, arguments[-1] + "\n")
if command == "rm":
    key, container = find(arguments[-1])
    if not container: finish(1, err="Error: No such container: " + arguments[-1])
    del state["containers"][key]
    finish(0, arguments[-1] + "\n")
if command == "inspect":
    if "--format" in arguments:
        fmt = option("--format")
        key, container = find(arguments[-1])
        if not container: finish(1, err="Error: No such object: " + arguments[-1])
        status = container["state"]
        values = {"{{.State.Status}}": status, "{{.State.Status}} {{.Path}}": status + " " + container.get("entry", "/bin/sh"),
                  "{{.Config.Image}}": container["image"],
                  "{{.Id}}\t{{.State.Status}}\t{{.Config.Image}}": key + "\t" + status + "\t" + container["image"]}
        finish(0, values[fmt] + "\n")
    key, container = find(arguments[-1])
    if not container: finish(1, err="No such object")
    image = state["images"].get(container["image"], {})
    finish(0, json.dumps([{"Id": key, "Image": image.get("id", container["image"])}]))
if command == "port":
    key, container = find(arguments[-1])
    lines = ""
    for index, value in enumerate(container["arguments"] if container else []):
        if value == "--publish":
            host = container["arguments"][index + 1].split(":")
            lines += host[2].split("/")[0] + "/tcp -> 127.0.0.1:" + host[1] + "\n"
    finish(0, lines)
if command == "logs": finish(0, "container log line\n")
if command in ("update", "cp", "builder"): finish(0, "Total reclaimed space: 1.5GB\n" if command == "builder" else "")
if command == "system": finish(0, json.dumps({"Type": "Build Cache", "Size": "2GB", "Reclaimable": "1.5GB (75%)"}) + "\n")
if command == "volume":
    name = arguments[-1]
    if arguments[1] == "inspect": finish(0 if name in state["volumes"] else 1, "[]" if name in state["volumes"] else "")
    if arguments[1] == "create": state["volumes"].append(name); finish(0, name + "\n")
    if arguments[1] in ("rm", "remove"): state["volumes"].remove(name); finish(0, name + "\n")
if command == "run":
    transfer = next(v for i, v in enumerate(arguments) if arguments[i - 1] == "--mount" and ",target=/transfer" in v)
    folder = transfer.split("source=")[1].split(",target=")[0]
    archive = arguments[arguments.index("-cpf" if "-cpf" in arguments else "-xpf") + 1].replace("/transfer/", "")
    if "-cpf" in arguments:
        with open(os.path.join(folder, archive), "w") as f: f.write("volume data")
    finish(0)
if command == "exec":
    interactive = "--interactive" in arguments
    rest = [a for a in arguments[1:] if a != "--interactive"]
    if rest[0] == "--user": rest = rest[2:]
    if rest[0] == "-it": rest = rest[1:]
    name, program = rest[0], rest[1:]
    if program and program[0] == "/usr/bin/env":
        program = program[2:]
        while program and "=" in program[0]: program = program[1:]
    key, container = find(name)
    if not container or container["state"] != "running": finish(1, err="Error response from daemon: container is not running")
    joined = " ".join(program)
    apps = state.get("apps", [])
    if program[:3] == ["/usr/local/bin/outerctl", "app", "list"]:
        headers = ["service_id", "frontend_id", "display_name", "socket_path", "external_socket_path", "url", "icon_path",
                   "endpoint_kind", "scheme", "host", "port"]
        rows = ["\t".join(headers)]
        for app in apps:
            rows.append("\t".join(str(app.get(h, "")) for h in headers))
        finish(0, "\n".join(rows) + "\n")
    if program[:3] == ["/usr/local/bin/outerctl", "app", "upsert"]:
        service = program[program.index("--backend") + 1]
        for app in apps:
            if app["service_id"] == service: app["external_socket_path"] = program[program.index("--external-socket-path") + 1]
        finish(0)
    if program[:3] == ["/usr/local/bin/outerctl", "image", "list-commands"]: finish(0, "")
    if program[:2] == ["/usr/local/bin/outershell-socket-bridge", "--version"]:
        version = container.get("bridge", state.get("bridge", "outershell-socket-bridge 1"))
        finish(0 if version else 127, version + "\n")
    if program[:2] == ["/bin/sh", "-c"] and "install -m 0755 /tmp/outershell-socket-bridge" in joined:
        container["bridge"] = "outershell-socket-bridge 1"; finish(0)
    if program[:2] == ["/bin/sh", "-c"] and "uname -m" in joined: finish(0, "aarch64")
    if program[:1] == ["/usr/bin/test"]: finish(0 if program[2] in state.get("sockets", []) else 1)
    if program[:1] == ["/bin/ls"]: finish(0, "".join(app["service_id"] + ".sh\n" for app in apps))
    if "outershelld-api ]; then printf available" in joined: finish(0, "available" if state.get("support", True) else "missing")
    if "stat -c %u" in joined: finish(0, "0\n")
    if "image-apps" in joined:
        finish(0, "".join(f"{a['service_id']}\t{a['declared_port']}\t{a['declared_socket']}\n" for a in apps if a.get("declared_port")))
    if program[:2] == ["/usr/local/bin/outershell-socket-bridge", "bridge"] and interactive:
        save()
        fcntl.flock(LOCK, fcntl.LOCK_UN)
        bridge(state, name)
    finish(0)
finish(2, err="fake docker: unsupported command " + " ".join(arguments))
'''

FAKE_BRIDGE = r'''
def bridge(state, name):
    import select
    out = sys.stdout.buffer
    def frame(kind, stream, payload=b""):
        out.write(struct.pack("<IHHII", 0x3142524F, 1, kind, stream, len(payload)) + payload); out.flush()
    def reference(offset, payload, data):
        struct.pack_into("<II", payload, offset, len(payload) + len(data), len(data))
    def response(route, query, body):
        if route == 1:
            backends = []
            for app in state.get("apps", []):
                record = bytearray(48)
                strings = b""
                for offset, value in ((0, app["service_id"]), (40, "running" if app.get("running") else "stopped")):
                    struct.pack_into("<II", record, offset, 48 + len(strings), len(value.encode()))
                    strings += value.encode()
                backends.append(bytes(record) + strings)
            payload = bytearray(12 + 8 * len(backends))
            struct.pack_into("<I", payload, 8, len(backends))
            for index, backend in enumerate(backends):
                struct.pack_into("<II", payload, 12 + index * 8, len(payload), len(backend)); payload += backend
            body_out = bytes(payload)
        elif route == 7:
            since = int(dict(part.split(b"=") for part in query.split(b"&")).get(b"sinceBackends", b"0"))
            import time
            for _ in range(10):
                with open(STATE) as current:
                    version = json.load(current).get("backends_version", 1)
                if version != since: break
                time.sleep(0.1)
            body_out = struct.pack("<IIQQQII", 1 if version != since else 4, 0, version, 0, 0, 0, 0)
        elif route == 2:
            body_out = b"log for " + query
        else:
            message = b"done " + body
            payload = bytearray(12)
            struct.pack_into("<I", payload, 0, 0 if b"fail" in body else 1)
            struct.pack_into("<II", payload, 4, 12, len(message))
            body_out = bytes(payload) + message
        reply = bytearray(24)
        struct.pack_into("<HI", reply, 0, 107, 200)
        struct.pack_into("<II", reply, 16, 24, len(body_out))
        reply += body_out
        return struct.pack("<I", len(reply)) + bytes(reply)
    frame(10, 0)
    frame(1, 0)
    buffers = {}
    data = sys.stdin.buffer
    def read(count):
        value = b""
        while len(value) < count:
            part = data.read(count - len(value))
            if not part: sys.exit(0)
            value += part
        return value
    while True:
        magic, version, kind, stream, length = struct.unpack("<IHHII", read(16))
        payload = read(length)
        if kind == 2:
            buffers[stream] = b""
            frame(3, stream)
        elif kind == 5:
            buffers[stream] = buffers.get(stream, b"") + payload
            value = buffers[stream]
            if len(value) >= 4 and len(value) >= 4 + struct.unpack_from("<I", value)[0]:
                message = value[4:]
                route = struct.unpack_from("<H", message, 2)[0]
                query_offset, query_length, body_offset, body_length = struct.unpack_from("<IIII", message, 8)
                frame(5, stream, response(route, message[query_offset:query_offset + query_length],
                                          message[body_offset:body_offset + body_length]))
                frame(6, stream)
                frame(7, stream)
                buffers.pop(stream, None)
        elif kind == 8:
            frame(9, stream, payload)
'''


def message(prefix, references):
    data = bytearray(prefix)
    offset = len(data)
    data.extend(bytes(8 * len(references)))
    for index, value in enumerate(references):
        struct.pack_into("<II", data, offset + index * 8, len(data), len(value))
        data.extend(value)
    return bytes(data)


def build_tools(directory):
    """Builds outershelld and outerctl into directory, or reuses them from $OUTERSHELL_TEST_TOOLS."""
    reuse = os.environ.get("OUTERSHELL_TEST_TOOLS")
    if reuse and (Path(reuse) / "outershelld").exists():
        return Path(reuse)
    directory.mkdir(parents=True, exist_ok=True)
    sources = ["Backend/OuterShellBuffer.c", "Backend/OuterShellAPI.c", "Backend/OuterShellImage.c",
               "Backend/OuterShellPlatform.c", "outershelld/OuterService.c", "outershelld/outershelld.c"]
    subprocess.run(["cc", "-std=gnu17", "-O1", "-g", "-w", "-o", directory / "outershelld",
                    *[ROOT / source for source in sources], "-ldl", "-lpthread", "-lm", "-lpng", "-lz"], check=True)
    subprocess.run(["c++", "-std=c++17", "-w", "-I", ROOT / "Resources", "-o", directory / "outerctl",
                    ROOT / "Resources/outerctl.cpp"], check=True)
    if reuse:
        Path(reuse).mkdir(parents=True, exist_ok=True)
        for name in ("outershelld", "outerctl"):
            shutil.copy2(directory / name, Path(reuse) / name)
    return directory


class LinuxContainers(contextlib.AbstractContextManager):
    """A temporary Outer Shell home, a fake Docker, and outershelld serving them."""

    def __init__(self, docker=True, rootless_socket=True, docker_host=None):
        self.temporary = tempfile.TemporaryDirectory(prefix="olc", dir="/tmp")
        self.root = Path(self.temporary.name).resolve()
        tools = build_tools(self.root / "tools")
        self.bin = self.root / "bin"
        self.daemon_root = self.root / "daemon"
        for name in ("home/state", "home/config", "home/services", "bin", "run", "fake", "daemon"):
            (self.root / name).mkdir(parents=True, exist_ok=True)
        (self.root / "run").chmod(0o700)
        for name in ("outershelld", "outerctl"):
            shutil.copy2(tools / name, self.daemon_root / name)
        resources = self.daemon_root / "container-bootstrap"
        shutil.copytree(ROOT / "Container/Support", resources)
        (resources / "bin/aarch64").mkdir(parents=True)
        for name in ("outershelld", "outerctl", "outershell-socket-bridge"):
            (resources / "bin/aarch64" / name).write_text(name)
        if docker:
            path = self.bin / "docker"
            path.write_text(FAKE_DOCKER.replace('if state.get("down")', FAKE_BRIDGE + '\nif state.get("down")', 1))
            path.chmod(0o755)
        self.listener = None
        if rootless_socket:
            self.listener = socket.socket(socket.AF_UNIX)
            self.listener.bind(str(self.root / "run/docker.sock"))
        self.environment = dict(
            os.environ, HOME=str(self.root / "home"), XDG_RUNTIME_DIR=str(self.root / "run"),
            OUTERSHELL_HOME=str(self.root / "home/state"), XDG_CONFIG_HOME=str(self.root / "home/config"),
            OUTERSHELLD_API_SOCKET=str(self.root / "api"), FAKE_STATE=str(self.root / "fake"),
            PATH=f"{self.bin}:/usr/local/bin:/usr/bin:/bin", DOCKER_CONTEXT="elsewhere", DOCKER_HOST="tcp://elsewhere:2375")
        self.environment.pop("OUTER_SHELL_DOCKER_HOST", None)
        if docker_host:
            self.environment["OUTER_SHELL_DOCKER_HOST"] = docker_host
        self.daemon = None

    def __enter__(self):
        self.start()
        return self

    def start(self):
        self.daemon = subprocess.Popen(
            [self.daemon_root / "outershelld", "--service-manager", "internal", "--services-dir", self.root / "home/services",
             "--api-socket-path", self.root / "api", "--database", self.root / "home/state/registry.orwa",
             "--system-database", self.root / "system", "--stay-alive"],
            env=self.environment, stdout=subprocess.DEVNULL, stderr=open(self.root / "outershelld.log", "ab"))
        for _ in range(200):
            if (self.root / "api").exists():
                return
            time.sleep(0.05)
        raise AssertionError("outershelld did not start")

    def stop(self):
        if self.daemon:
            self.daemon.terminate()
            self.daemon.wait()
            self.daemon = None
            (self.root / "api").unlink(missing_ok=True)

    def __exit__(self, *exception):
        self.stop()
        if self.listener:
            self.listener.close()
        self.temporary.cleanup()

    def exchange(self, data):
        with socket.socket(socket.AF_UNIX) as connection:
            connection.settimeout(120)
            connection.connect(str(self.root / "api"))
            connection.sendall(struct.pack("<I", len(data)) + data)
            def exact(count):
                value = b""
                while len(value) < count:
                    part = connection.recv(count - len(value))
                    if not part:
                        raise AssertionError("outershelld closed the connection")
                    value += part
                return value
            return exact(struct.unpack("<I", exact(4))[0])

    def request(self, operation, workspace="", arguments=None, overview=False):
        """Sends a container request; returns (error, result, snapshot)."""
        prefix = struct.pack("<HHI", 35, OPERATIONS.index(operation), 1 if overview else 0)
        reply = self.exchange(message(prefix, [workspace.encode(), offset_archive_encode(arguments) if arguments else b""]))
        assert struct.unpack_from("<H", reply)[0] == 109, reply[:16]
        def reference(offset):
            start, length = struct.unpack_from("<II", reply, offset)
            return reply[start:start + length]
        error = reference(6).decode() if struct.unpack_from("<I", reply, 2)[0] else None
        result = offset_archive_decode(reference(14)) if reference(14) else {}
        snapshot = offset_archive_decode(reference(22)) if reference(22) else {}
        return error, result, snapshot

    def ok(self, operation, workspace="", arguments=None, overview=False):
        error, result, snapshot = self.request(operation, workspace, arguments, overview)
        assert error is None, (operation, error)
        return result, snapshot

    def raw(self, data):
        """Sends a raw container provider body (a transfer chunk or environment query) through the UI route."""
        reply = self.exchange(message(struct.pack("<HHI", 26, 9, 0), [b"", data]))
        assert struct.unpack_from("<H", reply)[0] == 107, reply[:8]
        start, length = struct.unpack_from("<II", reply, 16)
        return reply[start:start + length]

    def environments(self):
        """The rows of an environment query: lists of nine strings."""
        reply = self.exchange(struct.pack("<H", 34))
        assert reply[:4] == b"OSED", reply[:64]
        count, row_size, rows = struct.unpack_from("<III", reply, 12)
        def text(offset):
            start, length = struct.unpack_from("<II", reply, offset)
            return reply[start:start + length].decode()
        return [[text(rows + index * row_size + field * 8) for field in range(9)] for index in range(count)]

    def ctl(self, *arguments, timeout=120):
        result = subprocess.run([self.daemon_root / "outerctl", *arguments], env=self.environment, capture_output=True,
                                text=True, timeout=timeout)
        return result.returncode, result.stdout.strip(), result.stderr.strip()

    def docker(self):
        with open(self.root / "fake/docker.json") as state:
            return json.load(state)

    def set_docker(self, **changes):
        import fcntl
        with open(self.root / "fake/docker.json.lock", "a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            state = self.docker() if (self.root / "fake/docker.json").exists() else {
                "containers": {}, "images": {}, "volumes": [], "log": [], "count": 0}
            state.update(changes)
            with open(self.root / "fake/docker.json.tmp", "w") as output:
                json.dump(state, output)
            os.replace(self.root / "fake/docker.json.tmp", self.root / "fake/docker.json")

    def commands(self, since=0):
        return [entry["arguments"] for entry in self.docker()["log"][since:]] if (self.root / "fake/docker.json").exists() else []

    def workspace(self, identifier):
        _, snapshot = self.ok("list")
        return next((value for value in snapshot["workspaces"] if value["id"] == identifier), None)

    def wait(self, identifier, seconds=60):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            value = self.workspace(identifier)
            if value and value["state"] != "creating":
                return value
            time.sleep(0.2)
        raise AssertionError("the container is still building")

    def containers(self, identifier):
        """The fake Docker's containers for an Outer Shell container, by state."""
        return sorted(value["state"] for value in self.docker()["containers"].values()
                      if value["name"].startswith(("outershell-" + identifier, "outershell-container-" + identifier)))
