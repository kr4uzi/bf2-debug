"""End-to-end test with a BF2 runtime or stock x86 CPython, the built DLL and a tiny mock BF2 mod."""
from pathlib import Path
import json
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import zipfile


BF2 = """\
def playerConvFunc(player):
    return player

def init_module():
    pass
"""

ADMIN = """\
def init():
    pass

def inner():
    x = 1
    left = {'same': {'key': 11}}
    right = {'same': {'key': 22}}
    large = 'x' * 200000
    x = 2  # first
    x = 3  # second
    try:
        raise ValueError('caught')
    except ValueError:
        pass
    return x  # last

def update():
    x = 42
    assert inner() == 3

def shutdown():
    open('shutdown.txt', 'w').close()
"""


# Run only with the debugger loaded. Keep the line markers above stable.
OUTPUT_INIT = """
def init():
    import host, sys
    assert host.pmgr_getPlayers() == []
    host.log('from host')
    sys.stdout.write('split ')
    sys.stdout.write('stdout\\x00tail\\n')
    sys.stderr.write('from stderr\\n')
    sys.stderr.flush()
    for args in ((), (123,)):
        try:
            host.log(*args)
        except (IndexError, TypeError):
            pass
        else:
            raise AssertionError('invalid host.log call accepted')
"""


def line(marker):
    return next(i for i, s in enumerate(ADMIN.splitlines(), 1) if s.endswith('# ' + marker))


class Client:
    def __init__(self, sock):
        self.sock = sock
        self.stream = sock.makefile('rb')
        self.sent = self.received = 0
        self.stops = []
        self.output = []

    def read(self):
        header = self.stream.readline()
        assert header.startswith(b'Content-Length: '), header
        assert self.stream.readline() == b'\r\n'
        packet = json.loads(self.stream.read(int(header.split(b':')[1])))
        self.received += 1
        assert packet['seq'] == self.received
        if packet.get('event') == 'stopped':
            self.stops.append(packet['body'])
        elif packet.get('event') == 'output':
            self.output.append(packet['body']['output'])
        return packet

    def request(self, command, **args):
        self.sent += 1
        data = json.dumps(dict(type='request', command=command, seq=self.sent, arguments=args)).encode()
        self.sock.sendall(b'Content-Length: %d\r\n\r\n' % len(data) + data)
        while True:
            packet = self.read()
            if packet['type'] == 'response':
                assert packet['request_seq'] == self.sent and packet['success'], packet
                return packet['body']

    def stop(self, reason):
        while not self.stops:
            self.read()
        stop = self.stops.pop(0)
        assert stop['reason'] == reason, stop
        return stop['threadId']

    def variables(self, ref):
        variables = self.request('variables', variablesReference=ref)['variables']
        return {var['name']: var for var in variables}

    def locals(self, frame):
        scopes = self.request('scopes', frameId=frame['id'])['scopes']
        return self.variables(scopes[0]['variablesReference'])


def connect(process, timeout=15):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        assert process.poll() is None, (process.args[0], 'exited before attach', process.returncode)
        try:
            return socket.create_connection(('127.0.0.1', 5678), timeout=10)
        except ConnectionRefusedError:
            time.sleep(0.1)
    raise TimeoutError('debugger did not start')


