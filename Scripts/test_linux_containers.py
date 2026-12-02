#!/usr/bin/env python3
"""Tests Linux container management in outershelld, with a fake rootless Docker.

Runs on Linux, with cc, c++, libpng and zlib. Scripts/test_linux_containers.sh
runs it in a container from other systems.
"""
import base64
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import traceback
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
from linux_container_fixture import INIT, LinuxContainers, build_tools  # noqa: E402
from offset_archive import offset_archive_decode  # noqa: E402

SUPPORT = "COPY --from=outershell/support /outershell-rootfs/ /"
ENTRY = 'ENTRYPOINT ["' + INIT + '"]'
TESTS = []


def test(function):
    TESTS.append(function)
    return function


def option_values(arguments, option):
    return [arguments[index + 1] for index, value in enumerate(arguments) if value == option]


def create(shell, name="Box", **arguments):
    result, snapshot = shell.ok("create", arguments=dict({"name": name, "cpus": 2, "memoryInMB": 2048}, **arguments))
    identifier = next(value["id"] for value in snapshot["workspaces"] if value["name"] == name)
    return identifier, shell.wait(identifier)


def creates(shell, since=0):
    return [arguments for arguments in shell.commands(since) if arguments[0] == "create"]


def rebuild(shell, identifier, dockerfile=None):
    if dockerfile is not None:
        shell.ok("updateDockerfile", identifier, {"dockerfile": dockerfile})
    shell.ok("rebuild", identifier)
    return shell.wait(identifier)


@test
def readiness_and_engine_selection():
    with LinuxContainers(docker=False) as shell:
        provider = shell.ok("list")[1]["providers"][0]
        assert provider["status"] == "notInstalled" and not provider["isAvailable"], provider
        assert shell.request("create", arguments={"name": "x"})[0].startswith("Install Docker Engine"), "unready create"
    with LinuxContainers(rootless_socket=False) as shell:
        provider = shell.ok("list")[1]["providers"][0]
        assert provider["status"] == "stopped" and "dockerd-rootless-setuptool.sh" in provider["detail"], provider
    with LinuxContainers() as shell:
        provider = shell.ok("list")[1]["providers"][0]
        assert provider["status"] == "ready" and provider["resources"] == {
            "maxCPUs": 4, "maxMemoryInMB": 8192, "defaultCPUs": 4, "defaultMemoryInMB": 8192}, provider
        entry = shell.docker()["log"][-1]
        assert entry["host"] == "unix://" + str(shell.root / "run/docker.sock") and entry["context"] is None
        assert entry["buildkit"] == "1", entry
        for changes, status, words in (({"down": True}, "stopped", "Rootless Docker is not ready"),
                                       ({"rootless": False}, "failed", "not rootless"),
                                       ({"buildx": False}, "failed", "needs the Buildx plugin"),
                                       ({"buildx": False, "version": "20.10.5"}, "ready", "ready"),
                                       ({"cpus": 2, "memory": 1 << 30}, "ready", "ready")):
            shell.set_docker(down=False, rootless=True, buildx=True, version="29.0.0", cpus=4, memory=8 << 30)
            shell.set_docker(**changes)
            provider = shell.ok("checkRuntimes")[1]["providers"][0]
            assert provider["status"] == status and words in provider["detail"], (changes, provider)
        assert provider["resources"]["maxCPUs"] == 2 and provider["resources"]["maxMemoryInMB"] == 1024, provider
        assert "Choose between 1 and 2 CPUs" in shell.request("create", arguments={"name": "x", "cpus": 3})[0]
        assert "Choose between 128 MB and 1024 MB" in shell.request("create", arguments={"name": "x", "cpus": 1, "memoryInMB": 2048})[0]
        assert "Choose between 1" in shell.request("create", arguments={"name": "x", "cpus": "2"})[0]
        assert shell.request("create", arguments={"name": "x", "dockerfile": "  "})[0] == "Invalid initial Dockerfile."
        assert shell.request("create", arguments={"name": "x", "networkMode": "none"})[0] == "Network mode must be bridge or host."
        shell.set_docker(down=True)
        shell.ok("checkRuntimes")
        assert "Rootless Docker is not ready" in shell.request("create", arguments={"name": "x"})[0]
        assert not shell.ok("list")[1]["workspaces"] and not list((shell.root / "home/state/containers").glob("*-*"))
    with LinuxContainers(docker_host="tcp://127.0.0.1:9") as shell:
        assert shell.ok("list")[1]["providers"][0]["status"] == "ready"
        assert shell.docker()["log"][-1]["host"] == "tcp://127.0.0.1:9"


