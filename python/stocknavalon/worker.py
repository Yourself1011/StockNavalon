"""Self-play's games, by a worker (docs/stockNavalon.md section 6): the best
network against itself and against earlier bests (the opponent pool), and
the measures of those games. A run starts it in a process of its own
(run.py's SelfPlayThread, --self-play-process), so self-play's Python
doesn't share the interpreter lock or the cores with training, or as a
thread of the run, as before.

The two sides talk through two queues (multiprocessing's, or the standard
library's for a thread):
- to the worker: ("best",) reload its network (best.pt, or with --self-play latest
  selfplay.pt), it having changed;
  ("fog", share) the share of games to start with fog; ("stop",).
- from it: ("progress", positions evaluated since the last report);
  ("games", kept, held, games, evaluated): finished games as text
  (polyengine.records_to_text), those for training and those held out;
  ("measures", {...}) after each batch of games; ("error", traceback).

Nothing on the GPU crosses between processes: the worker loads the best
network from the run's best.pt (or selfplay.pt) itself.
"""

from __future__ import annotations

import argparse
import collections
import os
import queue
import random
import threading
import traceback
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import torch

import polyengine as pe

from .model import DTYPES, Network, load_weights, pick_device
from . import crazy
from .selfplay import PoolPlay, SelfPlay
from .settings import search_config

# the latest games the logged share decided covers, about 15 to 20 minutes of
# self-play. Long enough to smooth over most of a restart's swing (all games
# start together, so those ending in a capture finish first and the ones
# reaching the turn limit come in a wave later), short enough to follow the
# network.
RECENT_GAMES = 512
# the latest self-play games commands per turn averages over
ACTIVITY_GAMES = 128
# the latest results kept against each pool network, for prioritized draws
POOL_RESULTS = 50
# the least weight a pool entry is drawn with, whatever its win rate: one it
# no longer struggles with still comes up now and then, so it isn't forgotten
POOL_FLOOR = 0.05
# the most of the mirrors any one style takes, so one the network can't win
# with (a weak style, not a weakness) can't take them over
MIRROR_CAP = 0.25


def capped(weights: list[float], cap: float) -> list[float]:
    """The weights as shares summing to 1, none above `cap` (as long as
    enough are nonzero): those over it held at it, the rest scaled up to
    fill what's left."""
    w = np.maximum(np.asarray(weights, dtype=float), 0.0)
    if w.sum() <= 0:
        return w.tolist()
    held = np.zeros(len(w), dtype=bool)
    while True:
        free = w * ~held
        room = 1.0 - cap * held.sum()
        if free.sum() <= 0 or room <= 0:
            break
        share = np.where(held, cap, free * room / free.sum())
        over = (share > cap + 1e-12) & ~held
        if not over.any():
            return share.tolist()
        held |= over
    return (w / w.sum()).tolist()


def style_entries() -> list[tuple[str, int]]:
    """The opponent pool's style entries (the current network playing a
    style, in one-sided style games): each one's name, and its place in the
    style draw's weights (SelfPlayConfig.style_weights: per unit type, then
    per strategy)."""
    units = [(f"{u.name.lower()} style", int(u)) for u in pe.UnitType.__members__.values()
             if pe.style_unit(u)]
    kinds = [(f"{k.name.lower()} style", len(pe.UnitType) + int(k) - 1)
             for k in (pe.StyleKind.EXPANSION, pe.StyleKind.ECONOMY)]
    return units + kinds


def style_entry(game: pe.GameRecord) -> tuple[str, int] | None:
    """A one-sided style game's entry name and the unstyled (current) seat;
    None for any other game."""
    styled = [(seat, s) for seat, s in enumerate(game.styles) if s]
    if len(styled) != 1:
        return None
    seat, (kind, unit, _) = styled[0]
    name = (unit.name if kind == pe.StyleKind.UNIT else kind.name).lower()
    return f"{name} style", 1 - seat


# what self-play plays with --self-play latest: the training network's average
SELF_PLAY_FILE = "selfplay.pt"

