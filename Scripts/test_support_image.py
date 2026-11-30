#!/usr/bin/env python3
"""Tests `outerctl container support-image` through outershelld and the Linux provider, with a fake Docker."""
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

root = Path(__file__).resolve().parent.parent
FAKE = r'''#!/usr/bin/env python3
import os, pathlib, sys
state = pathlib.Path(os.environ['FAKE_STATE'])
arguments = sys.argv[1:]
with open(state / 'log', 'a') as log:
    log.write(' '.join(arguments) + '\n')
if arguments[0] == 'info':
    print({'{{.Architecture}}': 'aarch64'}.get(arguments[2], '{"securityOptions":["name=rootless"],"cpus":4,"memoryBytes":8589934592}')
          if not (state / 'down').exists() else 'Cannot connect to the Docker daemon')
    sys.exit((state / 'down').exists())
elif arguments[0] in ('version', 'buildx'):
    print('29.0.0')
elif arguments[:2] == ['image', 'inspect']:
    if not (state / 'label').exists():
        sys.exit(1)
    print((state / 'label').read_text())
elif arguments[0] == 'build':
    context = pathlib.Path(arguments[-1])
    assert arguments[arguments.index('--tag') + 1] == 'outershell/support'
    for name in ('bin/outershelld', 'bin/outerctl', 'bin/outershell-socket-bridge', 'outershell-container-init', 'share/OUTERCTL.md'):
        assert (context / name).is_file(), name
    print('build step')
    import time
    time.sleep(float(os.environ.get('FAKE_DELAY', '0')) or (2 if (state / 'slow').exists() else 0))
    if (state / 'fail').exists():
        print('ERROR: no space left on device')
        sys.exit(1)
    (state / 'label').write_text((context / 'Dockerfile').read_text().split('support-context=')[1].strip())
else:
    sys.exit(2)
'''

with tempfile.TemporaryDirectory(prefix='si', dir='/tmp') as temporary:
    build = Path(temporary).resolve()
    for name in ('home/services', 'bin', 'run', 'state'):
        (build / name).mkdir(parents=True)
    (build / 'run').chmod(0o700)
    (build / 'bin/docker').write_text(FAKE)
    (build / 'bin/docker').chmod(0o755)
    resources = build / 'resources'
    shutil.copytree(root / 'Container/Support', resources)
    (resources / 'bin/aarch64').mkdir(parents=True)
    for name in ('outershelld', 'outerctl', 'outershell-socket-bridge'):
        (resources / 'bin/aarch64' / name).write_text(name)
    sources = ['Backend/OuterShellBuffer.c', 'Backend/OuterShellAPI.c', 'Backend/OuterShellImage.c',
               'Backend/OuterShellPlatform.c', 'outershelld/OuterService.c', 'outershelld/outershelld.c']
    subprocess.run(['cc', '-std=gnu17', '-O1', '-w', '-o', build / 'outershelld', *[root / source for source in sources],
                    '-ldl', '-lpthread', '-lm', '-lpng', '-lz'], check=True)
    subprocess.run(['c++', '-std=c++17', '-w', '-I', root / 'Resources', '-o', build / 'outerctl', root / 'Resources/outerctl.cpp'], check=True)
    provider = build / 'provider'
    shutil.copy2(root / 'Resources/outershell-container-provider', provider)
    provider.chmod(0o755)
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(str(build / 'run/docker.sock'))
    environment = dict(os.environ, HOME=str(build / 'home'), XDG_RUNTIME_DIR=str(build / 'run'), OUTERSHELL_HOME=str(build / 'home/state'),
                       XDG_CONFIG_HOME=str(build / 'home/config'), OUTERSHELLD_API_SOCKET=str(build / 'api'),
                       PATH=f"{build / 'bin'}:{os.environ['PATH']}", FAKE_STATE=str(build / 'state'), OUTER_SHELL_DOCKER_HOST='',
                       OUTER_SHELL_CONTAINER_PROVIDER=str(provider), OUTER_SHELL_CONTAINER_PROVIDER_RESOURCES=str(resources))

    def start(api, *options):
        process = subprocess.Popen([build / 'outershelld', '--service-manager', 'internal', '--services-dir', build / 'home/services',
                                    '--api-socket-path', build / api, '--system-database', build / 'system', '--stay-alive', *options],
                                   env=environment, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(200):
            if (build / api).exists():
                return process
            time.sleep(.05)
        raise AssertionError('outershelld did not start')

    def outerctl(*arguments, api='api'):
        result = subprocess.run([build / 'outerctl', 'container', *arguments], env=dict(environment, OUTERSHELLD_API_SOCKET=str(build / api)),
                                capture_output=True, text=True, timeout=60)
        return result.returncode, result.stdout.strip(), result.stderr.strip()

    def builds():
        return sum(line.startswith('build ') for line in (build / 'state/log').read_text().splitlines())

    current = (0, 'outershell/support is up to date.', '')
    built = (0, 'Built outershell/support.', '')
    command = ('support-image', '--provider', 'docker')
    daemons = [start('api')]
    try:
        assert outerctl(*command) == built
        assert outerctl(*command) == current and builds() == 1
        (resources / 'bin/aarch64/outerctl').write_text('newer')
        assert outerctl(*command) == built
        assert outerctl(*command) == current and builds() == 2
        (build / 'state/label').unlink()
        assert outerctl(*command) == built and builds() == 3

        (build / 'state/label').unlink()
        (build / 'state/fail').touch()
        status, output, error = outerctl(*command)
        assert status == 1 and not output and 'build step' in error and 'no space left on device' in error, error
        (build / 'state/fail').unlink()
        assert outerctl(*command) == built

        (build / 'state/label').unlink()
        (build / 'state/slow').touch()
        before = builds()
        results = []
        threads = [threading.Thread(target=lambda: results.append(outerctl(*command))) for _ in range(2)]
        [thread.start() for thread in threads]
        time.sleep(.7)
        began = time.monotonic()
        assert outerctl('list')[0] == 0 and time.monotonic() - began < 1, 'a build must not block the daemon'
        [thread.join() for thread in threads]
        assert sorted(results) == sorted([built, current]) and builds() == before + 1, results
        (build / 'state/slow').unlink()

        for arguments in (('support-image',), ('support-image', '--provider'), ('support-image', '--provider', 'docker', 'extra')):
            status, _, error = outerctl(*arguments)
            assert status == 1 and ('Usage' in error or 'Unknown argument' in error), (arguments, error)
        for other in ('apple.container', 'wsl.container', 'podman'):
            status, _, error = outerctl('support-image', '--provider', other)
            assert status == 1 and 'Only Docker' in error, error
        (build / 'state/down').touch()
        status, _, error = outerctl(*command)
        assert status == 1 and 'Rootless Docker is not ready' in error, error
        (build / 'state/down').unlink()
        (resources / 'Dockerfile').unlink()
        status, _, error = outerctl(*command)
        assert status == 1 and 'support resources are missing' in error, error

        daemons.append(start('guest', '--container-guest'))
        status, output, error = outerctl(*command, api='guest')
        assert status == 1 and not output, (output, error)
    finally:
        for daemon in daemons:
            daemon.terminate()
            daemon.wait()
print('support image tests passed')
