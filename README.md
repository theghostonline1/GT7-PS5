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
- Gran Turismo 7 version 01.710.000 (EU `PPSA01316` or US `PPSA01317`), or
  01.670.000 (EU)
- Using the offline patch in ps-patch-system? Turn its Offline mode off before
  you start the game. Both patch the same part of the game, so they can't run
  together.

## Install

Grab `gt7-server-0.1.3.elf` from the [latest release](https://theghostonline.dev/theghostonline/GT7-PS5/releases/latest).

1. **Back up your saves.** Copy your GT7 save data somewhere safe first.
2. **Load the payload.** Load it with Payload Manager, or send it to an elfldr
   on port 9021.
3. **Optional:** add `local/gt7-server` to Payload Manager's autoload list so
   it starts on every boot.
4. **Start Gran Turismo 7.** You'll get a notification once the game is
   patched, then it signs in by itself.

No config file is needed.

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
[open an issue](https://theghostonline.dev/theghostonline/GT7-PS5/issues) with
`/data/gt7-server/server.log` attached.

## Your save

Your online career is saved on the PS5 in `/data/gt7-server/save/`. Back up
that folder (and `ugc/` next to it) before you update.

## Troubleshooting

- `http://<ps5-ip>:8077/healthz` shows the payload version and whether the
  game is patched.
- Payload log: `/data/gt7-server/server.log` on the PS5.
- The game crashed with CE-108255-1 right after it was patched? Start it again.
  On 1.670 this happens on some starts; the next start has always worked.
- Still stuck? [Open an issue](https://theghostonline.dev/theghostonline/GT7-PS5/issues)
  with your firmware and game version.

## Other firmware and game versions

Each Gran Turismo 7 build needs its own patch table, so a version other than
01.710.000 or 01.670.000 won't patch yet. To get yours added, send me two files
from your dump of it: the decrypted `eboot.bin` and `sce_sys/param.json`. Send
them to me in a DM on Discord, not in a public channel or an issue.

## Building

```sh
make -C server                         # payload: ps5-payload-sdk v0.43+ with jansson
scripts/package-console.sh <version>   # the payload and the source zip, in dist/
```

## Support

If it brought your Gran Turismo 7 online, you can buy me a coffee.

<a href="https://buymeacoffee.com/theghostonline"><img src="https://cdn.buymeacoffee.com/buttons/v2/default-violet.png" alt="Buy Me a Coffee" height="50"></a> <a href="https://ko-fi.com/theghostonline"><img src="https://theghostonline.dev/assets/img/kofi-button.png" alt="Support on Ko-fi" height="50"></a>

Can't donate? A star or a bug report with your firmware and game version helps too.
Every release gets posted on Discord, and it's the quickest place to get help: [#gran-turismo-7](https://discord.gg/hwn2TdJQgK).

## License

AGPL-3.0, see [LICENSE](LICENSE). The full source code of the payload is
`gt7-ps5-src-<version>.zip` on every release page.

## Disclaimer

A preservation project for people who own the game. Not affiliated with
Polyphony Digital or Sony. No game files are included, apart from the
dealership list the payload has built in.