@test
def create_builds_and_starts_with_the_shared_arguments():
    with LinuxContainers() as shell:
        identifier, workspace = create(shell, baseImage="alpine:3.22")
        assert workspace["state"] == "running", workspace
        definition = workspace["definition"]
        assert definition["containerfile"] == f"FROM alpine:3.22\n{SUPPORT}\n{ENTRY}\n", definition
        assert not definition["needsRebuild"] and definition["baseImage"] == "alpine:3.22", definition
        assert workspace["runtime"]["operatingSystemName"] == "Alpine Linux", workspace["runtime"]
        arguments = creates(shell)[-1]
        name = option_values(arguments, "--name")[0]
        assert name.startswith("outershell-" + identifier + "-") and workspace["runtimeName"] == name, (name, workspace)
        assert option_values(arguments, "--label") == ["org.outershell.container-id=" + identifier], arguments
        assert "--init" in arguments and option_values(arguments, "--stop-timeout") == ["30"], arguments
        assert option_values(arguments, "--cpus") == ["2"] and option_values(arguments, "--memory") == ["2048M"], arguments
        context = shell.root / "home/state/containers" / identifier / "BuildContext"
        assert option_values(arguments, "--mount") == [f"type=bind,source={context},target=/var/lib/outershell/project"]
        assert not {"--entrypoint", "--user", "--env", "--network", "--restart"} & set(arguments), arguments
        assert arguments[-1] == f"outershell/container-{identifier}:latest"
        builds = [value for value in shell.commands() if value[0] == "build"]
        support, image = builds
        assert option_values(support, "--tag") == ["outershell/support"], support
        labeled = Path(option_values(support, "--file")[0]).read_text()
        assert labeled.startswith((ROOT_SUPPORT / "Dockerfile").read_text()) and "LABEL org.outershell.support-context=" in labeled
        assert option_values(image, "--label") == ["org.outershell.managed=true"], image
        assert image[-1].endswith("/Runtime/StagedBuildContext"), image
        assert shell.docker()["images"]["outershell/support:latest"]["labels"]["org.outershell.support-context"]
        assert shell.ok("rename", identifier, {"name": "  Renamed  "})[1]["workspaces"][0]["name"] == "Renamed"
        assert shell.request("changeRuntime", identifier, {"runtimeProviderID": "apple.container"})[0] == \
            "Only Docker is available on this server."


@test
def rebuild_keeps_running_and_stopped_state():
    with LinuxContainers() as shell:
        identifier, _ = create(shell, dockerfile="FROM debian:bookworm\n")
        assert rebuild(shell, identifier, "FROM debian:bookworm\nRUN one\n")["state"] == "running"
        assert shell.containers(identifier) == ["running"]
        shell.ok("stop", identifier)
        assert shell.workspace(identifier)["state"] == "stopped"
        assert rebuild(shell, identifier, "FROM debian:bookworm\nRUN two\n")["state"] == "stopped"
        assert shell.containers(identifier) == ["created"], shell.containers(identifier)
        shell.ok("start", identifier)
        assert shell.workspace(identifier)["state"] == "running"
        shell.set_docker(containers={})
        assert shell.workspace(identifier)["state"] == "absent"
        assert rebuild(shell, identifier, "FROM debian:bookworm\nRUN three\n")["state"] == "running"
        before = shell.docker()["containers"]
        failed = rebuild(shell, identifier, "FROM debian:bookworm\nRUN FAILSTART\n")
        assert failed["state"] == "running" and failed["buildProgress"]["phase"] == "failed", failed
        assert "The replacement container could not start. The previous container was retained." in failed["buildProgress"]["log"]
        assert "Container startup failed.\ncontainer log line" in failed["buildProgress"]["log"], failed["buildProgress"]
        assert shell.docker()["containers"] == before
        failed = rebuild(shell, identifier, "FROM debian:bookworm\nRUN FAILBUILD\n")
        assert "The image build failed" in failed["buildProgress"]["log"] and shell.docker()["containers"] == before
        assert failed["definition"]["needsRebuild"]
        shell.stop()
        shell.start()
        after = shell.workspace(identifier)
        assert after["state"] == "running" and after["buildProgress"]["phase"] == "failed", after
        assert not rebuild(shell, identifier, "FROM debian:bookworm\nRUN four\n").get("buildProgress")
        shell.ok("stop", identifier)
        shell.stop()
        shell.start()
        assert rebuild(shell, identifier)["state"] == "stopped"