def test_debugger(root, exe, dll, mode):
    marker = root / 'shutdown.txt'
    marker.unlink(missing_ok=True)
    command = [exe, '-once', '-inject=' + str(dll)]
    if mode == 'abrupt':
        command.append('+pyDebugForwardOutput=1')
    process = subprocess.Popen(command, cwd=root)
    try:
        with connect(process) as sock:
            client = Client(sock)
            with client.stream:
                assert client.request('initialize')['supportsConditionalBreakpoints']
                client.request('attach')
                client.request('setExceptionBreakpoints', filters=['unhandled'])
                client.request('configurationDone')
                tid = client.stop('entry')
                if mode in ('drain', 'stalled'):
                    # Stay connected through Py_Finalize. A slow client must
                    # not prevent process exit, even with a full send buffer.
                    if mode == 'stalled':
                        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
                    client.request('continue', threadId=tid)
                    if mode == 'drain':
                        while 'last line\n' not in client.output:
                            client.read()
                        assert client.output.count('x' * 16384 + '\n') == 16
                        assert client.stream.read(1) == b'', 'expected an orderly TCP shutdown'
                        sock.shutdown(socket.SHUT_WR)
                    assert process.wait(timeout=10) == 0
                    assert marker.exists(), 'shutdown did not run'
                    return

                source = {'path': str(root / 'admin' / 'default.py')}

                def set_breakpoints(*items):
                    result = client.request('setBreakpoints', source=source, breakpoints=list(items))
                    assert all(bp['verified'] for bp in result['breakpoints'])

                def resume(reason, expected):
                    client.request('continue', threadId=tid)
                    assert client.stop(reason) == tid
                    frames = client.request('stackTrace', threadId=tid)['stackFrames']
                    assert frames[0]['line'] == line(expected), frames[0]
                    return frames

                set_breakpoints(dict(line=line('first'), condition='x == 1'))
                frames = resume('breakpoint', 'first')
                # The two pipe readers can deliver output in either order.
                expected = {'[bf2] from host\n', 'split stdout\x00tail\n', 'from stderr\n'}
                while not expected.issubset(client.output):
                    client.read()
                assert frames[0]['id'] != frames[1]['id']
                values = client.locals(frames[0])
                assert values['x']['value'] == '1'
                assert len(values['large']['value']) == 200000
                left, right = [client.variables(values[n]['variablesReference'])['same']
                               for n in ('left', 'right')]
                assert left['variablesReference'] != right['variablesReference']
                assert client.variables(left['variablesReference'])['key']['value'] == '11'
                assert client.variables(right['variablesReference'])['key']['value'] == '22'
                assert client.request('evaluate', expression='x', frameId=frames[1]['id'])['result'].strip() == '42'

                set_breakpoints(dict(line=line('second'), condition='x == 2'), dict(line=line('last')))
                frames = resume('breakpoint', 'second')
                assert client.locals(frames[0])['x']['value'] == '2'
                # The caught exception must not stop us before the last line.
                frames = resume('breakpoint', 'last')
                assert client.locals(frames[0])['x']['value'] == '3'
                if mode == 'disconnect':
                    client.request('disconnect')
        assert process.wait(timeout=10) == 0
        assert marker.exists(), 'shutdown did not run'
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()


def main(artifacts, runtime, stdlib=None):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        exe = Path(shutil.copy(artifacts / 'debug-test.exe', root))
        dll = Path(shutil.copy(next(artifacts.glob('bf2py*-debug.dll')), root))
        if stdlib is None:
            # Keep the matching runtime and compressed ZIP together.
            for name in ('dice_py.dll', 'MSVCR71.dll', 'zlib122.dll', 'pylib-2.3.4.zip'):
                shutil.copy(runtime / name, root)
            (root / 'python').mkdir()
            for extension in (runtime / 'python').glob('*.pyd'):
                shutil.copy(extension, root / 'python')
        else:
            shutil.copy(runtime, root / 'dice_py.dll')
            with zipfile.ZipFile(root / 'pylib-2.3.4.zip', 'w') as archive:
                for source in stdlib.rglob('*.py'):
                    archive.write(source, source.relative_to(stdlib).as_posix())
        (root / 'python/bf2').mkdir(parents=True)
        (root / 'python/bf2/__init__.py').write_text(BF2)
        (root / 'admin').mkdir()
        admin = root / 'admin/default.py'

        def write_admin(source):
            # Python 2 only checks whole seconds when validating a .pyc.
            # Several fixtures can be written within the same second.
            admin.with_suffix('.pyc').unlink(missing_ok=True)
            admin.write_text(source)

        def once():
            return subprocess.run([exe, '-once'], cwd=root, timeout=10).returncode

        write_admin(ADMIN)
        assert once() == 0, 'clean run failed'
        assert (root / 'shutdown.txt').exists()
        for stage in ('init', 'update', 'shutdown'):
            write_admin(ADMIN + '\ndef %s():\n    raise RuntimeError("expected")\n' % stage)
            assert once() == 1, stage
        write_admin(ADMIN + OUTPUT_INIT)
        for mode in ('disconnect', 'abrupt'):
            test_debugger(root, exe, dll, mode)
        for mode, count in (('drain', 16), ('stalled', 256)):
            write_admin(ADMIN + """
def shutdown():
    import sys
    open('shutdown.txt', 'w').close()
    sys.stdout.write(('x' * 16384 + '\\n') * %d)
    sys.stdout.write('last line')
""" % count)
            test_debugger(root, exe, dll, mode)
        print('Simulator exit codes, output, disconnects and connected shutdown passed.')


if __name__ == '__main__':
    if sys.argv[2:] == ['--bf2']:
        from originals import original_runtime  # bf2-python/tests on PYTHONPATH
        with original_runtime('download') as runtime:
            main(Path(sys.argv[1]), runtime)
    else:
        main(*map(Path, sys.argv[1:]))
