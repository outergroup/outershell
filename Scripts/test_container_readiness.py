#!/usr/bin/env python3
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from unittest.mock import Mock, patch

provider = runpy.run_path(str(Path(__file__).resolve().parents[1] / "Resources/outershell-container-provider"))
g = provider["probe_docker_readiness"].__globals__
ROOTLESS = '{"securityOptions":["name=rootless"],"cpus":2,"memoryBytes":4109926400}'

def DOCKERFILES(copy, entry):
    return [
        ("FROM a\n" + copy, [entry]), ("FROM a\n" + copy + entry + "\n", []), ("FROM a\nRUN x\n", []), ("", []),
        ("FROM a\n" + copy + "ENTRYPOINT [\"/mine\"]\n", []), ("FROM a\n" + copy + "USER app\n", ["USER root", entry]),
        ("FROM a\n" + copy + entry + "\nUSER app:staff\n", ["USER root"]), ("FROM a\n" + copy + entry + "\nUSER app\nUSER 0:0\n", []),
        ("FROM a\nUSER $NAME\n" + copy + entry, []), ("FROM a AS b\n" + copy + "FROM c\n", []), ("FROM a AS b\n" + copy + "FROM --platform=x B\n", [entry]),
        ("FROM a AS b\n" + copy + entry + "\nFROM b as c\nFROM c\n", []), ("FROM a\nCOPY --chmod=1 --from=outershell/support:latest /x /\n", [entry]),
        ("FROM a\nCOPY --from=outershell/supports /x /\n", []), ("FROM a\n" + copy + "RUN python <<'EOF'\nfrom x import y\nENTRYPOINT z\nEOF\n", [entry]),
        ("FROM a\n" + copy + "RUN cat <<-A <<B\nUSER q\nA\nUSER q\nB\n", [entry]), ("FROM a\n" + copy + "RUN x \\\n  # note\n  USER q\n", [entry]),
        ("FROM a\n" + copy + "RUN cat <<<word\nUSER q\n", ["USER root", entry]), ("from a\n  " + copy.replace("COPY", "copy") + "\tentrypoint exec /usr/local/bin/outershell-container-init\n", []),
        ("FROM a\r\n" + copy.strip() + "\r\nUSER root\r\n", [entry]), ("# syntax=x\nFROM a\n# ENTRYPOINT [\"z\"]\n" + copy, [entry]),
    ]