@test
def dockerfiles_get_the_lines_that_start_outer_shell():
    with LinuxContainers() as shell:
        identifier, _ = create(shell, dockerfile="FROM debian:bookworm\n")
        for text, completed in ((f"FROM debian:bookworm\n{SUPPORT}\n", f"FROM debian:bookworm\n{SUPPORT}\n{ENTRY}\n"),
                                (f"FROM debian:bookworm\r\n{SUPPORT}\r\n", f"FROM debian:bookworm\r\n{SUPPORT}\r\n{ENTRY}\n"),
                                ("FROM outershell/container-base:21\nUSER root\n",
                                 f"FROM debian:bookworm\n{SUPPORT}\nUSER root\n{ENTRY}\n")):
            workspace = rebuild(shell, identifier, text)
            assert workspace["definition"]["containerfile"] == completed and workspace["state"] == "running", workspace
        workspace = rebuild(shell, identifier, f"FROM debian:bookworm\n{SUPPORT}\n{ENTRY}\nUSER x\n")
        assert workspace["buildProgress"]["log"].endswith("Dockerfile:\nUSER root\n"), workspace["buildProgress"]
        external = shell.root / "external"
        external.mkdir()
        (external / "Dockerfile").write_text(f"FROM debian:bookworm\n{SUPPORT}\n")
        other = str(uuid.uuid4())
        assert shell.ctl("container", "upsert", "--container", other, "--name", "External", "--provider", "docker",
                         "--build-context", str(external), "--outershell-owns-runtime", "true")[0] == 0
        status, output, error = shell.ctl("container", "start", "--container", other, "--wait")
        assert status == 1 and ENTRY in output + error, (output, error)
        assert (external / "Dockerfile").read_text() == f"FROM debian:bookworm\n{SUPPORT}\n"
        link = shell.root / "linked"
        link.symlink_to(external)
        (external / "Dockerfile").write_text("FROM debian:bookworm\n")
        assert shell.ctl("container", "upsert", "--container", other, "--build-context", str(link))[0] == 0
        assert shell.ctl("container", "start", "--container", other, "--wait")[0] == 0
        assert shell.workspace(other)["state"] == "running"


@test
def configuration_reaches_the_container():
    with LinuxContainers() as shell:
        identifier, _ = create(shell, dockerfile="FROM debian:bookworm\n")
        data, unicode = shell.root / "data", shell.root / "Ünïcode 文件"
        data.mkdir()
        unicode.mkdir()
        status, _, error = shell.ctl("container", "upsert", "--container", identifier, "--mount", f"{data}:/data:ro",
                                     "--mount", f"{unicode}:/u", "--publish", "8080:80", "--env", "GREETING=héllo", "--env", "EMPTY=")
        assert status == 0, error
        assert shell.workspace(identifier)["definition"]["needsRebuild"]
        since = len(shell.commands())
        rebuild(shell, identifier)
        arguments = creates(shell, since)[-1]
        assert f"type=bind,source={data},target=/data,readonly" in option_values(arguments, "--mount"), arguments
        assert f"type=bind,source={unicode},target=/u" in option_values(arguments, "--mount"), arguments
        assert option_values(arguments, "--publish") == ["127.0.0.1:8080:80/tcp"]
        assert option_values(arguments, "--env") == ["GREETING=héllo", "EMPTY="]
        workspace = shell.workspace(identifier)
        assert not workspace["definition"]["needsRebuild"], workspace["definition"]
        assert [mount["guestPath"] for mount in workspace["mounts"]] == ["/var/lib/outershell/project", "/data", "/u"]
        for options, message in ((("--mount", f"{shell.root / 'home/state'}:/x"), "Outer Shell's own folders"),
                                 (("--mount", "/:/x"), "Outer Shell's own folders")):
            status, _, error = shell.ctl("container", "upsert", "--container", identifier, *options)
            assert status == 1 and message in error, (options, error)
        error = shell.request("configure", identifier, {"environment": [{"name": "1X", "value": ""}]})[0]
        assert error == "Environment variable names must be unique shell identifiers.", error
        error = shell.request("configure", identifier, {"publishedPorts": [{"hostPort": 1, "containerPort": 2}],
                                                         "networkMode": "host"})[0]
        assert error == "Host networking uses server ports directly; remove published port mappings.", error
        shell.ok("configure", identifier, {"publishedPorts": [], "networkMode": "host", "restartPolicy": "unless-stopped",
                                           "useInit": False})
        since = len(shell.commands())
        rebuild(shell, identifier)
        arguments = creates(shell, since)[-1]
        assert option_values(arguments, "--network") == ["host"] and option_values(arguments, "--restart") == ["unless-stopped"]
        assert "--init" not in arguments
        assert shell.workspace(identifier)["definition"]["networkMode"] == "host"


