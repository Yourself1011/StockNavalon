# The live game: stockNavalon in the real app

stockNavalon plays the AI seats of a single-player game in the Steam app on this Mac. A library of ours, loaded into the app, hooks the app's bot; each of its decisions goes over a socket to `python -m stocknavalon.live`, which follows the game and answers with the command to play. The app draws and plays everything as usual. Offline single-player only (`notes/integration.md` has the scope).

- `src/live/live.cc` → `build/release/liblive.dylib`: the library in the app
- `src/live/hook.cc`: the arm64 inline hook it uses
- `src/live/launch.sh`: starts the app with the library
- `src/live/check.py`: checks it all without the app, with the oracle standing in
- `python/stocknavalon/live.py`: the Python side

## Use

```bash
cmake --build --preset release --target live oracle
src/live/launch.sh                        # Steam running; starts the app in the background
python -m stocknavalon.live runs/followlatest
```

Then start a single-player game in the app: stockNavalon plays every seat but yours (`--seats TRIBE...` for some only). Without the Python side connected, or once it stops, the app's own AI plays as always. The search flags are the other tools' (`stocknavalon/settings.py`); each decision holds the app until it's searched, so the budget sets the pace (about 0.2 s a command at `--evaluations 128 --samples 1`, 0.7 s at the default 128 simulations and 2 samples, 1.5 s at `--evaluations 512 --samples 2`). The game's difficulty only sets the AI seats' handicap, which the bot plays with (Easy's is 0, against the person's 1).

If the app starts without the library (nothing in `/tmp/stocknavalon-live.log`), Steam restarted it: put `DYLD_INSERT_LIBRARIES=<repo>/build/release/liblive.dylib %command%` in the game's Steam launch options instead, and start it from Steam.

## How it works

- **Loading:** `DYLD_INSERT_LIBRARIES`, allowed since the app is signed ad hoc without the hardened runtime. When dyld loads `GameAssembly.dylib` (found by its install name), the library hooks `il2cpp_init` from the image's own symbol table (no dyld calls while dyld is loading). After the app's `il2cpp_init` returns, it binds the il2cpp API (`il2cpp::bind`), finds `AI.GetMove` and `CommandTriggerUtils.TryGetTriggerCommand` by name (their `MethodInfo`'s code address), hooks them, and listens on `/tmp/stocknavalon-live.sock` (`STOCKNAVALON_LIVE_SOCKET`; log in `STOCKNAVALON_LIVE_LOG`).
- **The hook** (`live::hook`): the first four instructions become `LDR X16, #8; BR X16` and the address; the trampoline holds them and jumps back. Code pages are written through a private copy (`mach_vm_protect` with `VM_PROT_COPY`), trampolines in a `MAP_JIT` page. A function whose first four instructions read the PC is refused, so a changed build fails safe.
- **A decision:** the app's bot (`GameManager.TryCreateAndExecuteAICommandsCoroutine`) asks `TryGetTriggerCommand` for a pending reward or offer, else `AI.GetMove`, once a command, on the main thread. The hook sends `{"decide": "move" | "trigger", "player", "local"}` and answers requests until told what to do: `play k` (the k-th of its last `legal`), `pass` (the app's own code decides) or `none` (no trigger: `GetMove` comes next, and the answer is among its legal commands). Requests: `version`, `initial` (`ClientBase.initialGameState` in the game's format, as the oracle's `save`), `commands <from>`, `state`, `legal` (the oracle's code, `game.cc`, shared). A failure, or no answer in 5 minutes, is a pass.
- **Following the game** (`live.Session`): the starting state is read back in an oracle (`load`, `mirror.LoadedGame`), and every command in the app's `CommandStack` is played on it in the game's own format (`run`) and on our engine, in lockstep (`mirror.Lockstep`: random outcomes fixed from the copy, the two compared before each command). Replaying a game from its start reproduces it exactly (the only differences are caches: continents, the village-name hash). A rules difference is shown once and then not checked; a command our engine can't play stops following that game, and the app's AI plays it out.
- **Choosing:** the search on our game, as in the Crazy matches (`crazy.play_game`), matched to the copy's legal list (`Lockstep.find`) and played by its index, checked against the app's own list.

`src/live/check.py` runs all of this against the oracle with the library loaded the same way: the oracle's `ai` request calls `AI.GetMove`, so each is a decision over the socket, answered with random legal moves. A Steam update needs `src/oracle/setup.sh` (the copy plays the pinned build's rules: the Python side warns when the versions differ) and then `check.py` again.
