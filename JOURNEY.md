# The reverse-engineering journey

Badlion Client is the hardest target in the [Prometheus](https://github.com/prometheusreengineering/prometheus-minecraft)
family: fully obfuscated, launched by Lunar's launcher, no mod loader, encrypted
classes, a native command line and a startup tamper check. This is how the
unlock was found. The short version is in the [README](README.md); the hooks it
settled on are in [CONTRIBUTING.md](CONTRIBUTING.md#how-it-works).

## 1. A plain `-javaagent` is tamper-killed

Launching Badlion with `JAVA_TOOL_OPTIONS=-javaagent:...` makes its native
launcher fast-fail the JVM at startup (exit `0xC0000409`, launcher log
`[GC|S::Suicide] .dll told mc to terminate`), before any `net.badlion` class
loads. A normal launch exits 0. The check keys on the literal `-javaagent`;
plain `-D` properties and `-Xbootclasspath/a:` pass fine. Badlion Anti-Cheat was
shut down 2023-06-19, so this is purely a client-side tamper check, not a server
anti-cheat.

## 2. Launcher options can't be delivered through the environment

The only input channels into Badlion's Java process are the natively-built
command line (uneditable), the launcher's JVM-args field (filtered), and the
environment variables `JAVA_TOOL_OPTIONS` / `_JAVA_OPTIONS`. The environment
channel carries only VM-init options (`-X*`, `-XX*`, `-D`, `-agent*`); launcher
options such as `--patch-module` and `--add-opens` are rejected with
*"Unrecognized option … Could not create the Java Virtual Machine"*. So the two
class-transform hooks are both out of reach: `-javaagent` is tamper-killed, and
`--patch-module` can't be delivered.

## 3. A native JVMTI agent (`-agentpath`) survives the check

Launching with the JDK's own `jdwp.dll` as an `-agentlib`/`-agentpath` agent
reaches the menu normally — no `0xC0000409`. The tamper check keys on
`-javaagent`, not on native agents. **This is the way in:** a native JVMTI agent
is environment-deliverable, passes the launcher's filter, and isn't
tamper-killed.

## 4. Classes are decrypted below JVMTI

BLClient.jar encrypts only its own classes (`net.badlion.*`): they keep a fake
`CAFEBABE 0000 0034` header but the constant pool and body are scrambled
per-class, so `javap` and decompilers both fail. A `ClassFileLoadHook` only ever
sees that on-disk ciphertext — Badlion decrypts *inside* HotSpot's class parser,
after the hook fires. `RetransformClasses` replays the cached ciphertext too.
The only way to recover plaintext is to query the **live parsed klass** with
`GetConstantPool` + `GetBytecodes` (+ `GetClassMethods` / `GetClassFields`),
which read the in-memory `InstanceKlass` — already decrypted. That's what
[`tools/bldump3.c`](tools/bldump3.c) does, dumping ~2,860 plaintext classes to
decompilable `.dump` files. The names stay ProGuard-obfuscated.

## 5. Ownership is a native JSON string

Cosmetic ownership is decided client-side by **native** methods on
`net.badlion.client.Wrapper`, each returning a JSON `String`. `getStoreItems()`
returns the full purchasable catalog with no lock flags; `getAvailableCosmetics`
returns your owned list. An item is owned/equippable iff it is in
`getAvailableCosmetics` and not locked, and store items carry no lock flag — so
the unlock is simply *make `getAvailableCosmetics` return the full catalog* and
force the equip methods to succeed. Hooking the native method at its JNI
boundary (via `NativeMethodBind`) is downstream of Badlion's TLS and
certificate pinning, so there is no network, no certificate and no proxy to
defeat.

## 6. The full catalog is bigger than the store

`getStoreItems` serves ~421 purchasable cosmetics, but the client can render
~1,470. The complete list lives in the game's own `blc/cosmetics/cosmetics.json`
inside the sharded data jars. The agent reads it in-process through the
`Wrapper`'s own class loader and builds the full catalog from it, so every
renderable cosmetic is unlocked with no offline prep.

## 7. Settings are editor-context-bound

`updateCosmetic` is bound to the settings editor (`cosmetic:-1` means "the
cosmetic open in the editor"), so replaying it headless is a no-op, and passing
it through to the server makes the server reject the premium edit and the client
revert. Settings are instead saved locally, keyed by (id, type) because ids
repeat across types, and injected back into the login data — into both
`globalData` and `cosmeticData`, since different cosmetic types read them from
different places.

## The two holdouts

Everything unlocks, renders and persists except two render-code effects that no
data injection can reach:

- **Nametag border/icon style** is applied only by a server-push refresh that
  toggles the server disable/enable state; it never re-reads `globalData`, so
  there is no client-side lever for it.
- **"Glowing Eyes"** (the one `glow:true` cosmetic) is skipped in-world by an
  async shader render-part that is never ready. The data jars are
  integrity-checked, so editing the glow flag on disk is reverted on launch, and
  the flag only controls emissive lighting, not the render skip. Non-glow eyes
  render fine.