@test
def resources_update_in_place():
    with LinuxContainers() as shell:
        identifier, _ = create(shell, dockerfile="FROM debian:bookworm\n")
        result, snapshot = shell.ok("updateResources", identifier, {"cpus": 3, "memoryInMB": 1024})
        assert result == {"resourcesApplied": True}, result
        update = [value for value in shell.commands() if value[0] == "update"][-1]
        assert update[1:7] == ["--cpus", "3", "--memory", "1024m", "--memory-swap", "2048m"], update
        workspace = shell.workspace(identifier)
        assert workspace["cpus"] == 3 and not workspace["definition"]["needsRebuild"], workspace
        assert "Choose between 1 and 4 CPUs" in shell.request("updateResources", identifier, {"cpus": 5})[0]
        assert shell.workspace(identifier)["cpus"] == 3
        shell.set_docker(containers={})
        assert shell.ok("updateResources", identifier, {"cpus": 1})[0] == {"resourcesApplied": False}
        assert shell.workspace(identifier)["definition"]["needsRebuild"]


@test
def image_volumes_and_delete():
    with LinuxContainers() as shell:
        identifier, workspace = create(shell, dockerfile="FROM debian:bookworm\nVOLUME /data\n")
        item = workspace["persistentData"][0]
        volume = f"outershell-{identifier}-{item['id']}"
        assert item["hostPath"] == volume and item["guestPath"] == "/data", item
        assert f"type=volume,source={volume},target=/data" in option_values(creates(shell)[-1], "--mount")
        assert shell.docker()["volumes"] == [volume]
        first = item["id"]
        workspace = rebuild(shell, identifier, "FROM debian:bookworm\n")
        assert workspace["persistentData"] == [], workspace["persistentData"]
        workspace = rebuild(shell, identifier, "FROM debian:bookworm\nVOLUME /data\n")
        assert workspace["persistentData"][0]["id"] == first, "a volume that comes back keeps its data"
        external = shell.root / "external"
        external.mkdir()
        (external / "Dockerfile").write_text("FROM debian:bookworm\n")
        other = str(uuid.uuid4())
        shell.ctl("container", "upsert", "--container", other, "--name", "External", "--provider", "docker",
                  "--build-context", str(external), "--outershell-owns-runtime", "true")
        assert shell.ctl("container", "start", "--container", other, "--wait")[0] == 0
        for container in (identifier, other):
            status, _, error = shell.ctl("container", "delete", "--container", container, "--delete-data")
            assert status == 0, error
        assert shell.docker()["volumes"] == [] and shell.docker()["containers"] == {}
        assert not any(key.startswith("outershell/container-") for key in shell.docker()["images"])
        assert not (shell.root / "home/state/containers" / identifier).exists()
        assert (external / "Dockerfile").exists() and shell.ok("list")[1]["workspaces"] == []


