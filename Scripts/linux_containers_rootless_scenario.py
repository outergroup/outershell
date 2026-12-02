"""A container's life through outershelld, against a real rootless Docker.

Scripts/test_linux_containers_rootless.sh runs this as the rootless user of a
docker:dind-rootless container, with outershelld installed in /tmp/daemon.
"""
import base64
import http.client
import os
import socket
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from container_messages import api_reference, container_request  # noqa: E402
from offset_archive import offset_archive_decode  # noqa: E402

W = "/tmp/real"
os.makedirs(W, exist_ok=True)
env = dict(os.environ, HOME=W + "/home", OUTERSHELL_HOME=W + "/home/state", XDG_CONFIG_HOME=W + "/home/config",
           XDG_RUNTIME_DIR="/run/user/1000", OUTERSHELLD_API_SOCKET=W + "/api")
env.pop("DOCKER_HOST", None)
for d in ("home/state", "home/config", "home/services"):
    os.makedirs(f"{W}/{d}", exist_ok=True)
log = open(W + "/outershelld.log", "ab")
daemon = subprocess.Popen(["/tmp/daemon/outershelld", "--service-manager", "internal", "--services-dir", W + "/home/services",
                           "--api-socket-path", W + "/api", "--stay-alive"], env=env, stdout=log, stderr=log)
for _ in range(100):
    if os.path.exists(W + "/api"): break
    time.sleep(0.1)

def exchange(data):
    with socket.socket(socket.AF_UNIX) as c:
        c.settimeout(600); c.connect(W + "/api"); c.sendall(struct.pack("<I", len(data)) + data)
        def exact(n):
            b = b""
            while len(b) < n:
                p = c.recv(n - len(b)); assert p; b += p
            return b
        return exact(struct.unpack("<I", exact(4))[0])

def request(op, wid="", args=None):
    r = exchange(container_request(op, wid, args))
    err = api_reference(r, 6).decode() if struct.unpack_from("<I", r, 2)[0] else None
    res = api_reference(r, 14); snap = api_reference(r, 22)
    return err, offset_archive_decode(res) if res else {}, offset_archive_decode(snap) if snap else {}

def workspace(i):
    return next((w for w in request("list")[2]["workspaces"] if w["id"] == i), None)

def wait(i, seconds=900):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        w = workspace(i)
        if w and w["state"] != "creating": return w
        time.sleep(2)
    raise AssertionError("still building")

def check(label, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + label, "" if condition else detail, flush=True)
    if not condition: check.failed = True
check.failed = False

# A server that listens at once but answers HTTP only after 6 seconds, and a
# server that echoes bytes and never speaks HTTP.
SLOW_SERVER = """import http.server, socket, time
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", 8001)); s.listen(64); held = []; until = time.time() + 6
while time.time() < until:
    s.settimeout(max(until - time.time(), 0.01))
    try: held.append(s.accept()[0])
    except OSError: pass
s.settimeout(None)
class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b"slow-ready"; self.send_response(200); self.send_header("Content-Length", str(len(body)))
        self.end_headers(); self.wfile.write(body)
server = http.server.HTTPServer(("127.0.0.1", 8001), Handler, bind_and_activate=False); server.socket = s
server.serve_forever()
"""
ECHO_SERVER = """import socket, threading
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("127.0.0.1", 8002)); s.listen(64)
def echo(c):
    while (d := c.recv(4096)): c.sendall(d)
    c.close()
while True: threading.Thread(target=echo, args=(s.accept()[0],), daemon=True).start()
"""

def write_file_line(path, text):
    return f"RUN echo {base64.b64encode(text.encode()).decode()} | base64 -d > {path}\n"

def relay_get(relay, path="/index.html"):
    conn = http.client.HTTPConnection("localhost", timeout=10)
    conn.sock = socket.socket(socket.AF_UNIX); conn.sock.settimeout(10); conn.sock.connect(relay)
    conn.request("GET", path); return conn.getresponse().read()

def endpoint(i, suffix):
    w = workspace(i)
    return next((a for a in (w or {}).get("apps", []) if a["serviceID"].endswith("." + suffix)), None)

def in_container(i, *command):
    return subprocess.run(["docker", "exec", workspace(i)["runtimeName"], *command], capture_output=True, text=True,
                          env=dict(os.environ, DOCKER_HOST="unix:///run/user/1000/docker.sock"))

