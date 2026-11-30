#!/usr/bin/env python3
"""Tests that outershelld removes the allowlist entries it added, and no others."""
import os
from pathlib import Path
import platform
import socket
import struct
import subprocess
import tempfile
import time

root = Path(__file__).resolve().parent.parent
mac = platform.system() == 'Darwin'
libraries = ['-framework', 'ImageIO', '-framework', 'CoreGraphics', '-framework', 'CoreFoundation'] if mac else ['-lpng', '-lz']

with tempfile.TemporaryDirectory(prefix='oa', dir='/tmp') as temporary:
    build = Path(temporary).resolve()
    home = build / 'home'
    runtime = build / 'run'
    (home / 'services').mkdir(parents=True)
    runtime.mkdir(mode=0o700)
    sources = ['Backend/OuterShellBuffer.c', 'Backend/OuterShellAPI.c', 'Backend/OuterShellImage.c',
               'Backend/OuterShellPlatform.c', 'outershelld/OuterService.c', 'outershelld/outershelld.c']
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-w', '-o', build / 'outershelld',
                    *[root / source for source in sources], '-ldl', '-lpthread', '-lm', *libraries], check=True)
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-w', '-I', root / 'Resources', '-o', build / 'outerctl',
                    root / 'Resources/outerctl.cpp'], check=True)
    environment = dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(home / '.config'),
                       XDG_STATE_HOME=str(home / '.local/state'), XDG_RUNTIME_DIR=str(runtime),
                       OUTERSHELL_HOME=str(home / 'state'), OUTERSHELLD_API_SOCKET=str(build / 'api'))
    system = os.geteuid() == 0
    if mac:
        assert not system, 'Do not run this test as root on macOS.'
        allow = home / 'Library/Application Support/org.outerssh/http-unix.allow'
    else:
        allow = Path('/etc/outerssh/http-unix.allow') if system else home / '.config/outerssh/http-unix.allow'
        assert not (system and allow.exists()), f'{allow} exists; use a disposable container.'
    daemon = None

    def start():
        global daemon
        (build / 'api').unlink(missing_ok=True)
        daemon = subprocess.Popen([build / 'outershelld', '--service-manager', 'internal', '--services-dir', home / 'services',
                                   '--api-socket-path', build / 'api', '--system-database', home / 'system.orwa', '--stay-alive'],
                                  env=environment, stdout=subprocess.DEVNULL, stderr=open(build / 'log', 'a'))
        for _ in range(200):
            if (build / 'api').exists():
                return
            time.sleep(.05)
        raise AssertionError((build / 'log').read_text())

    def stop():
        daemon.terminate()
        daemon.wait()

    def outerctl(*arguments):
        subprocess.run([build / 'outerctl', *arguments], env=environment, check=True, stdout=subprocess.DEVNULL)

    def endpoint(backend, path, identifier=None):
        outerctl('endpoint', 'upsert', '--backend', backend, '--name', 'Test', '--socket-path', path,
                 *(['--endpoint-id', identifier] if identifier else []))

    def backend(identifier):
        outerctl('backend', 'upsert', '--backend', identifier)

    def unregister(identifier):
        query = f'serviceID={identifier}&operation=unregister&scope=user'.encode()
        message = struct.pack('<HHIIIII', 26, 3, 0, 24, len(query), 24 + len(query), 0) + query
        with socket.socket(socket.AF_UNIX) as connection:
            connection.connect(str(build / 'api'))
            connection.sendall(struct.pack('<I', len(message)) + message)
            assert connection.recv(65536)

    def lines():
        return allow.read_text().splitlines() if allow.exists() else []

    def expect(*wanted):
        assert lines() == list(wanted), (lines(), wanted)

    try:
        start()
        backend('a')
        backend('b')
        endpoint('a', '/srv/a.sock')
        expect('/srv/a.sock')
        outerctl('endpoint', 'remove', '--backend', 'a', '--endpoint-id', 'a:main')
        expect()

        allow.write_text('# mine\r\n/srv/mine.sock\n/srv/a.sock.other\n\nlast')
        mine = ('# mine', '/srv/mine.sock', '/srv/a.sock.other', '', 'last')
        mode = allow.stat().st_mode & 0o777
        endpoint('a', '/srv/mine.sock')
        endpoint('a', '/srv/a.sock', 'a:2')
        expect(*mine, '/srv/a.sock')
        outerctl('backend', 'remove', '--backend', 'a')
        expect(*mine)
        assert allow.read_bytes() == b'# mine\r\n/srv/mine.sock\n/srv/a.sock.other\n\nlast\n'
        assert allow.stat().st_mode & 0o777 == mode
        assert [p.name for p in allow.parent.iterdir() if p.name.startswith('http-unix.allow')] == ['http-unix.allow']

        backend('a')
        endpoint('a', '/srv/shared.sock')
        endpoint('b', '/srv/shared.sock')
        unregister('a')
        expect(*mine, '/srv/shared.sock')
        stop()
        start()
        expect(*mine, '/srv/shared.sock')
        unregister('b')
        expect(*mine)

        backend('a')
        endpoint('a', '/srv/old.sock')
        endpoint('a', '/srv/new.sock')
        expect(*mine, '/srv/new.sock')
        outerctl('endpoint', 'remove', '--backend', 'a', '--socket-path', '/srv/new.sock')
        expect(*mine)

        endpoint('a', '/srv/deleted.sock')
        allow.write_text('\n'.join(mine) + '\n')
        backend('b')
        expect(*mine)
        endpoint('a', '/srv/deleted.sock')
        expect(*mine, '/srv/deleted.sock')
        allow.unlink()
        outerctl('backend', 'remove', '--backend', 'a')
        expect()
        backend('a')
        endpoint('a', '/srv/a.sock')
        outerctl('endpoint', 'upsert', '--backend', 'a', '--name', 'Port', '--endpoint-id', 'a:port', '--port', '8888')
        expect('/srv/a.sock')

        target = allow.with_name('elsewhere')
        allow.rename(target)
        allow.symlink_to(target)
        outerctl('endpoint', 'remove', '--backend', 'a', '--endpoint-id', 'a:main')
        assert target.read_text() == '/srv/a.sock\n' and allow.is_symlink()
        allow.unlink()
        target.rename(allow)
        backend('b')
        expect()

        if not mac and not system:
            endpoint('b', str(runtime / 'x.sock'))
            expect('%t/x.sock')
            stop()
            environment['XDG_RUNTIME_DIR'] = str(build)
            start()
            unregister('b')
            expect()
        backend('c')
        for i in range(60):
            endpoint('c', f'/srv/{i}.sock', f'c:{i}')
        assert len(lines()) == 60
        outerctl('backend', 'remove', '--backend', 'c')
        expect()
        stored = list(home.rglob('registry.orwa'))
        assert stored and all(b'outershell.allowlist-entries' not in path.read_bytes() for path in stored), stored
    finally:
        if daemon:
            stop()
print('allowlist revocation tests passed')