@test
def storage_and_support_image():
    with LinuxContainers() as shell:
        result = shell.ok("supportImage", arguments={"runtimeProviderID": "docker"})[0]
        assert result == {"built": True}, result
        assert shell.ok("supportImage", arguments={"runtimeProviderID": "docker"})[0] == {"built": False}
        (shell.daemon_root / "container-bootstrap/share/OUTERCTL.md").write_text("changed")
        assert shell.ok("supportImage", arguments={"runtimeProviderID": "docker"})[0] == {"built": True}
        assert shell.request("supportImage", arguments={"runtimeProviderID": "podman"})[0] == "Only Docker is available on this server."
        identifier, _ = create(shell, dockerfile="FROM debian:bookworm\n")
        unused = f"outershell/container-{uuid.uuid4()}:latest"
        images = shell.docker()["images"]
        images[unused] = {"labels": {}, "volumes": {}, "id": "sha256:" + "1" * 64, "entry": "/bin/sh"}
        images["debian:bookworm"] = {"labels": {}, "volumes": {}, "id": "sha256:" + "2" * 64, "entry": "/bin/sh"}
        shell.set_docker(images=images)
        storage = shell.ok("containerStorage")[0]["storage"]
        assert [image["reference"] for image in storage["images"]] == [unused], storage["images"]
        assert storage["buildCache"] == {"totalBytes": 2000000000, "reclaimableBytes": 1500000000}, storage["buildCache"]
        error = shell.request("cleanContainerStorage", arguments={"images": ["debian:bookworm"]})[0]
        assert error.startswith("Image references changed"), error
        storage = shell.ok("cleanContainerStorage", arguments={"images": [unused]})[0]["storage"]
        assert storage["deleted"] == [unused] and storage["images"] == [], storage
        storage = shell.ok("cleanContainerBuildCache", arguments={"buildCacheMode": "old"})[0]["storage"]
        assert storage["buildCacheCleanup"] == {"mode": "old", "reclaimedBytes": 1500000000}, storage
        prune = [value for value in shell.commands() if value[0] == "builder"][-1]
        assert prune == ["builder", "prune", "--force", "--filter", "until=168h", "--keep-storage", "10GB"], prune
        assert shell.request("cleanContainerBuildCache", arguments={"buildCacheMode": "x"})[0] == \
            "Choose old cache or all unused build cache."
        images = shell.docker()["images"]
        images["sha256:" + "3" * 64] = {"labels": {"org.outershell.managed": "true"}, "volumes": {}, "id": "sha256:" + "3" * 64,
                                        "entry": "/bin/sh", "untagged": True}
        images["sha256:" + "4" * 64] = {"labels": {}, "volumes": {}, "id": "sha256:" + "4" * 64, "entry": "/bin/sh", "untagged": True}
        shell.set_docker(images=images)
        storage = shell.ok("containerStorage")[0]["storage"]
        assert [image["reference"] for image in storage["images"]] == ["sha256:" + "3" * 64], storage["images"]
        shell.ok("updateDockerfile", identifier, {"dockerfile": "ARG BASE\nFROM $BASE\n"})
        assert shell.ok("containerStorage")[0]["storage"]["images"] == [], "a dynamic base can name any image"


@test
def apps_relays_and_addresses():
    with LinuxContainers() as shell:
        identifier, _ = create(shell, dockerfile="FROM debian:bookworm\n")
        shell.ok("configure", identifier, {"publishedPorts": [{"hostPort": 8080, "containerPort": 8000}]})
        rebuild(shell, identifier)
        apps = [{"service_id": "org.example.files", "frontend_id": "files", "display_name": "Files",
                 "socket_path": "/run/user/0/files.sock", "running": True},
                {"service_id": "org.example.web", "frontend_id": "web", "display_name": "Web", "endpoint_kind": "1",
                 "scheme": "1", "host": "localhost", "port": "8000", "declared_port": 8000,
                 "declared_socket": "/run/user/0/web.sock", "running": True}]
        shell.set_docker(apps=apps, sockets=["/run/user/0/files.sock", "/run/user/0/web.sock"])
        workspace = shell.workspace(identifier)
        files, web = sorted(workspace["apps"], key=lambda app: app["serviceID"])
        relay = Path(files["externalSocketPath"])
        assert relay.parent.parent == shell.root / "run/outershell-relays" and relay.suffix == ".sock", files
        assert files["isRunning"] and web["publishedPort"] == 8080 and web["socketPath"] == "/run/user/0/web.sock", web
        upserts = {value[value.index("--backend") + 1]: value[value.index("--external-socket-path") + 1]
                   for value in shell.commands() if "upsert" in value}
        assert upserts["org.example.web"] == "tcp://127.0.0.1:8080", upserts
        assert upserts["org.example.files"].endswith(".sock"), upserts
        allowed = (shell.root / "home/config/outerssh/http-unix.allow").read_text()
        assert str(relay).replace(str(shell.root / "run"), "%t") in allowed.splitlines(), allowed
        names = (shell.root / "home/config/outerssh/endpoints.d/outershell-containers").read_text().splitlines()
        assert names[0] == "outerssh-endpoints-v2" and "tcp localhost 8080" in names and f"unix {relay}" in names, names
        log = shell.ok("appLogs", identifier, {"serviceID": "org.example.files", "logIndex": 2})[0]["appLog"]
        assert base64.b64decode(log["logPayload"]) == b"log for serviceID=org.example.files&logIndex=2&bytes=524288", log
        assert shell.request("appLogs", identifier, {"serviceID": ""})[0] == "A service ID is required."
        shell.ok("startApp", identifier, {"serviceID": "org.example.files"})
        assert shell.request("stopApp", identifier, {"serviceID": "fail"})[0] == "done serviceID=fail&operation=stop&scope=user"
        published = shell.ok("publishSocket", identifier, {"socketPath": "/run/user/0/other.sock"})[0]["publishedSocketPath"]
        assert Path(published).is_socket(), published
        assert shell.request("publishSocket", identifier, {"socketPath": "/tmp/x"})[0] == "The container returned an invalid socket path."
        icons = shell.root / "home/config/outerssh/endpoint-icons"
        icons.mkdir(mode=0o700)
        png = base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aVZ0AAAAASUVORK5CYII=")
        icon = icons / (hashlib.sha256(f"unix {relay}".encode()).hexdigest() + ".png")
        icon.write_bytes(png)
        icon.chmod(0o600)
        overview = shell.ok("list", overview=True)[1]["workspaces"][0]
        app = next(app for app in overview["apps"] if app["serviceID"] == "org.example.files")
        key = hashlib.sha256(png).hexdigest()
        assert app["iconURL"] == "/api/icon?key=" + key and "definition" not in overview, app
        assert (shell.root / "home/state/web-icons" / (key + ".png")).read_bytes() == png
        shell.ok("stop", identifier)
        for _ in range(50):
            if not list((shell.root / "run/outershell-relays").glob("*/*")):
                break
            time.sleep(0.1)
        assert not relay.exists() and not list((shell.root / "run/outershell-relays").glob("*/*"))
        stopped = shell.workspace(identifier)
        assert all(not app["isRunning"] and "externalSocketPath" not in app for app in stopped["apps"]), stopped["apps"]


