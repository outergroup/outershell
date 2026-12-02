#!/usr/bin/env python3
"""Unchanged overview watches wait; layout and container changes wake them. Runs on Linux, with a fake Docker."""
import concurrent.futures
from pathlib import Path
import socket
import struct
import sys
import time
import uuid
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from linux_container_fixture import LinuxContainers  # noqa: E402
from offset_archive import offset_archive_decode  # noqa: E402
from test_layout_storage import exact, request, layout_document  # noqa: E402

def events(path, versions=(0, 0, 0)):
    query = f'sinceBackends={versions[0]}&sinceLog={versions[1]}&sinceOverview={versions[2]}'.encode()
    message = struct.pack('<HHIIIII', 26, 7, 0, 24, len(query), 24 + len(query), 0) + query
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(6)
        sock.connect(str(path))
        sock.sendall(struct.pack('<I', len(message)) + message)
        reply = exact(sock, struct.unpack('<I', exact(sock, 4))[0])
    offset, length = struct.unpack_from('<II', reply, 16)
    body = reply[offset:offset+length]
    assert len(body) >= 40
    flags = struct.unpack_from('<I', body)[0]
    layout_offset, layout_length = struct.unpack_from('<II', body, 32)
    layout = body[layout_offset:layout_offset+layout_length]
    assert bool(layout) == bool(flags & 8), 'Layout must accompany exactly the overview notifications'
    return flags, struct.unpack_from('<QQQ', body, 8), layout

with LinuxContainers() as shell:
    api = shell.root / 'api'
    identifier = str(uuid.uuid4())
    assert shell.ctl('container', 'upsert', '--container', identifier, '--name', 'One', '--provider', 'docker',
                     '--runtime-name', 'one')[0] == 0
    deadline = time.monotonic() + 15
    while [w['name'] for w in offset_archive_decode(request(api, 13)[1])['workspaces']] != ['One']:
        assert time.monotonic() < deadline, 'the snapshot never listed the container'
        time.sleep(.05)
    flags, versions, layout = events(api)
    assert flags & 8
    assert layout.startswith(b'OSLAY002') and struct.unpack_from('<Q', layout, 8)[0] == 0
    with concurrent.futures.ThreadPoolExecutor() as pool:
        pending = pool.submit(events, api, versions)
        time.sleep(3)
        assert not pending.done(), 'Unchanged snapshot generated a notification'
        assert request(api, 12, layout_document(0))[0] == 200
        flags, versions, layout = pending.result()
        assert flags & 8
        assert struct.unpack_from('<Q', layout, 8)[0] == 1
        assert layout == layout_document(1)
        pending = pool.submit(events, api, versions)
        assert shell.ctl('container', 'upsert', '--container', identifier, '--name', 'Two')[0] == 0
        flags, versions, layout = pending.result()
        while not flags & 8:
            flags, versions, layout = events(api, versions)
        assert offset_archive_decode(request(api, 13)[1])['workspaces'][0]['name'] == 'Two'
    print('PASS: unchanged discovery stays quiet; layout and container changes notify with the layout attached')
