<!-- Title: Conventional Commits, e.g. `feat: unlock the aura catalog` or `fix: keep equipped pets after a restart`. -->

## What and why

<!-- What this changes, and the problem it solves. Link the issue: "Fixes #123". -->

## How it was tested

<!-- There's no test suite: this is a native agent. Say what you checked in game, on which Badlion build and Minecraft
version, and attach the relevant `_unlock.log` lines. -->

## Checklist

- [ ] `./build.ps1` builds `blunlock.dll` without warnings.
- [ ] I tested it in game and said what I checked (in-game testing is the only check there is).
- [ ] New JNI calls are guarded (`ExceptionCheck`/`ExceptionClear`, null checks) and degrade quietly — the agent
      never crashes the game.
- [ ] I hook native methods by name and don't hardcode obfuscated `net.badlion.*` class names.
- [ ] The agent's files stay the source of truth: changes are persisted, and `updateCosmetic` never reaches the server.
- [ ] I followed the [AI policy](https://github.com/prometheusreengineering/minecraft-badlion/blob/main/CONTRIBUTING.md#ai): I wrote or understand every line, and I'm the one discussing
      this PR.
