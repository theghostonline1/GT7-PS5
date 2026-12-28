#!/usr/bin/env python3
"""Two gt7-servers sharing one lobby: A (the lobby host) and B (mp_host = A). B's player makes a room, A's player
finds it, joins with the code, chats; the owner updates and deletes it. usage: mp_lobby.py [A url] [B url]"""
import json, sys, urllib.request

A = sys.argv[1] if len(sys.argv) > 1 else 'http://127.0.0.1:18077'
B = sys.argv[2] if len(sys.argv) > 2 else 'http://127.0.0.1:18078'
ok = True


def api(base, path, body):
    req = urllib.request.Request(base + path, data=json.dumps(body).encode(), method='POST')
    req.add_header('Content-Type', 'application/json')
    try:
        with urllib.request.urlopen(req) as r:
            return r.status, json.loads(r.read())['result']
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def check(name, cond, extra=''):
    global ok
    print(('PASS ' if cond else 'FAIL ') + name, extra)
    ok = ok and cond


ROOM_KEYS = {'room_id', 'code', 'name', 'room_type', 'game_ticket', 'session_stats', 'owner', 'hidden_list',
             'last_updated', 'rtt_samples'}
st, room = api(B, '/room/create', {'room_type': 'OpenMatch', 'game_ticket': 'dGlja2V0', 'name': 'Sunday cup',
                                   'capacity': 8, 'rtt_samples': [12, 15], 'attributes': {'course': 'fuji'},
                                   'room_version': 3})
check('B creates a room through the host', st == 200 and ROOM_KEYS <= set(room), json.dumps(room)[:200])
check('owner is B\'s player', room['owner']['user']['np_online_id'] == 'GuestDriver')
check('owner is a sport user', {'driver_rating', 'sportsmanship_rating'} <= set(room['owner']['user']))
st, found = api(A, '/room/search', {'limit': 20, 'offset': 0})
check('A sees it in the lobby list', st == 200 and found['matched_count'] == 1 and found['rooms'][0]['code'] == room['code'])
st, d = api(A, '/room/get_detail', {'code': room['code']})
names = sorted(m['user']['np_online_id'] for m in d['members'])
check('A joins by code', st == 200 and names == ['GuestDriver', 'HostDriver'], str(names))
st, c = api(A, '/room/post_chat', {'room_id': room['room_id'], 'cast': 'BROADCAST', 'message': 'hi'})
check('chat', st == 200 and c['chat']['message'] == 'hi' and c['message_id'])
api(B, '/room/update_info', {'room_id': room['room_id'], 'session_stats': 'c3RhdHM=', 'attributes': {'course': 'spa'}})
st, d = api(B, '/room/get_detail', {'room_id': room['room_id']})
check('owner updates the room', d['room']['session_stats'] == 'c3RhdHM=' and d['room']['attributes']['course'] == 'spa')
st, s = api(B, '/multiplay/create_session', {'game_ticket': 'dGlja2V0', 'config': {'region_list': []}})
check('session points at the race server', s['mps'] == {'address': s['mps']['address'], 'port': 9700} and s['game_ticket'] == 'dGlja2V0', str(s))
st, x = api(A, '/room/delete', {'room_id': room['room_id']})
check('only the owner can delete', x['deleted_count'] == 0)
st, x = api(B, '/room/delete', {'room_id': room['room_id']})
check('owner deletes', x['deleted_count'] == 1)
st, found = api(A, '/room/search', {'limit': 20})
check('lobby is empty again', found['matched_count'] == 0)
for path, want in (('/room/search_place', 'places'), ('/room/list_place_event', 'events'), ('/room/get_place_folders', 'folders')):
    st, r = api(B, path, {'place_keys': ['brand_central']})
    check(path, st == 200 and want in r)
print('ALL PASS' if ok else 'SOME FAILED')
sys.exit(0 if ok else 1)
