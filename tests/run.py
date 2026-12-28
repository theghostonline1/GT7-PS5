#!/usr/bin/env python3
"""The online API on this computer: two gt7-servers (host build, no patcher), the second one using the first's lobby.

  tests/run.py server/build/gt7-server-host      starts both, runs ugc_e2e.py and mp_lobby.py, stops both
"""
import pathlib, socket, subprocess, sys, tempfile, time, urllib.request

HERE = pathlib.Path(__file__).resolve().parent


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def own_address():
    """This computer's address on its network: a lobby host believes a guest's name only when it comes from another address
    than its own loopback, as it does between two consoles. None without a network."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.connect(('192.0.2.1', 9))             # nothing is sent
            return s.getsockname()[0]
        except OSError:
            return None


def start(binary, where, name, port, extra=''):
    d = where / name
    d.mkdir()
    cfg = d / 'config.ini'
    cfg.write_text(f'port = {port}\ndata_dir = {d}\npatch = off\npsn_bypass = off\npsn_online_id = {name}\n'
                   f'psn_account_id = {port}\n{extra}')
    p = subprocess.Popen([binary, str(cfg)], stdout=open(d / 'out.log', 'w'), stderr=subprocess.STDOUT)
    for _ in range(100):
        try:
            urllib.request.urlopen(f'http://127.0.0.1:{port}/healthz', timeout=1).read()
            return p
        except OSError:
            if p.poll() is not None:
                break
            time.sleep(0.1)
    sys.exit(f'{name} did not start:\n' + (d / 'out.log').read_text()[-2000:])


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    a, b = free_port(), free_port()
    bad = 0
    with tempfile.TemporaryDirectory() as t:
        where = pathlib.Path(t)
        lan = own_address()
        race = 'mps_address = 192.0.2.7\nmps_port = 9700\n'
        servers = [start(sys.argv[1], where, 'HostDriver', a, 'lan_access = full\nbind = 0.0.0.0\n' + race if lan else 'bind = 127.0.0.1\n')]
        if lan:
            servers.append(start(sys.argv[1], where, 'GuestDriver', b, f'bind = 127.0.0.1\nmp_host = {lan}:{a}\n' + race))
        else:
            print('no network: the lobby between two servers is not tested')
        try:
            for test in [['ugc_e2e.py', f'http://127.0.0.1:{a}']] + ([['mp_lobby.py', f'http://127.0.0.1:{a}', f'http://127.0.0.1:{b}']] if lan else []):
                print('==', test[0], flush=True)
                bad |= subprocess.run([sys.executable, '-I', str(HERE / test[0]), *test[1:]]).returncode
        finally:
            for p in servers:
                p.kill()
                p.wait()
    sys.exit(bad)


if __name__ == '__main__':
    main()
