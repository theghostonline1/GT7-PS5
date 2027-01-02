#!/usr/bin/env python3
"""What the server tells the console app (src/diag.c), against a stand-in console under $DIAG_ROOT.

  - /__eboot: the game's eboot.bin in parts, the end of the file, a title that isn't there, no path outside the game
  - a crash while the game uploads its save (two reports of 2026-11-16, with the sizes of their uploads): the crash record
    has the last save requests and answers with their sizes, an upload that broke off, and whether what we keep in the
    game's memory was still ours
  - the start after it works: the report made then still carries the record. The app's own report.js does the collecting.
  - a start the console refuses (reports of 2026-11-22: the installed package couldn't be mounted, and the app said
    nothing): its code, what the app makes of it, which starts are no failure, and what ends it
  - a game in /mnt/sandbox/<title>_001, and a package without a param.json of its own: version, files and eboot are found
  - a game whose folder brings system libraries along (fakelib; reports of 2026-11-21): the files with their sha256, and for
    the libraries the patch works with, whose copy the running game has; the same for a game without that folder

  python3 -I tests/diag_test.py server/build/gt7-server-host      (the app's part needs node)
"""
import base64, hashlib, http.client, json, os, pathlib, shutil, signal, socket, subprocess, sys, tempfile, time

HERE = pathlib.Path(__file__).resolve().parent
NODE = os.environ.get('NODE') or shutil.which('node') or '/opt/homebrew/bin/node'
GAME, USA, ODD = 'PPSA01316', 'PPSA01317', 'PPSA02124'
PART_MAX = 768 * 1024
UPLOADS = (32807, 7175, 7193, 2129)
passed = 0


def check(ok, what):
    global passed
    print('  ok  ' if ok else ' FAIL ', what, flush=True)
    if not ok:
        raise SystemExit(f'failed: {what}')
    passed += 1


def put(root, path, data):
    p = str(root) + path
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p + '.new', 'wb') as f:
        f.write(data if isinstance(data, bytes) else data.encode())
    os.replace(p + '.new', p)


def kernel_block(pid):
    """As the console prints it (registers of the first report)."""
    return (f'# A user thread receives a fatal signal\n# signal: 11 (SIGSEGV)\n# thread name: Job#1\n# proc ID: {pid}\n'
            f'# proc name: eboot.bin\n# registers:\n# rcx: 0000000006603070  rdx: 000000ec06603020\n# rip: 0000000000ce1bc3\n'
            f'[Syscore App] App Crash : PID=0x{pid:x}, reason=0xb\n')


LNC = '[SceLncService] W:\\Build\\J03950016\\vsh\\shell\\shell_core\\lnc_service\\'
UTIL = '[SceLncUtil] W:\\Build\\J03950016\\vsh\\common_lib\\lnc_util\\src\\lnc_util_ipc_client.cpp(211) '


def asked(title, version='01.710.000'):
    """The console's launcher takes a start, as firmware 13.60 prints it (13.20 and 14.23 too)."""
    return (f'[SceLncService] launchApp({title})\n[SceLncService] category={{gd}} appCategoryType={{0x00000000}} isVRMode={{0}}\n'
            f'[SceLncService] appType={{SCE_LNC_APP_TYPE_BIG_APP}} [] appVer={{}} contentVersion={{{version}}} appCategoryType={{0x00000000}}\n'
            '[PS]Error: W:\\Build\\J03950016\\vsh\\shell\\shell_core\\process_starter\\process_check.cpp at 1694\n'
            f'scePatchCacheCheckRelatedContentsCache({title}) return 80182247\n')


def answered(code):
    return f'{LNC}lnc_manager.cpp(536) launchApp: LNC_ISOK::0x{code:08x}\n{UTIL}launchApp: LNC_ISOK::0x{code:08x}\n'


def in_front(title, version='01.710.000'):
    """Another app is in front: the console closes it and starts the game again by itself."""
    return asked(title, version) + f'{LNC}lnc_manager.cpp(216) checkExistingApp: LNC_ISOK::0x80940011\n' + answered(0x80940011)


def error_screen(title):
    return (f'[SceShellUI] I/PSM.UI : SceneQ : Loaded[0.00msec] : LaunchFlowError.{title} : Scene\n'
            f'[SceShellUI] I/PSM.UI : OnFocusActiveSceneChanged [SplashScreen.{title} : SplashScreen] -> [Noname : BodyFactoryDialog]\n')


