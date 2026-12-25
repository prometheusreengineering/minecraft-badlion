# minecraft-badlion

A [Prometheus](https://github.com/prometheusreengineering/prometheus-minecraft) patch for Badlion Client that unlocks
every cosmetic in your game and saves what you equip. Unlike the other patches it's not a Mixin loaded by the generic
loader — Badlion has no mod loader, so this is a standalone native agent you launch with a script.

[![Download Count](https://img.shields.io/github/downloads/prometheusreengineering/minecraft-badlion/total?style=for-the-badge)](https://github.com/prometheusreengineering/minecraft-badlion/releases/)
[![Discord](https://img.shields.io/discord/1197794960985043034?style=for-the-badge&label=Discord&color=rgb(88%2C%20101%2C%20242)%20)](https://discord.gg/BFDWmPfmXg)
[![Unit tests](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2Fprometheusreengineering%2Fminecraft-badlion%2Fbadges%2Funit-tests.json&style=for-the-badge)](https://github.com/prometheusreengineering/minecraft-badlion/actions/workflows/tests.yml)
[![Coverage](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2Fprometheusreengineering%2Fminecraft-badlion%2Fbadges%2Fcoverage.json&style=for-the-badge)](https://github.com/prometheusreengineering/minecraft-badlion/actions/workflows/tests.yml)

## Compatibility

| Client         | Minecraft | Platform    |
|:---------------|:----------|:------------|
| Badlion Client | 1.21.10   | Windows x64 |

Verified on Badlion Client **v4.4.4 PRODUCTION4** (Minecraft **1.21.10**), on Badlion's bundled JDK 21. The agent is
native, so Linux and macOS would need their own builds.

> [!IMPORTANT]
> This isn't installed by the Prometheus loader. Run [`launch.bat`](launch.bat) instead of Lunar's own launcher: it
> downloads the latest agent from this repo's releases, caches it, and starts Lunar with it attached, updating itself on
> every launch. See [Use](#use).

## Features

- **Every cosmetic unlocked**, so you can equip anything the client can render — the full catalog (~1,470 ids), built
  in your game from Badlion's own cosmetic data, not just the ~421 the store offers.
- **What you equip is kept**: equipped cosmetics (one active per type) and their settings (cloak render type, shield
  and eyes height, bandana position, pet data, …) are saved on this computer and come back after a restart.
- **Premium+ features**, such as the AFK emote.
- **Every cosmetic's data dumped** to `dumps/<TYPE>/<ID>.json`, one file per cosmetic, if you want to look inside.
- **Safe across Badlion updates**: if an update renames a method or changes a shape the agent hooks, it degrades
  quietly instead of crashing your game.

> [!NOTE]
> Everything is unlocked in your game only. Badlion's servers never see what you equip, so other players don't either.

## Use

Fully quit Lunar, then run:

```bat
launch.bat
```

It downloads the latest `blunlock.dll` from this repo's [releases](https://github.com/prometheusreengineering/minecraft-badlion/releases/latest),
caches it, sets `JAVA_TOOL_OPTIONS`, and starts Lunar's launcher. Then start Badlion from the Lunar GUI. It
self-updates on every launch, falls back to the cached DLL when offline, and runs a locally built DLL instead if you
set `BLUNLOCK_DLL` to its path. To build one, see [CONTRIBUTING.md](CONTRIBUTING.md#building).

## Files

The agent keeps its files in the shared Prometheus folder, under `badlion/`:

| OS      | Folder                                      |
|:--------|---------------------------------------------|
| Windows | `%APPDATA%\.minecraft\prometheus\badlion`   |

To use another base folder, set the `PROMETHEUS_FOLDER` environment variable. Inside it:

| File                         | What it holds                                             |
|:-----------------------------|-----------------------------------------------------------|
| `equipped.txt`               | The equipped cosmetics, one active per type.              |
| `settings/*.json`            | Per-cosmetic settings, keyed by (id, type).               |
| `dumps/<TYPE>/<ID>.json`     | Every cosmetic the client has sent you.                   |
| `bin/blunlock.dll`           | The cached agent `launch.bat` downloaded.                 |
| `_unlock.log`                | What the agent did. Attach it to bug reports.             |

## Limitations

- **Windows x64 only** — the agent is native.
- **Client-side only** — other players don't see these cosmetics.
- The **store** shows empty once everything is owned (it only lists unowned items), and the **boots** category stays
  empty (the catalog serves no boots).
- Two render-code effects don't apply: **nametag border/icon style** and the one **"Glowing Eyes"** cosmetic. See
  [JOURNEY.md](JOURNEY.md#the-two-holdouts).

## How it's built

How the agent works, how to build and run it, and the reverse-engineering tools are in
[CONTRIBUTING.md](CONTRIBUTING.md). The story of how the unlock was found is in [JOURNEY.md](JOURNEY.md).

## Disclaimer

This project is intended for educational purposes only. We are not responsible for any damage caused by this project.

Prometheus is not affiliated with or endorsed by Badlion or its developers. Badlion Client and its cosmetics belong to
their owners. Using Prometheus may go against Badlion Client's terms of service: you use it at your own risk, including
to your Badlion Client account.

## License

AGPL-3.0-or-later © Prometheus Reengineering
