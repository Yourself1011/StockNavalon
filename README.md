# stockNavalon

stockNavalon is a Polytopia bot: AlphaZero-style search with a neural network, playing through fog by sampling the hidden state ([`docs/stockNavalon.md`](docs/stockNavalon.md)). This repository also holds **polyengine**, the C++ game engine it's built on: the rules, a playable CLI, a Python package (`polyengine`), and building blocks for search.

- `src/engine/`: polyengine, the game. It doesn't depend on any bot.
- `src/stockNavalon/`: the bot's C++ code, built on the engine: encoding, tribe inference, determinization, the search, game records and self-play.
- `src/oracle/`: the oracle, the real game's own rules loaded from the Steam build, to check the engine against ([`docs/oracle.md`](docs/oracle.md)). The game's files it uses go in `game/`, which is gitignored.
- `src/live/`: a library loaded into the real app, through which stockNavalon plays its AI seats ([`docs/live.md`](docs/live.md)).
- `python/stocknavalon/`: the network and training loop (PyTorch).
- `notes/`: working notes for development: the to-do list, designs not built yet, and what training runs showed.
- `tests/engine/`, `tests/stockNavalon/`: their tests, in one doctest binary; `tests/python/`: the Python package's.

## LLM Use

The code and documentation in this repo was mainly written by LLMs

## Setup

