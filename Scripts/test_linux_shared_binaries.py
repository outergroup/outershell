#!/usr/bin/env python3
"""Check that updating shared Linux root support leaves other users on their own outershelld."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

repo = Path(__file__).resolve().parents[1]
package = (repo / 'Scripts/package_release.sh').read_text()


def shell_function(name):
    lines = package.split('\n')
    start = lines.index(name + '() {')
    heredoc_end = None
    for index in range(start + 1, len(lines)):
        line = lines[index]
        if heredoc_end is not None:
            if line == heredoc_end:
                heredoc_end = None
            continue
        match = re.search(r"<<-?'?(\w+)'?\s*$", line)
        if match:
            heredoc_end = match.group(1)
        elif line == '}':
            return '\n'.join(lines[start:index + 1]) + '\n'
    raise AssertionError(name)


def write_tool(path, body):
    path.write_text('#!/bin/sh\n' + body)
    path.chmod(0o700)


with tempfile.TemporaryDirectory(prefix='outer-shell-shared-binaries-test-') as temporary:
    root = Path(temporary)
    binary = root / 'test'
    sources = [repo / 'Tests/RootSupportReadinessTest.c']
    sources += [repo / 'Backend' / name for name in ('OuterShellBuffer.c', 'OuterShellAPI.c', 'OuterShellPlatform.c')]
    sources += [repo / 'Tests/OuterShellImageStubs.c', repo / 'outershelld/OuterService.c']
    subprocess.run(shlex.split(os.environ.get('CC', 'cc')) + ['-std=gnu17', '-O0', '-o', str(binary)] +
                   list(map(str, sources)) + ['-ldl', '-lpthread', '-lm'], check=True)
    functions = subprocess.check_output([str(binary), 'shared-binaries', 'unused'], text=True)
    packaged = package.split("cat <<'OUTERSHELL_SHARED_BINARY_SH'\n", 1)[1].split('OUTERSHELL_SHARED_BINARY_SH\n', 1)[0]
    assert packaged == functions, 'Public installer and root bootstrap must share binary update rules'
    print('PASS: installer and root bootstrap agree')

    for newer, older, expected in (('0.2.17', '0.2.14', True), ('0.2.14', '0.2.17', False),
                                   ('0.2.17', '0.2.17', False), ('0.10.0', '0.9.9', True),
                                   ('0.2.17', '', True), ('0.2.17', 'root-support', True),
                                   ('', '0.2.17', False), ('1.0', '1.0.0', False), ('1.0.1', '1.0', True)):
        result = subprocess.run(['/bin/sh', '-c', functions + 'outershell_version_newer "$1" "$2"', 'sh', newer, older])
        assert (result.returncode == 0) == expected, (newer, older)
    print('PASS: version ordering')

    fixture = root / 'fixture'
    mocks = root / 'bin'
    mocks.mkdir()
    write_tool(mocks / 'id', 'printf "%s\\n" 1001\n')
    write_tool(mocks / 'stat', 'for last; do :; done\ncase "$last" in */uid-*) printf "%s\\n" "${last##*/uid-}" ;; *) exit 1 ;; esac\n')
    write_tool(mocks / 'getent', '[ "$1" = passwd ] || exit 2\n[ "$2" = 1003 ] && exit 2\nprintf "user%s:x:%s:%s::%s/home/user%s:/bin/sh\\n" "$2" "$2" "$2" "$TEST_FIXTURE" "$2"\n')
    write_tool(mocks / 'runuser', 'printf "%s\\n" "$2" >> "$TEST_FIXTURE/runuser-calls"\nshift 3\nexec "$@"\n')
    write_tool(mocks / 'sudo', '[ "$1" = -n ] && shift\nexec "$@"\n')
    write_tool(mocks / 'systemctl', 'exit 0\n')
    write_tool(mocks / 'selinuxenabled', 'exit 1\n')
    path = str(mocks) + ':' + os.environ['PATH']

    def make_fixture(system_version):
        subprocess.run(['rm', '-rf', str(fixture)], check=True)
        libexec = fixture / 'opt/outershell/libexec'
        libexec.mkdir(parents=True)
        (fixture / 'opt/outershell/bin').mkdir()
        (libexec / 'outershelld').write_text('outershelld ' + system_version)
        (libexec / 'outershelld').chmod(0o755)
        (fixture / 'opt/outershell/bin/outerctl').write_text('outerctl ' + system_version)
        (fixture / 'opt/outershell/bin/outerctl').chmod(0o755)
        (libexec / 'version').write_text(system_version + '\n')
        markers = fixture / 'var/lib/outershell/system-binary-users'
        markers.mkdir(parents=True)
        for uid in ('1001', '1002', '1003', '1004', '1005'):
            (markers / ('uid-' + uid)).touch()
            state = fixture / ('home/user' + uid) / '.local/state/outershell'
            (state / 'outershelld').mkdir(parents=True)
            (state / 'bin').mkdir()
            if uid == '1004':
                (state / 'outershelld/outershelld').write_text('outershelld private')
                (state / 'bin/outerctl').write_text('outerctl private')
            elif uid == '1005':
                os.symlink('/elsewhere/outershelld', state / 'outershelld/outershelld')
            else:
                os.symlink(str(libexec / 'outershelld'), state / 'outershelld/outershelld')
                os.symlink(str(fixture / 'opt/outershell/bin/outerctl'), state / 'bin/outerctl')
        payload = fixture / 'payload'
        payload.mkdir()
        (payload / 'outershelld').write_text('outershelld 0.2.17')
        (payload / 'outerctl').write_text('outerctl 0.2.17')

    def refresh():
        script = 'set -eu\nroot_install=false\n'
        script += 'system_outershell_home="$TEST_FIXTURE/var/lib/outershell"\n'
        script += 'system_daemon_root="$TEST_FIXTURE/opt/outershell/libexec"\n'
        script += 'system_outershelld_path="$system_daemon_root/outershelld"\n'
        script += 'system_outerctl_path="$TEST_FIXTURE/opt/outershell/bin/outerctl"\n'
        script += 'system_version_path="$system_daemon_root/version"\n'
        script += 'system_binary_users_dir="$system_outershell_home/system-binary-users"\n'
        script += 'system_binary_user_marker="$system_binary_users_dir/uid-1001"\n'
        for name in ('linux_selinux_shell_functions', 'linux_shared_binary_shell_functions',
                     'current_user_uses_system_binaries', 'refresh_system_binaries_with_sudo'):
            script += shell_function(name)
        script = script.replace('__OUTER_SHELL_VERSION__', '0.2.17')
        script += 'refresh_system_binaries_with_sudo "$TEST_FIXTURE/payload/outershelld" "$TEST_FIXTURE/payload/outerctl"\n'
        subprocess.run(['/bin/sh', '-c', script], env=dict(os.environ, PATH=path, TEST_FIXTURE=str(fixture)), check=True)

    def user_file(uid, relative):
        return fixture / ('home/user' + uid) / '.local/state/outershell' / relative

    make_fixture('0.2.14')
    refresh()
    assert (fixture / 'opt/outershell/libexec/outershelld').read_text() == 'outershelld 0.2.17'
    assert (fixture / 'opt/outershell/bin/outerctl').read_text() == 'outerctl 0.2.17'
    assert (fixture / 'opt/outershell/libexec/version').read_text() == '0.2.17\n'
    for uid in ('1001', '1002'):
        for relative, expected in (('outershelld/outershelld', 'outershelld 0.2.14'), ('bin/outerctl', 'outerctl 0.2.14')):
            path_to_check = user_file(uid, relative)
            assert not path_to_check.is_symlink() and path_to_check.read_text() == expected, (uid, relative)
            assert os.access(path_to_check, os.X_OK)
            assert not Path(str(path_to_check) + '.detached').exists()
    assert user_file('1003', 'outershelld/outershelld').is_symlink()
    assert user_file('1004', 'outershelld/outershelld').read_text() == 'outershelld private'
    assert os.readlink(user_file('1005', 'outershelld/outershelld')) == '/elsewhere/outershelld'
    assert (fixture / 'runuser-calls').read_text().split() == ['user1001', 'user1001', 'user1002', 'user1002']
    print('PASS: update gives other users a private copy of their current binaries')

    make_fixture('0.2.18')
    refresh()
    assert (fixture / 'opt/outershell/libexec/outershelld').read_text() == 'outershelld 0.2.18'
    assert (fixture / 'opt/outershell/libexec/version').read_text() == '0.2.18\n'
    assert user_file('1002', 'outershelld/outershelld').is_symlink()
    assert not (fixture / 'runuser-calls').exists()
    print('PASS: an older installer leaves newer shared binaries alone')

    assert 'ln -s "$system_outershelld_path" "$outershelld_path"' not in package
    print('PASS: user installs keep private binaries')
