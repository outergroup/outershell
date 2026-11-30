#!/usr/bin/env python3
"""Exercise layout persistence through an isolated outershelld API socket."""
import concurrent.futures
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time


def exact(sock, count):
    data = b''
    while len(data) < count:
        block = sock.recv(count - len(data))
        if not block:
            raise RuntimeError('Unexpected API disconnect')
        data += block
    return data


def request(path, route, body=b''):
    message = struct.pack('<HHIIIII', 26, route, 0, 24, 0, 24, len(body)) + body
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(5)
        sock.connect(str(path))
        sock.sendall(struct.pack('<I', len(message)) + message)
        reply = exact(sock, struct.unpack('<I', exact(sock, 4))[0])
    assert struct.unpack_from('<H', reply)[0] == 107
    status = struct.unpack_from('<I', reply, 2)[0]
    offset, length = struct.unpack_from('<II', reply, 16)
    return status, reply[offset:offset + length]


def layout_string(text):
    data = text.encode()
    return struct.pack('<I', len(data)) + data


def layout_list(values):
    return struct.pack('<I', len(values)) + b''.join(map(layout_string, values))


def layout_map(values, encode):
    return struct.pack('<I', len(values)) + b''.join(layout_string(key) + encode(value) for key, value in values.items())


def layout_key(*fields):
    return ''.join(f'{len(field.encode())}:{field}' for field in fields)


def layout_document(revision, pins={}, order={}, groups=[], names={}):
    return (b'OSLAY002' + struct.pack('<Q', revision) + layout_map(pins, layout_list) + layout_map(order, layout_list) +
            layout_list(groups) + layout_map(names, layout_string))


def legacy_document(revision, value):
    return b'OSLAY001' + struct.pack('<Q', revision) + json.dumps(value).encode()


LEGACY_NAMES = {
    json.dumps(['host', 'user', 'com.example', 'com.example:main']): 'Notebook \U0001f33f',
    json.dumps(['container', 'abc', 'svc', json.dumps(['svc:main', '/run/a "b".sock', '/lab?x=\u00e9', 0])]): 'Lab',
    'unrecognized': 'Kept',
}
LEGACY_HOST = next(iter(LEGACY_NAMES))
LEGACY = {'version': 1, 'extra': [1, {'a': None}], 'pins': {'user': [LEGACY_HOST], 'root': []},
          'order': {}, 'groups': ['container:c', 'user', 'root'], 'names': LEGACY_NAMES}
HOST_KEY = layout_key('host', 'user', 'com.example', 'com.example:main')
CONVERTED = dict(pins={'user': [HOST_KEY], 'root': []}, order={}, groups=LEGACY['groups'], names={
    HOST_KEY: 'Notebook \U0001f33f',
    layout_key('container', 'abc', 'svc', 'svc:main', '/run/a "b".sock', '/lab?x=\u00e9'): 'Lab',
    'unrecognized': 'Kept',
})