def records_encoding(records) -> pe.Encoding:
    """An encoding that fits every one of these games' maps (at least the
    default size)."""
    return pe.Encoding(map_size=max([pe.Encoding().map_size] + [r.map_size for r in records]))


def run_encoding(args: argparse.Namespace) -> pe.Encoding:
    """The run's encoding: its largest map size (--map-sizes), smaller maps
    padded."""
    return pe.Encoding(map_size=max(args.map_sizes))


def self_play_settings(args: argparse.Namespace, fog_share: float) -> pe.SelfPlayConfig:
    """Self-play's settings from the run's flags (also the bootstrap's, with
    the score evaluator, and the opponent pool's)."""
    return pe.self_play_config(
        search=search_config(args, root_noise=True),
        max_turns=args.max_turns,
        map_sizes=list(args.map_sizes),
        stall_turns=args.stall_turns,
        fog_share=fog_share,
        network_beliefs=args.network_beliefs,
        peace_treaties=args.peace_treaties,
        full_share=args.full_share,
        full_first_decision=getattr(args, "full_first_decision", True),
        quick_simulations=args.quick_simulations,
        threads=args.session_threads,
        handicap_share=args.handicap_share,
        style_mirror_share=getattr(args, "style_mirror_share", 0.0),
        # one-sided style games are the opponent pool's (Worker._style_draw),
        # in pairs for steadier win rates
        style_share=0.0,
        pair_style_games=args.pool_share > 0 and getattr(args, "pool_styles", False),
        style_strength=getattr(args, "style_strength", 0.3),
        style_strategy_weight=getattr(args, "style_strategy_weight", 1.0),
        style_rarity_boost=getattr(args, "style_rarity_boost", 2.0),
        handicap_stars=args.handicap_stars,
        handicap_income_share=args.handicap_income_share,
        handicap_income=args.handicap_income,
        handicap_catch_up_share=args.handicap_catch_up_share,
        catch_up_from_turn=args.catch_up_from_turn,
        catch_up_below=args.catch_up_below,
        trailing_search_factor=args.trailing_search_factor,
        explore_candidates=args.explore_candidates,
        # a game whose search found nothing to do, to replay
        failures_path=os.path.join(args.dir, "failures.txt") if getattr(args, "dir", None) else "",
    )


def snapshot_steps(path: str) -> int:
    """The training steps a snapshot (step_N.pt) comes from."""
    return int(os.path.basename(path)[5:-3])


def pool_snapshots(run_dir: str, size: int, best_steps: int | None) -> list[str]:
    """The opponent pool: the latest `size` earlier best networks, from the
    snapshots kept at each promotion (pool/) and the anchored ones
    (checkpoints/), leaving out the current best."""
    found = {}
    for folder in ("checkpoints", "pool"):
        path = os.path.join(run_dir, folder)
        if not os.path.isdir(path):
            continue
        for name in os.listdir(path):
            if name.startswith("step_") and name.endswith(".pt"):
                found[snapshot_steps(name)] = os.path.join(path, name)
    steps = sorted(s for s in found if s != best_steps)[-size:] if size > 0 else []
    return [found[s] for s in steps]