def not_mounted(title, version='01.710.000'):
    """The installed package can't be mounted."""
    starter = '[PS]Error: W:\\Build\\J03950016\\vsh\\shell\\shell_core\\process_starter\\'
    return (asked(title, version) + '[SceLncService] PrepareProcessLaunchDir()\n'
            f'{starter}process_pfs_mount_ppr.cpp at 138\nsceFsMountPprPkg() ret = 80020016\n'
            f'{starter}process_mount.cpp at 5112\nPfsMountGameData_PPR() ret = 0x80020016\n'
            f'{starter}process_mount.cpp at 6533\nPrepareProcessLaunchPkg() ret = 80020016\n'
            f'{LNC}lnc_mount_root.cpp(416) mountApp0Dir: LNC_ISOK::0x80020016\n'
            f'{LNC}lnc_application.cpp(466) initializeApp0Dir: LNC_ISOK::0x80020016\n'
            f'{LNC}lnc_manager.cpp(565) launchApp: LNC_ISOK::0x80020016\n'
            + error_screen(title) + f'{UTIL}launchApp: LNC_ISOK::0x80020016\n')


def chatter(n, tag):
    return ''.join(f'[SceShellCore] FMEM {i:5d}.{tag}/ 754.4   0.0/   0.0 NPXS40082 SceShellCore\n' for i in range(n))


