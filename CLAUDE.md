# CLAUDE.md

Prometheus patch for Badlion Client: a native JVMTI agent that unlocks every cosmetic client-side and saves what the player equips to disk. Unlike the other Prometheus patches it is not a Mixin patch — Badlion has no mod loader, encrypts its own classes on disk, builds its command line in native code, and tamper-checks for `-javaagent` — so the unlock is a standalone Windows DLL injected through `JAVA_TOOL_OPTIONS`. Read [CONTRIBUTING.md](CONTRIBUTING.md) for the hook design, commit style (Conventional Commits) and the project's AI policy, and [JOURNEY.md](JOURNEY.md) for how the approach was found.

## Layout

- **`src/blunlock.c`** is the whole shipped agent; there is no build system beyond [`build.ps1`](build.ps1) (MSVC `cl /LD`; `msvc.ps1` finds the compiler for it and `test.ps1`). It exports `Agent_OnLoad`, arms the JVMTI `NativeMethodBind` event, and from `OnBind` redirects the native methods of `net.badlion.client.Wrapper` to replacement C functions (`h_*`). It matches those methods by **method name only** (`getAvailableCosmetics`, `getStoreItems`, `enableCosmetic`, `disableCosmetic`, `enableCosmeticsBulk`, `disableCosmeticBulk`, `updateCosmetic`, `getWebPermissions`), never by the obfuscated class name, so a rename of `Wrapper` doesn't matter. Any native method it doesn't recognise is left alone.
- **`tools/`** holds the read-only reverse-engineering agents and scripts (`bldump3.c`, `blhook2.c`, `blperm.c`, `parse_dump.py`, `disasm.py`, `merge_mirror.py`, `build_fullcatalog.py`), documented in [CONTRIBUTING.md](CONTRIBUTING.md#tools-tools). They are not part of the DLL.
- **`tests/`**, run by [`test.ps1`](test.ps1), and [`check-game.ps1`](check-game.ps1): see [Building / checking](#building--checking).
- **`launch.bat`** is the player's launcher: it downloads the latest `blunlock.dll` from GitHub Releases, caches it under the data folder's `bin/`, and starts Lunar with `JAVA_TOOL_OPTIONS=-agentpath:<dll>`. `BLUNLOCK_DLL` overrides it with a local build.

## State on disk

`resolve_data_dir` picks the data folder: an explicit `-agentpath` option (development), else `<PROMETHEUS_FOLDER>\badlion`, else `%APPDATA%\.minecraft\prometheus\badlion` — the shared Prometheus folder's `badlion` subfolder, like the other patches. `make_dirs` (a `mkdir -p`) creates it. Everything lives there:

- `equipped.txt`: the equipped set, keyed by **(id, type)** — a cosmeticId is only unique within a type — one active per type, re-applied at login via each item's `"active":true` flag.
- `settings/<key>.json`: the raw `updateCosmetic` argument per cosmetic. `settings_key` keys by (id, type); never let one type's settings overwrite another's.
- `dumps/<TYPE>/<ID>.json`: one file per cosmetic (every type, not just unlocked ones), written verbatim and skip-if-unchanged during the catalog build, mirroring minecraft-essential's `dumps/`.
- `bin/blunlock.dll`: the agent `launch.bat` cached. `_unlock.log`: the agent's log (`logmsg`).
- `catalog.json`, `fullcatalog.json`, `fullstore.json`: optional pre-built fallbacks, read at startup; superseded by the in-process build. `real_latest.json`: a capture of the real store response, for debugging.

## How unlocking works (non-obvious)

- Badlion decides ownership client-side in **native** methods on `Wrapper`, each returning a JSON `String`. The agent hooks them at the JNI boundary, **after** Badlion's TLS, decryption and parsing, and returns its own JSON — so the request never reaches the server and there is no certificate or pinning to defeat. The hooks return synchronously; there is no RPC-callback indirection like Lunar's.
- `getStoreItems` serves ~421 purchasable cosmetics; the client can render ~1,470. The full list is in the game's own `blc/cosmetics/cosmetics.json` inside the sharded data jars. `ensure_catalogs` (once, on the first `getStoreItems`/`getAvailableCosmetics`, on a game thread) reads it with `read_game_resource`: JNI only, through the `Wrapper`'s own class loader (`getClassLoader().getResourceAsStream(...).readAllBytes()`), no obfuscated names. `build_catalogs_from_json` turns it into the two catalogs.
- The client only applies a cosmetic's saved settings for items it **registered from `getStoreItems`**, so the full catalog is injected into *both* `getStoreItems` and `getAvailableCosmetics`. Only "safe" cosmetic types (`type_is_safe`) go into the catalogs; the dumps cover every type.
- `getAvailableCosmetics` returns the full catalog merged with genuinely-owned items, with the equipped item of each type marked `active` and its saved settings injected into **both** `globalData` and `cosmeticData` (different types read them from different places, e.g. a cape's `cloakRenderType` vs a pet's `petData`).
- `enableCosmetic`/`Bulk` record the equip and return success; `disableCosmetic` is type-level (`{"cosmeticType":"MASK"}`, no id). `updateCosmetic` saves the setting locally and returns success — it must **not** pass through, because the server rejects premium edits and the client then reverts. So the agent's files are the only source of truth across restarts.
- `grant_premium` (JNI, from `h_getAvail`) flips the `premium` field and adds the Premium+ permission strings; `getWebPermissions` adds them too. This unlocks Premium+ features such as the AFK emote.
- **Two holdouts** no data injection can reach: nametag border/icon style (applied only by a server-push refresh that never re-reads `globalData`) and the one `glow:true` "Glowing Eyes" cosmetic (skipped by an async shader render-part; the data jars are integrity-checked, so editing the flag on disk is reverted). See [JOURNEY.md](JOURNEY.md#the-two-holdouts). Don't re-attempt these without a new render-code lever.

## Agent rules

- **Hook native methods by name, never name obfuscated classes.** `net.badlion.*` is ProGuard-obfuscated and its names change between builds; comments use the obfuscated names as labels from the dumps only. Where you need a game class or resource, reach it by structure or through the class loader at runtime (as `read_game_resource` does), not by a hardcoded name.
- **Never crash the game.** Guard every JNI call with `ExceptionCheck`/`ExceptionClear`, null-check everything, and log-and-continue when a method can't bind or a shape changed. The agent degrades to "that feature stays locked", never to a crash.
- **The agent's files are the source of truth.** The server never sees these calls, so persist on every change and restore at login.
- **Plain C, Windows x64, standard JNI/JVMTI only.** No `-javaagent` (tamper-killed) and no launcher options (undeliverable through the environment).

## Reading the client's code

Badlion's classes are encrypted on disk and decrypted below JVMTI, so a `ClassFileLoadHook` only sees ciphertext. The only way to plaintext is to query the live parsed klass: `tools/bldump3.c` is a query-only JVMTI agent (`GetConstantPool` + `GetBytecodes` + `GetClassMethods`/`GetClassFields`) that dumps each loaded `net/badlion/*` class to a self-describing `.dump`. `tools/parse_dump.py` parses it and `tools/disasm.py` disassembles the bytecode (run it from `tools/`, not with `python -I`, since it imports `parse_dump`). Classes stay ProGuard-obfuscated. [JOURNEY.md](JOURNEY.md) explains why the other routes (ClassFileLoadHook, RetransformClasses, jar editing) all fail.

## Building / checking

- `./build.ps1` compiles `src/blunlock.c` to `blunlock.dll` with MSVC against JDK 21 headers (`jvmti.h`, `jni.h`). It uses `cl.exe` if on `PATH`, else finds Visual Studio with `vswhere`. `-Jdk` overrides the header path (default: Badlion's bundled JDK); `-Out` the output. Any JDK 21's headers work — CI builds against a Temurin JDK.
- **Releasing:** push a tag `v*.*.*`; `.github/workflows/release.yml` builds the DLL on a Windows runner and attaches it to the GitHub release as `blunlock.dll` (the exact name `launch.bat` downloads), with `.github/release-notes/<tag>.md` as the notes.
- `./test.ps1` runs every test; run it after any change to `src/blunlock.c` and add a test for the change. `-Dll` tests an existing DLL (the release workflow does), `-Coverage` builds with clang-cl and writes LCOV to `tests/out/coverage` (test builds link with `/INCREMENTAL:NO`: incremental linking corrupts clang's profile data).
  - `tests/unit/test_blunlock.c` includes `blunlock.c` whole to reach its static functions, under AddressSanitizer. Each test starts from `fresh()`; a new global in the agent has to be reset in `forget()`. List a new test in `TESTS`.
  - `tests/agent` runs the real DLL in a JVM. `Wrapper.java` declares the natives, `fake_server.c` implements them by asking `FakeServer.answer`, and `AgentTest.java` holds the scenarios, one JVM each (listed in `test.ps1`'s `$rounds`; the second launch needs the first one's folder). `cosmetics.json` there is made up: never commit the game's. `-Xcheck:jni` warnings fail a scenario, so check for an exception after every call that can throw (`threw`).
- CI (`.github/workflows/tests.yml`) runs it twice on Windows, plain and with coverage; `pr-report.yml` posts the results through [prometheusreengineering/.github](https://github.com/prometheusreengineering/.github).
- **CI can't start the real client**, unlike lunar's and labyclient's: every `net/badlion` class in `BLClient.jar` is encrypted, and starting the client without Badlion's launcher ends in a `ClassFormatError` (tried 2026-12-25 on 1.21.10). Don't work around that by reimplementing the decryption. `./check-game.ps1` checks the real client on the user's machine from `_unlock.log`; its patterns follow the agent's log lines, so change them together. **In-game testing is done by the user**; report what was and wasn't verified. When you change what a hook returns, check it against a fresh `cosmetics.json` dump and the live client too: the fake only knows the shapes we gave it.
- The target is **C for 64-bit Windows**; there is no Java-8 constraint here (that's the Mixin patches). Keep the code dependency-free beyond the Windows API and JNI/JVMTI.
