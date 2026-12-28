#!/usr/bin/env python3
"""End-to-end Showcase test against a host gt7-server: share, list, download, like, favorite, delete."""
import json, os, sys, urllib.request

B = sys.argv[1] if len(sys.argv) > 1 else 'http://127.0.0.1:18077'
ok = True


def call(path, body=None, method='POST', data=None, headers=None):
    req = urllib.request.Request(B + path, method=method,
                                 data=data if data is not None else (json.dumps(body).encode() if body is not None else None))
    if body is not None: req.add_header('Content-Type', 'application/json')
    for k, v in (headers or {}).items(): req.add_header(k, v)
    try:
        with urllib.request.urlopen(req) as r:
            return r.status, dict(r.headers), r.read()
    except urllib.error.HTTPError as e:
        return e.code, dict(e.headers), e.read()


def api(path, body):
    st, _, raw = call(path, body)
    return st, json.loads(raw)['result'] if st == 200 else raw


def check(name, cond, extra=''):
    global ok
    print(('PASS ' if cond else 'FAIL ') + name, extra)
    ok = ok and cond


def share(type_, title, files, scope=0, tags=(), multipart=False, single_encoding=None, per_file=False):
    st, url = api('/file/get_upload_url', {'type': 1, 'hash': 'x'})
    check(f'{title}: upload url', st == 200 and url.startswith('http://'), url)
    path = url.split('127.0.0.1:18077', 1)[-1] if '127.0.0.1:18077' in url else '/' + url.split('/', 3)[3]
    names = [n for n, _ in files]
    if per_file:
        for n, d in files:
            st, h, _ = call(f'{path}/{n}', method='PUT', data=d)
            check(f'{title}: per-file upload {n}', st == 200)
    else:
        body = b''.join(d for _, d in files)
        hdr = {}
        if single_encoding: hdr['Content-Encoding'] = single_encoding
        if multipart:
            bd = 'XyZboundary'
            body = (f'--{bd}\r\nContent-Disposition: form-data; name="key"\r\n\r\nabc\r\n--{bd}\r\n'
                    f'Content-Disposition: form-data; name="file"; filename="blob"\r\nContent-Type: application/octet-stream\r\n\r\n').encode() \
                + body + f'\r\n--{bd}--\r\n'.encode()
            hdr['Content-Type'] = f'multipart/form-data; boundary={bd}'
        st, h, _ = call(path, method='PUT' if not multipart else 'POST', data=body, headers=hdr)
        check(f'{title}: upload', st == 200 and 'ETag' in h)
    put = {'type': type_, 'scope': scope, 'title': title, 'description': 'desc ' + title, 'tags': list(tags),
           'keywords': ['kw'], 'author': {'name': 'GT7Driver', 'is_official': False}, 'upload_url': url,
           'suffix_list': names, 'binary_size_list': [len(d) for _, d in files],
           'upload_file_size': sum(len(d) for _, d in files), 'meta': {'photo': {'width': 1920, 'height': 1080}}}
    if len(files) == 1 and not per_file: put.pop('binary_size_list')
    st, u = api('/ugc/put', put)
    check(f'{title}: put', st == 200 and isinstance(u.get('id'), int) and u['id'] >> 47 == type_, json.dumps(u)[:160])
    # the client's own parser checks: scope 0..2, status in {0,1,2,3,9}, strings and arrays typed
    check(f'{title}: ugc fields', all(k in u for k in ('id', 'user_id', 'type', 'status', 'scope', 'title', 'description',
                                                         'tags', 'keywords', 'hidden_list', 'author', 'create_time', 'update_time')))
    return u


def download(u, suffix):
    st, h, raw = call((f"/ugc_file//" if suffix.startswith("x") else "/") + f"{u['type']}/{u['id']}/{'0' * 32}_{suffix}", method="GET")
    return st, h, raw


edit, thumb, tex = b'{"edit":1}', os.urandom(3000), os.urandom(5000)
liv = share(10, 'Red GT3', [('edit.json', edit), ('thumb.jpg', thumb), ('2k.dat', tex)], tags=['gt3'])
for suf, want in (('edit.json', edit), ('thumb.jpg', thumb), ('2k.dat', tex), ('thumb_s.jpg', thumb)):
    st, h, raw = download(liv, suf)
    check(f'download {suf}', st == 200 and raw == want, f'{st} {len(raw)} {h.get("Content-Type")}')
st, _, _ = download(liv, 'nothere.png')
check('download missing file is 404', st == 404)

