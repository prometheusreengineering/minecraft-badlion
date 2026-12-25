# Contributing

Want help contributing? Join the [Discord](https://discord.gg/BFDWmPfmXg)!

## Code Contributions

Badlion Client has no mod loader, ships ProGuard-obfuscated classes that are
encrypted on disk, builds its Java command line in native code, and tamper-checks
for `-javaagent` at startup. So unlike the other Prometheus patches, this isn't a
Mixin patch loaded by the generic loader — it's a standalone, Windows-first
**native JVMTI agent** ([`src/blunlock.c`](src/blunlock.c)) injected through
`JAVA_TOOL_OPTIONS`. It doesn't touch the game's bytecode; it intercepts the
handful of **native** methods on `net.badlion.client.Wrapper` that decide
cosmetic ownership, using the JVMTI `NativeMethodBind` event to point each one at
a replacement C function. [JOURNEY.md](JOURNEY.md) is how that approach was found.

Please use [Conventional Commits](https://www.conventionalcommits.org/en/v1.0.0/) in your pull request titles.

### How it works

Badlion decides cosmetic ownership client-side through JNI **native** methods on
`net.badlion.client.Wrapper`, each returning a JSON `String`:

| Native method | Role |
| --- | --- |
| `getAvailableCosmetics(String)` | your owned/available list (server-fetched) |
| `getStoreItems()` | the purchasable catalog (`{"cosmetics":[...]}`, no lock flags) |
| `enableCosmetic` / `enableCosmeticsBulk` | equip (server round-trip) |
| `disableCosmetic` / `disableCosmeticBulk` | unequip |
| `updateCosmetic(String)` | change a cosmetic's settings |
| `getWebPermissions()` | the account's permission strings |

The agent redirects these at their JNI boundary with `NativeMethodBind` —
*after* TLS, decryption and parsing — so there's no network, no certificate and
no cert-pinning to defeat, and no `-javaagent` (which Badlion kills).

- **`getStoreItems`** and **`getAvailableCosmetics`** are rewritten to return the
  full catalog merged with your genuinely-owned items, so every cosmetic shows
  owned. The client only applies a cosmetic's saved settings for items it
  *registered* from `getStoreItems`, so the full catalog is injected into both.
- The full catalog (~1,470 ids, more than the ~421 the store serves) is built
  in-process from the game's own `blc/cosmetics/cosmetics.json`, read through the
  `Wrapper`'s class loader, so there's no offline prep step.
- **`enableCosmetic`/`Bulk`** are forced to succeed so anything is equippable;
  equipped state is saved to `equipped.txt`, keyed by **(id, type)** — a
  cosmeticId is only unique *within* a type — and re-applied at login via each
  item's `"active":true` flag, one active per type.
- **`updateCosmetic`** settings are saved per (id, type) and injected back into
  the login data, into both the item's `globalData` and `cosmeticData`. It must
  **not** pass through to the server, which rejects the edit and makes the client
  revert.
- **`getWebPermissions`** gets the Premium+ permission strings added.
- Every cosmetic the catalog build sees is dumped to `dumps/<TYPE>/<ID>.json`.

### Building

You need MSVC (`cl.exe`) and the JDK 21 headers (`jvmti.h`, `jni.h`). Any JDK 21
works; `build.ps1` defaults to the one Badlion bundles at
`%APPDATA%\Badlion Client\Data\jdk-21.0.2`.

```powershell
./build.ps1                       # -> blunlock.dll
./build.ps1 -Jdk <jdk> -Out <dll> # override the JDK headers / output path
```

`build.ps1` uses `cl.exe` if it's already on `PATH` (a Developer prompt, or CI's
MSVC setup), otherwise it finds Visual Studio with `vswhere` and loads
`vcvars64.bat`.

### Testing

```powershell
./test.ps1                                  # needs MSVC and a JDK 21, like the build
./test.ps1 -Coverage -Llvm <llvm>\bin       # measured with clang instead
```

It runs, in well under a minute:

- **Unit tests** (`tests/unit`) of the agent's C functions: the JSON scanning, the equipped set, settings, the catalog
  and the merged answers. They're built with AddressSanitizer, so a write past a buffer fails them.
- **The agent in a real JVM** (`tests/agent`): `blunlock.dll`, loaded through `JAVA_TOOL_OPTIONS` as in the game,
  against a fake `net.badlion.client.Wrapper` whose native methods ask a fake server. Each scenario is one launch: a
  first one that equips and sets things, a second one that has to restore them, a server that refuses or throws, a
  client without `cosmetics.json` or without the fields the agent expects, and one without the agent, to prove the
  fake says no on its own. The JVM runs with `-Xcheck:jni`, and a misused JNI call fails the test.

Results are in `tests/out`. CI runs both on every pull request; the Tests and Coverage checks show the results.

The fake can't tell you that Badlion still has these methods and shapes, and CI can't start the real client: its
classes only decrypt under Badlion's own launcher, signed in to an account. So before a release, and after a Badlion
update, check it on your machine:

```powershell
./build.ps1
./check-game.ps1   # starts Lunar with your build; start Badlion from it
```

It reads `_unlock.log` while the game starts and says whether the agent hooked the client, built the catalog and
restored what you wore. Whether a cosmetic looks right is still yours to see.

### Running it in game

Fully quit Lunar first, so the whole chain (Lunar → Badlion launcher → `javaw`)
inherits `JAVA_TOOL_OPTIONS`. Then:

- **Released DLL:** run [`launch.bat`](launch.bat). It downloads the latest
  `blunlock.dll` from this repo's GitHub Releases, caches it, attaches it, and
  starts Lunar — self-updating on every launch.
- **Your local build:** set `BLUNLOCK_DLL` to the DLL `build.ps1` produced and
  run `launch.bat`; it uses that and skips the download. Or set
  `JAVA_TOOL_OPTIONS=-agentpath:<dll>` yourself and start Lunar.

Then launch Badlion from the Lunar GUI. The agent logs to `_unlock.log` in its
data folder (`%APPDATA%\.minecraft\prometheus\badlion`).

### Agent rules

The details are in [CLAUDE.md](CLAUDE.md); the rules that matter most:

- **Hook only the native methods on `net.badlion.client.Wrapper`.** The client is
  obfuscated and its class names change between builds; where a comment names a
  game class it uses the obfuscated name as a label from the dumps, never
  hardcoded in a lookup. Find structure at runtime, don't name obfuscated classes.
- **Degrade quietly.** If a method can't be bound or the JSON shape changed, log
  it and carry on — never crash the game.
- **Build the response the client expects, locally.** The server never sees these
  calls, so the agent's files are the only source of truth across restarts;
  `updateCosmetic` in particular must never reach the server.
- **Native C, Windows x64, no Java runtime dependency** beyond standard JNI/JVMTI.

### Tools (`tools/`)

Read-only agents and scripts used to reverse-engineer the client; not part of the
shipped DLL.

- **`bldump3.c`** — JVMTI agent that reconstitutes decrypted `net.badlion.*`
  classes from the live klass (`GetConstantPool`/`GetBytecodes`) into a
  self-describing `.dump` per class.
- **`blhook2.c`** — `NativeMethodBind` capture agent: logs the inputs/outputs of
  the cosmetic native methods (how the schemas were learned).
- **`blperm.c`** — smaller capture agent for `getWebPermissions`.
- **`parse_dump.py`** — parses a `.dump` (class, fields, methods, constant pool).
- **`disasm.py`** — JVM bytecode disassembler with constant-pool resolution
  (imports `parse_dump.py`; run it from `tools/`, not with `python -I`).
- **`merge_mirror.py`** — Python reference for the catalog-merge / injection logic.
- **`build_fullcatalog.py`** — offline reference for the catalog build (the agent
  does this in-process now; kept for inspection / regeneration).

### Releasing

Write the release notes in `.github/release-notes/v<version>.md` (in [the pattern every release follows](https://github.com/prometheusreengineering/.github/blob/main/RELEASE_NOTES.md)),
run `./check-game.ps1`, commit, then push a tag like `v1.1.0`. The release workflow builds
`blunlock.dll` on a Windows runner against a Temurin JDK, tests it and creates the GitHub
release with the DLL attached and those notes (GitHub's generated ones if the
file is missing). `launch.bat` takes the latest release's `blunlock.dll`, so a
release has exactly that one asset, named `blunlock.dll`.

### AI

The use of AI-generated code is allowed so long as
 - It is used alongside human-generated code (fully vibe-coded PRs are not allowed)
 - You are the one creating and discussing the PR. We do not want to talk to your agent.
 - You are able to explain the code your agent has written as if you wrote it.