class Worker:
    """Self-play, continuously, with the best network only: its own copy,
    reloaded from best.pt when the run says it changed, so a bad stretch of
    training never reaches the games (or with --self-play latest from
    selfplay.pt, the training network's average, refreshed on a schedule)."""

    def __init__(self, args: argparse.Namespace, seed: int, decided: list[bool],
                 gpu_lock=None):
        self.args, self.seed = args, seed
        self.device = torch.device(args.device) if args.device else pick_device()
        self.encoding = run_encoding(args)
        # every network call and weight reload of this worker's, whose Crazy
        # pool games evaluate from threads of their own
        self.gpu_lock = gpu_lock if gpu_lock is not None else threading.Lock()
        # the network to play: the best, or with --self-play latest the
        # training network's average the run keeps there
        self.best_path = os.path.join(args.dir, SELF_PLAY_FILE if getattr(
            args, "self_play", "best") == "latest" else "best.pt")
        self.model = self._network()
        self.best_steps = self._load_best()
        self.fog_share = 1.0
        self.finished = 0
        # whether each of the latest games ended in a capture, starting from
        # the run's games so far
        self._decided = collections.deque(decided, maxlen=RECENT_GAMES)
        # commands per player turn in the latest games of this worker only:
        # how active the current network plays, the first thing to fall when
        # it turns passive
        self._activity = collections.deque(maxlen=ACTIVITY_GAMES)
        # whether each of the latest games ended in a stalemate
        self._stalled = collections.deque(maxlen=RECENT_GAMES)
        # handicap games, apart: who won each, the side with the head start
        # ("leader"), the other ("trailing"), or nobody
        self._handicap = collections.deque(maxlen=RECENT_GAMES)
        # what each of the latest ordinary games' armies spent on each unit
        # type (pe.unit_spending): the army mix, and what style games draw from
        self._spending = collections.deque(maxlen=RECENT_GAMES)
        # whether each of the latest styled sides trained its style's unit
        self._fielded = collections.deque(maxlen=RECENT_GAMES)
        # the tiles each side owned at the end: ordinary games' sides, and
        # each strategy style's styled sides
        self._territory = {kind: collections.deque(maxlen=RECENT_GAMES)
                           for kind in ("plain", "expansion", "economy")}
        # opponent-pool games: how the current network did in each (1 won,
        # 0 lost, 0.5 neither), and the games played of each kind
        self._pool = collections.deque(maxlen=RECENT_GAMES)
        # (pool: every game against the pool, network: those against its
        # networks)
        self._played = {"self": 0, "pool": 0, "network": 0}
        # the style entries, if they're in the pool
        self._styles = (style_entries() if args.pool_share > 0 and getattr(args, "pool_styles", False)
                        else [])
        # pool networks, loaded once each, by snapshot path
        self._opponents: dict[str, Network] = {}
        # the current network's latest results against each pool network, by
        # path (1 won, 0 lost, 0.5 neither): what prioritized draws use
        self._against: dict[str, collections.deque] = {}
        self._pool_rng = np.random.default_rng(seed)
        self.games = 0
        # the real game's Crazy bot as pool opponents (CrazyPool), if any and
        # the oracle is there
        self.crazy = CrazyPool(self) if CrazyPool.wanted(args) else None

    def _network(self) -> Network:
        return Network(self.encoding, self.args.channels, self.args.blocks).to(
            self.device, DTYPES[self.args.inference_dtype]).eval()

    def _load_best(self) -> int:
        """The best network's weights, into the playing copy; its steps."""
        best = torch.load(self.best_path, map_location="cpu")
        with self.gpu_lock:
            load_weights(self.model, best["model"])
        return best["steps"]

    def _win_rate(self, path: str) -> float:
        """The current network's recent win rate against a pool network,
        smoothed toward 50% (one virtual win and one loss), so one it hasn't
        played counts as even."""
        results = self._against.get(path, ())
        return (sum(results) + 1) / (len(results) + 2)

    def _pool_weights(self, paths: list[str]) -> np.ndarray:
        """How likely each pool entry is to be drawn: uniform, or with
        prioritized fictitious self-play (AlphaStar) by how often it beats the
        current network, (1 - win rate)^2 (at least POOL_FLOOR), so practice
        goes where the current network is weakest."""
        if not paths:
            return np.zeros(0)
        if self.args.pool_weighting == "uniform":
            weights = np.ones(len(paths))
        else:
            weights = np.array([max(POOL_FLOOR, (1 - self._win_rate(p)) ** 2) for p in paths])
        return weights / weights.sum()

    def pool_split(self) -> dict:
        """The whole pool, its networks, the Crazy entries and the style
        entries drawn together: each kind's share of its weights (what share
        of pool games it gets), and the style entries' own weights, in the
        style draw's layout."""
        paths = pool_snapshots(self.args.dir, self.args.pool_size, self.best_steps)
        crazy_names = self.crazy.entries if self.crazy is not None else []
        styles = [name for name, _ in self._styles]
        weights = self._pool_weights(paths + crazy_names + styles)
        n, c = len(paths), len(crazy_names)
        style_weights = [0.0] * (len(pe.UnitType) + 2)
        for (name, k), w in zip(self._styles, weights[n + c:]):
            style_weights[k] = float(w)
        return {"network": float(weights[:n].sum()), "crazy": float(weights[n:n + c].sum()),
                "style": float(weights[n + c:].sum()), "style_weights": style_weights}

    def mirror_weights(self) -> list[float]:
        """The mirrors' style weights, in the style draw's layout: the reverse
        of the pool's draw, most for the styles the network plays worst, by
        the current network's win rate against each style's entry, squared
        (at least POOL_FLOOR); a unit's times 1 - its share of the armies'
        spending, so its favourites stay rare; none above MIRROR_CAP of them."""
        spent = np.mean(self._spending, axis=0) if self._spending else None
        total = float(spent.sum()) if spent is not None else 0.0
        weights = [0.0] * (len(pe.UnitType) + 2)
        for name, k in self._styles:
            w = max(POOL_FLOOR, self._win_rate(name) ** 2)
            if k < len(pe.UnitType) and total > 0:
                w *= 1 - float(spent[k]) / total
            weights[k] = w
        return capped(weights, MIRROR_CAP)

    def _style_draw(self, runner: SelfPlay):
        """The self-play sessions' one-sided style games: their share, so the
        style entries get their share of the pool's games, and which styles."""
        if not self._styles:
            return
        split = self.pool_split()
        share = self.args.pool_share
        # pool games against networks and Crazy are played elsewhere: the
        # sessions play the rest, of which these are a part
        rest = max(1e-9, 1 - share * (split["network"] + split["crazy"]))
        runner.set_style_draw(min(1.0, share * split["style"] / rest), split["style_weights"],
                              self.mirror_weights())

    def _drawer(self):
        """A function drawing a pool network to play (`--pool-weighting`),
        as (path, network), by the pool and its weights now; None with an
        empty pool."""
        paths = pool_snapshots(self.args.dir, self.args.pool_size, self.best_steps)
        # games still playing one that left the pool keep their own reference
        for path in list(self._opponents):
            if path not in paths:
                del self._opponents[path]
        if not paths:
            return None
        # the networks among themselves (the Crazy entries' share is the
        # CrazyPool's to keep)
        weights = self._pool_weights(paths)

        def draw() -> tuple[str, Network]:
            path = paths[self._pool_rng.choice(len(paths), p=weights)]
            if path not in self._opponents:
                net = self._network()
                load_weights(net, torch.load(path, map_location="cpu")["model"])
                self._opponents[path] = net
            return path, self._opponents[path]
        return draw

    def measures(self, runner: SelfPlay) -> dict:
        """The games' measures for the status line, as the run shows them."""
        out = {"decided": float(np.mean(self._decided)) if self._decided else 0.0,
               "decided_full": len(self._decided) == self._decided.maxlen,
               "stalled": float(np.mean(self._stalled)) if self._stalled else None,
               "activity": float(np.mean(self._activity)) if self._activity else None,
               "handicap": None, "pool": None,
               "times": dict(runner.times), "cache": list(runner.cache),
               "games": self.games}
        if self._handicap:
            n = len(self._handicap)
            out["handicap"] = {"games": n,
                               "leader_won": round(self._handicap.count("leader") / n, 3),
                               "trailing_won": round(self._handicap.count("trailing") / n, 3)}
        if self._pool:
            pool = {"games": len(self._pool),
                    "current_won": round(float(np.mean(self._pool)), 3)}
            rates = {path: self._win_rate(path) for path in self._against}
            if rates:
                path = min(rates, key=rates.get)
                named = path in CRAZY_ENTRIES.values() or path.endswith(" style")
                pool["hardest"] = {"steps": None if named else snapshot_steps(path),
                                   "name": path if named else None,
                                   "current_won": round(rates[path], 3)}
            out["pool"] = pool
        if self.crazy is not None:
            out["crazy_pool"] = self.crazy.measures()
        if self._spending:
            spent = np.sum(self._spending, axis=0)
            total = float(spent.sum()) or 1.0
            out["armies"] = {pe.UnitType(u).name.lower(): round(float(spent[u]) / total, 3)
                             for u in np.argsort(-spent)[:4] if spent[u] > 0}
        if self._fielded:
            out["style_fielded"] = round(float(np.mean(self._fielded)), 3)
        if self._styles:
            # where the mirrors go: the top styles, and the strategies
            names = {k: name for name, k in self._styles}
            shares = {names[k]: w for k, w in enumerate(self.mirror_weights()) if k in names}
            top = sorted(shares, key=shares.get, reverse=True)[:4]
            out["style_mirrors"] = {n: round(shares[n], 3) for n in
                                    dict.fromkeys(top + ["expansion style", "economy style"])}
        if any(self._territory[k] for k in ("expansion", "economy")):
            out["style_territory"] = {k: round(float(np.mean(v)), 1)
                                      for k, v in self._territory.items() if v}
        return out

    def _play_pool(self, runner: PoolPlay, outbox) -> bool:
        """A few opponent-pool games, if they're due (`pool_share` of all
        games) and the pool has any. Returns whether it played."""
        # the networks' part of the pool share, by their share of the pool's
        # weights (the Crazy and style entries take the rest)
        share = self.args.pool_share * (self.pool_split()["network"] if self._styles or self.crazy
                                        else 1.0)
        total = self._played["self"] + self._played["pool"]
        # a share of 1 is every game, the first included (0 games played
        # isn't below 1 x 0)
        if share <= 0 or (share < 1 and self._played["network"] >= share * total):
            return False
        draw = self._drawer()
        if draw is None:
            return False
        # each pair of games plays one opponent throughout (PoolPlay)
        games, opponents, evaluated = runner.play(self.model, draw, 8)
        # for training, but not the held-out games or self-play's measures
        outbox.put(("games", pe.records_to_text(games), "", len(games), evaluated))
        for g, path in zip(games, opponents):
            current = 1 - g.pool_opponent_seat
            result = 0.5 if g.winner < 0 else float(g.winner == current)
            self._pool.append(result)
            if path is not None:
                self._against.setdefault(
                    path, collections.deque(maxlen=POOL_RESULTS)).append(result)
        self._played["pool"] += len(games)
        self._played["network"] += len(games)
        self.games += len(games)
        return True

    def _read(self, inbox) -> tuple[bool, bool]:
        """The run's messages so far: whether to stop, and whether the best
        network changed."""
        stop = changed = False
        while True:
            try:
                message = inbox.get_nowait()
            except queue.Empty:
                return stop, changed
            if message[0] == "stop":
                stop = True
            elif message[0] == "best":
                changed = True
            elif message[0] == "fog":
                self.fog_share = message[1]

    def run(self, inbox, outbox):
        """Games until told to stop."""
        config = self_play_settings(self.args, self.fog_share)
        runner = SelfPlay(self.encoding, self.device, config, parallel=self.args.parallel,
                          seed=self.seed, gpu_lock=self.gpu_lock)
        pool = PoolPlay(self.encoding, self.device, config, parallel=self.args.parallel,
                        seed=self.seed + 1,
                        gpu_lock=self.gpu_lock) if self.args.pool_share > 0 else None
        while True:
            stop, changed = self._read(inbox)
            if stop:
                if self.crazy is not None:
                    self.crazy.close()
                return
            if changed:
                self.best_steps = self._load_best()
                # answers from the old network no longer hold
                runner.clear_caches()
                if pool is not None:
                    pool.clear_caches()
            runner.set_fog_share(self.fog_share)
            if self.crazy is not None:
                self.crazy.step(outbox)
            if pool is not None:
                pool.set_fog_share(self.fog_share)
                if self._play_pool(pool, outbox):
                    outbox.put(("measures", self.measures(runner)))
                    continue
            # a few games at a time, so a new best comes in often; the
            # positions evaluated are reported as they go, not only once a
            # game finishes
            counted = [0]

            def progress(p):
                outbox.put(("progress", int(p["evaluated"]) - counted[0]))
                counted[0] = int(p["evaluated"])

            self._style_draw(runner)
            games, stats = runner.play(self.model, 8, progress=progress, progress_seconds=2.0)
            # one game in `holdout_every` kept out of training; handicap
            # games train, but aren't held out
            kept, held = [], []
            ordinary = [g for g in games
                        if g.handicap_leader < 0 and not g.catch_up and not g.styled]
            for g in games:
                self.finished += 1
                every = self.args.holdout_every
                hold = (every and self.finished % every == 0 and g.handicap_leader < 0
                        and not g.catch_up and not g.styled)
                (held if hold else kept).append(g)
            outbox.put(("games", pe.records_to_text(kept), pe.records_to_text(held),
                        len(games), int(stats["evaluated"]) - counted[0]))
            # whether each styled side trained its unit at all
            # whether each unit-styled side trained its unit at all, and the
            # tiles strategy-styled sides held at the end against ordinary ones
            self._fielded.extend(
                pe.unit_spending(g, seat)[int(style[1])] > 0
                for g in games for seat, style in enumerate(g.styles)
                if style and style[0] == pe.StyleKind.UNIT)
            for g in games:
                owners = list(g.final_territory)
                for seat, style in enumerate(g.styles):
                    if style and style[0] != pe.StyleKind.UNIT and owners:
                        self._territory[style[0].name.lower()].append(owners.count(seat))
            for g in ordinary:
                owners = list(g.final_territory)
                if owners:
                    self._territory["plain"].extend(owners.count(s) for s in range(len(g.tribes)))
            # what ordinary games' armies spend, for what style games draw from
            self._spending.extend(pe.unit_spending(g) for g in ordinary)
            if self._spending:
                runner.set_army_spending(np.mean(self._spending, axis=0).tolist())
            self._decided.extend(g.winner >= 0 for g in ordinary)
            self._stalled.extend(g.stalled for g in ordinary)
            # every seat plays each turn
            self._activity.extend(
                g.move_count / max(1, len(g.tribes) * g.turns) for g in ordinary)
            for g in games:
                leader = g.handicap_leader
                if leader >= 0:
                    self._handicap.append("nobody" if g.winner < 0 else
                                          "leader" if g.winner == leader else "trailing")
            # one-sided style games are the style entries' pool games: the
            # current (unstyled) side's result
            styled = 0
            for g in games:
                entry = style_entry(g) if self._styles else None
                if entry is None:
                    continue
                name, seat = entry
                result = 0.5 if g.winner < 0 else float(g.winner == seat)
                self._pool.append(result)
                self._against.setdefault(name, collections.deque(maxlen=POOL_RESULTS)).append(result)
                styled += 1
            self.games += len(games)
            self._played["self"] += len(games) - styled
            self._played["pool"] += styled
            outbox.put(("measures", self.measures(runner)))