@test
def share_and_import():
    with LinuxContainers() as shell:
        identifier, _ = create(shell, name="Shared", dockerfile="FROM debian:bookworm\nVOLUME /data\n")
        data = shell.root / "data"
        data.mkdir()
        (data / "notes.txt").write_text("hello")
        shell.ok("configure", identifier, {"mounts": [{"hostPath": str(data), "guestPath": "/data2", "isReadOnly": True}],
                                           "environment": [{"name": "A", "value": "1"}]})
        shared = shell.ok("prepareShare", identifier, {"includeMountedFolders": True})[0]
        assert shared["fileName"] == "Shared.outershell-container" and shared["includedMountCount"] == 1, shared
        archive, offset = b"", 0
        while True:
            chunk = shell.raw(struct.pack("<4sHH16sQQII", b"OSCT", 1, 1, uuid.UUID(shared["transferID"]).bytes, offset, 1000, 0, 0))
            magic, version, status, next_offset, total, data_offset, data_length, error_offset, error_length = \
                struct.unpack_from("<4sHHQQIIII", chunk)
            assert status == 0, chunk[error_offset:error_offset + error_length]
            archive += chunk[data_offset:data_offset + data_length]
            offset = next_offset
            if offset >= total:
                break
        assert len(archive) == shared["byteCount"]
        transfer = shell.ok("beginImport")[0]["transferID"]
        for start in range(0, len(archive), 700):
            piece = archive[start:start + 700]
            header = struct.pack("<4sHH16sQQII", b"OSCT", 1, 2, uuid.UUID(transfer).bytes, start, len(piece), 48, len(piece))
            reply = shell.raw(header + piece)
            assert struct.unpack_from("<H", reply, 6)[0] == 0, reply
        asked = shell.ok("finishImport", arguments={"transferID": transfer})[0]
        assert asked["needsMountDestination"] and asked["importMounts"][0]["directoryName"] == "data", asked
        destination = shell.root / "imported"
        result = shell.ok("finishImport", arguments={"transferID": transfer, "mountDestinationRoot": str(destination),
                                                     "name": "Copy"})[0]
        copy = shell.wait(result["importedWorkspaceID"])
        assert copy["name"] == "Copy" and copy["state"] == "running", copy
        assert (destination / "data/notes.txt").read_text() == "hello"
        assert copy["definition"]["environment"] == [{"name": "A", "value": "1"}], copy["definition"]
        assert [mount["hostPath"] for mount in copy["mounts"]][1:] == [str(destination / "data")]
        bad = shell.root / "bad"
        (bad / "BuildContext").mkdir(parents=True)
        (bad / "BuildContext/link").symlink_to("/etc/passwd")
        tarball = shell.root / "bad.tar.gz"
        subprocess.run(["tar", "-czf", tarball, "-C", bad, "BuildContext"], check=True)
        transfer = shell.ok("beginImport")[0]["transferID"]
        data = tarball.read_bytes()
        shell.raw(struct.pack("<4sHH16sQQII", b"OSCT", 1, 2, uuid.UUID(transfer).bytes, 0, len(data), 48, len(data)) + data)
        error = shell.request("finishImport", arguments={"transferID": transfer})[0]
        assert "links" in error, error


