<!-- Title: Conventional Commits, e.g. `feat: unlock the aura catalog` or `fix: keep equipped pets after a restart`. -->

## What and why

<!-- What this changes, and the problem it solves. Link the issue: "Fixes #123". -->

## How it was tested

<!-- CI runs `./test.ps1`, but never the real client. Say what you checked in game (`./check-game.ps1` and by eye), on
which Badlion build and Minecraft version, and attach the relevant `_unlock.log` lines. -->

## Checklist

- [ ] `./build.ps1` builds `blunlock.dll` without warnings.
- [ ] `./test.ps1` passes, with a test for what this changes.
- [ ] I tested it in game and said what I checked (CI can't start Badlion).
- [ ] New JNI calls are guarded (`ExceptionCheck`/`ExceptionClear`, null checks) and degrade quietly — the agent
      never crashes the game.
- [ ] I hook native methods by name and don't hardcode obfuscated `net.badlion.*` class names.
- [ ] The agent's files stay the source of truth: changes are persisted, and `updateCosmetic` never reaches the server.
- [ ] I followed the [AI policy](https://github.com/prometheusreengineering/minecraft-badlion/blob/main/CONTRIBUTING.md#ai): I wrote or understand every line, and I'm the one discussing
      this PR.