def main():
    with tempfile.TemporaryDirectory(prefix='shell-layout-') as temporary:
        root = Path(temporary)
        home = root / 'home'
        (home / 'services').mkdir(parents=True)
        api = root / 'api'
        log = open(root / 'daemon.log', 'wb')
        env = dict(os.environ, OUTERSHELL_HOME=str(home), HOME=str(home), XDG_CONFIG_HOME=str(home / '.config'))
        def start():
            process = subprocess.Popen([sys.argv[1], '--service-manager', 'internal', '--services-dir', str(home / 'services'), '--api-socket-path', str(api), '--stay-alive'], env=env, stdout=log, stderr=log)
            for _ in range(100):
                try:
                    request(api, 11)
                    return process
                except (OSError, RuntimeError):
                    if process.poll() is not None:
                        raise RuntimeError((root / 'daemon.log').read_text())
                    time.sleep(.05)
            process.terminate()
            process.wait()
            raise RuntimeError('Daemon did not start')
        process = start()
        web_process = None
        try:
            status, empty = request(api, 11)
            assert status == 200 and empty == layout_document(0)
            value = {'pins': {'user': ['one']}, 'order': {'user': ['two']}, 'groups': ['container:c', 'user', 'root'], 'names': {'one': 'Notebook 🌿'}}
            status, saved = request(api, 12, layout_document(0, **value))
            assert status == 200 and struct.unpack_from('<Q', saved, 8)[0] == 1
            assert saved == layout_document(1, **value)
            assert request(api, 12, layout_document(0))[0] == 409
            good = layout_document(1, names={'a': 'b'})
            for bad in [b'', good[:-1], good + b'\0', good[:31], good.replace(b'OSLAY002', b'OSLAY001'),
                        legacy_document(1, {}), good[:-1] + b'\xff', good[:-1] + b'\0',
                        good[:16] + b'\xff\xff\xff\xff' + good[20:]]:
                assert request(api, 12, bad)[0] == 400
            assert request(api, 12, layout_document(1, names={'large': 'x' * (256 * 1024)}))[0] == 400
            assert request(api, 11)[1] == saved
            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                statuses = list(pool.map(lambda name: request(api, 12, layout_document(1, **dict(value, names={'one': name})))[0], ['A', 'B']))
            assert sorted(statuses) == [200, 409]
            latest = request(api, 11)[1]
            if len(sys.argv) > 2:
                import http.client
                web_socket = root / 'web'
                web_process = subprocess.Popen([sys.argv[2], '--socket-path', str(web_socket), '--api-socket-path', str(api), '--web-root', str(root)], env=env, stdout=log, stderr=log)
                for _ in range(100):
                    if web_socket.exists():
                        break
                    time.sleep(.05)
                def http_request(method, body=None):
                    connection = http.client.HTTPConnection('localhost', timeout=5)
                    connection.sock = socket.socket(socket.AF_UNIX)
                    connection.sock.settimeout(5)
                    connection.sock.connect(str(web_socket))
                    connection.request(method, '/api/layout', body=body)
                    response = connection.getresponse()
                    result = response.status, response.read()
                    connection.close()
                    return result
                assert http_request('GET') == (200, latest)
                status, updated = http_request('POST', layout_document(2, **value))
                assert status == 200 and struct.unpack_from('<Q', updated, 8)[0] == 3
                assert http_request('POST', layout_document(2, **value))[0] == 409
                latest = updated
            process.terminate(); process.wait(timeout=10)
            process = start()
            assert request(api, 11)[1] == latest
            layout = next(home.rglob('*.layout'))
            assert layout.stat().st_mode & 0o777 == 0o600
            layout.write_bytes(b'corrupted')
            assert request(api, 11)[0] == 500
            assert request(api, 12, layout_document(0))[0] == 500
            assert layout.read_bytes() == b'corrupted'
            for revision, record, expected in [(7, LEGACY, CONVERTED), (3, {}, {})]:
                process.terminate(); process.wait(timeout=10)
                layout.write_bytes(legacy_document(revision, record))
                process = start()
                assert request(api, 11) == (200, layout_document(revision, **expected))
                assert layout.read_bytes() == layout_document(revision, **expected)
                assert layout.stat().st_mode & 0o777 == 0o600
            for record in [b'OSLAY001' + bytes(8) + b'{bad}', legacy_document(1, []), legacy_document(1, {'names': {'a': 1}}),
                           legacy_document(1, {}) + b'x', b'OSLAY001']:
                process.terminate(); process.wait(timeout=10)
                layout.write_bytes(record)
                process = start()
                assert request(api, 11)[0] == 500
                assert layout.read_bytes() == record
            print('PASS: legacy conversion, read/write, revision conflicts, concurrent clients, validation, restart persistence, permissions, corruption protection')
        finally:
            if web_process:
                web_process.terminate(); web_process.wait(timeout=10)
            process.terminate(); process.wait(timeout=10)
            log.close()


if __name__ == '__main__':
    main()
