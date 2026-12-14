"""Games against the real game's own Crazy bot (docs/oracle.md, "Playing
against the game's AI"): the oracle plays the game, its AI (AI.GetMove, at
Crazy, with Crazy's handicap) takes one seat, and the network takes the
other through a mirrored polyengine game, searching on what its own player
can see. The mirror checks the rules as it goes, as src/oracle/mirror.py
does: each step it compares both legal lists and the states, and a game
stops at its first difference, which is reported and counted for neither
side.

    python -m stocknavalon.crazy runs/ninth --games 20 --sizes 11 14

Games come in pairs, as gates' do: both start from the same real game (map
and tribes), the network in one seat, then the other (crazy.Starts); tribes
are drawn at random, and with --type any (the default) the map types take
turns by pair (and the --sizes in turn, each with every type), the results
broken down by type and size. A game still going at
--max-turns goes to the side ahead on score. Needs the oracle built
(cmake --build --preset release) and the game set up (docs/oracle.md).
"""

from __future__ import annotations

import argparse
import contextlib
import math
import os
import queue
import random
import sys
import threading
import time
import traceback
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, as_completed, wait
from dataclasses import asdict, dataclass, field

import numpy as np
import torch

import polyengine as pe

from .model import Network, as_input, belief_outputs, pick_device, tie_breaks
from .settings import add_search_arguments, side_searches

def _repository() -> str:
    """The repository's root: the first directory up from here (or from the
    working directory, for a copy of the package in the build tree) with
    src/oracle/mirror.py."""
    for start in (os.path.dirname(os.path.abspath(__file__)), os.getcwd()):
        d = start
        while True:
            if os.path.exists(os.path.join(d, "src", "oracle", "mirror.py")):
                return d
            parent = os.path.dirname(d)
            if parent == d:
                break
            d = parent
    return os.getcwd()


ROOT = _repository()
sys.path.insert(0, os.path.join(ROOT, "src", "oracle"))
try:
    import mirror  # noqa: E402
except ImportError:  # no oracle code here: matches against Crazy can't run
    mirror = None


def evaluator(model: Network, device: torch.device, encoding: pe.Encoding, gpu_lock=None):
    """The network as pe.search's (and run_cli's) evaluate callback, its
    inputs in the model's precision (a run's network is float16), every GPU
    step under `gpu_lock` if given, as a run's matches share the GPU with
    training (MPS has trouble with two threads submitting at once)."""
    lock = gpu_lock if gpu_lock is not None else contextlib.nullcontext()

    @torch.no_grad()
    def evaluate(planes, globals_, rows, slots, belief_rows):
        with lock:
            out = model(as_input(planes, model, device), as_input(globals_, model, device))
            logits = out["policy"][torch.from_numpy(rows).to(device),
                                   torch.from_numpy(slots).to(device)]
            beliefs = (belief_outputs(out, torch.from_numpy(belief_rows).to(device), encoding)
                       .float().cpu().numpy() if len(belief_rows) else None)
            return (logits.float().cpu().numpy(), out["value"].float().cpu().numpy(), beliefs,
                    np.ascontiguousarray(tie_breaks(out).float().cpu().numpy()))
    return evaluate


class BatcherClosed(RuntimeError):
    """A request to a Batcher closed while its game was still playing."""