# the Crazy pool entries (--pool-crazy), by flag value: their names in the
# pool's results
CRAZY_ENTRIES = {"handicap": "crazy", "fair": "crazy (no handicap)"}


class CrazyPool:
    """The real game's Crazy bot as permanent pool opponents
    (--pool-crazy): games through the oracle (crazy.play_game), a few at a
    time (--pool-crazy-parallel) in threads of their own, their positions
    evaluated together (crazy.Batcher) by the worker's current network. Each
    entry ("crazy", with its handicap; "crazy (no handicap)") is drawn by
    the pool's weighting with the networks: the entries' share of the
    weights is the share of pool games that are Crazy games, so PFSP brings
    Crazy up more while it beats the network. A game is recorded as it's
    played (our moves with the search's targets, Crazy's without) and goes
    to training as a pool game; one stopped by a rules difference, a failed
    oracle or an error of ours is dropped and counted, never stopping the
    run."""

    @staticmethod
    def wanted(args) -> bool:
        entries = [e for e in getattr(args, "pool_crazy", []) if e != "none"]
        return (bool(entries) and args.pool_share > 0 and crazy.mirror is not None
                and os.path.exists(crazy.Settings().oracle))

    def __init__(self, worker: "Worker"):
        self.worker = worker
        args = worker.args
        self.entries = [CRAZY_ENTRIES[e] for e in args.pool_crazy if e != "none"]
        # one encoding for every size (the largest), as the evaluator decodes
        self.settings = {
            name: crazy.Settings(sizes=tuple(args.map_sizes), max_turns=args.max_turns,
                                 save=os.path.join(args.dir, "crazy"),
                                 handicap=name == CRAZY_ENTRIES["handicap"])
            for name in self.entries}
        self.search = search_config(args, root_noise=True)
        self.batcher = crazy.Batcher(crazy.evaluator(
            worker.model, worker.device,
            crazy.match_encoding(next(iter(self.settings.values()))), worker.gpu_lock))
        self.pool = ThreadPoolExecutor(max_workers=max(1, args.pool_crazy_parallel))
        self.running: list = []
        self.rng = random.Random(worker.seed * 7 + 3)
        self.games = 0
        self.played = 0
        self.dropped = collections.Counter()

    def _one(self, name: str, seed: int, seat: int) -> "crazy.Outcome":
        settings = self.settings[name]
        self.batcher.started()
        try:
            return crazy.play_game(
                self.worker.model, self.worker.device, self.search, seed, seat, settings,
                self.worker.args.network_beliefs, map_type=self.rng.choice(crazy.MAP_TYPES),
                map_size=self.rng.choice(settings.sizes), evaluate=self.batcher, record=True)
        except Exception:
            return crazy.Outcome(seed, seat, [], "", None, False, 0, "error",
                                 error=traceback.format_exc())
        finally:
            self.batcher.finished()

    def _due(self) -> bool:
        """Whether another Crazy game is due: fewer running than the cap, and
        Crazy's games short of their share of the pool's (the entries' share
        of the pool weights)."""
        if len(self.running) >= self.worker.args.pool_crazy_parallel:
            return False
        w = self.worker
        share = w.pool_split()["crazy"]
        pool_games = w._played["pool"] + len(self.running)
        return self.games + len(self.running) <= share * max(1, pool_games)

    def step(self, outbox):
        """Takes the finished games (to training, their results to the
        pool's), and starts more if they're due."""
        w = self.worker
        done = [f for f in self.running if f.done()]
        self.running = [f for f in self.running if not f.done()]
        kept = []
        for f in done:
            o, name = f.result(), f.name
            self.games += 1
            if o.record is None:
                reason = ("error" if o.error is not None else "oracle failed" if o.failed
                          else "rules difference")
                self.dropped[reason] += 1
                continue
            kept.append(o.record)
            result = 0.5 if o.record.winner < 0 else float(o.record.winner == o.seat)
            w._pool.append(result)
            w._against.setdefault(name, collections.deque(maxlen=POOL_RESULTS)).append(result)
        if kept:
            self.played += len(kept)
            w._played["pool"] += len(kept)
            w.games += len(kept)
            outbox.put(("games", pe.records_to_text(kept), "", len(kept), 0))
        while self._due():
            paths = pool_snapshots(w.args.dir, w.args.pool_size, w.best_steps)
            weights = w._pool_weights(paths + self.entries)[len(paths):]
            name = self.entries[self.rng.choices(range(len(self.entries)),
                                                 weights=list(weights))[0]]
            seed = (w.seed * 1_000_003 + self.games + len(self.running)) % (1 << 31)
            future = self.pool.submit(self._one, name, seed,
                                      (self.games + len(self.running)) % 2)
            future.name = name
            self.running.append(future)

    def measures(self) -> dict:
        return {"games": self.played, "running": len(self.running),
                "dropped": dict(self.dropped)}

    def close(self):
        self.pool.shutdown(wait=False, cancel_futures=True)
        self.batcher.close()


def main(args: argparse.Namespace, seed: int, decided: list[bool], inbox, outbox,
         gpu_lock=None, threads: int | None = None):
    """A worker's whole life, in its own process (or a thread with the run's
    `gpu_lock`): games until told to stop; an error goes to the run as its
    traceback."""
    try:
        if threads is not None:
            # the network runs on the GPU: a few CPU threads are plenty, and
            # more would compete with the run's own
            torch.set_num_threads(threads)
        Worker(args, seed, decided, gpu_lock).run(inbox, outbox)
    except KeyboardInterrupt:
        # Ctrl-C reaches every process: the run stops it anyway
        pass
    except Exception:
        outbox.put(("error", traceback.format_exc()))