@test
def environment_discovery():
    with LinuxContainers() as shell:
        identifier, workspace = create(shell, dockerfile="FROM debian:bookworm\n")
        other = str(uuid.uuid4())
        shell.ctl("container", "upsert", "--container", other, "--name", "Gone", "--provider", "docker", "--runtime-name", "gone")
        rows = {row[0]: row for row in shell.environments()}
        key = next(key for key, value in shell.docker()["containers"].items() if value["name"] == workspace["runtimeName"])
        assert rows[identifier][2:7] == ["docker", key, "running", f"outershell/container-{identifier}:latest",
                                         "unix://" + str(shell.root / "run/docker.sock")], rows[identifier]
        assert rows[other][4] == "absent" and "No such object" in rows[other][7], rows[other]


@test
def slow_docker_does_not_block_the_daemon():
    with LinuxContainers() as shell:
        identifier, _ = create(shell, dockerfile="FROM debian:bookworm\n")
        shell.set_docker(slow=2)
        import threading
        listing = threading.Thread(target=lambda: shell.ok("list"))
        listing.start()
        time.sleep(0.3)
        began = time.monotonic()
        status, output, _ = shell.ctl("container", "list")
        assert status == 0 and identifier in output and time.monotonic() - began < 1, "the registry waited for Docker"
        listing.join()


@test
def socket_bridge_and_container_allowlists():
    with LinuxContainers() as shell:
        identifier, workspace = create(shell, dockerfile="FROM debian:bookworm\n")
        name = workspace["runtimeName"]
        containers = shell.docker()["containers"]
        next(value for value in containers.values() if value["name"] == name)["bridge"] = "outer-socket-bridge 1"
        shell.set_docker(containers=containers)
        since = len(shell.commands())
        shell.ok("publishSocket", identifier, {"socketPath": "/run/user/0/app.sock"})
        commands = shell.commands(since)
        copies = [value for value in commands if value[0] == "cp"]
        assert copies and copies[0][1].endswith("/container-bootstrap/bin/aarch64/outershell-socket-bridge"), copies
        assert copies[0][2] == name + ":/tmp/outershell-socket-bridge", copies
        scripts = [value[-1] for value in commands if value[0] == "exec" and "http-unix.allow" in value[-1]]
        assert scripts and "/root/.config/outerssh" in scripts[0] and "/run/user/0/app.sock" in scripts[0], scripts
        since = len(shell.commands())
        shell.ok("publishSocket", identifier, {"socketPath": "/run/user/1000/app.sock"})
        scripts = [value[-1] for value in shell.commands(since) if value[0] == "exec" and "http-unix.allow" in value[-1]]
        assert "/etc/outerssh" in scripts[0] and not any(value[0] == "cp" for value in shell.commands(since)), scripts


@test
def external_build_folders():
    with LinuxContainers() as shell:
        external = shell.root / "external"
        external.mkdir()
        (external / "Dockerfile").write_text("FROM debian:bookworm\n")
        (external / "data").mkdir()
        (external / "data/link").symlink_to("../Dockerfile")
        identifier = str(uuid.uuid4())
        assert shell.ctl("container", "upsert", "--container", identifier, "--name", "Sealed", "--provider", "docker",
                         "--build-context", str(external), "--sealed", "--outershell-owns-runtime", "true")[0] == 0
        assert shell.ctl("container", "start", "--container", identifier, "--wait")[0] == 0
        arguments = creates(shell)[-1]
        assert not option_values(arguments, "--mount"), arguments
        staged = shell.root / "home/state/containers" / identifier / "Runtime/StagedBuildContext"
        assert (staged / "data/link").is_symlink() and os.readlink(staged / "data/link") == "../Dockerfile"
        workspace = shell.workspace(identifier)
        assert [mount["guestPath"] for mount in workspace["mounts"]] == [] and not workspace["definition"]["needsRebuild"]
        assert shell.ctl("container", "upsert", "--container", identifier, "--build-context", str(external),
                         "--self-modifying")[0] == 0
        assert shell.workspace(identifier)["definition"]["needsRebuild"]
        os.mkfifo(external / "pipe")
        workspace = rebuild(shell, identifier)
        assert "special file: pipe" in workspace["buildProgress"]["log"], workspace["buildProgress"]
        (external / "pipe").unlink()
        (external / "Dockerfile").unlink()
        (external / "Dockerfile").symlink_to(shell.root / "elsewhere")
        (shell.root / "elsewhere").write_text("FROM debian:bookworm\n")
        workspace = shell.workspace(identifier)
        assert "could not be read" in workspace["outerShellSupport"]["detail"] and "definition" not in workspace, workspace


