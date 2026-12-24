# minecraft-badlion

A client-side cosmetic unlock for **Badlion Client** — a native JVMTI agent that
unlocks every cosmetic in your own game, and saves what you equip (and how you
configure it) across restarts.

Unlike the other Prometheus patches (Lunar, Essential, LabyMod, PolyPlus, Dawn),
this is **not** a Mixin patch loaded by the generic loader. Badlion has no mod
loader, ships ProGuard-obfuscated classes encrypted on disk, builds its Java
command line in native code, and tamper-checks for `-javaagent` at startup. So
the unlock is a standalone, Windows-first **native agent** injected through
`JAVA_TOOL_OPTIONS`. Everything it does is local to your own game — nothing extra
is sent to Badlion's servers, and (as with every Prometheus patch) the cosmetics
are client-side only: other players don't see them.

> Verified on Badlion Client **v4.4.4 PRODUCTION4** (Minecraft **1.21.10**), which
> runs on Badlion's bundled **JDK 21**. Windows x64.

## How it works

Badlion decides cosmetic ownership client-side through JNI **native** methods on
`net.badlion.client.Wrapper`, each returning a JSON `String`:

| Native method | Role |
| --- | --- |
| `getAvailableCosmetics(String)` | your owned/available list (server-fetched) |
| `getStoreItems()` | the full catalog (`{"cosmetics":[...]}`, no lock flags) |
| `enableCosmetic` / `enableCosmeticsBulk` | equip (server round-trip) |
| `disableCosmetic` / `disableCosmeticBulk` | unequip |
| `updateCosmetic(String)` | change a cosmetic's settings |

The agent uses the JVMTI **`NativeMethodBind`** event to redirect these at their
JNI boundary — *after* TLS, decryption and parsing — so there's no network, no
certificate, no cert-pinning to defeat, and no `-javaagent` (which Badlion kills).

- **`getAvailableCosmetics`** is rewritten to return the full `getStoreItems`
  catalog merged with your genuinely-owned items ⇒ every cosmetic shows owned.
- **`enableCosmetic`/`Bulk`** are forced to succeed so anything is equippable.
- Equipped state is saved to `equipped.txt`, keyed by **(id, type)** — a
  cosmeticId is only unique *within* a type — and re-applied at login via each
  item's `"active":true` flag, one active per type.
