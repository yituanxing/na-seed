import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('probe', Path('tests/full-alpine-xfce-bus-probe.py'))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

assert mod.process_state('53 (name ) with) S ' + ' '.join(map(str, range(4, 53)))) == (53, 'S', 29, 20)
table = """Num RefCount Protocol Flags Type St Inode Path
1: 0002 0000 00010000 0001 01 12 /tmp/dbus-fixture
2: 0002 0000 00000000 0001 03 13 /tmp/dbus-accepted
3: 0002 0000 00010000 0002 01 14 /tmp/dbus-datagram
4: 0002 0000 bad 0001 01 15 /tmp/dbus-bad
5: 0002 0000 00010000 0001 01 16 @/tmp/dbus-abstract
"""
assert list(mod.listener_addresses(table)) == [(12, '/tmp/dbus-fixture'), (16, '@/tmp/dbus-abstract')]
assert mod.classify('@/tmp/dbus-abstract', 1000, 1000) == ('desktop', 'unix:abstract=/tmp/dbus-abstract')
assert mod.classify('/tmp/dbus-foreign', 1001, 1000) is None
assert mod.classify('/tmp/dbus-path%3B/tmp/injection', 1000, 1000) is None
assert mod.classify('/run/dbus/system_bus_socket', 101, 1000) == ('system', 'unix:path=/run/dbus/system_bus_socket')

with tempfile.TemporaryDirectory() as path:
    path = Path(path)
    (path / 'net').mkdir()
    (path / 'net/unix').write_text(table)
    for pid in (53, 54):
        procdir = path / str(pid)
        (procdir / 'fd').mkdir(parents=True)
        (procdir / 'stat').write_text(f'{pid} (dbus-daemon) S ' + ' '.join(map(str, range(4, 53))))
        (procdir / 'status').write_text(f'Uid:\t{pid}\t1000\t{pid}\t{pid}\n')
        (procdir / 'comm').write_text('dbus-daemon' if pid == 53 else 'not-a-daemon')
        (procdir / 'fd/6').symlink_to('socket:[12]' if pid == 53 else 'socket:[16]')
        (procdir / 'fd/7').symlink_to('socket:[13]')
    assert mod.snapshot(path, 1000, [('dbus-daemon', 53), ('dbus-daemon', 54), ('xfwm4', 99)]) == {
        ('desktop', 'unix:path=/tmp/dbus-fixture'): {53}
    }

bus = 'unix:path=/tmp/dbus-fixture'
name = 'org.example.NotRunning'
with patch.object(mod.subprocess, 'run') as runner:
    runner.return_value = subprocess.CompletedProcess([], 0, stdout='\n   uint32 53\n', stderr='')
    assert mod.query_owner(bus, name, None) == ('owner', 53)
    command = runner.call_args.args[0]
    assert f'--bus={bus}' in command
    assert '--dest=org.freedesktop.DBus' in command
    assert 'org.freedesktop.DBus.GetConnectionUnixProcessID' in command
    assert command[-1] == 'string:' + name
    assert not ({'--session', '--system', 'org.freedesktop.DBus.StartServiceByName'} & set(command))
    for stderr, expected in (
        ('org.freedesktop.DBus.Error.NameHasNoOwner: missing', 'unowned'),
        ('org.freedesktop.DBus.Error.NoReply: no reply', 'timeout'),
        ('org.freedesktop.DBus.Error.AccessDenied: permission denied', 'denied'),
        ('cannot connect', 'connection-or-query-error'),
    ):
        runner.return_value = subprocess.CompletedProcess([], 1, stdout='', stderr=stderr)
        assert mod.query_owner(bus, name, None) == (expected, None)
rows = """:1.2 1013 xfconfd desktop :1.2 - - -
:1.3 1095 xfwm4 desktop :1.3 - - -
:1.4 1095 xfwm4 desktop :1.4 - - -
:1.5 - no-pid desktop :1.5 - - -
:1.6 99999999999 oversized desktop :1.6 - - -
org.xfce.SessionManager 894 not-unique desktop - - - -
"""
assert mod.unique_pid_rows(rows) == (3, 2, {1013, 1095})
with patch.object(mod.subprocess, 'run') as runner:
    runner.return_value = subprocess.CompletedProcess([], 0, stdout=rows, stderr='')
    assert mod.query_clients(bus, None) == ('observed', 3, 2, {1013, 1095})
    args = runner.call_args.args[0]
    assert args[0] == 'busctl' and args[-1] == 'list'
    assert f'--address={bus}' in args and '--unique' in args and '--augment-creds=no' in args
    assert not ({'--system', '--user', 'call', 'monitor'} & set(args))
    runner.return_value = subprocess.CompletedProcess([], 0, stdout='', stderr='')
    assert mod.query_clients(bus, None) == ('no-pid-credentials', 0, 0, set())
    runner.side_effect = subprocess.TimeoutExpired(args, 5)
    assert mod.query_clients(bus, None) == ('timeout', 0, 0, set())

print('ALPINE_DBUS_DISCOVERY_AND_READONLY_QUERY_FIXTURE_PASS')