class Batcher:
    """Evaluations from several games' searches, gathered into one network
    call: each game's search (its own thread, `mirror.play`'s loop) asks for
    one position at a time, and one at a time a network call is mostly
    waiting (behind self-play's batches on a shared GPU). A caller's request
    waits until every game playing has one in, or `wait_seconds` pass; then
    one call evaluates them all, and each gets its share back."""

    def __init__(self, evaluate, wait_seconds: float = 0.005):
        self.evaluate, self.wait_seconds = evaluate, wait_seconds
        self.requests: queue.Queue = queue.Queue()
        # games playing now: how many requests a batch can expect
        self.playing = 0
        self.closed = False
        self._lock = threading.Lock()
        self._thread = threading.Thread(target=self._serve, daemon=True)
        self._thread.start()

    def started(self):
        with self._lock:
            self.playing += 1

    def finished(self):
        with self._lock:
            self.playing -= 1

    def close(self):
        """Stops serving, once the requests in already are answered; a game
        still playing gets an error for its next request (BatcherClosed)
        instead of waiting for ever."""
        with self._lock:
            self.closed = True
            self.requests.put(None)
        self._thread.join()

    def __call__(self, planes, globals_, rows, slots, belief_rows):
        request = {"args": (planes, globals_, rows, slots, belief_rows),
                   "done": threading.Event()}
        with self._lock:
            if self.closed:
                raise BatcherClosed("the batcher was closed")
            self.requests.put(request)
        request["done"].wait()
        if "error" in request:
            raise request["error"]
        return request["result"]

    def _serve(self):
        while True:
            first = self.requests.get()
            if first is None:
                return
            batch = [first]
            deadline = time.perf_counter() + self.wait_seconds
            while len(batch) < max(1, self.playing):
                left = deadline - time.perf_counter()
                try:
                    request = self.requests.get(timeout=max(0.0, left))
                except queue.Empty:
                    break
                if request is None:
                    self.requests.put(None)  # stop once this batch is done
                    break
                batch.append(request)
            self._evaluate(batch)

    def _evaluate(self, batch: list[dict]):
        """One network call for the batch: positions, slots and belief rows
        joined (each request's row numbers moved past the ones before), the
        outputs split back."""
        args = [r["args"] for r in batch]
        counts = [len(a[0]) for a in args]
        offsets = np.cumsum([0] + counts[:-1])
        planes = np.concatenate([a[0] for a in args])
        globals_ = np.concatenate([a[1] for a in args])
        rows = np.concatenate([a[2] + o for a, o in zip(args, offsets)])
        slots = np.concatenate([a[3] for a in args])
        belief_rows = np.concatenate([a[4] + o for a, o in zip(args, offsets)])
        try:
            moves, values, beliefs, ties = self.evaluate(planes, globals_, rows, slots,
                                                         belief_rows)
        except Exception as e:
            for r in batch:
                r["error"] = e
                r["done"].set()
            return
        at_move = at_belief = at = 0
        for r, (_, _, a_rows, _, a_beliefs), n in zip(batch, args, counts):
            k, b = len(a_rows), len(a_beliefs)
            r["result"] = (moves[at_move:at_move + k], values[at:at + n],
                           None if beliefs is None or b == 0 else beliefs[at_belief:at_belief + b],
                           ties[at:at + n])
            at_move, at_belief, at = at_move + k, at_belief + b, at + n
            r["done"].set()


# the map types by name, in the engine's order
MAP_TYPES = [name.lower() for name in pe.MapType.__members__]


@dataclass
class Settings:
    """Where the oracle and the game are, and the games' format: `type` a
    map type, or "any" for each in turn (map_type_of); `sizes` the map sizes,
    in turn (map_size_of; a single game plays the first)."""
    oracle: str = os.path.join(ROOT, "build", "release", "oracle")
    build: str = os.path.join(ROOT, "game", "current")
    type: str = "any"
    sizes: tuple[int, ...] = (11,)
    max_turns: int = 50
    history: int = 6
    save: str | None = None  # the real state at each rules difference
    handicap: bool = True  # Crazy's extra income; False: the usual income


@dataclass
class Outcome:
    """One game: the network's seat, who won (None: a rules difference
    stopped it first), whether by a capture (decided) rather than on score
    at the turn limit, and the difference if any."""
    seed: int
    seat: int
    tribes: list[str]
    map_type: str
    won: bool | None
    decided: bool
    turns: int
    verdict: str
    detail: list[str] = field(default_factory=list)
    # the oracle failed (died, or stopped answering): neither a result nor a
    # rules difference
    failed: bool = False
    # our own code raised during the game (its traceback): neither either
    error: str | None = None
    map_size: int = 0
    # with play_game's `record`: the game's training record (completed; our
    # moves with the search's targets, Crazy's without), for a game played
    # to the end without a rules difference
    record: object = None