- **Settings** (`updateCosmetic` args) are saved per id/type and injected into the
  login data. Badlion reads them back from the item's `globalData` (e.g. a cape's
  `cloakRenderType`/`shoulders`) and, for some types, from `cosmeticData` (e.g. a
  pet's `petData`), so the agent injects the saved `extra_data` into **both**.

## The reverse-engineering journey

This repo exists because the investigation turned up a lot that isn't obvious.
The condensed findings:

1. **The tamper check keys on the literal `-javaagent`.** Launching with a
   `-javaagent` makes Badlion's native launcher fast-fail the JVM at startup
   (exit `0xC0000409`, log `[GC|S::Suicide] .dll told mc to terminate`). Plain
   `-D` system properties and `-Xbootclasspath/a:` pass fine. BAC (Badlion
   Anti-Cheat) was shut down 2023-06-19, so this is purely a client tamper check.
2. **`--patch-module` / `--add-opens` can't be delivered via env.**
   `JAVA_TOOL_OPTIONS`/`_JAVA_OPTIONS` carry only VM-init options; launcher
   options are rejected with *"Unrecognized option"*. Only true `-X*`/`-agent*`
   options pass.
3. **Native JVMTI agents (`-agentpath`) survive the tamper check** — proven with
   the JDK's own `jdwp.dll`. This is the way in.
4. **Classes are decrypted below JVMTI.** A `ClassFileLoadHook` only ever sees the
   on-disk ciphertext (fake `CAFEBABE 0000 0034` header, scrambled constant
   pool); Badlion decrypts inside HotSpot's class parser, *after* the hook.
   `RetransformClasses` replays the cached ciphertext too. The only way to recover
   plaintext is to query the **live parsed klass** via `GetConstantPool` +
   `GetBytecodes` — which `tools/bldump3.c` does, dumping decompilable bytecode.
5. **Ownership is a native JSON string**, so hooking the method (not a MITM proxy)
   is the clean cut point — downstream of Badlion's native TLS/pinning.
6. **`updateCosmetic` is editor-context-bound** (`cosmetic:-1` = "the cosmetic open
   in the settings editor"), so replaying it headless is a no-op; settings have to
   be injected into the login data instead.

Full detail lives in the Prometheus project memory; this README is the summary.

## Features

- Unlocks the **full** cosmetic catalog — every cosmetic the client can render
  (~1,470 ids), not just the purchasable subset `getStoreItems` serves (~421).
  The agent builds this in-process from the game's own
  `blc/cosmetics/cosmetics.json` on the first call, so there is **no offline prep
  step** and the catalog is always current (`tools/build_fullcatalog.py` remains
  as the offline reference).
- Equipped cosmetics persist across restarts, one active per type.
- Per-cosmetic settings (cloak render type/shoulders, shield position/height,
  mask/bandana position, eyes height/colour, pet data, …) persist, handled
  generically via `globalData` + `cosmeticData` injection.
- **Every cosmetic's data dumped** to `dumps/<TYPE>/<ID>.json`, one file per
  cosmetic (every type, not just the unlocked ones), the same way the Essential
  patch does — handy for seeing what the client knows about each cosmetic.

## Build

Needs MSVC (cl.exe) and Badlion's bundled JDK 21 headers.

```powershell
./build.ps1          # produces blunlock.dll
```

## Use

Fully quit Lunar, then run:

```bat
launch.bat           :: updates the DLL, then starts Lunar's launcher
```

`launch.bat` downloads the latest `blunlock.dll` from this repo's GitHub
Releases, caches it, sets `JAVA_TOOL_OPTIONS`, and starts Lunar — so it
self-updates on every launch, like the prometheus-minecraft loader. Then launch
Badlion from the Lunar GUI. To run a locally built DLL instead (development),
set `BLUNLOCK_DLL` to its path, which skips the download.

### Where files are stored

Everything the agent keeps lives in the shared Prometheus folder under
`badlion/` — on Windows `%APPDATA%\.minecraft\prometheus\badlion`, the same base
the other Prometheus patches use (override it with `PROMETHEUS_FOLDER`):

| Path | What it holds |
| --- | --- |
| `badlion/equipped.txt`           | the equipped cosmetics, one active per type |
| `badlion/settings/*.json`        | per-cosmetic saved settings, keyed by (id, type) |
| `badlion/dumps/<TYPE>/<ID>.json` | every cosmetic the client has sent you |
| `badlion/bin/blunlock.dll`       | the cached agent `launch.bat` downloaded |
| `badlion/_unlock.log`            | what the agent did |

## Tools (`tools/`)

- **`bldump3.c`** — read-only JVMTI agent that reconstitutes decrypted
  `net.badlion.*` classes from the live klass (`GetConstantPool`/`GetBytecodes`)
  into a self-describing `.dump` per class.
- **`blhook2.c`** — `NativeMethodBind` capture agent: logs the inputs/outputs of
  the cosmetic native methods (how the schemas were learned).
- **`blperm.c`** — smaller capture agent for `getWebPermissions` (how the
  Premium+ permission format was learned).
- **`parse_dump.py`** — parses a `.dump` (class, fields, methods, constant pool).
- **`disasm.py`** — JVM bytecode disassembler with constant-pool resolution.
- **`merge_mirror.py`** — Python reference for the catalog-merge / injection logic,
  used to validate the C implementation.
- **`build_fullcatalog.py`** — offline reference for the catalog build (the agent
  now does this in-process; the script is kept for inspection / regeneration).

## Limitations

- **Windows x64 only** (the agent is native). Linux/macOS would need their own
  builds (`LD_PRELOAD`-style / hardened-runtime caveats on macOS).
- **Client-side only** — other players do not see these cosmetics.
- The **store** shows empty once everything is owned (it only lists unowned items).
- The **boots** category stays empty — `getStoreItems` serves no boots to unlock.
- Fragile by nature: a Badlion update that renames these native methods or changes
  the JSON shape will break it. The agent degrades quietly (no crash) when a hook
  can't bind.

## Scope

Cosmetics only, client-side, on your own machine. No anti-cheat is bypassed (BAC is
dead); the one thing worked around is a client-side tamper check on `-javaagent`.
