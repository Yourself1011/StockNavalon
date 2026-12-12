# The live game: stockNavalon in the real app

stockNavalon plays the AI seats of a single-player game in the Steam app on this Mac. A library of ours, loaded into the app, hooks the app's bot; each of its decisions goes over a socket to `python -m stocknavalon.live`, which follows the game and answers with the command to play. The app draws and plays everything as usual. Offline single-player only (`notes/integration.md` has the scope).

- `src/live/live.cc` → `build/release/liblive.dylib`: the library in the app
- `src/live/hook.cc`: the arm64 inline hook it uses
- `src/live/launch.sh`: starts the app with the library
- `src/live/check.py`: checks it all without the app, with the oracle standing in
- `python/stocknavalon/live.py`: the Python side

## Setup

Needs an Apple Silicon Mac with the Steam install of The Battle of Polytopia, CMake 3.25+, Ninja, a C++20 compiler, [uv](https://docs.astral.sh/uv/), and a trained network: a run directory (`runs/NAME`, from training: README) or a `.pt` file. From the repo's root after cloning:

```bash
uv venv .venv
uv pip install --python .venv/bin/python nanobind scikit-build-core pytest
uv pip install --python .venv/bin/python --no-build-isolation -e ".[train]"
cmake --preset release
cmake --build --preset release --target live oracle
src/oracle/setup.sh                       # pins the game's rules for the oracle (docs/oracle.md)
```

After a Steam update of the game, run `src/oracle/setup.sh` again. After pulling changes, run the `cmake --build` line and the `-e ".[train]"` install again, then restart the app with `launch.sh` so it loads the new library.

## Use

```bash
src/live/launch.sh                        # Steam running; starts the app in the background
.venv/bin/python -m stocknavalon.live runs/NAME
```

Then start a single-player game in the app: stockNavalon plays every seat but yours (`--seats TRIBE...` for some only). Without the Python side connected, or once it stops, the app's own AI plays as always. The search flags are the other tools' (`stocknavalon/settings.py`); each decision holds the app until it's searched, so the budget sets the pace (measured on an M-series Mac: about 0.2 s a command at `--evaluations 128 --samples 1`, 1.5 s at `--evaluations 512 --samples 2` and at the default 128 simulations and 2 samples, whose turn-search simulations cost several evaluations each). The game's difficulty only sets the AI seats' handicap, which the bot plays with (Easy's is 0, against the person's 1).

**Saved games:** each game it follows is saved as a record in `game/played` (`--save DIR`; `''` not to), one file a game named by time and seed, rewritten every turn and when the game ends or the bot disconnects. It holds every command, yours and the bot's, with the random outcomes the app fixed, so it replays on our engine (`pe.load_records`): a position it played oddly can be found again and searched. The terminal game (`stocknavalon.play`) saves its games there too.

**`--eval`** shows each side's evaluation under the log, in a block written over itself (`live.Watcher`): yours, on your turns only, from searches on your own fogged view (nothing hidden shows) at each budget of `--eval-steps` (32 to 512 simulations) in turn, updated after each and started again after every command you play, with the network's predicted final score lead (yours less the best opponent's) and turns left and the search's leading moves (share of visits, value); and the AI's, its own search's value at its last move. Nothing is searched during the AI's turns.

If the app starts without the library (nothing in `/tmp/stocknavalon-live.log`), Steam restarted it: put `DYLD_INSERT_LIBRARIES=<repo>/build/release/liblive.dylib %command%` in the game's Steam launch options instead, and start it from Steam.

## How it works

- **Loading:** `DYLD_INSERT_LIBRARIES`, allowed since the app is signed ad hoc without the hardened runtime. When dyld loads `GameAssembly.dylib` (found by its install name), the library hooks `il2cpp_init` from the image's own symbol table (no dyld calls while dyld is loading). After the app's `il2cpp_init` returns, it binds the il2cpp API (`il2cpp::bind`), finds `AI.GetMove`, `CommandTriggerUtils.TryGetTriggerCommand` and `GameManager.Update` by name (their `MethodInfo`'s code address), hooks them, and listens on `/tmp/stocknavalon-live.sock` (`STOCKNAVALON_LIVE_SOCKET`; log in `STOCKNAVALON_LIVE_LOG`).
- **The hook** (`live::hook`): the first four instructions become `LDR X16, #8; BR X16` and the address; the trampoline holds them and jumps back. Code pages are written through a private copy (`mach_vm_protect` with `VM_PROT_COPY`), trampolines in a `MAP_JIT` page. A function whose first four instructions read the PC is refused, so a changed build fails safe.
- **A decision:** the app's bot (`GameManager.TryCreateAndExecuteAICommandsCoroutine`) asks `TryGetTriggerCommand` for a pending reward or offer, else `AI.GetMove`, once a command, on the main thread. The hook sends `{"decide": "move" | "trigger", "player", "local"}` and answers requests until told what to do: `play k` (the k-th of its last `legal`), `pass` (the app's own code decides) or `none` (no trigger: `GetMove` comes next, and the answer is among its legal commands). Requests: `version`, `initial` (`ClientBase.initialGameState` in the game's format, as the oracle's `save`), `commands <from>`, `state`, `legal` (the oracle's code, `game.cc`, shared). A failure, or no answer in 5 minutes, is a pass.
- **Watching the game:** once a frame (`GameManager.Update`, outside decisions), the app's game (`GameManager.GameState`, its starting state `ClientBase.initialGameState`) is checked against what was last sent: a new connection, a new or loaded game (another starting state; the one sent is held by a GC handle, so no later one can take its address) or new commands send `{"event": "game", "local", "from", "since"}` (`since` as `commands <from>` answers), with `"initial"` when `from` is 0. So a game is followed from the moment it's open, or from the moment the Python side connects mid-game, and the evaluation starts on the move in front of you. Nothing answers an event; the Python side reads the socket on a thread of its own, so the app never waits on it, and follows the commands it hasn't yet (a gap waits for the next decision). The oracle standing in for the app has no frames: there only decisions catch up.
- **Following the game** (`live.Session`): the starting state is read back in an oracle (`load`, `mirror.LoadedGame`), and every command in the app's `CommandStack` is played on it in the game's own format (`run`) and on our engine, in lockstep (`mirror.Lockstep`: random outcomes fixed from the copy, the two compared before each command). Replaying a game from its start reproduces it exactly (the only differences are caches: continents, the village-name hash). A rules difference is shown once and then not checked; a command our engine can't play stops following that game, and the app's AI plays it out.
- **Choosing:** the search on our game, as in the Crazy matches (`crazy.play_game`), matched to the copy's legal list (`Lockstep.find`) and played by its index, checked against the app's own list.

`src/live/check.py` runs all of this against the oracle with the library loaded the same way: the oracle's `ai` request calls `AI.GetMove`, so each is a decision over the socket, answered with random legal moves. A Steam update needs `src/oracle/setup.sh` (the copy plays the pinned build's rules: the Python side warns when the versions differ) and then `check.py` again.