def map_type_of(settings: Settings, game: int) -> str:
    """Game `game`'s map type: the settings', or with "any" each type in turn
    by pair of games, so both seats play on each."""
    return MAP_TYPES[(game // 2) % len(MAP_TYPES)] if settings.type == "any" else settings.type


def map_size_of(settings: Settings, game: int) -> int:
    """Game `game`'s map size: the sizes in turn by pair of games, each
    through every map type first when they take turns too."""
    pair = game // 2
    rounds = pair // len(MAP_TYPES) if settings.type == "any" else pair
    return settings.sizes[rounds % len(settings.sizes)]


def match_encoding(settings: Settings) -> pe.Encoding:
    """An encoding for every game of the settings: the largest size."""
    return pe.Encoding(map_size=max(settings.sizes))


class Starts:
    """A match's real starts, one a pair of games: the real game's maps
    can't be made again from a seed, so the first of a pair to get there
    makes the game and saves it (the oracle's `save`), and both load it, so
    both play from the same start, caches and all (a loaded game leaves the
    map's continents empty; Crazy plays the same from it)."""

    def __init__(self, settings: Settings):
        self.settings = settings
        self._lock = threading.Lock()
        self._pairs: dict[int, threading.Lock] = {}
        self._saved: dict[int, dict] = {}

    def real(self, pair: int, map_type: str, size: int,
             tribes: list[str]) -> "mirror.RealGame":
        """Pair `pair`'s start, in an oracle of its own."""
        s = self.settings
        with self._lock:
            lock = self._pairs.setdefault(pair, threading.Lock())
        with lock:
            if pair not in self._saved:
                preset = mirror.mapstats.PRESETS.get(map_type, map_type)
                made = mirror.RealGame(s.oracle, s.build, preset, size, tribes,
                                       keep_handicaps=True)
                try:
                    self._saved[pair] = made.ask("save 0")
                finally:
                    made.close()
            saved = self._saved[pair]
        return mirror.LoadedGame(s.oracle, s.build, saved["version"], saved["state"])


def play_game(model: Network, device: torch.device, search: pe.SearchConfig, seed: int,
              seat: int, settings: Settings, network_beliefs: bool = True,
              gpu_lock=None, map_type: str | None = None, evaluate=None,
              tribes: list[str] | None = None, start=None,
              map_size: int | None = None, record: bool = False) -> Outcome:
    """One game against Crazy, the network in `seat`, on `map_type` and
    `map_size` (by default the settings' type and first size); its positions
    evaluated by `evaluate` (a Batcher's, shared with other games, on
    match_encoding), else on its own. `tribes` by default drawn from the
    seed; `start(map_type, map_size, tribes)`, if given, the real game to
    start from (Starts.real), else a new one. With `record`, the outcome
    keeps the game's training record (Outcome.record)."""
    map_type = map_type or settings.type
    map_size = map_size or settings.sizes[0]
    encoding = match_encoding(settings)
    evaluate = evaluate or evaluator(model, device, encoding, gpu_lock)
    rng = random.Random(seed)
    tribes = tribes or rng.sample(mirror.mapstats.TRIBES, 2)
    moves = [0]
    # beliefs once a turn and tree reuse, as self-play and gates search
    decisions = pe.DecisionSearch()

    def pick(game: pe.Game) -> pe.Command:
        found = decisions.search(game, encoding, evaluate, search,
                                 network_beliefs=network_beliefs,
                                 seed=seed * 100003 + moves[0])
        moves[0] += 1
        commands, visits, chosen = found[0], found[1], found[4]
        # the search's moves are its samples' (what the player can see), so
        # one can be illegal in the real game, a hidden unit in the way: the
        # most visited legal one instead, as self-play falls back (the chosen
        # one first; without Gumbel there's none)
        legal = {mirror.command_key(c) for c in game.legal_commands()}
        order = sorted(range(len(commands)), key=lambda i: (i != chosen, -visits[i]))
        command = next((commands[i] for i in order if mirror.command_key(commands[i]) in legal),
                       game.legal_commands()[0])
        decisions.played(command)
        # its targets only when it's the search's own choice (a fallback, the
        # choice being illegal in the real game, gets none, as in self-play)
        pick.search = decisions if command == commands[order[0]] else None
        return command

    pick.search = None
    args = argparse.Namespace(oracle=settings.oracle, build=settings.build, type=map_type,
                              size=map_size, history=settings.history, save=settings.save,
                              steps=100000)
    result: dict = {}
    try:
        real = start(map_type, map_size, tribes) if start is not None else None
        steps, verdict, detail = mirror.play(args, seed, ai_seats=(1 - seat,), pick=pick,
                                             tribes=tribes, max_turns=settings.max_turns,
                                             result=result, ai_handicap=settings.handicap,
                                             real=real, record=record)
    except mirror.OracleFailed as e:
        return Outcome(seed, seat, tribes, map_type, None, False, result.get("turns", 0),
                       f"oracle failed: {e}", failed=True, map_size=map_size)
    won, decided = None, False
    if verdict.startswith("no differences"):
        if result.get("winner") is not None:
            won, decided = result["winner"] == seat, True
        elif result.get("scores"):
            # the turn limit: the side ahead on score
            scores = result["scores"]
            won = scores[seat] > scores[1 - seat]
    kept = None
    if record and verdict.startswith("no differences"):
        kept = result["record"]
        # our network in `seat` (side 0), Crazy in the other, not trained
        kept.seat_zero_side = seat
        kept.pool_opponent_seat = 1 - seat
        pe.complete_record(kept)
    return Outcome(seed, seat, tribes, map_type, won, decided, result.get("turns", 0), verdict,
                   detail, map_size=map_size, record=kept)


def game_of_match(model: Network, device: torch.device, search: pe.SearchConfig, seed: int,
                  g: int, settings: Settings, network_beliefs: bool, batcher: Batcher,
                  starts: Starts | None = None) -> Outcome:
    """Game `g` of a match (seed + g), its positions evaluated through the
    match's batcher. Games go in pairs (g // 2): the same map type, size and
    tribes, the network in seat 0 then 1, from the same real start with
    `starts` (else each its own map). A bug of ours
    in it is kept with its traceback (Outcome.error) and the other games go
    on, their rules differences still counting."""
    batcher.started()
    try:
        pair = g // 2
        tribes = random.Random(seed + 2 * pair).sample(mirror.mapstats.TRIBES, 2)
        start = ((lambda map_type, size, tribes: starts.real(pair, map_type, size, tribes))
                 if starts is not None else None)
        return play_game(model, device, search, seed + g, g % 2, settings, network_beliefs,
                         map_type=map_type_of(settings, g), evaluate=batcher,
                         tribes=tribes, start=start, map_size=map_size_of(settings, g))
    except Exception:
        return Outcome(seed + g, g % 2, [], map_type_of(settings, g), None, False, 0, "error",
                       error=traceback.format_exc(), map_size=map_size_of(settings, g))
    finally:
        batcher.finished()


def match(model: Network, device: torch.device, search: pe.SearchConfig, games: int,
          settings: Settings, seed: int = 0, parallel: int = 4, network_beliefs: bool = True,
          gpu_lock=None, progress=None, progress_seconds: float = 30.0,
          max_minutes: float | None = None) -> dict:
    """`games` games against Crazy (in pairs from the same start, the
    network in each seat: game_of_match), `parallel` at a
    time, each with its own oracle. `progress`, if given, is called every
    `progress_seconds` with the games so far (as evaluate.match's progress:
    games, of, win_rate, seconds). Past `max_minutes` no more games start;
    those playing finish. Returns the results as evaluate.match's (games,
    win_rate, captures, was_captured, ...; a game the turn limit ends goes to
    the side ahead on score, but isn't decided), with the games a rules
    difference stopped counted apart, those differences, per map type
    (by_map) and size (by_size) the games played, won and decided, and the
    games never started
    (not_started)."""
    model.eval()
    start = reported = time.time()
    outcomes: list[Outcome] = []
    not_started = 0
    batcher = Batcher(evaluator(model, device, match_encoding(settings), gpu_lock))
    starts = Starts(settings)

    with ThreadPoolExecutor(max_workers=max(1, parallel)) as pool:
        pending = {pool.submit(game_of_match, model, device, search, seed, g, settings,
                               network_beliefs, batcher, starts) for g in range(games)}
        while pending:
            done, pending = wait(pending, timeout=5, return_when=FIRST_COMPLETED)
            outcomes.extend(f.result() for f in done)
            now = time.time()
            if max_minutes is not None and now - start >= max_minutes * 60:
                # the time's up: games not begun yet never will
                for f in pending:
                    if f.cancel():
                        not_started += 1
                pending = {f for f in pending if not f.cancelled()}
            if progress is not None and now - reported >= progress_seconds:
                reported = now
                ended = [o for o in outcomes if o.won is not None]
                progress({"games": len(outcomes), "of": games,
                          "win_rate": (round(sum(o.won for o in ended) / len(ended), 3)
                                       if ended else None),
                          "seconds": round(now - start)})
    batcher.close()
    played = [o for o in outcomes if o.won is not None]
    failed = [o for o in outcomes if o.failed]
    errors = [o for o in outcomes if o.error is not None]
    decided = [o for o in played if o.decided]
    captures = sum(o.won for o in decided)
    n = len(played)
    return {"games": n,
            "win_rate": round(sum(o.won for o in played) / n, 3) if n else None,
            "decided_percent": round(100 * len(decided) / n, 1) if n else None,
            "captured_percent": round(100 * captures / n, 1) if n else None,
            "was_captured_percent": round(100 * (len(decided) - captures) / n, 1) if n else None,
            "captures": captures, "was_captured": len(decided) - captures,
            "seconds": round(time.time() - start, 1),
            "stopped": len(outcomes) - len(played) - len(failed) - len(errors),
            "failed": len(failed),
            "errors": [o.error for o in errors],
            "not_started": not_started,
            "by_map": by_map(played),
            "by_size": by_size(played),
            "by_tribe": by_tribe(played),
            "differences": [asdict(o) for o in outcomes
                            if o.won is None and not o.failed and o.error is None]}


def by_size(played: list[Outcome]) -> dict[int, dict[str, int]]:
    """Per map size, smallest first: games played to the end, won, and
    decided by a capture."""
    out = {}
    for size in sorted({o.map_size for o in played}):
        games = [o for o in played if o.map_size == size]
        out[size] = {"games": len(games), "won": sum(o.won for o in games),
                     "decided": sum(o.decided for o in games)}
    return out


def by_map(played: list[Outcome]) -> dict[str, dict[str, int]]:
    """Per map type, in the engine's order: games played to the end, won,
    and decided by a capture."""
    out = {}
    for t in MAP_TYPES:
        games = [o for o in played if o.map_type == t]
        if games:
            out[t] = {"games": len(games), "won": sum(o.won for o in games),
                      "decided": sum(o.decided for o in games)}
    return out


def by_tribe(played: list[Outcome]) -> dict[str, dict[str, dict[str, int]]]:
    """Per tribe, by name, as the network's ("as") and as Crazy's
    ("against"): games played to the end, won by the network, and decided by
    a capture."""
    out = {"as": {}, "against": {}}
    for o in played:
        for side, tribe in (("as", o.tribes[o.seat]), ("against", o.tribes[1 - o.seat])):
            d = out[side].setdefault(tribe, {"games": 0, "won": 0, "decided": 0})
            d["games"] += 1
            d["won"] += bool(o.won)
            d["decided"] += o.decided
    return {side: dict(sorted(d.items())) for side, d in out.items()}


class CrazySeat:
    """The real game's Crazy bot as a seat of the terminal game
    (stocknavalon.play --crazy): a real game in lockstep with the terminal's
    (mirror.Lockstep), started from the real game's map. Every command a
    person or a bot plays goes to the real game first (before_command), the
    Crazy seat's turns come from its AI (turn), and the two games are
    compared on the way: the first rules difference is shown, and the game
    goes on unchecked from there."""

    def __init__(self, seat: int, tribes: list[str], seed: int, settings: Settings):
        args = argparse.Namespace(oracle=settings.oracle, build=settings.build,
                                  type=settings.type, size=settings.sizes[0],
                                  history=settings.history, save=settings.save)
        self.seat = seat
        self.lockstep = mirror.Lockstep(args, seed, tribes, ai_seats=(seat,))
        self.checking = True

    def start(self) -> pe.Game:
        return self.lockstep.game

    def _legal(self, game: pe.Game) -> list:
        step = self.lockstep
        step.finish_reward(game)
        legal = step.legal()
        if self.checking:
            try:
                step.check(game, legal)
            except mirror.Difference as d:
                self.checking = False
                saved = (f"; saved in {self.lockstep.args.save}/{self.lockstep.seed}.json"
                         if self.lockstep.args.save else "")
                print(f"rules check: {d.verdict} (not checked from here on{saved})", flush=True)
                for line in d.detail:
                    print("    " + line, flush=True)
        return legal

    def before_command(self, game: pe.Game, command: pe.Command):
        legal = self._legal(game)
        try:
            k = self.lockstep.find(game, legal, command)
        except mirror.Difference as d:
            raise RuntimeError(f"the real game doesn't allow {game.describe(command)} here")
        self.lockstep.play(game, k, legal[k], command, apply_ours=False)

    def turn(self, game: pe.Game) -> list[pe.Command]:
        played = []
        while not game.game_over and game.current_player == self.seat:
            legal = self._legal(game)
            if self.lockstep.over(game, legal):
                break
            k, chosen, ours = self.lockstep.ai_move(game, legal)
            self.lockstep.play(game, k, chosen, ours)
            played.append(ours)
        return played

    def close(self):
        self.lockstep.close()


def wilson(wins: int, games: int, z: float = 1.96) -> tuple[float, float]:
    """The Wilson score interval of a win rate."""
    if games == 0:
        return 0.0, 1.0
    p = wins / games
    centre = (p + z * z / (2 * games)) / (1 + z * z / games)
    half = z * math.sqrt(p * (1 - p) / games + z * z / (4 * games * games)) / (1 + z * z / games)
    return centre - half, centre + half


def report(g: int, o: Outcome, start: float, wins: int, losses: int,
           stopped: int) -> tuple[int, int, int]:
    """Prints one game's result; returns the counts with it (a game the
    oracle failed in, or one our code failed in, counts in none of them)."""
    if o.failed or o.error is not None:
        pass
    elif o.won is None:
        stopped += 1
    elif o.won:
        wins += 1
    else:
        losses += 1
    if o.error is not None:
        print(f"game {g}, {o.map_type} {o.map_size}: an error in our code ({time.time() - start:.0f} s in)\n"
              + o.error, flush=True)
        return wins, losses, stopped
    outcome = ("failed" if o.failed else "stopped" if o.won is None
               else "won" if o.won else "lost")
    print(f"game {g}, {o.map_type} {o.map_size}: network seat {o.seat} ({o.tribes[o.seat]} against "
          f"{o.tribes[1 - o.seat]}): {outcome} at turn {o.turns}, {o.verdict} "
          f"({time.time() - start:.0f} s in)", flush=True)
    if o.won is None:
        for line in o.detail:
            print("    " + line, flush=True)
    return wins, losses, stopped


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("checkpoint", help="a run directory (its best network) or a .pt file")
    parser.add_argument("--games", type=int, default=10)
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--type", default="any", choices=["any"] + MAP_TYPES,
                        help="the map type, or any: each in turn by pair of games")
    parser.add_argument("--sizes", type=int, nargs="+", default=[11],
                        help="map sizes, in turn by pair (each with every map type)")
    parser.add_argument("--max-turns", type=int, default=50)
    parser.add_argument("--parallel", type=int, default=12,
                        help="games at a time, an oracle each")
    parser.add_argument("--save", help="save the real state at each rules difference here")
    parser.add_argument("--handicap", action=argparse.BooleanOptionalAction, default=True,
                        help="Crazy's extra income (--no-handicap: the usual income)")
    parser.add_argument("--device", default=None)
    parser.add_argument("--network-beliefs", action=argparse.BooleanOptionalAction,
                        default=True)
    parser.add_argument("--channels", type=int, default=64)
    parser.add_argument("--blocks", type=int, default=6)
    add_search_arguments(parser, simulations=200, samples=4, turn_search=["8"],
                         replies=["likely"], transpositions=["on"])
    args = parser.parse_args()

    from .play import load
    device = torch.device(args.device) if args.device else pick_device()
    model = load(args.checkpoint, device, args.channels, args.blocks)
    search = side_searches(args, 1)[0]
    settings = Settings(type=args.type, sizes=tuple(args.sizes), max_turns=args.max_turns,
                        save=args.save,
                        handicap=args.handicap)
    wins = losses = stopped = 0
    start = time.time()

    batcher = Batcher(evaluator(model, device, match_encoding(settings)))
    starts = Starts(settings)

    def one(g: int) -> tuple[int, Outcome]:
        return g, game_of_match(model, device, search, args.seed, g, settings,
                                args.network_beliefs, batcher, starts)

    with ThreadPoolExecutor(max_workers=max(1, args.parallel)) as pool:
        done = [pool.submit(one, g) for g in range(args.games)]
        finished = (f.result() for f in as_completed(done))
        outcomes = []
        for g, o in finished:
            wins, losses, stopped = report(g, o, start, wins, losses, stopped)
            outcomes.append(o)
    batcher.close()
    low, high = wilson(wins, wins + losses)
    print(f"against Crazy: {wins} won, {losses} lost ({100 * low:.0f}–{100 * high:.0f}% "
          f"win rate, 95%), {stopped} stopped by a rules difference, "
          f"{sum(o.failed for o in outcomes)} where the oracle failed, "
          f"{sum(o.error is not None for o in outcomes)} with an error in our code")
    ended = [o for o in outcomes if o.won is not None]
    for t, d in list(by_map(ended).items()) + list(by_size(ended).items()):
        print(f"  {str(t):12s} won {d['won']} of {d['games']} ({d['decided']} decided)")
    tribes = by_tribe(ended)
    for side, title in (("as", "playing as"), ("against", "against Crazy as")):
        print(f"  {title}:")
        for t, d in tribes[side].items():
            print(f"    {t:12s} won {d['won']} of {d['games']} ({d['decided']} decided)")


if __name__ == "__main__":
    main()