class ReadinessTests(unittest.TestCase):
    def probe(self, executable="/fake/docker", host="unix:///custom/docker.sock", socket=True, code=0, output=ROOTLESS, error=""):
        with patch.dict(g, docker_path=lambda: executable, docker_host=lambda: host), \
             patch.object(Path, "is_socket", return_value=socket), \
             patch.dict(g, run=lambda *args, **kwargs: subprocess.CompletedProcess(args, code, output, error)):
            return g["probe_docker_readiness"]()

    def test_missing_and_stopped(self):
        self.assertEqual(self.probe(executable=None)[0], "notInstalled")
        status, detail = self.probe(socket=False)
        self.assertEqual(status, "stopped")
        self.assertIn("unix:///custom/docker.sock", detail)
        self.assertEqual(self.probe(code=1, error="Cannot connect to the Docker daemon")[0], "stopped")

    def test_engine_must_respond_and_be_rootless(self):
        self.assertEqual(self.probe()[0], "ready")
        self.assertEqual(self.probe(output='{"securityOptions":["name=seccomp"],"cpus":2,"memoryBytes":1}')[0], "failed")
        self.assertEqual(self.probe(output="invalid JSON")[0], "failed")
        self.assertEqual(self.probe(code=1, error="permission denied")[0], "failed")
        self.assertEqual(self.probe(host="tcp://test:123", socket=False)[0], "ready")

    def test_start_reports_daemon_failure_with_logs(self):
        docker = Mock(side_effect=[
            subprocess.CompletedProcess([], 0, "", ""),
            subprocess.CompletedProcess([], 0, "running /usr/local/bin/outershell-container-init", ""),
            subprocess.CompletedProcess([], 1, "", ""),
            subprocess.CompletedProcess([], 0, "", "daemon could not load libc"),
        ])
        with patch.dict(g, docker=docker, container_name=lambda _: "qa"):
            with self.assertRaisesRegex(RuntimeError, "daemon could not load libc"):
                g["start_and_check_runtime"]("qa")
        self.assertEqual([call.args[0][0] for call in docker.call_args_list],
                         ["start", "inspect", "exec", "logs"])

    def test_custom_entrypoint_can_start_without_daemon(self):
        docker = Mock(side_effect=[
            subprocess.CompletedProcess([], 0, "", ""),
            subprocess.CompletedProcess([], 0, "running /bin/sleep", ""),
        ])
        with patch.dict(g, docker=docker, container_name=lambda _: "qa"):
            g["start_and_check_runtime"]("qa")

    def test_changed_support_files_rebuild_support_image(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            binaries = root / "bin" / "aarch64"
            binaries.mkdir(parents=True)
            for name in ["outershelld", "outerctl", "outershell-socket-bridge"]:
                (binaries / name).write_bytes(b"one")
            (root / "Dockerfile").write_text("FROM scratch\n")
            (root / "outershell-container-init").write_text("#!/bin/sh\n")
            skill = root / "share" / "skills" / "outer-shell" / "SKILL.md"
            skill.parent.mkdir(parents=True)
            skill.write_text("one\n")
            labels = []

            def build(context, tag, *args, **kwargs):
                self.assertEqual(tag, "outershell/support")
                labels.append((context / "Dockerfile").read_text().splitlines()[-1].split("=")[1])

            def inspect(*args, **kwargs):
                return subprocess.CompletedProcess([], 0, labels[-1] if labels else "", "")

            with patch.dict(g, provider_resources=lambda: root, docker=inspect, build_image=build,
                            engine_architecture=lambda: "aarch64"):
                g["ensure_support_image"](None)
                g["ensure_support_image"](None)
                (binaries / "outershelld").write_bytes(b"two")
                g["ensure_support_image"](None)
                skill.write_text("two\n")
                g["ensure_support_image"](None)
            self.assertEqual(len(labels), 3)
            self.assertEqual(len(set(labels)), 3)

    def test_legacy_dockerfiles_are_upgraded(self):
        upgraded = g["upgraded_dockerfile"](
            "# syntax=docker/dockerfile:1\nFROM outershell/container-base:21\nUSER root\n"
        )
        self.assertEqual(upgraded, "# syntax=docker/dockerfile:1\nFROM debian:bookworm\n"
                         "COPY --from=outershell/support /outershell-rootfs/ /\nUSER root\n")
        bootstrapped = g["upgraded_dockerfile"](
            "FROM alpine:3.22\n\nCOPY --chmod=0755 .outershell/bootstrap/ /tmp/outershell-bootstrap/\n"
            "RUN /tmp/outershell-bootstrap/install.sh && rm -rf /tmp/outershell-bootstrap\nRUN true\n"
        )
        self.assertEqual(bootstrapped, "FROM alpine:3.22\n\n"
                         "COPY --from=outershell/support /outershell-rootfs/ /\nRUN true\n")
        current = "FROM debian:bookworm\nCOPY --from=outershell/support /outershell-rootfs/ /\n"
        self.assertEqual(g["upgraded_dockerfile"](current), current)

    def test_support_lines_that_dockerfiles_need(self):
        copy = "COPY --from=outershell/support /outershell-rootfs/ /\n"
        entry = 'ENTRYPOINT ["/usr/local/bin/outershell-container-init"]'
        for contents, expected in DOCKERFILES(copy, entry):
            self.assertEqual(g["missing_support_lines"](contents), expected, contents)

    def test_dockerfiles_are_completed_only_in_outer_shells_folder(self):
        copy = "FROM a\nCOPY --from=outershell/support /outershell-rootfs/ /"
        entry = 'ENTRYPOINT ["/usr/local/bin/outershell-container-init"]'
        written = []
        with patch.dict(g, read_dockerfile=lambda _: copy, write_dockerfile=lambda _, text: written.append(text)):
            g["upgrade_definition"]("x", {})
            self.assertEqual(written, [copy + "\n" + entry + "\n"])
            with patch.dict(g, CONTAINER_BUILD_CONTEXTS={"x": "/elsewhere"}), self.assertRaisesRegex(ValueError, "ENTRYPOINT"):
                g["upgrade_definition"]("x", {})
        self.assertEqual(len(written), 1)

    def test_timeout(self):
        def timeout(*args, **kwargs):
            self.assertEqual(kwargs["timeout"], 3)
            raise subprocess.TimeoutExpired(args, 3)
        with patch.dict(g, docker_path=lambda: "/fake/docker", docker_host=lambda: "tcp://test:123", run=timeout):
            self.assertEqual(g["probe_docker_readiness"]()[0], "failed")

    def test_selected_host_overrides_inherited_context(self):
        with patch.dict(os.environ, DOCKER_CONTEXT="wrong", OUTER_SHELL_DOCKER_HOST="unix:///custom.sock"):
            env = g["docker_environment"]()
            self.assertNotIn("DOCKER_CONTEXT", env)
            self.assertEqual(env["DOCKER_HOST"], "unix:///custom.sock")
            self.assertEqual(env["DOCKER_BUILDKIT"], "1")

    def test_builds_require_buildkit(self):
        def probe(version, has_buildx):
            def run(arguments, **kwargs):
                if arguments[1] == "info":
                    return subprocess.CompletedProcess(arguments, 0, ROOTLESS, "")
                if arguments[1] == "version":
                    return subprocess.CompletedProcess(arguments, 0, version + "\n", "")
                return subprocess.CompletedProcess(arguments, 0 if has_buildx else 1, "", "")
            with patch.dict(g, docker_path=lambda: "/fake/docker", docker_host=lambda: "tcp://test:123", run=run):
                return g["probe_docker_readiness"]()
        self.assertEqual(probe("20.10.24+dfsg1", False)[0], "ready")
        self.assertEqual(probe("27.3.1", True)[0], "ready")
        status, detail = probe("26.1.5+dfsg1", False)
        self.assertEqual(status, "failed")
        self.assertIn("Buildx", detail)

    def test_resource_limits_follow_docker_host(self):
        def limits(output):
            with patch.dict(g, docker_path=lambda: "/fake/docker", docker_host=lambda: "tcp://test:123",
                            run=lambda *args, **kwargs: subprocess.CompletedProcess(args, 0, output, "")):
                self.assertEqual(g["probe_docker_readiness"]()[0], "ready")
                with patch.dict(g, docker_readiness=lambda: ("ready", "ready")):
                    return (g["resource_limits"](), g["requested_resources"]({}),
                            g["runnable_cpus"](4), g["runnable_memory"](8192), g["requested_resources"])
        resources, defaults, cpus, memory, _ = limits(ROOTLESS)
        self.assertEqual(resources, {"maxCPUs": 2, "maxMemoryInMB": 3919, "defaultCPUs": 2, "defaultMemoryInMB": 3919})
        self.assertEqual((defaults, cpus, memory), ((2, 3919), 2, 3919))
        resources, defaults, cpus, memory, _ = limits('{"securityOptions":["name=rootless"],"cpus":16,"memoryBytes":68719476736}')
        self.assertEqual((defaults, cpus, memory), ((4, 8192), 4, 8192))
        self.assertEqual(resources["maxCPUs"], 16)
        with patch.dict(g, resource_limits=lambda: {"maxCPUs": 2, "maxMemoryInMB": 3919, "defaultCPUs": 2, "defaultMemoryInMB": 3919}):
            self.assertEqual(g["requested_resources"]({"cpus": 1, "memoryInMB": 1536}), (1, 1536))
            with self.assertRaisesRegex(ValueError, "between 1 and 2 CPUs"):
                g["requested_resources"]({"cpus": 4})
            with self.assertRaisesRegex(ValueError, "between 128 MB and 3919 MB"):
                g["requested_resources"]({"memoryInMB": 8192})
            with self.assertRaises(ValueError):
                g["requested_resources"]({"cpus": True})

    def test_recheck_after_install(self):
        with patch.dict(g, _docker_readiness_cache=(g["time"].monotonic(), ("notInstalled", "missing")),
                        probe_docker_readiness=lambda: ("ready", "ready"), list_workspaces=lambda **kwargs: []):
            self.assertEqual(g["provider_dictionary"]()["status"], "notInstalled")
            result = g["handle_request"]({"operation": "checkRuntimes"})
            self.assertTrue(result["providers"][0]["isAvailable"])

    def test_create_fails_before_writing_when_unready(self):
        with patch.dict(g, docker_readiness=lambda: ("stopped", "Start Docker")):
            with self.assertRaisesRegex(RuntimeError, "Start Docker"):
                g["operation_create"]({})

if __name__ == "__main__":
    unittest.main()
