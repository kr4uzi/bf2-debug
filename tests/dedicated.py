"""Hold a real DAP breakpoint in bf2_w32ded.exe and prove that play resumes."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import time

from originals import check_hash, original_runtime
from server import CONFIG, EXPECTED, MAP, install
from simulator import Client, connect, main as run_simulator

RELEASE = 'https://github.com/kr4uzi/bf2-python/releases/download/v.1.1.1/'
BUNDLES = {
    '2.3.4': '3d6e23af55a7cf151c8a009fc6a0d92da0fd2a479660afe927040e56c20b9717',
    '2.7.18': 'c48bfb9d97e0b03740188a6aee08a01326db5cd0159654f36086f5fce005ed1c',
}


def check_frame(client, frame, tick, version):
    values = client.locals(frame)
    for name, expected in [('tick', str(tick)), ('version', version), ('state', EXPECTED)]:
        assert values[name]['value'] == expected, (name, values[name])
    # Call through the embedded host while paused, including after the idle interval.
    tickets = client.request('evaluate', expression='game.getTickets(1)', frameId=frame['id'])
    assert tickets['result'].strip() == '100', tickets


def exercise(process, script, version, hold):
    line = next(i for i, s in enumerate(script.read_text().splitlines(), 1)
                if s.endswith('# breakpoint'))
    # Send the editor's path as supplied. Windows TEMP often uses the 8.3
    # spelling, while the launcher uses a canonical path for the same file.
    print(f'Setting breakpoint at {script}:{line} (resolved to {script.resolve()})', flush=True)
    with connect(process, timeout=45) as sock:
        client = Client(sock)
        with client.stream:
            client.request('initialize')
            client.request('attach')
            result = client.request('setBreakpoints', source={'path': str(script)},
                                    breakpoints=[{'line': line}])
            assert result['breakpoints'][0]['verified'], result
            client.request('configurationDone')
            tid = client.stop('entry')
            for tick in (5, 155):
                client.request('continue', threadId=tid)
                sock.settimeout(90)  # Includes loading the stock map.
                tid = client.stop('breakpoint')
                sock.settimeout(10)
                frame = client.request('stackTrace', threadId=tid)['stackFrames'][0]
                assert frame['name'] == 'checkpoint' and frame['line'] == line, frame
                assert Path(frame['source']['path']).samefile(script), frame
                check_frame(client, frame, tick, version)
                print(f'Python {version} stopped at tick {tick}, {EXPECTED}', flush=True)
                if tick == 5:
                    print(f'Leaving DAP idle at the breakpoint for {hold}s', flush=True)
                    start = time.monotonic()
                    try:
                        code = process.wait(timeout=hold)
                    except subprocess.TimeoutExpired:
                        pass
                    else:
                        raise RuntimeError(f'Server exited during pause with {code:#x}')
                    # Reuse the original frame handle. No polls or DAP keepalives during the hold.
                    check_frame(client, frame, tick, version)
                    print(f'Frame still live after {time.monotonic() - start:.1f}s', flush=True)
            # Disconnect while stopped. The server must finish the callback and quit.
            client.request('disconnect')


def run(root, artifacts, version, hold):
    launcher = shutil.copy2(artifacts / 'launcher.exe', root)
    shutil.copy2(artifacts / f'bf2py{version}-debug.dll', root)
    (root / 'admin').mkdir()
    script = root / 'admin/ci_probe.py'
    shutil.copy2(Path(__file__).with_name('breakpoint_probe.py'), script)
    (root / 'ci.con').write_text(CONFIG, encoding='ascii')
    (root / 'ci-maps.con').write_text(MAP, encoding='ascii')
    command = [launcher, '+config', 'ci.con', '+mapList', 'ci-maps.con']
    log = root / 'launcher.log'
    with log.open('wb') as out:
        process = subprocess.Popen(command, cwd=root, stdout=out, stderr=subprocess.STDOUT)
        try:
            exercise(process, script, version, hold)
            code = process.wait(timeout=30)
            if code:
                raise RuntimeError(f'Server exited with {code:#x}')
            lines = (root / 'checkpoints.txt').read_text().splitlines()
            assert lines == [f'{tick} {version} {EXPECTED}' for tick in (5, 155)], lines
        except BaseException:
            # A missed breakpoint can produce EOF just before the launcher
            # reports a clean exit. Allow it to flush its diagnostics.
            try:
                print(f'Launcher exited with {process.wait(timeout=3):#x}', flush=True)
            except subprocess.TimeoutExpired:
                process.kill()  # Windows terminates the launcher's debuggee on debugger exit.
                process.wait()
            if (root / 'checkpoints.txt').exists():
                print((root / 'checkpoints.txt').read_text(), flush=True)
            print(log.read_text(errors='replace')[-8000:], flush=True)
            raise
    print('Resumed for 150 more updates, disconnected at the second stop and exited cleanly.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('artifacts', type=Path)
    parser.add_argument('runtime', choices=['original', *BUNDLES])
    parser.add_argument('--hold', type=int, default=120, help='idle seconds at the first stop')
    parser.add_argument('--simulator', action='store_true',
                        help='also run debug-test.exe from the matching per-version artifact')
    args = parser.parse_args()
    if args.hold < 1 or not __debug__:
        parser.error('Use a positive hold time and enable Python assertions')
    with original_runtime(os.getenv('BF2_SERVER_INSTALLER', 'download'), server=True) as root:
        version = '2.3.4'
        if args.runtime != 'original':
            version = args.runtime
            bundle = root.parent / f'bf2-python-{version}.zip'
            subprocess.run(['curl', '-fsSL', '--retry', '3', '-o', bundle, RELEASE + bundle.name],
                           check=True)
            check_hash(bundle, BUNDLES[version])
            install(bundle, root, arch=None)
        if args.simulator:
            run_simulator(args.artifacts, root)
        run(root, args.artifacts, version, args.hold)


if __name__ == '__main__':
    main()
