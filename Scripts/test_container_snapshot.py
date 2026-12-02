#!/usr/bin/env python3
"""Verify outershelld's shared container snapshot: cold loads, cached reads, background refresh, and mutation races.

Runs on Linux, with a fake Docker (see linux_container_fixture.py).
"""
import concurrent.futures
from pathlib import Path
import struct
import sys
import time
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
from linux_container_fixture import LinuxContainers, message  # noqa: E402
from offset_archive import offset_archive_decode  # noqa: E402


def snapshot(shell):
    reply = shell.exchange(message(struct.pack("<HHI", 26, 13, 0), [b"", b""]))
    assert struct.unpack_from("<HI", reply) == (107, 200), reply[:16]
    start, length = struct.unpack_from("<II", reply, 16)
    return offset_archive_decode(reply[start:start + length])


def names(shell):
    return sorted(workspace["name"] for workspace in snapshot(shell)["workspaces"])


def wait_names(shell, expected):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if names(shell) == expected:
            return
        time.sleep(0.05)
    raise AssertionError(f"the snapshot did not reach {expected}: {names(shell)}")


with LinuxContainers() as shell:
    identifier = str(uuid.uuid4())
    assert shell.ctl("container", "upsert", "--container", identifier, "--name", "One", "--provider", "docker",
                     "--runtime-name", "one")[0] == 0
    wait_names(shell, ["One"])
    with concurrent.futures.ThreadPoolExecutor() as pool:
        assert list(pool.map(lambda _: names(shell), range(6))) == [["One"]] * 6
    start = time.monotonic()
    for _ in range(10):
        assert names(shell) == ["One"]
    elapsed = time.monotonic() - start
    assert elapsed < 0.25, elapsed
    assert shell.ctl("container", "upsert", "--container", identifier, "--name", "Two")[0] == 0
    wait_names(shell, ["Two"])
    shell.set_docker(slow=1)
    time.sleep(2.5)
    assert shell.ctl("container", "upsert", "--container", identifier, "--name", "Three")[0] == 0
    wait_names(shell, ["Three"])
    time.sleep(1.5)
    assert names(shell) == ["Three"]
    shell.set_docker(slow=0)
    listing = shell.exchange(message(struct.pack("<H", 33), [b""]))
    assert struct.unpack_from("<HI", listing) == (108, 0), listing[:16]
    reply = shell.exchange(struct.pack("<H", 36))
    assert struct.unpack_from("<HI", reply) == (109, 0), reply[:16]
    start, length = struct.unpack_from("<II", reply, 22)
    assert offset_archive_decode(reply[start:start + length])["workspaces"][0]["name"] == "Three"
    print(f"PASS: shared cold load, cached reads ({elapsed * 1000:.1f} ms for ten), background updates, mutation race")