def until(condition, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        value = condition()
        if value: return value
        time.sleep(0.5)
    return condition()

try:
    err, _, snap = request("list")
    provider = snap["providers"][0]
    check("rootless Docker is ready", provider["status"] == "ready", provider)
    dockerfile = ("FROM alpine:3.22\nCOPY --from=outershell/support /outershell-rootfs/ /\n"
                  "RUN apk add --no-cache python3 && mkdir -p /srv/t && echo hello-from-real-docker > /srv/t/index.html\n"
                  "RUN outerctl image add-endpoint --id test --name Test --port 8000 -- /usr/bin/python3 -m http.server 8000 "
                  "--bind 127.0.0.1 --directory /srv/t\n"
                  + write_file_line("/srv/slow.py", SLOW_SERVER) + write_file_line("/srv/echo.py", ECHO_SERVER) +
                  "RUN outerctl image add-app --id slow --name Slow --tcp-port 8001 -- /usr/bin/python3 /srv/slow.py\n"
                  "RUN outerctl image add-endpoint --id raw --name Raw --port 8002 --ready connect --start eager "
                  "-- /usr/bin/python3 /srv/echo.py\n")
    err, _, snap = request("create", args={"name": "Real", "baseImage": "alpine:3.22", "dockerfile": dockerfile,
                                           "cpus": 2, "memoryInMB": 1024})
    check("create accepted", err is None, err)
    i = next(w["id"] for w in snap["workspaces"] if w["name"] == "Real")
    w = wait(i)
    check("container runs", w["state"] == "running", w.get("buildProgress", {}).get("log", "")[-3000:])
    check("entrypoint added", w["definition"]["containerfile"].endswith('ENTRYPOINT ["/usr/local/bin/outershell-container-init"]\n'))
    check("support available", w["outerShellSupport"]["status"] == "available", w["outerShellSupport"])
    listed = next((a for a in workspace(i)["apps"] if a["serviceID"].endswith("test")), None)
    check("image app is listed with its relay address", listed and listed["externalSocketPath"].startswith("/run/user/1000/outershell-relays/"), listed)
    err, _, _ = request("startApp", i, {"serviceID": listed["serviceID"] if listed else ""})
    check("startApp through the service manager relay", err is None, err)
    app = None
    for _ in range(60):
        w = workspace(i)
        app = next((a for a in w["apps"] if a["serviceID"].endswith("test") and a.get("externalSocketPath")), None)
        if app and app["isRunning"]: break
        time.sleep(2)
    check("image app is listed and running", app is not None and app["isRunning"], w["apps"])
    if app:
        relay = app["externalSocketPath"]
        conn = http.client.HTTPConnection("localhost", timeout=10)
        conn.sock = socket.socket(socket.AF_UNIX); conn.sock.settimeout(10); conn.sock.connect(relay)
        conn.request("GET", "/index.html"); body = conn.getresponse().read()
        check("HTTP through the relay reaches the app", b"hello-from-real-docker" in body, body[:200])
        err, result, _ = request("appLogs", i, {"serviceID": app["serviceID"]})
        check("app logs through the service manager", err is None and "logPayload" in result.get("appLog", {}), err)
    tools = in_container(i, "sh", "-c", "command -v bash curl socat || true")
    check("the image has no bash, curl or socat", tools.stdout.strip() == "", tools.stdout)
    socket_path = "/run/user/0/org.outershell.image."
    slow = endpoint(i, "slow")
    err, _, _ = request("startApp", i, {"serviceID": slow["serviceID"] if slow else ""})
    check("startApp of a server that answers late (add-app --tcp-port)", err is None, err)
    time.sleep(3)
    slow = endpoint(i, "slow")
    check("not reachable while it listens without answering", slow is not None and not slow["isRunning"] and
          in_container(i, "test", "-S", socket_path + "slow").returncode != 0, slow)
    slow = until(lambda: (lambda e: e if e and e["isRunning"] and e.get("externalSocketPath") else None)(endpoint(i, "slow")), 30)
    check("reachable once it answers", slow is not None and relay_get(slow["externalSocketPath"], "/") == b"slow-ready", slow)
    raw = until(lambda: (lambda e: e if e and e["isRunning"] and e.get("externalSocketPath") else None)(endpoint(i, "raw")), 30)
    echoed = b""
    if raw:
        with socket.socket(socket.AF_UNIX) as c:
            c.settimeout(10); c.connect(raw["externalSocketPath"]); c.sendall(b"no http here"); c.shutdown(socket.SHUT_WR)
            while (part := c.recv(4096)): echoed += part
    check("a server ready on connect (--ready connect) forwards bytes", echoed == b"no http here", (raw, echoed))
    killed = in_container(i, "pkill", "-f", "http.server 8000")
    check("the server exits", killed.returncode == 0, killed.stderr)
    gone = until(lambda: in_container(i, "test", "-S", socket_path + "test").returncode != 0, 5)
    back = until(lambda: in_container(i, "test", "-S", socket_path + "test").returncode == 0, 20)
    check("its socket goes away, and returns when it restarts", gone and back, (gone, back))
    app = until(lambda: (lambda e: e if e and e["isRunning"] and e.get("externalSocketPath") else None)(endpoint(i, "test")), 30)
    check("HTTP through the relay after the restart", app is not None and b"hello-from-real-docker" in relay_get(app["externalSocketPath"]), app)
    err, _, _ = request("stop", i)
    check("stop", err is None and workspace(i)["state"] == "stopped", err)
    request("rebuild", i)
    w = wait(i)
    check("rebuild keeps it stopped", w["state"] == "stopped" and not w.get("buildProgress"), w.get("buildProgress"))
    err, _, _ = request("start", i)
    check("start", err is None and workspace(i)["state"] == "running", err)
    request("updateDockerfile", i, {"dockerfile": dockerfile + "RUN false\n"})
    request("rebuild", i)
    w = wait(i)
    check("failed build keeps the running container", w["state"] == "running" and w["buildProgress"]["phase"] == "failed",
          w.get("buildProgress", {}).get("log", "")[-500:])
    err, result, _ = request("updateResources", i, {"cpus": 1, "memoryInMB": 512})
    check("live resource update", err is None and (result.get("resourcesApplied") or "memory.swap" in result.get("resourcesDetail", "")),
          (err, result))
    err, result, _ = request("containerStorage")
    check("storage inventory", err is None and "buildCache" in result["storage"], err)
    err, _, _ = request("delete", i)
    check("delete", err is None and workspace(i) is None, err)
finally:
    daemon.terminate()
    daemon.wait()
print("FAILED" if check.failed else "Rootless Docker scenario passed.")
sys.exit(1 if check.failed else 0)
