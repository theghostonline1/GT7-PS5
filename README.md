# Gran Turismo 7 PS5 Online

[![Buy Me a Coffee](https://img.shields.io/badge/Buy_Me_a_Coffee-Support_this_project-8466FF?style=for-the-badge&logo=buymeacoffee&logoColor=white)](https://buymeacoffee.com/theghostonline) [![Ko-fi](https://img.shields.io/badge/Ko--fi-8466FF?style=for-the-badge&logo=kofi&logoColor=white)](https://ko-fi.com/theghostonline) [![Discord](https://img.shields.io/badge/Discord-%23gran--turismo--7-8466FF?style=for-the-badge&logo=discord&logoColor=white)](https://discord.gg/hwn2TdJQgK)

Gran Turismo 7 online on a jailbroken PS5, with no PC needed.
One payload patches the game and runs the online side on the console itself.

You get signed in, your career saves to the PS5 and the online menus work.
Racing other people isn't there yet, multiplayer is a work in progress.

## What works

Tested on a PS5 on firmware 13.60 with game version 1.710 (EU):

- Signs in online, no error codes
- Online career: progress saves to the PS5 and is still there after you
  restart the game
- News loads
- Used car and legend car dealerships (see [Dealerships](#dealerships))
- The Lobby menu opens
- Runs with the PC switched off

Also tested on firmware 12.40 with game version 1.670 (EU): signs in online,
the online career saves to the PS5, and the used car dealership loads. And a
tester confirmed the US version (`PPSA01317`, 1.710) on a PS5 Pro on 13.60.

Not tested on a console yet: the [Showcase](#showcase).

## What doesn't work yet

- Multiplayer: the Lobby opens, but you can't create rooms, join Sport mode
  or race other people yet. It's a work in progress.
- Weekly challenges are empty. They come from Polyphony's servers, which
  turn the console away.
- Leaderboards and friends are empty, you're the only player on your server.
- The Showcase only has what you share yourself, it's your own server.
- Your offline patch career doesn't carry over. Online starts a fresh career.

## How it works

```
Gran Turismo 7  ->  gt7-server payload (on the PS5)
```

The payload patches the running game in memory so it talks to `127.0.0.1`
instead of Polyphony's servers, keeps the PSN checks happy offline, and answers
every request itself. Nothing on disk is changed.

## Requirements

- A jailbroken PS5 that loads payloads (tested with Payload Manager 0.6.1 on 13.60,
  and with elfldr on 12.40)
- Gran Turismo 7 version 01.710.000 (EU `PPSA01316` or US `PPSA01317`),
  01.700.000 (US), or 01.690.000 or 01.670.000 (EU). 1.700 and 1.690 aren't
  confirmed to sign in yet
- Firmware 5.50 to 14.42. It's only been tested on the ones named above, and the server file up to
  0.2.3 doesn't start on 14.xx
- Using the offline patch in ps-patch-system? Turn its Offline mode off before
  you start the game. Both patch the same part of the game, so they can't run
  together.

## Install

Grab `GT7-PS5-PPSA99495.zip` and `gt7-server-0.2.5.elf` from the
[latest release](https://github.com/theghostonline1/GT7-PS5/releases/latest).

1. **Back up your saves.** Copy your GT7 save data somewhere safe first.
2. **Install the app.** Unzip `GT7-PS5-PPSA99495.zip` into `/data/homebrew` and mount it like
   your other folder apps. It shows up in the Media tab as Gran Turismo 7 Online.
3. **Add the .elf to Payload Manager.** Upload it in Payload Manager's web page (it goes to
   `local/gt7-server`).
4. **Open the app and press Start the server.** Turn on Start with the console in Settings
   and it's there after every reboot.
5. **Start the game.** Press Start the game in the app, or start Gran Turismo 7 yourself once
   the app says Ready for the game. It signs in by itself.

The app is a Media app, so it opens over the game without closing it. It shows what the server sees, and Report sends me the logs when something's wrong. If your game version isn't supported yet, the app says so, and a report
with your game's files is how it gets added.

No Payload Manager? Load `gt7-server-0.2.5.elf` with any loader (elfldr on port 9021 works)
before you start the game.

## Dealerships

The used car and legend car dealers work out of the box. The payload has the
game's own dealer list from October 2026 built in, with every car in stock.

If you've played with the offline patch for ps-patch-system, its bigger list
(`/data/gt7offline/shop_catalog_1710.json`) is used instead. You can also put
your own list (same format) in `/data/gt7-server/shop_catalog.json`, that one
wins. Each day the dealers show a different mix of cars from the list.

## Showcase

Share a livery, decal, helmet, suit, photo or replay like you normally would
and it shows up in the Showcase: Recent, Trending, search, your own library
and favorites. Likes work too. Everything you share stays on the PS5 in
`/data/gt7-server/ugc/`.

This part is new and hasn't been tested on a console yet. If sharing fails,
[open an issue](https://github.com/theghostonline1/GT7-PS5/issues) with
`/data/gt7-server/server.log` attached.

## Your save

Your online career is saved on the PS5 in `/data/gt7-server/save/`. Back up
that folder (and `ugc/` next to it) before you update.

## Troubleshooting

- Open the app. The Server tab names what's wrong, and Report sends everything I need to fix
  it. Status is at [theghostonline.dev/srv](https://theghostonline.dev/srv).
- The Server tab says Not signed in? Close the game and start it again. If it
  stays like that, send a report. The error code is in it.
- The Server tab says your PS5 couldn't open the game, or didn't start it? The
  PS5 gave up before Gran Turismo 7 was running, so the server isn't the cause. Get the
  game to start from the home screen first.
- `http://<ps5-ip>:8077/healthz` shows the payload version and whether the
  game is patched.
- Payload log: `/data/gt7-server/server.log` on the PS5.
- The game crashed right after you started it? The server could cause that up to
  0.2.3, so update the app and the .elf. If it still happens, start the game again
  and send a report from the app.
- Still stuck? [Open an issue](https://github.com/theghostonline1/GT7-PS5/issues)
  with your firmware and game version.

## Other firmware and game versions

Each Gran Turismo 7 build needs its own patch table, so a version other than
01.710.000, 01.700.000, 01.690.000 or 01.670.000 won't patch yet. To get yours added, start the game
and send a report from the app while it's open. Leave The game's eboot.bin switched on in the list,
that's the file I need. Please don't post game files in a public channel or an issue.

## Building

```sh
make -C server                         # the payload
make -C server test                    # game starts on a simulated console and the online API, on your computer
scripts/package-console.sh <version>   # a release: the payload and the source zip, in dist/
```

It needs [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) with jansson. For firmware 14.xx it has to be newer than
v0.50; `scripts/check-firmware.py` says which firmwares a payload starts on.

The app in `app/gt7-server` runs on [PS5 React](https://github.com/half144/ps5-react).
`scripts/get-ps5-react.sh` fetches it and applies `app/ps5-react.patch`, then
`npm run build -- --app-dir ../app/gt7-server` from `ps5-react` builds it.

## Support

If it brought your Gran Turismo 7 online, you can buy me a coffee.

<a href="https://buymeacoffee.com/theghostonline"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-violet.png" alt="Buy Me a Coffee" height="50"></a> <a href="https://ko-fi.com/theghostonline"><img src="https://raw.githubusercontent.com/theghostonline1/.github/main/assets/kofi-button.png" alt="Support on Ko-fi" height="50"></a>

Can't donate? A star or a bug report with your firmware and game version helps too.
Every release gets posted on Discord, and it's the quickest place to get help: [#gran-turismo-7](https://discord.gg/hwn2TdJQgK).

## License

AGPL-3.0, see [LICENSE](LICENSE). The full source code of the payload is
`gt7-ps5-src-<version>.zip` on every release page.

## Disclaimer

A preservation project for people who own the game. Not affiliated with
Polyphony Digital or Sony. No game files are included, apart from the
dealership list the payload has built in.