Needs CMake 3.25+, Ninja and a C++20 compiler. For the Python package, also [uv](https://docs.astral.sh/uv/):

```bash
uv venv .venv
uv pip install --python .venv/bin/python nanobind scikit-build-core pytest
```

The venv is optional for C++ work. When it's there, the CMake build also builds and tests the Python module.

## Build

Three presets, each building into `build/<preset>`:

```bash
cmake --preset release        # optimized
cmake --build --preset release

cmake --preset check          # optimized, with the sanitizers and container checks
cmake --build --preset check

cmake --preset dev            # debug info, sanitizers, full debug checks (the editor's)
cmake --build --preset dev
```

Each builds:

- `final_program`: the CLI, against the random bot
- `play_stocknavalon`: the same CLI, against stockNavalon
- `run_tests`: the C++ tests
- `random_game`, `one_ply_search` and `search_vs_random`: the examples
- `oracle` (macOS): the real game's rules, once `src/oracle/setup.sh` has pinned a copy of the game ([`docs/oracle.md`](docs/oracle.md))
- `live` (macOS): `liblive.dylib`, loaded into the real app so stockNavalon plays its AI seats ([`docs/live.md`](docs/live.md))
- the Python module (into `build/<preset>/python`), when the venv has nanobind

The configure step (`cmake --preset ...`) only needs rerunning when the build setup changes. New source files are picked up on the next build.

## Test

```bash
ctest --preset release        # C++ and Python tests (seconds)
ctest --preset check          # C++ tests under the sanitizers (about 40 seconds)
ctest --preset dev            # the same with full debug checks, unoptimized (10+ minutes)
```

`check` is the one to run before finishing a change: optimized, it runs the whole suite under the address and undefined-behaviour sanitizers in well under a minute, and still catches out-of-bounds writes and the like. `dev` adds libc++'s full debug mode and no optimization, which is good for stepping through code but slow for the full suite. The Python tests run against the module just built, not the pip-installed one. The sanitized builds compile the Python module but don't test it, since a sanitized module can't load into a normal Python. Add `-R cpp` or `-R python` to run one suite.

## Run

```bash
./build/release/final_program [map file | map type] [tribe...] [--seed N] [--size N]
./build/release/final_program src/engine/map.txt Imperius Bardur
./build/release/final_program lakes Imperius Bardur --seed 7
```

- **The map:** a map type (`drylands`, `lakes`, `pangea`, `continents`, `archipelago` or `waterworld`) generates a map of that type, 14x14 unless `--size` says otherwise. Otherwise it loads a map file (format in `src/engine/map.h`), by default `src/engine/map.txt`.
- **Players:** every player defaults to Imperius.
- **`--bot N`** makes seat N a random bot; repeat it for more bots. It plays its whole turn as soon as yours ends. With every seat a bot, the game plays itself, stopping after 300 turns, and shows the final map.
- **`--watch`:** in a game of bots only, shows the board after every turn and waits for Enter (`q` to stop). **`--delay S`** does the same without waiting, S seconds a turn. **`--pov`** watches from each bot's point of view instead: after its turn, its own status and the map through its fog (with `--delay` too).
- **`--no-treaties`:** no peace treaties (training games are played without them).
- **The map display:** drawn with emojis. Add `--ascii` for a letter view, if your terminal shows emojis badly.
- **`--reveal`:** the map only shows what the current player has explored; this shows everything, including the bot's commands, which would otherwise give away what's in the fog.

```bash
./build/release/final_program lakes Imperius Bardur --bot 1 --seed 7
```

### Playing stockNavalon

`play_stocknavalon` is the same CLI, with stockNavalon in the `--bot` seats instead of the random bot:

```bash
./build/release/play_stocknavalon lakes Imperius Bardur --size 11 --bot 1
```

- **Fair play:** it searches on determinized games, so it only knows what its own player could.
- **Its options:** `--simulations N` per determinized game (default 200), `--samples N` determinized games per command (default 4), and `--horizon N`, the turn changes its search may look across (by default no cutoff: it goes as deep as its simulations reach).
- **How it plays:** `play_stocknavalon` judges positions by the score lead, so expect it to build up score rather than attack.
- **Against a trained network:** `stocknavalon.play` runs the same CLI with the network's search, from a run directory (its best network, `best.pt`) or a `.pt` snapshot, with the same options plus `--device`:

    ```bash
    .venv/bin/python -m stocknavalon.play runs/second lakes Imperius Bardur --size 11 --bot 1
    ```

    It plays without peace treaties, as in training, unless given `--peace-treaties`, and guesses what's hidden from the network's beliefs (`--no-network-beliefs` for the fixed priors). Without `--seed` it picks a random one and prints it, so a game can be replayed. To watch it play itself, make both seats bots: `--bot 0 --bot 1 --watch`, or `--pov` to see what each bot sees. After each of its turns it shows its own evaluation of the position, as the search's value and a chance of winning (with fog, from what that player can see). `--explain` also lists each decision: the command played and the search's leading moves, with their priors, visits and values. `--turn-search N` (or `off`) picks turn search for every bot, or one value per seat to put two searches against each other, for example `--bot 0 --bot 1 --turn-search off 0 --evaluations 200` (each bot's evaluation line says which it plays; `--evaluations` keeps their cost equal). `--crazy SEAT` makes a seat the real game's own Crazy bot, against you or a `--bot` seat, on the real game's map with its rules checked as you play (needs the oracle and the game set up: [`docs/oracle.md`](docs/oracle.md)).

### CLI commands

| Cmd | Args  | Description                                                         |
| --- | ----- | ------------------------------------------------------------------- |
| `l` |       | List the current player's legal commands                            |
| `c` | `n`   | Apply legal command number `n` from `l`                             |
| `e` |       | End turn                                                            |
| `i` | `x y` | Inspect a tile and its unit                                         |
| `s` |       | Show the current player's stars, techs, cities, tasks and diplomacy |
| `p` |       | Print the map                                                       |
| `k` |       | Show the key for the emoji map                                      |
| `q` |       | Quit                                                                |

## Python

The engine is also a Python package, `polyengine`, built with nanobind and scikit-build-core. Install it into the venv (editable):

```bash
uv pip install --python .venv/bin/python --no-build-isolation -e .
```

Rerun that after changing C++ code. Then:

```python
import polyengine as pe

tribes = [pe.Tribe.IMPERIUS, pe.Tribe.BARDUR]
game = pe.Game(pe.generate_map(tribes, seed=1), tribes, seed=1)
game.apply(pe.Command(pe.CommandType.RESEARCH, arg=pe.TechType.RIDING))
view = pe.make_view(game, 0)          # what player 0 knows
results = pe.play_random_games(100, tribes)   # loops in C++
```

A call into the engine costs about as much as a game step, so loops over many games or positions belong in C++ as single calls. The full guide is [`docs/python.md`](docs/python.md).

## Training stockNavalon

The network and training loop are in `python/stocknavalon` (PyTorch). Install them into the venv, then measure the machine and start a run:

```bash
uv pip install --python .venv/bin/python --no-build-isolation -e ".[train]"
.venv/bin/python -m stocknavalon.measure          # network and self-play speed
.venv/bin/python -m stocknavalon.rating runs/NAME # Elo of each best network so far
.venv/bin/python -m stocknavalon.searches runs/NAME  # Gumbel search against PUCT, same network
.venv/bin/python -m stocknavalon.versus runs/NAME    # the training network's average against the best, a full match (--save FILE keeps the games)
.venv/bin/python -m stocknavalon.crazy runs/NAME     # against the real game's Crazy bot, through the oracle (docs/oracle.md)
.venv/bin/python -m stocknavalon.diagnose runs/NAME  # the economy checks: villages, ruins, ports, bridges, idle units
.venv/bin/python -m stocknavalon.losses MATCH.txt     # how each side lost the games of a match saved with versus --save
.venv/bin/python -m stocknavalon.valuesource runs/NAME # raw value against search values: which predicts held-out results best
.venv/bin/python -m stocknavalon.offline --dir runs/NAME --sizes 64x6 128x10  # network sizes trained offline on the run's games, compared
.venv/bin/python -m stocknavalon.run --dir runs/NAME
```

A run bootstraps from score-evaluator games (or the network's own, with `--init`), then runs self-play, training and evaluation at once, with training held to `--reuse` samples per new position. Every `--gate-steps` the training network's average plays the best network and replaces it if it wins (self-play plays the training network, refreshed every `--self-play-refresh` steps, the gates then only keeping `best.pt`, or with `--self-play best` the best network; `--no-promote` keeps the starting best throughout; `--stop-after-gates N` stops after N gates); every `--eval-steps` the best network plays the random bot and the score-evaluator search and the real game's Crazy bot (`--crazy-games`, 32; 0 for none). It saves its games, checkpoints and log in the run directory; Ctrl-C stops it cleanly, and running it again resumes. It uses Apple Silicon's GPU (MPS) when one is available. The flags and their defaults are in `run.py`; how it works is `docs/stockNavalon.md` section 6.

## Editor setup

`.clangd` points clangd at the dev build's `compile_commands.json`, which CMake writes and keeps up to date. Run `cmake --preset dev` once after cloning; with the venv set up, it covers the Python bindings too.

## Docs

- [`docs/stockNavalon.md`](docs/stockNavalon.md): how stockNavalon, the bot, works (network, search, determinization, self-play, training)
- [`docs/tribeInference.md`](docs/tribeInference.md): the spec for working out an unmet opponent's possible tribes exactly from their opening score changes
- [`docs/encoding.md`](docs/encoding.md): the spec for encoding states and commands as arrays for the network
- [`docs/oracle.md`](docs/oracle.md): the oracle, the real game's rules from the Steam build: setup, requests, how it works
- [`docs/live.md`](docs/live.md): stockNavalon playing the AI seats of a game in the real app (`src/live/`)
- [`docs/cpp.md`](docs/cpp.md): using the engine as a C++ library (linking, commands, fog, `LegalMoves` for search, threads), with compiled examples in `examples/`
- [`docs/python.md`](docs/python.md): the `polyengine` Python package (setup, commands, full API reference, speed)
- [`src/engine/GAME.md`](src/engine/GAME.md): the rules spec
- [`src/engine/ENGINE.md`](src/engine/ENGINE.md): how the engine implements it, and the assumptions made

Working notes, for development rather than reference: [`notes/todo.md`](notes/todo.md) (the checklist), [`notes/design.md`](notes/design.md) (designs not built yet, and why), [`notes/runs.md`](notes/runs.md) (what training runs showed), [`notes/integration.md`](notes/integration.md) (checking the engine against the real game).
