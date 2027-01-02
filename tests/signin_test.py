#!/usr/bin/env python3
"""Whether the game signed in, as the server says it in /__status and server.log and the console app shows it.

The requests are the ones the game was recorded with: a start that signs in, one that stops before it asks for the server
list and only reports an error code, and logins that were refused (sign_in again and again, sign_out after some of them).

  python3 -I tests/signin_test.py server/build/gt7-server-host      (the app's part needs node)
"""
import http.client, json, os, pathlib, shutil, socket, subprocess, sys, tempfile, time

HERE = pathlib.Path(__file__).resolve().parent
NODE = os.environ.get('NODE') or shutil.which('node') or '/opt/homebrew/bin/node'
TOKEN = {'Authorization': 'Bearer 0123456789abcdef'}
passed = 0


def check(ok, what):
    global passed
    print('  ok  ' if ok else ' FAIL ', what, flush=True)
    if not ok:
        raise SystemExit(f'failed: {what}')
    passed += 1


def main(binary):
    root, data = (pathlib.Path(tempfile.mkdtemp(prefix=f'gt7-signin-{n}-')) for n in ('root', 'data'))
    os.environ['DIAG_ROOT'] = str(root)
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    (data / 'config.ini').write_text(f'port = {port}\ndata_dir = {data}\npatch = off\npsn_bypass = off\nbind = 127.0.0.1\n'
                                     'psn_online_id = HostDriver\npsn_account_id = 5\n')
    (root / 'sim').mkdir()

    def request(method, path, body=None, headers={}):
        c = http.client.HTTPConnection('127.0.0.1', port, timeout=10)
        c.request(method, path, body, headers)
        r = c.getresponse()
        raw = r.read()
        c.close()
        return r.status, raw

    def status():
        return json.loads(request('GET', '/__status')[1])

    def game(pid):
        """The next start of the game, patched at once."""
        new = root / 'sim/new'
        new.write_text(json.dumps({'title': 'PPSA01317', 'pid': pid, 'phases': [
            f'patching pid {pid}', f'pid {pid} (01.710.000) patched, game uses http://127.0.0.1:8077']}))
        new.replace(root / 'sim/game.json')
        end = time.time() + 8
        while time.time() < end:
            s = status()
            if s['game'] and s['game']['pid'] == pid and s['game']['running'] and 'patched' in s['timeline'][-1]['text']:
                return s
            time.sleep(0.1)
        raise SystemExit(f'the game did not start: {s["game"]}')

    def error(code):
        body = code if isinstance(code, bytes) else json.dumps({'code': code}, separators=(',', ':')).encode()
        return request('POST', '/analytics/report_error_code', body, {'Content-Type': 'application/json'})

    def connect(tries=1, out=False):
        # Without server/config/all.json, which the game fetches in between: it waits 5 s for keys only a console has.
        request('POST', '/portal/connect', b'{}')
        for _ in range(tries):
            request('POST', '/auth/sign_in', b'{}')
            if out:
                request('POST', '/auth/sign_out', b'{}')

    log = lambda: (data / 'server.log').read_text()

    def app(s):
        """What the console app makes of this status: {phase, works}."""
        if not os.path.exists(NODE):
            return None
        r = subprocess.run([NODE, str(HERE / 'phase_test.mjs')], input=json.dumps(s), capture_output=True, text=True, timeout=30)
        if r.returncode:
            raise SystemExit(r.stderr[-1500:])
        return json.loads(r.stdout)

    def shows(s, phase, works, what):
        got = app(s)
        if got:
            check(got == {'phase': phase, 'works': works}, f'the app: {what}' + ('' if got == {'phase': phase, 'works': works} else f' (got {got})'))

    if not os.path.exists(NODE):
        print('no node: what the app shows is not tested')
    proc = subprocess.Popen([binary, f'{data}/config.ini'], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    try:
        for _ in range(100):
            try:
                request('GET', '/healthz')
                break
            except OSError:
                time.sleep(0.05)
        check('signIn' not in status()['state'], 'no game yet: nothing is said about signing in')

        print('a start that only reports an error code')
        s = game(201)
        check(s['state'].get('signIn') == 'signing in' and 'errorCode' not in s['state'], 'patched, nothing heard yet: signing in')
        shows(s, 'patching', False, 'connecting the game')
        check(error('CE-210716') == (200, b'{"result":{}}'), 'the game gets the answer it always got')
        check('api: POST /analytics/report_error_code (20 bytes): CE-210716' in log(), 'server.log has the code')
        s = status()
        check(s['state']['signIn'] == 'not signed in' and s['state']['errorCode'] == 'CE-210716', 'not signed in, with the code')
        check('never asked for the server list' in s['state']['signInStep'], 'and how far it got')
        shows(s, 'offline', False, 'not signed in, and not counted as working')
        for _ in range(4):
            error('CE-210716')
        error('CE-230111')
        request('GET', '/static/discover/hot_keywords/11.json')
        s = status()
        codes = s['state']['errorCodes']
        check({k: v['count'] for k, v in codes.items()} == {'CE-210716': 5, 'CE-230111': 1} and s['state']['errorCode'] == 'CE-230111',
              'every code is counted, the newest is the one shown')
        check(all(v['first'] <= v['last'] for v in codes.values()), 'with when it came first and last')
        text = log()
        check(text.count(': CE-210716') == 5 and text.count("WARN  signin: the game isn't signed in") == 1 == text.count('notify: GT7 local server: the game'), 'each one is in the log, the warning only once')
        check(sum("isn't signed in" in t['text'] for t in s['timeline']) == 1, 'and it is in the timeline')

        print('bodies that are no code')
        for body in (b'', b'{}', b'[1]', b'{"code":7}', b'{"code":"' + b'A' * 300 + b'"}', b'{"code":"x\\ny <b>"}', b'\x00\x01'):
            check(error(body)[0] == 200, f'{body[:16]!r} is answered')
        check(set(status()['state']['errorCodes']) == {'CE-210716', 'CE-230111'}, 'and none of them counts')
        check('(10 bytes): no code in it: {"code":7}' in log() and '(2 bytes): no code in it: ..' in log(), 'the log shows what came instead')
        for i in range(40):
            error(f'CE-3{i:05d}')
        check(len(status()['state']['errorCodes']) <= 16, 'many codes are kept within bounds')

        print('a start that signs in')
        s = game(202)
        check(s['state'] == {'signIn': 'signing in', 'signInStep': s['state']['signInStep']}, "the start before it doesn't count")
        connect()
        s = status()
        check(s['state']['signIn'] == 'signing in' and 'asked to sign in 1 time' in s['state']['signInStep'], 'asking to sign in is not enough')
        shows(s, 'patching', False, 'still connecting')
        request('POST', '/save/get_save_history', b'{}', TOKEN)
        s = status()
        check(s['state']['signIn'] == 'signed in' and 'the game signed in' in log(), 'it uses the token it was given: signed in')
        shows(s, 'online', True, 'online, and counted as working')
        error('CE-230111')
        s = status()
        check(s['state']['signIn'] == 'signed in' and 'errorCode' not in s['state'] and s['state']['errorCodes']['CE-230111']['count'] == 1,
              'an error in a menu later on is kept, and it is still signed in')
        shows(s, 'online', True, 'still online')

        print('logins that are refused')
        for pid, out, code in ((203, True, 'CE-210720'), (204, False, 'CE-230111')):
            game(pid)
            connect(3, out)
            s = status()
            check(s['state']['signIn'] == 'signing in', f'{code}: sign_in was asked for three times, and it is not signed in')
            shows(s, 'patching', False, 'not counted as working')
            error(code)
            s = status()
            check(s['state']['signIn'] == 'not signed in' and s['state']['errorCode'] == code and '3 times' in s['state']['signInStep'], 'then the code')
            shows(s, 'offline', False, 'not signed in')
        connect()
        request('POST', '/reward/get_list', b'{}', TOKEN)
        s = status()
        check(s['state']['signIn'] == 'signed in' and 'errorCode' not in s['state'], 'the same start tries again and gets in')
        shows(s, 'online', True, 'online after all')

        print('an older server, and the other states')
        old = json.loads(json.dumps(s))
        old['state'] = {}
        shows(old, 'online', False, "a server that doesn't say it: shown as before, not counted as working")
        bad = json.loads(json.dumps(s))
        bad['state']['signIn'] = 'not signed in'
        bad['timeline'].append({'at': '', 'text': 'pid 204: unknown game build, not patched'})
        shows(bad, 'unsupported', False, 'an unsupported version is named first')
        (root / 'sim/game.json').unlink()
        end = time.time() + 5
        while status()['game']['running'] and time.time() < end:
            time.sleep(0.1)
        s = status()
        check(not s['game']['running'] and s['state']['signIn'] == 'signed in', 'a report after the game was closed still has the last start')
        shows(s, 'waiting', True, 'ready for the game')
    finally:
        proc.kill()
        proc.wait()
        shutil.rmtree(root)
        shutil.rmtree(data)
    print(f'{passed} checks passed')


if __name__ == '__main__':
    main(sys.argv[1])
