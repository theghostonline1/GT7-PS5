// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 theghostonline
// Gran Turismo 7 Online: what the shared app needs to know about this server (tools/stamp.py copies it in).
export const GAME = {
  id: 'gt7',
  name: 'Gran Turismo 7 Online',
  word: 'GT7',
  repo: 'GT7-PS5',
  report: 'gt7',
  version: '0.2.2',
  app: '0.2.3',  // the app's own version, when only the app changed since the server's
  // Blue and red together on every highlight (as Ghost VR pairs its two colours), on a navy base.
  colors: {accent: '#3d7dff', hi: '#79a3ff', accent2: '#ec3446', deep: '#1d2b4d', tint: '#c2d3ff', onAccent: '#ffffff',
    wash: ['#3d7dff', '#ec3446'], ink: '#0a0e18', panel: '#121a2b', raised: '#192237', lifted: '#212c45',
    line: '#2e3b59', muted: '#96a1b8', soft: '#d5dbe8', snow: '#f3f5fa'},
  server: {name: 'gt7-server', port: 8077, slot: 'gt7-server'},
  backend: null,
  titles: [{id: 'PPSA01316', label: 'Gran Turismo 7'}, {id: 'PPSA01317', label: 'Gran Turismo 7 (USA)'}],
  builds: ['01.710.000', '01.690.000', '01.670.000'],
  buildNote: {},
  // signin.c: patched is not signed in. proof: a server that doesn't say it (0.2.2 and older) isn't reported as working.
  state: {key: 'signIn', label: 'Game', online: /^signed in$/, offline: /^not signed in$/, error: 'errorCode', proof: true},
  problems: [
    {key: 'connect', label: 'Can\'t connect (CE code)', icon: 'globe'},
    {key: 'version', label: 'My game version isn\'t supported', icon: 'layers'},
    {key: 'shops', label: 'Shops or used cars empty', icon: 'grid'},
    {key: 'crash', label: 'The game crashes', icon: 'warning'},
    {key: 'start', label: 'The server doesn\'t start', icon: 'power'},
    {key: 'other', label: 'Something else', icon: 'question'},
  ],
  extraFiles: [],
  // Retail eboots as dumped from the console: a 1.710 with another hash is a modified dump.
  knownEboots: {'5532ada3661ad6d1f518ceb9f5b6e779e25449f616791cd0aaef4335a20f4bb5': '01.710.000 retail'},
};