@test
def persistent_data_travels_with_a_shared_container():
    with LinuxContainers() as shell:
        identifier, workspace = create(shell, name="Data", dockerfile="FROM debian:bookworm\nVOLUME /data\n")
        item = workspace["persistentData"][0]["id"]
        shared = shell.ok("prepareShare", identifier, {"includePersistentData": True})[0]
        archive, offset = b"", 0
        while True:
            chunk = shell.raw(struct.pack("<4sHH16sQQII", b"OSCT", 1, 1, uuid.UUID(shared["transferID"]).bytes, offset, 1 << 20, 0, 0))
            _, _, status, offset, total, start, length, _, _ = struct.unpack_from("<4sHHQQIIII", chunk)
            archive += chunk[start:start + length]
            if offset >= total:
                break
        assert any("-cpf" in value for value in shell.commands()), "the volume was archived"
        transfer = shell.ok("beginImport")[0]["transferID"]
        shell.raw(struct.pack("<4sHH16sQQII", b"OSCT", 1, 2, uuid.UUID(transfer).bytes, 0, len(archive), 48, len(archive)) + archive)
        since = len(shell.commands())
        copy = shell.wait(shell.ok("finishImport", arguments={"transferID": transfer})[0]["importedWorkspaceID"])
        restores = [value for value in shell.commands(since) if value[0] == "run" and "-xpf" in value]
        assert copy["persistentData"][0]["id"] == item and restores, (copy["persistentData"], restores)
        volume = f"outershell-{copy['id']}-{item}"
        assert volume in shell.docker()["volumes"] and not list((shell.root / "home/state/containers" / copy["id"]).glob("Volume Archives/*"))


@test
def known_addresses_are_not_assigned_again():
    with LinuxContainers() as shell:
        identifier, _ = create(shell, dockerfile="FROM debian:bookworm\n")
        shell.set_docker(apps=[{"service_id": "org.example.a", "frontend_id": "a", "socket_path": "/run/user/0/a.sock",
                                "running": True}], sockets=["/run/user/0/a.sock"])
        shell.workspace(identifier)
        since = len(shell.commands())
        shell.workspace(identifier)
        assert not [value for value in shell.commands(since) if "upsert" in value], "an address was assigned again"


@test
def watchers_assign_addresses_when_apps_change():
    with LinuxContainers() as shell:
        identifier, _ = create(shell, dockerfile="FROM debian:bookworm\n")
        shell.workspace(identifier)
        time.sleep(1)
        since = len(shell.commands())
        shell.set_docker(apps=[{"service_id": "org.example.late", "frontend_id": "late", "socket_path": "/run/user/0/late.sock",
                                "running": False}], backends_version=2)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            upserts = [value for value in shell.commands(since) if "upsert" in value and "org.example.late" in value]
            if upserts:
                break
            time.sleep(0.2)
        assert upserts, "the watcher did not refresh the container"
        assert upserts[0][upserts[0].index("--external-socket-path") + 1].startswith(str(shell.root / "run/outershell-relays"))
        bridges = [value for value in shell.commands() if value[0] == "exec" and "bridge" in value and "/run/user/0/outershelld-api" in value]
        assert bridges, "no watcher bridge"
        shell.ok("stop", identifier)
        shell.workspace(identifier)


ROOT_SUPPORT = Path(__file__).resolve().parent.parent / "Container/Support"

if __name__ == "__main__":
    failures = []
    with tempfile.TemporaryDirectory() as tools:
        os.environ["OUTERSHELL_TEST_TOOLS"] = tools
        build_tools(Path(tools) / "build")
        for function in TESTS:
            if sys.argv[1:] and function.__name__ not in sys.argv[1:]:
                continue
            try:
                function()
                print("ok  ", function.__name__, flush=True)
            except Exception:
                failures.append(function.__name__)
                print("FAIL", function.__name__, flush=True)
                traceback.print_exc()
    if failures:
        print("FAILED:", ", ".join(failures))
        sys.exit(1)
    print("Linux container tests passed.")
