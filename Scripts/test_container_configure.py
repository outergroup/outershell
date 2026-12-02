#!/usr/bin/env python3
"""Tests `outerctl container` configuration and control commands on Linux, with a fake Docker."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from linux_container_fixture import LinuxContainers  # noqa: E402

ID = 'aaaaaaaa-0000-4000-8000-000000000001'
EXTERNAL = 'aaaaaaaa-0000-4000-8000-000000000002'
UNKNOWN = 'aaaaaaaa-0000-4000-8000-000000000003'
CONTROL = ('start', 'stop', 'rm', 'build', 'create', 'volume')

with LinuxContainers() as shell:
    shell.environment['FROM_SHELL'] = 'a=b c'
    build = shell.root
    context, data = build / 'context', build / 'some data'
    for folder in (context, data):
        folder.mkdir()
    (context / 'Dockerfile').write_text('FROM debian:bookworm\n')

    def outerctl(*arguments):
        return shell.ctl('container', *arguments)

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
    accepted('--name', 'One', *owned, '--mount', f'{data}:/data/:ro', '--mount', f'{context}/../context:/src',
             '--publish', '8080:80', '--env', 'A=1', '--env', 'EMPTY=', '--env', 'FROM_SHELL')
    everything = [f'mount: {data}:/data:ro', f'mount: {context}:/src', 'port: 8080:80', 'env: A', 'env: EMPTY', 'env: FROM_SHELL']
    assert described() == everything, described()
    status, output, error = outerctl('start', '--container', ID, '--wait')
    assert status == 0, (output, error)
    created = [arguments for arguments in shell.commands() if arguments[0] == 'create'][-1]
    values = {option: [created[index + 1] for index, value in enumerate(created) if value == option]
              for option in ('--mount', '--publish', '--env')}
    assert values['--mount'] == [f'type=bind,source={data},target=/data,readonly', f'type=bind,source={context},target=/src'], values
    assert not {'--entrypoint', '--user'} & set(created), created
    assert not any(value.startswith(('XDG_', 'OUTERSHELLD_')) for value in values['--env']), values
    assert values['--publish'] == ['127.0.0.1:8080:80/tcp'], values
    assert values['--env'] == ['A=1', 'EMPTY=', 'FROM_SHELL=a=b c'], values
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

    def control_calls():
        return [arguments for arguments in shell.commands() if arguments[0] in CONTROL]

    def refused(message, *arguments):
        calls = len(control_calls())
        status, output, error = outerctl(*arguments)
        assert status == 1 and not output and message in error, (arguments, output, error)
        assert calls == len(control_calls()), arguments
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
        before = len(shell.commands())
        status, output, error = outerctl(*arguments)
        assert status == 0, (arguments, output, error)
        return [' '.join(value) for value in shell.commands(before) if value[0] in ('start', 'stop', 'rm')]

    def runtime_name():
        return shell.workspace(ID)['runtimeName']

    name = runtime_name()
    assert name.startswith('outershell-' + ID + '-'), name
    assert operate('stop', '--container', ID.upper()) == ['stop --time 30 ' + name]
    assert operate('rebuild', '--container', ID, '--wait') == ['rm --force ' + name], 'a stopped container stays stopped'
    name = runtime_name()
    assert operate('start', '--container', ID, '--wait') == ['start ' + name]
    calls = operate('rebuild', '--container', ID, '--wait')
    assert [call.split()[0] for call in calls] == ['stop', 'start', 'rm'] and calls[0] == 'stop ' + name, calls
    name = runtime_name()
    containers = shell.docker()['containers']
    next(value for value in containers.values() if value['name'] == name)['state'] = 'restarting'
    shell.set_docker(containers=containers)
    assert [call.split()[0] for call in operate('rebuild', '--container', ID, '--wait')] == ['stop', 'start', 'rm']
    name = runtime_name()
    assert operate('delete', '--container', ID, '--delete-data')[-1] == 'rm --force ' + name
    assert ID not in outerctl('list')[1] and (context / 'Dockerfile').is_file()
    refused('No container is registered', 'start', '--container', ID)
print('container configure tests passed')