class Server:
    def __init__(self, binary, data):
        with socket.socket() as s:
            s.bind(('127.0.0.1', 0))
            self.port = s.getsockname()[1]
        self.binary, self.data, self.proc = binary, data, None
        put(data, '/config.ini', f'port = {self.port}\ndata_dir = {data}\npatch = off\npsn_bypass = off\nbind = 127.0.0.1\n'
                                 'psn_online_id = HostDriver\npsn_account_id = 5\n')

    def start(self):
        self.proc = subprocess.Popen([self.binary, f'{self.data}/config.ini'], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        for _ in range(100):
            try:
                return self.request('GET', '/healthz')
            except OSError:
                time.sleep(0.05)
        raise SystemExit('the server did not start')

    def stop(self):
        if self.proc:
            self.proc.send_signal(signal.SIGKILL)
            self.proc.wait()
            self.proc = None

    def request(self, method, path, body=None):
        c = http.client.HTTPConnection('127.0.0.1', self.port, timeout=10)
        c.request(method, path, body)
        r = c.getresponse()
        raw = r.read()
        c.close()
        try:
            return r.status, json.loads(raw), len(raw)
        except ValueError:
            return r.status, raw, len(raw)


def upload(seq, size):
    """A save/put_update_data body of that many bytes."""
    body = lambda pad: json.dumps({'sequence_no': seq, 'device_id': 'd', 'items': [
        {'blob': {'tag': 'GarageData', 'op': 'set', 'id': '0', 'attr': '', 'blob': {'hash': 'x' * pad, 'magic': 1}}}]}).encode()
    return body(size - len(body(0)))


def main(binary):
    root, data = (pathlib.Path(tempfile.mkdtemp(prefix=f'gt7-diag-{n}-')) for n in ('root', 'data'))
    os.environ['DIAG_ROOT'] = str(root)
    app0 = f'/mnt/sandbox/{GAME}_000/app0'
    eboot, moved = os.urandom(2_000_003), os.urandom(5000)
    put(root, app0 + '/eboot.bin', eboot)
    put(root, app0 + '/sce_sys/param.json', json.dumps({'contentId': f'EP9001-{GAME}_00-GRANTURISMO70000', 'contentVersion': '01.710.000', 'titleId': GAME}))
    put(root, f'/user/app/{USA}/mount.lnk', '/data/homebrew/GT7 USA\n')
    put(root, '/data/homebrew/GT7 USA/eboot.bin', moved)
    put(root, f'/user/app/{ODD}/mount.lnk', '/data/homebrew/../../secret\n')
    put(root, '/secret/eboot.bin', b"not the game's")
    put(root, '/msgbuf.txt', '')
    srv = Server(binary, data)

    def part(title, **q):
        c = http.client.HTTPConnection('127.0.0.1', srv.port, timeout=10)
        c.request('GET', f'/__eboot?title={title}' + ''.join(f'&{k}={v}' for k, v in q.items()))
        r = c.getresponse()
        body, size = r.read(), r.getheader('X-File-Size')
        c.close()
        return r.status, base64.b64decode(body, validate=True) if r.status == 200 else body, size

    def game(pid, title=GAME):
        if pid:
            put(root, '/sim/game.json', json.dumps({'title': title, 'pid': pid, 'phases': [f'patching pid {pid}']}))
        else:
            os.unlink(f'{root}/sim/game.json')

    def status(cond, what):
        end = time.time() + 8
        while time.time() < end:
            s = srv.request('GET', '/__status')[1]
            if cond(s):
                return s
            time.sleep(0.1)
        raise SystemExit(f"never: {what}; game {s.get('game')}, lastCrash {s.get('lastCrash')}")

    def report():
        r = subprocess.run([NODE, str(HERE / 'report_test.mjs'), str(srv.port)], capture_output=True, text=True, timeout=30)
        if r.returncode:
            raise SystemExit(r.stderr[-1500:])
        return json.loads(r.stdout)

    def screen(s):
        """What the app's first screen makes of a status."""
        r = subprocess.run([NODE, str(HERE / 'phase_test.mjs')], input=json.dumps(s), capture_output=True, text=True, timeout=30)
        if r.returncode:
            raise SystemExit(r.stderr[-1500:])
        return json.loads(r.stdout)

    app = os.path.exists(NODE)
    if not app:
        print('no node: what the app collects is not tested')
    try:
        srv.start()
        print("the game's eboot.bin")
        got, answers = b'', []
        while len(got) < len(eboot):
            st, b, size = part(GAME, offset=len(got))
            answers.append((st, size, len(b)))
            if st != 200 or not b:
                break
            got += b
        check(got == eboot, 'read in parts, byte for byte')
        check([a[2] for a in answers] == [PART_MAX, PART_MAX, len(eboot) - 2 * PART_MAX] and {a[:2] for a in answers} == {(200, str(len(eboot)))},
              "768 KiB a part at most, each with the file's size")
        check(all(part(GAME, offset=o, bytes=n)[:2] == (200, eboot[o:o + n]) for o, n in ((0, 1), (1, 2), (7, 3), (786431, 4))), 'small parts at odd offsets')
        check(part(GAME, offset=len(eboot) - 5, bytes=100)[1] == eboot[-5:], 'a part past the end stops at the end')
        check(part(GAME, offset=len(eboot))[:2] == (200, b''), 'nothing at the end')
        check(part(GAME, offset=len(eboot) + 1)[0] == 416 and part(GAME, offset=-1)[0] == 416, 'an offset outside the file is refused')
        check(len(part(GAME, bytes=1 << 40)[1]) == PART_MAX and len(part(GAME, bytes=-3)[1]) == PART_MAX, 'an odd size gives a normal part')
        check(part(USA)[1] == moved, "a game that isn't running is read from the folder in its mount.lnk")
        check(part(ODD)[0] == 404, 'a mount.lnk that leads out of its folder is not followed')
        check(part('PPSA99999')[0] == 404, "a title that isn't there")
        check({part(t)[0] for t in ('', '../secret', 'ppsa01316', 'PPSA01316_000', 'PPSA0131%2F', '..%2F..%2Fsecret')} == {400}, 'only a title id is taken')
        check(srv.request('GET', '/__file?name=../secret/eboot.bin')[0] == 400, 'no file outside the data folder either')

        print('a crash while the save is uploaded')
        check(srv.request('GET', '/__status')[1].get('lastCrash', 0) is None, 'no crash yet: none is named')
        check(srv.request('POST', '/save/put_update_data', upload(1, 999))[0] == 200, 'an upload from before this start')
        time.sleep(0.05)
        game(127)
        status(lambda s: s['game'] and s['game']['running'], 'the game runs')
        hist = srv.request('POST', '/save/get_save_history', b'')
        sizes = [srv.request('POST', '/save/put_update_data', upload(i + 4, n))[::2] for i, n in enumerate(UPLOADS)]
        check(hist[0] == 200 and {s[0] for s in sizes} == {200}, 'the save requests are answered')
        for _ in range(60):   # more than the last requests hold
            srv.request('POST', '/analytics/send_action_log', b'{}')
        cut = upload(8, 7193)
        with socket.create_connection(('127.0.0.1', srv.port)) as s:   # the game dies in the middle of one
            s.sendall(b'POST /save/put_update_data HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n' % len(cut) + cut[:5000])
            time.sleep(0.2)
        srv.request('GET', '/healthz')
        put(root, '/msgbuf.txt', kernel_block(127))
        game(None)
        s = status(lambda s: s['game']['crashed'], 'the crash is seen')
        record = s['game']['crashFile']
        check(record.startswith(f'crashes/{GAME}-') and s['lastCrash']['file'] == record and s['lastCrash']['title'] == GAME, 'the crash record is named')
        check(abs(time.time() - time.mktime(time.strptime(s['lastCrash']['at'], '%Y-%m-%dT%H:%M:%SZ')) + time.timezone) < 30, 'with its time')
        text = (data / record).read_text()
        kernel, seen = text.split('\n== what the server saw\n')
        check('pid 127 ended' in kernel and 'rip: 0000000000ce1bc3' in kernel, "the kernel's lines come first, as before")
        first, saves, rest = seen.split('\n\n')
        check(first.startswith("what we keep in the game's memory: "), "it says whether what we keep in the game's memory was ours")
        check('\nsign-in: pid 127 signed in, signed in at 20' in first, 'and that the game was signed in')
        saves, rest = saves.splitlines(), rest.splitlines()
        check(saves[0] == 'the last /save/ requests:' and len(saves) == 1 + 1 + len(UPLOADS) + 1, 'the save requests of this start, and no other')
        check(f' POST /save/get_save_history: 0 bytes in, 200 with {hist[2]} bytes, ' in saves[1], 'the save history with the size of its answer')
        check(all(f' POST /save/put_update_data: {n} bytes in, 200 with {a[1]} bytes, ' in l for n, a, l in zip(UPLOADS, sizes, saves[2:])),
              f"the uploads with their sizes, {', '.join(map(str, UPLOADS))}, and their answers'")
        check(saves[-1].endswith(' POST /save/put_update_data: 5000 bytes in, not read to the end'), 'and the one that broke off')
        check(rest[0] == 'the last requests:' and len(rest) == 51 and sum('/analytics/' in l for l in rest) == 49, 'the last 50 of all requests')
        log = (data / 'server.log').read_text()
        check('POST /save/put_update_data: not read to the end, 5000 bytes of its body came' in log, 'the log has the one that broke off too')
        stored = json.loads(next((data / 'save').glob('*.json')).read_text())
        check(stored['sequence_no'] == 7 and len(stored['blobs']['GarageData']['0']['blob']['hash']) > 1900, 'the stored save is the last whole upload')
        check(any(q.get('in') == 5000 and q['status'] == 0 for q in s['requests']) and all('in' in q for q in s['requests']), "/__status has the sizes too")

        print('the start after it works')
        game(184)
        s = status(lambda s: s['game']['pid'] == 184 and s['game']['running'], 'the second start runs')
        check(s['game']['crashFile'] == '' and not s['game']['crashed'], 'the second start has no crash of its own')
        if app:
            rep = report()
            check('pid 127' in rep['logs'].get('crash.txt', '') and '7193 bytes in' in rep['logs']['crash.txt'], "the report made then carries the first one's record")
            check("crashed; the kernel's lines are in " + record in rep['logs']['server.log'], 'and the log names it')
        srv.stop()
        os.unlink(f'{root}/sim/game.json')
        srv.start()
        s = srv.request('GET', '/__status')[1]
        check(s['game'] is None and s['lastCrash']['file'] == record, 'it is still named after the server was started again')
        if app:
            check('pid 127' in report()['logs'].get('crash.txt', ''), 'and still in the report')

        print('a game that runs in _001')
        param = json.dumps({'contentId': f'UP9001-{USA}_00-GRANTURISMO70000', 'contentVersion': '01.710.000', 'titleId': USA})
        os.makedirs(f'{root}/mnt/sandbox/{USA}_000/app0')   # left over, nothing in it
        for name in (f'{USA}_01', f'{USA}_0001', f'{USA}_abc', f'{USA}-001'):
            put(root, f'/mnt/sandbox/{name}/app0/eboot.bin', b'not a sandbox of the game')
        right = f'/mnt/sandbox/{USA}_001/app0'
        put(root, right + '/eboot.bin', eboot[::-1])
        put(root, right + '/sce_sys/param.json', param)
        put(root, f'/mnt/sandbox/{USA}_002/app0/eboot.bin', b'a later one')
        game(185, USA)
        info = status(lambda s: s['game'] and s['game']['title'] == USA and s['game'].get('info'), "the game's files are read")['game']['info']
        check(info['param'] == right + '/sce_sys/param.json' and info['contentVersion'] == '01.710.000' and info['region'] == 'US', 'its version and region')
        check((info['paths']['app0'] or {}).get('path') == right and sorted(info['app0']) == ['eboot.bin', 'sce_sys'], 'its folder and what is in it')
        check(info['eboot'].get('path') == right + '/eboot.bin' and info['eboot'].get('sha256') == hashlib.sha256(eboot[::-1]).hexdigest(), 'its eboot')
        check(part(USA, bytes=64)[1] == eboot[::-1][:64], '/__eboot reads that one, before the folder in mount.lnk')
        if app:
            files = report()['logs']['game-files.txt']
            check(right in files and '01.710.000' in files, 'and the report has its param.json')

        print('a package whose folder has no param.json')
        os.unlink(f'{root}{right}/sce_sys/param.json')
        put(root, f'/user/appmeta/{USA}/param.json', param)
        game(186, USA)
        info = status(lambda s: s['game']['pid'] == 186 and s['game'].get('info'), "the game's files are read")['game']['info']
        check(info['param'] == f'/user/appmeta/{USA}/param.json' and info['contentVersion'] == '01.710.000', 'its version is found')
        if app:
            check('01.710.000' in report()['logs']['game-files.txt'], 'and the report has it')

        print('whose system libraries the game runs with')
        PSN = ('libSceNpManager', 'libSceNpAuth', 'libSceNpCommon', 'libSceNpWebApi2', 'libSceNetCtl')
        check(info['fakelib'] == [] and info['paths']['lib'] is None and [l['from'] for l in info['libs']] == ['unknown'] * 5,
              "no such folder, and the game's libraries aren't found: nothing is claimed")
        sha = lambda b: hashlib.sha256(b).hexdigest()
        own = {n: os.urandom(3000 + i) for i, n in enumerate(PSN)}
        laid = f'/mnt/sandbox/{USA}_001/s5dnDlbxFR/common/lib'
        for n, b in own.items():
            put(root, f'/system/common/lib/{n}.sprx', b)
            put(root, f'{laid}/{n}.sprx', b)
        put(root, f'/mnt/sandbox/{USA}_001/download0/x', b'')

        def libs(pid):
            game(pid, USA)
            i = status(lambda s: s['game']['pid'] == pid and s['game'].get('info'), "the game's files are read")['game']['info']
            return i, {l['name'].removesuffix('.sprx'): l for l in i['libs']}

        info, got = libs(190)
        check(info['fakelib'] == [] and info['paths']['lib']['path'] == laid, 'a game without fakelib: no files, and its libraries are found')
        check(list(got) == list(PSN) and all(l['from'] == 'console' and l['sha256'] == l['console'] == sha(own[n]) and l['size'] == len(own[n]) for n, l in got.items()),
              "all five are the console's own")
        fake, late = {n: os.urandom(900 + len(n)) for n in ('libSceNpManager', 'libSceNpWebApi2', 'libSceAgc')}, os.urandom(700)
        fake['libSceNpAuth'] = own['libSceNpAuth']                          # the folder has the same file as the console
        backport = f'/data/homebrew/backports/{USA}/fakelib'
        for n, b in fake.items():
            put(root, f'{right}/fakelib/{n}.sprx', b)
        put(root, backport + '/libSceNpCommon.sprx', late)
        with open(f'{root}{backport}/big.sprx', 'wb') as f:
            f.truncate(64 * 1024 * 1024 + 1)
        put(root, f'{laid}/libSceNpManager.sprx', fake['libSceNpManager'])   # laid over the console's
        put(root, f'{laid}/libSceNpCommon.sprx', late)                       # from the folder next to the game
        put(root, f'{laid}/libSceNetCtl.sprx', b'from somewhere else')       # libSceNpWebApi2 is in the folder and not laid
        info, got = libs(191)
        dirs = {d['path']: {f['name']: f for f in d['files']} for d in info['fakelib']}
        check(list(dirs) == [right + '/fakelib', backport] and [d['count'] for d in info['fakelib']] == [4, 2], 'a game with fakelib, and a folder next to the game')
        check(dirs[right + '/fakelib'] == {f'{n}.sprx': {'name': f'{n}.sprx', 'size': len(b), 'sha256': sha(b)} for n, b in fake.items()},
              'each file with its size and sha256')
        check(dirs[backport]['big.sprx'] == {'name': 'big.sprx', 'size': 64 * 1024 * 1024 + 1, 'error': 'too big to hash'}, 'a very big one is only named')
        check({n: l['from'] for n, l in got.items()} == {'libSceNpManager': right + '/fakelib', 'libSceNpAuth': 'console', 'libSceNpCommon': backport,
                                                         'libSceNpWebApi2': 'console', 'libSceNetCtl': 'other'},
              'whose each one is: what the game really has counts, not what is in the folder')
        check(got['libSceNpManager']['sha256'] == sha(fake['libSceNpManager']) and got['libSceNpManager']['console'] == sha(own['libSceNpManager']), 'with both sha256')
        said = [f'diag: {right}/fakelib holds 4 files: ', f'diag: {backport} holds 2 files: ',
                f'diag: whose system libraries the game runs with: libSceNpManager.sprx {right}/fakelib, libSceNpAuth.sprx console, ']
        check(all(t in (data / 'server.log').read_text() for t in said), 'server.log says it too')
        if app:
            rep = report()['logs']
            sent = json.loads(rep['status.json'])['game']['info']
            check(sent['fakelib'] == info['fakelib'] and sent['libs'] == info['libs'] and all(t in rep['server.log'] for t in said), 'and the report has all of it')
        for n in range(70):
            put(root, f'{right}/fakelib/lib{n}.sprx', b'x')
        os.unlink(f'{root}/system/common/lib/libSceNetCtl.sprx')
        os.unlink(f'{root}{laid}/libSceNpAuth.sprx')
        info, got = libs(192)
        check(info['fakelib'][0]['count'] == 74 and len(info['fakelib'][0]['files']) == 64, 'a folder with very many files: 64 of them, and how many there are')
        check(got['libSceNetCtl']['from'] == 'unknown' and got['libSceNetCtl']['console'] == '', "the console's own can't be read: nothing is claimed")
        check(got['libSceNpAuth']['from'] == 'unknown' and got['libSceNpAuth']['error'] == 'No such file or directory', "a library the game's folder lacks says so")
        shutil.rmtree(f'{root}/system')
        shutil.rmtree(f'{root}/data')

        print('the console refuses to start the game')
        srv.stop()
        os.unlink(f'{root}/sim/game.json')
        shutil.rmtree(f'{root}/mnt/sandbox')
        os.unlink(f'{root}/user/appmeta/{USA}/param.json')
        os.unlink(f'{root}/user/app/{USA}/mount.lnk')
        put(root, f'/user/app/{USA}/app.pkg', b'a package')
        refused = lambda s: s['launch'] and s['launch']['failed']
        now = lambda: srv.request('GET', '/__status')[1]
        klog = chatter(40, 1) + not_mounted(USA) + chatter(40, 2)   # a start that failed before the server was there
        put(root, '/msgbuf.txt', klog)
        srv.start()
        check(now()['launch'] is None, 'a start that failed before the server started is not shown')

        def kernel(text):
            nonlocal klog
            klog += text
            put(root, '/msgbuf.txt', klog)

        def ask():
            check(srv.request('POST', f'/__launch?title={USA}&wait=0')[0] == 202, 'the app asks for a start')
        ask()
        kernel(in_front(USA))
        s = status(lambda s: s['launch'] and s['launch']['code'], "the launcher's first answer")
        check(s['launch']['code'] == '0x80940011' and not s['launch']['failed'], '0x80940011, another app in front, is no failure')
        kernel(chatter(30, 3) + not_mounted(USA, '01.710.001'))
        s = status(refused, 'the refused start')
        l = s['launch']
        check((l['title'], l['code'], l['opening'], l['version']) == (USA, '0x80020016', True, '01.710.001'), 'the start after it failed: 0x80020016, on opening the game')
        check('PfsMountGameData_PPR() ret = 0x80020016' in l['lines'] and len(l['lines']) < 24, "with the kernel's lines about it")
        check(l['info']['kind'] == 'package' and l['info']['paths']['app_pkg']['size'] == 9 and l['info']['paths']['patch_pkg'] is None, 'and what is installed')
        check(s['game'] is None and not s['warnings'], 'no game ran, and no warning stays behind')
        for _ in range(5):
            now()
        said = f"the console didn't start {USA} (01.710.001): 0x80020016, it couldn't open the installed game; sceFsMountPprPkg() ret = 80020016"
        check((data / 'server.log').read_text().count(said) == 1, 'the log says it once')
        check(sum('refused it (0x80020016)' in t['text'] for t in now()['timeline']) == 1, 'the timeline too')
        if app:
            check(screen(s) == {'phase': 'waiting', 'works': False, 'refused': {'code': '0x80020016', 'opening': True}}, 'the app shows it')
            rep = report()
            check(rep['game']['title'] == USA and rep['game']['version'] == '01.710.001', "the report's key has the version the kernel named")
            check(said in rep['logs']['server.log'] and 'PfsMountGameData_PPR' in rep['logs']['status.json'], 'and the report says why')
            old = json.loads(json.dumps(s))
            old['launch']['seenAt'] = '2026-11-22T22:58:03.827Z'
            check('refused' not in screen(old), 'one from long ago is not on the first screen any more')
            del old['launch']
            check('refused' not in screen(old), 'a server that does not know about starts is fine')
        ask()
        time.sleep(1.3)
        check(not refused(now()), 'asked again: the failure from before is gone, and its lines are not read again')
        kernel(chatter(5, 4)[:-20])
        now()
        kernel('\n[SceLncService] launch')   # read in the middle of a line
        now()
        kernel(not_mounted(USA)[len('[SceLncService] launch'):])
        s = status(refused, 'the next refused start')
        check(s['launch']['version'] == '01.710.000', 'a line that was only half there is read when it is whole')
        game(187, USA)
        s = status(lambda s: s['game'] and s['game']['pid'] == 187 and s['game'].get('info'), 'the game runs')
        check(not refused(s) and s['launch']['code'] == '' and s['launch']['lines'] == [], 'a game that runs afterwards clears it')
        check(s['game']['info']['param'] == 'not found' and s['launch']['version'] == '01.710.000', "its param.json isn't found, the kernel's version stays")
        if app:
            check(report()['game']['version'] == '01.710.000' and 'refused' not in screen(s), "the running game's report has that version")
        game(None)
        s = status(lambda s: not s['game']['running'], 'the game ends')
        check(not refused(s) and not refused(now()), 'and it stays cleared when the game ends')

        print('starts from the home screen')
        klog = klog[len(klog) // 2:]   # the kernel's buffer dropped its oldest lines
        kernel(chatter(3, 5))
        check(not refused(now()), 'the buffer moved on: the old lines are still old ones')
        kernel(asked('PPSA99495') + answered(0x80940033) + error_screen('PPSA99495'))
        check(not refused(now()), "another app's failure is not the game's")
        kernel(asked(USA) + answered(0x8094000c))
        s = now()
        check(s['launch']['code'] == '0x8094000c' and not refused(s), "the launcher's own answer without the error screen is no failure")
        kernel(asked(USA) + answered(0x80940033) + error_screen(USA))
        s = now()
        check(refused(s) and s['launch']['code'] == '0x80940033' and not s['launch']['opening'], 'with the error screen it is one')
        kernel(chatter(3, 6) + in_front(USA) + asked(USA))
        check(not refused(now()), 'a start that is under way replaces it')
        klog = not_mounted(USA) + chatter(2000, 7)   # everything read so far is gone from the buffer
        kernel('')
        check(refused(now()), 'a whole new buffer is read from its start')

        put(data, f'/crashes/{ODD}-20990101-010203.txt', 'a newer one of another title\n')
        put(data, '/crashes/zzzz.txt', 'not a record')
        last = srv.request('GET', '/__status')[1]['lastCrash']
        check(last == {'file': f'crashes/{ODD}-20990101-010203.txt', 'title': ODD, 'at': '2099-01-01T01:02:03Z'}, 'the newest record counts, whatever its title')
    finally:
        srv.stop()
        shutil.rmtree(root)
        shutil.rmtree(data)
    print(f'{passed} checks passed')


if __name__ == '__main__':
    main(sys.argv[1])
