#!/usr/bin/env python3
"""Tests `outerctl container` configuration and control commands on Linux, with a fake Docker."""
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

root = Path(__file__).resolve().parent.parent
FAKE = r'''#!/usr/bin/env python3
import os, pathlib, sys
state = pathlib.Path(os.environ['FAKE_STATE'])
arguments = sys.argv[1:]
if arguments[0] == 'container':
    arguments.pop(0)
with open(state / 'log', 'a') as log:
    log.write(' '.join(arguments) + '\n')
if arguments[0] == 'info':
    print({'{{.Architecture}}': 'aarch64'}.get(arguments[2], '{"securityOptions":["name=rootless"],"cpus":4,"memoryBytes":8589934592}')
          if not (state / 'down').exists() else 'Cannot connect to the Docker daemon')
    sys.exit((state / 'down').exists())
elif arguments[0] in ('version', 'buildx'):
    print('29.0.0')
elif arguments[:2] == ['image', 'inspect']:
    print('[{"Config": {}}]')
elif arguments[0] == 'create':
    (state / 'created').write_text('\0'.join(arguments))
elif arguments[0] == 'start':
    (state / 'running').touch()
elif arguments[0] == 'inspect' and (state / 'stopped').exists() and not (state / 'running').exists():
    print((state / 'stopped').read_text() or 'exited')
elif arguments[0] == 'inspect' and (state / 'running').exists():
    print('running /init' if '.Path' in ' '.join(arguments) else 'running')
elif arguments[0] in ('build', 'rm', 'stop', 'volume') or arguments[:2] in (['image', 'ls'], ['image', 'rm']) or arguments[0] == 'ps':
    pass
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

    environment['FROM_SHELL'] = 'a=b c'
    ID = 'aaaaaaaa-0000-4000-8000-000000000001'
    EXTERNAL = 'aaaaaaaa-0000-4000-8000-000000000002'
    UNKNOWN = 'aaaaaaaa-0000-4000-8000-000000000003'
    context = build / 'context'
    data = build / 'some data'
    for folder in (context, data):
        folder.mkdir()
    (context / 'Dockerfile').write_text('FROM debian:bookworm\n')

    def described():
        status, output, error = outerctl('describe', '--container', ID)
        assert status == 0, error
        return [line for line in output.splitlines() if line.split(':')[0] in ('mount', 'port', 'env')]

    def upsert(*options, identifier=ID):
        return outerctl('upsert', '--container', identifier, *options)

    def accepted(*options):
        status, _, error = upsert(*options)
        assert status == 0, (options, error)

    def rejected(message, *options, identifier=ID):
        before = described()
        status, _, error = upsert(*options, identifier=identifier)
        assert status == 1 and message in error, (options, status, error)
        assert described() == before, options

    owned = ('--provider', 'docker', '--build-context', str(context), '--outershell-owns-runtime', 'true')
    daemon = start('api')
    try:
        accepted('--name', 'One', *owned, '--mount', f'{data}:/data/:ro', '--mount', f'{context}/../context:/src',
                 '--publish', '8080:80', '--env', 'A=1', '--env', 'EMPTY=', '--env', 'FROM_SHELL')
        everything = [f'mount: {data}:/data:ro', f'mount: {context}:/src', 'port: 8080:80', 'env: A', 'env: EMPTY', 'env: FROM_SHELL']
        assert described() == everything, described()
        status, output, error = outerctl('start', '--container', ID, '--wait')
        assert status == 0, (output, error)
        created = (build / 'state/created').read_text().split('\0')
        values = {option: [created[index + 1] for index, value in enumerate(created) if value == option]
                  for option in ('--mount', '--publish', '--env')}
        assert values['--mount'] == [f'type=bind,src={data},dst=/data,readonly', f'type=bind,src={context},dst=/src'], values
        assert not {'--entrypoint', '--user'} & set(created), created
        assert not any(value.startswith(('XDG_', 'OUTERSHELLD_')) for value in values['--env']), values
        assert values['--publish'] == ['127.0.0.1:8080:80/tcp'], values
        assert {'A=1', 'EMPTY=', 'FROM_SHELL=a=b c'} <= set(values['--env']), values
        accepted('--name', 'Renamed')
        assert described() == everything
        accepted('--mount', f'{data}:/data')
        assert described() == [f'mount: {data}:/data', *everything[2:]]
        accepted('--clear-ports', '--env', 'B=2')
        assert described() == [f'mount: {data}:/data', 'env: B']
        accepted('--clear-mounts', '--clear-env', '--publish', '1:65535')
        assert described() == ['port: 1:65535']

        for value in ('x', f'{data}', f'{data}:', f'{data}:data', f'{data}:/', f'{data}:/a/../b', f'{data}:/a//b', ':/data'):
            rejected('Use --mount', '--mount', value)
        rejected('does not exist', '--mount', f'{build}/missing:/data')
        rejected('does not exist', '--mount', f'{context}/Dockerfile:/data')
        rejected('is reserved', '--mount', f'{data}:/var/lib/outershell/project')
        rejected('More than one', '--mount', f'{data}:/data', '--mount', f'{context}:/data')
        (build / 'a,b').mkdir()
        rejected('commas', '--mount', f'{build}/a,b:/data')
        rejected("Outer Shell's own folders", '--mount', f'{build}/home/state:/data')
        rejected("Outer Shell's own folders", '--mount', '/:/data')
        for value in ('80', '80:', ':80', '0:80', '80:0', '65536:80', '80:65536', '127.0.0.1:80:80', '80:80/udp', '-1:80', '000000080:80'):
            rejected('Use --publish', '--publish', value)
        rejected('More than one', '--publish', '80:80', '--publish', '80:81')
        for value in ('', '=x', '1A=x', 'A-B=x'):
            rejected('Use --env', '--env', value)
        rejected("isn't set", '--env', 'NOT_SET_ANYWHERE')
        rejected('More than one', '--env', 'A=1', '--env', 'A=2')
        for clear, option, value in (('--clear-mounts', '--mount', f'{data}:/data'), ('--clear-ports', '--publish', '80:80'), ('--clear-env', '--env', 'A=1')):
            rejected("can't be combined", clear, option, value)
            rejected("can't be combined", option, value, clear)
            rejected('Missing value', option)

        accepted_external = upsert('--name', 'Two', '--provider', 'docker', '--runtime-name', 'two', identifier=EXTERNAL)
        assert accepted_external[0] == 0, accepted_external
        registered = outerctl('list')[1]
        owned_options = (('--env', 'A=1'), ('--publish', '80:80'), ('--mount', f'{data}:/data'), ('--clear-env',), ('--cpus', '1'),
                         ('--memory-mb', '512'), ('--build-context', str(context)), ('--build-context', str(context), '--self-modifying'),
                         ('--outershell-build-context',))
        for options in owned_options:
            for extra in ((), ('--name', 'Changed'), ('--outershell-owns-runtime', 'false')):
                status, _, error = upsert(*options, *extra, identifier=EXTERNAL)
                assert status == 1 and error.startswith('Build context, CPU'), (options, error)
            status, _, error = upsert('--name', 'New', '--provider', 'docker', '--runtime-name', 'new', *options, identifier=UNKNOWN)
            assert status == 1 and error.startswith('Build context, CPU'), (options, error)
            status, _, error = upsert('--outershell-owns-runtime', 'false', *options)
            assert status == 1 and error.startswith('Build context, CPU'), (options, error)
        assert outerctl('list')[1] == registered
        assert upsert('--name', 'Two!', identifier=EXTERNAL)[0] == 0

        log = build / 'state/log'
        def refused(message, *arguments):
            calls = len([line for line in log.read_text().splitlines() if line.split()[0] in ('start', 'stop', 'rm', 'build', 'create', 'volume')])
            status, output, error = outerctl(*arguments)
            assert status == 1 and not output and message in error, (arguments, output, error)
            assert calls == len([line for line in log.read_text().splitlines() if line.split()[0] in ('start', 'stop', 'rm', 'build', 'create', 'volume')]), arguments
        for action in ('start', 'stop', 'rebuild', 'delete'):
            refused('run outside Outer Shell', action, '--container', EXTERNAL)
            refused('No container is registered', action, '--container', UNKNOWN)
            refused('Missing container', action)
        refused('run outside Outer Shell', 'delete', '--container', EXTERNAL, '--delete-data')
        refused('Unknown outerctl command', 'restart', '--container', ID)
        refused('Pass --delete-data', 'delete', '--container', ID)
        for action in ('start', 'stop', 'rebuild'):
            refused('Unknown argument', action, '--container', ID, '--delete-data')

        def operate(*arguments):
            before = len(log.read_text().splitlines())
            status, output, error = outerctl(*arguments)
            assert status == 0, (arguments, output, error)
            return [line for line in log.read_text().splitlines()[before:] if line.split()[0] in ('start', 'stop', 'rm')]
        name = 'outershell-container-' + ID
        assert any(line.startswith('stop') and line.endswith(name) for line in operate('stop', '--container', ID.upper()))
        (build / 'state/running').unlink()
        (build / 'state/stopped').touch()
        assert [line.split()[0] for line in operate('rebuild', '--container', ID, '--wait')] == ['stop', 'rm']
        assert operate('start', '--container', ID, '--wait') == ['start ' + name]
        assert [line.split()[0] for line in operate('rebuild', '--container', ID, '--wait')] == ['stop', 'rm', 'start']
        (build / 'state/running').unlink()
        (build / 'state/stopped').write_text('restarting')
        assert [line.split()[0] for line in operate('rebuild', '--container', ID, '--wait')] == ['stop', 'rm', 'start']
        assert operate('delete', '--container', ID, '--delete-data')[-1] == 'rm --force ' + name
        assert ID not in outerctl('list')[1] and (context / 'Dockerfile').is_file()
        refused('No container is registered', 'start', '--container', ID)
    finally:
        daemon.terminate()
        daemon.wait()
print('container configure tests passed')
