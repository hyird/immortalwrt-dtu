#!/usr/bin/env python3
"""Host service regression. Requires native libubus/libubox/libuci, ubus and ubusd."""
from contextlib import ExitStack
import fcntl
import json
import os
from pathlib import Path
import select
import shlex
import signal
import subprocess
import tempfile


root = Path(__file__).resolve().parents[1]
source = root / 'scripts/test-dtu-io-service.c'
template = (root / 'package/utils/dtu-io/files/dtu_io.config').read_text()


def ready(fd, timeout=2):
    assert select.select([fd], [], [], timeout)[0], f'Timed out on {fd}'


def terminate(proc):
    proc.kill()
    proc.wait(timeout=2)


with tempfile.TemporaryDirectory(prefix='dtu-io-') as directory, ExitStack() as cleanup:
    work = Path(directory)
    binary = work / 'service'
    subprocess.run([*shlex.split(os.environ.get('CC', 'cc')),
                    *shlex.split(os.environ.get('CPPFLAGS', '')),
                    '-std=c11', '-Wall', '-Wextra', '-Werror', str(source),
                    *shlex.split(os.environ.get('LDFLAGS', '')),
                    '-lubus', '-lubox', '-luci', '-o', str(binary)], check=True)
    config = work / 'dtu_io'
    config.write_text(template.replace("debounce_ms '20'", "debounce_ms '250'"))
    (work / 'board').write_text('ebyte,ecm30\n')
    bus = str(work / 'bus')
    cli = ['ubus', '-s', bus, '-t', '4']

    def spawn(*args, **kwargs):
        proc = subprocess.Popen(args, cwd=work, stdout=subprocess.PIPE, bufsize=0, **kwargs)
        cleanup.callback(terminate, proc)
        return proc

    def fifo(name):
        os.mkfifo(work / name)
        fd = os.open(work / name, os.O_RDWR | os.O_NONBLOCK)
        cleanup.callback(os.close, fd)
        return fd

    def call(method='status', args=None):
        text = subprocess.check_output([*cli, 'call', 'dtu.io', method, json.dumps(args or {})],
                                       timeout=2)
        return json.loads(text) if text else None

    def failed_output(value):
        result = subprocess.run([*cli, 'call', 'dtu.io', 'set_output',
                                 json.dumps({'channel': 'do1', 'value': value})],
                                capture_output=True, timeout=2)
        assert result.returncode, result
        event('W')

    def event(expected, timeout=2):
        ready(owner.stdout, timeout)
        line = owner.stdout.readline().decode().strip()
        assert line.startswith(expected + ' '), f'Expected {expected}, got {line!r}'
        return int(line.split()[1])

    def isolated(pid):
        handles = {fd.resolve() for fd in Path(f'/proc/{pid}/fd').iterdir()}
        assert not handles.intersection({work / 'edges', work / 'outputs',
                                         (work / 'serial').resolve()}), handles

    def query():
        ready(master, 2.5)
        assert os.read(master, 64) == b'AT+AIREAD\r\n'

    def answer():
        os.write(master, b'+OK\r\nch1:1,11\r\nch2:2,22\r\nch3:3,33\r\nch4:4,44\r\n')
        event('A')

    def notification():
        ready(observer.stdout)
        assert 'changed' in json.loads(observer.stdout.readline())

    edges, gate = fifo('edges'), fifo('gate')
    master, slave = os.openpty()
    cleanup.callback(os.close, master)
    cleanup.callback(os.close, slave)
    (work / 'serial').symlink_to(os.ttyname(slave))
    (work / 'outputs').touch()
    daemon = spawn('ubusd', '-s', bus)
    owner = spawn(binary, '-c', directory, env={**os.environ, 'TEST_BUS': bus})
    event('R')
    worker = event('V')
    assert worker != owner.pid
    assert event('O') == event('I') == event('D') == owner.pid
    query()
    answer()
    status = call()
    assert status['di'][0]['value'] and status['ai'][0]['value'] == '44'
    assert status['change_notifications']
    observer = spawn(*cli[:3], 'subscribe', 'dtu.io')
    event('S')
    assert call('set_output', {'channel': 'do0', 'value': True}) == {'value': True}
    event('W')
    event('D')
    notification()

    # Never repeat a command, including when a successful write could not
    # be verified. A new line request or any extra SET emits O or W.
    for fault, requested, actual in [('fail-write', True, False),
                                     ('fail-do-read', True, True),
                                     ('ignore-write', False, True)]:
        (work / fault).touch()
        failed_output(requested)
        if fault != 'fail-write':
            event('D')
        notification()
        event('D')  # read-only retry, without any RPC
        notification()
        outputs = call()['do']
        assert all(item['available'] for item in outputs)
        assert [item['value'] for item in outputs] == [True, actual] + [False] * 5

    (work / 'fail-di-read').touch()
    os.write(edges, b'F')  # one DI1 rising edge, no subsequent events
    event('I')
    notification()
    event('I')  # recover availability
    notification()
    event('I')  # settle the new candidate after a full quiet interval
    notification()
    inputs = call()['di']
    assert all(item['available'] for item in inputs)
    assert inputs[1]['raw'] and not inputs[1]['value']
    print('PASS transient GPIO failures: read-only recovery, notifications and no startup replay')

    with config.open('r+') as locked:
        fcntl.flock(locked, fcntl.LOCK_EX)
        reload = spawn(*cli, 'call', 'dtu.io', 'reload', stderr=subprocess.PIPE)
        reader = event('R')
        assert reader not in (owner.pid, worker)
        isolated(reader)
        # An independent RPC, input edges and UART conversion must all finish
        # while libuci is blocked. No periodic GPIO reads may intervene.
        assert call()['do'][0]['value']
        os.write(edges, b'G')  # DI0 rises; at its deadline a DI2 burst reveals a sequence gap
        event('I')
        di = call()['di'][0]
        assert di['raw'] and di['value']
        event('I')
        di = call()['di'][0]
        assert di['raw'] and di['value']  # lost DI0 bounce restarts the quiet period
        event('I')
        notification()
        assert not call()['di'][0]['value']
        query()
        answer()
        _, error = reload.communicate(timeout=2)
        assert reload.returncode and b'timed out' in error.lower(), error
        notification()
        status = call()
        assert status['config_error'] and status['do'][0]['value']
    config.write_text(template.replace("inverted '1'", "inverted '0'"))
    call('reload')
    event('R')
    event('I')
    status = call()
    assert not status['config_error'] and status['di'][0]['value']
    assert status['do'][0]['value']
    print('PASS held configuration lock: bounded failure, live IO and atomic reload recovery')

    (work / 'stall').touch()
    blocked = spawn(*cli, 'call', 'dtu.io', 'status', stderr=subprocess.DEVNULL)
    assert event('B') == worker
    pidfd = os.pidfd_open(worker)
    cleanup.callback(os.close, pidfd)
    daemon.send_signal(signal.SIGSTOP)
    assert os.WIFSTOPPED(os.waitpid(daemon.pid, os.WUNTRACED)[1])
    os.write(gate, b'x')
    assert event('F') == worker
    # Do not answer the ADC: the hardware owner must run the deadline even
    # while the bus is unable to accept a single complete reply.
    os.write(edges, b'\x00')
    assert event('I') == event('I') == owner.pid
    query()
    ready(pidfd, 4)
    terminate(blocked)
    daemon.send_signal(signal.SIGCONT)
    replacement = event('V')
    assert replacement not in (worker, owner.pid)
    isolated(replacement)
    status = call()
    assert not status['di'][0]['value'] and status['do'][0]['value']
    assert not status['ai'][0]['available'] and 'timeout' in status['ai'][0]['error']

    # An outage can outlast the retry burst. Once exhausted, only a
    # request should provoke another GET, never another SET.
    hold = work / 'hold-do-read'
    hold.touch()
    failed_output(False)
    event('D')
    for _ in range(3):
        event('D')
    assert all(not item['available'] for item in call()['do'])
    event('D')
    hold.unlink()
    outputs = call()['do']
    event('D')
    assert outputs[0]['value'] and not outputs[1]['value']
    print('PASS persistent GPIO failure: bounded retries and demand-driven recovery')
    owner.terminate()
    assert event('W') == event('Z') == owner.pid
    assert owner.wait(timeout=2) == 0
    print('PASS blocked ubusd: live edge/debounce and ADC deadline, re-registration without DO reset')