photo = share(21, 'Sunset', [('photo.jpg', os.urandom(4000))], multipart=True)
st, h, raw = download(photo, 'thumb.jpg')
check('single-file photo serves for any suffix', st == 200 and len(raw) == 4000)
gz = share(30, 'Logo', [('decal.svg', b'\x1f\x8b\x08' + os.urandom(100))], single_encoding='gzip')
st, h, raw = download(gz, 'decal.svg')
check('encoding kept', st == 200 and h.get('Content-Encoding') == 'gzip', str(h.get('Content-Encoding')))
helmet = share(11, 'Helmet', [('livery_set.json', b'{}'), ('thumb.jpg', os.urandom(100))], per_file=True)
st, h, raw = download(helmet, 'livery_set.json')
check('per-file upload served', st == 200 and raw == b'{}')
private = share(10, 'Secret', [('edit.json', b'{}')], scope=2)

st, sel = api('/discover/get_selection', {'filter': 3, 'type': 0, 'page': 0})
titles = [x['ugc']['title'] for x in sel['list']]
check('recent: public open items, newest first', titles == ['Helmet', 'Logo', 'Sunset', 'Red GT3'], str(titles))
check('page items have ugc, user, item', all(set(x) == {'ugc', 'user', 'item'} for x in sel['list']) and sel['total'] == 4)
st, sel = api('/discover/get_selection', {'filter': 3, 'type': 10, 'page': 0})
check('type filter (car style)', [x['ugc']['title'] for x in sel['list']] == ['Red GT3'])
st, sel = api('/discover/get_selection', {'filter': 3, 'type': 0, 'page': 1})
check('page 1 is empty', sel['list'] == [] and sel['total'] == 4)
st, mine = api('/ugc/get_list', {'page': 0, 'scope_list': [0, 1, 2], 'tags': [], 'user_id': 'x'})
check('my library includes private', mine['total'] == 5)
st, mine = api('/ugc/get_list', {'page': 0, 'scope_list': [0, 1], 'type_list': [10], 'tags': [], 'user_id': 'x'})
check('my library filters scope and type', [x['ugc']['title'] for x in mine['list']] == ['Red GT3'])
st, s = api('/discover/search_ugc', {'type': 0, 'text': 'sun', 'page': 0})
check('search by text', [x['ugc']['title'] for x in s['list']] == ['Sunset'])
st, s = api('/discover/search_ugc', {'type': 10, 'tags': ['gt3'], 'page': 0})
check('search by tag', s['total'] == 1)

iid = str(liv['id'])
api('/item/post_like', {'item_id': iid})
st, it = api('/item/get_item', {'item_id': iid})
check('like counted', it['like_count'] == 1 and it['liked'] is True and it['id'] == iid, str(it))
st, sel = api('/discover/get_selection', {'filter': 2, 'type': 0, 'page': 0})
check('trending puts the liked one first', sel['list'][0]['ugc']['title'] == 'Red GT3')
api('/item/delete_like', {'item_id': iid})
st, it = api('/item/get_item', {'item_id': iid})
check('unlike', it['like_count'] == 0 and it['liked'] is False)

api('/collection/add', {'id': liv['id']})
st, ids = api('/collection/get_id_list', {'type': 0})
check('favorites id list', ids == [liv['id']])
st, fav = api('/collection/get_list', {'type': 10, 'page': 0})
check('favorites list', fav['total'] == 1)
api('/collection/delete', {'id': liv['id']})
st, ids = api('/collection/get_id_list', {'type': 0})
check('favorite removed', ids == [])

st, ins = api('/ugc/inspect', {'ids': [liv['id'], 12345]})
check('inspect', ins == [{'id': liv['id'], 'exists': True, 'hidden': False}, {'id': 12345, 'exists': False, 'hidden': False}])
st, got = api('/ugc/get_list_by_ids', {'ids': [liv['id'], photo['id']]})
check('get_list_by_ids', [g['title'] for g in got] == ['Red GT3', 'Sunset'])
st, g = api('/ugc/get', {'id': photo['id']})
check('get', g['title'] == 'Sunset')
st, op = api('/ugc/open', {'id': private['id'], 'scope': 0, 'title': 'Not secret'})
check('open makes it public', op['scope'] == 0 and op['title'] == 'Not secret')
st, stats = api('/stats/get', {'user_id': 'x'})
check('profile social counts', stats['social']['car_style']['shared_count'] == 2, str(stats['social']['car_style']))
api('/ugc/delete', {'id': liv['id']})
st, sel = api('/discover/get_selection', {'filter': 3, 'type': 10, 'page': 0})
check('deleted is gone', [x['ugc']['title'] for x in sel['list']] == ['Not secret'])
st, _, _ = download(liv, 'edit.json')
check('deleted files are gone', st == 404)
st, kw = api('/static/discover/hot_keywords/10.json', None) if False else (200, None)
print('ALL PASS' if ok else 'SOME FAILED')
sys.exit(0 if ok else 1)
