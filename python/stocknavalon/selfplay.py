"""Self-play with the network: many games at once in C++, every waiting
position across them evaluated in one batch (docs/stockNavalon.md section
5).

The games are split between two sessions that take turns, so the CPU and the
GPU work at the same time: while the GPU evaluates one session's batch, the
CPU prepares the other's (advancing its games, encoding its positions) and
feeds it the previous results. PyTorch runs on the GPU asynchronously until a
result is copied back, which is what lets the two overlap.
"""

from __future__ import annotations

import contextlib
import time

import numpy as np
import torch

import polyengine as pe

from .model import Network, as_input, belief_outputs, tie_breaks


class _Pending:
    """A batch launched on the GPU, not yet collected: its outputs in one
    float32 tensor, so collecting it is one copy back (one wait for the GPU)
    rather than one per output: the move logits, the values, the tie-breaks
    (the predicted score lead and turns left, [B, 2]) and the raw belief
    outputs of the positions that want them."""

    def __init__(self, moves: torch.Tensor, values: torch.Tensor, size: int,
                 beliefs: torch.Tensor | None, tie_breaks: torch.Tensor):
        self.size = size
        self.shapes = [tuple(moves.shape), tuple(values.shape), tuple(tie_breaks.shape)]
        parts = [moves, values, tie_breaks]
        if beliefs is not None:
            self.shapes.append(tuple(beliefs.shape))
            parts.append(beliefs)
        self.flat = torch.cat([p.float().reshape(-1) for p in parts])

    def outputs(self) -> list[np.ndarray]:
        """The outputs on the CPU, after one copy back: moves, values,
        tie-breaks, and beliefs or None."""
        flat = self.flat.cpu().numpy()
        out, at = [], 0
        for shape in self.shapes:
            n = int(np.prod(shape))
            out.append(np.ascontiguousarray(flat[at:at + n].reshape(shape)))
            at += n
        return out + [None] * (4 - len(out))


# Where self-play's time goes, in seconds (SelfPlay.times): the CPU (advancing
# games, encoding, handing results back), waiting for the GPU lock (training
# or a gate using the GPU), and the GPU (queueing a batch and waiting for its
# results). Mostly the CPU means more cores would help; mostly the GPU or the
# lock, a faster GPU.
TIMES = ("cpu", "lock", "gpu")


class _Clock:
    def __init__(self, times: dict[str, float]):
        self.times, self.last = times, time.perf_counter()

    def to(self, kind: str):
        """The time since the last call goes to `kind`."""
        now = time.perf_counter()
        self.times[kind] += now - self.last
        self.last = now


@torch.no_grad()
def _launch(networks: list, session: pe.SelfPlaySession, encoding: pe.Encoding,
            device: torch.device, gpu_lock, clock: _Clock, route=None) -> _Pending | None:
    """Prepares the session's waiting positions on the CPU and starts the
    network on them, without waiting for it: one network for every position,
    or one per side (a match), or per `route(sides, games)`, which gives each
    position's group and a network per group (opponent-pool games, an
    opponent per game: PoolPlay), each group's outputs put together on the
    GPU. Only each position's move logits are kept
    (logits[rows, slots]), so a few KB come back from the GPU instead of
    every slot of every position."""
    planes, globals_, _ = session.pending_inputs(encoding, legal=False)
    b = len(planes)
    if b == 0:
        clock.to("cpu")
        return None
    rows, slots = session.pending_slots(encoding)
    belief_rows = session.pending_belief_rows()
    if route is None and all(n is networks[0] for n in networks):
        clock.to("cpu")
        model = networks[0]
        with gpu_lock:
            clock.to("lock")
            out = model(as_input(planes, model, device), as_input(globals_, model, device))
            moves = out["policy"][torch.from_numpy(rows).to(device),
                                  torch.from_numpy(slots).to(device)]
            beliefs = (belief_outputs(out, torch.from_numpy(belief_rows).to(device), encoding)
                       if len(belief_rows) else None)
            clock.to("gpu")
        return _Pending(moves, out["value"], b, beliefs, tie_breaks(out))

    side_of = session.pending_sides()
    group_of, networks = ((side_of, networks) if route is None
                          else route(side_of, session.pending_games()))
    clock.to("cpu")
    on = lambda a: torch.from_numpy(a).to(device)
    with gpu_lock:
        clock.to("lock")
        moves = torch.zeros(len(slots), device=device)
        values = torch.zeros(b, device=device)
        ties = torch.zeros((b, 2), device=device)
        beliefs = (torch.zeros((len(belief_rows), encoding.belief_output_count), device=device)
                   if len(belief_rows) else None)
        for group, network in enumerate(networks):
            idx = np.nonzero(group_of == group)[0]
            if len(idx) == 0:
                continue
            assert network is not None  # only network sides' positions are pending
            # this side's positions, and its moves among all the moves
            local = np.full(b, -1, np.int64)
            local[idx] = np.arange(len(idx))
            out = network(as_input(planes[idx], network, device),
                          as_input(globals_[idx], network, device))
            mine = np.nonzero(group_of[rows] == group)[0]
            moves[on(mine)] = out["policy"][on(local[rows[mine]]), on(slots[mine])].float()
            values[on(idx)] = out["value"].float()
            ties[on(idx)] = tie_breaks(out).float()
            mine = np.nonzero(group_of[belief_rows] == group)[0]
            if len(mine):
                beliefs[on(mine)] = belief_outputs(out, on(local[belief_rows[mine]]),
                                                   encoding).float()
        clock.to("gpu")
    return _Pending(moves, values, b, beliefs, ties)


def _collect(session: pe.SelfPlaySession, encoding: pe.Encoding,
             pending: _Pending, gpu_lock, clock: _Clock):
    """Waits for the batch's results and gives them to the session."""
    clock.to("cpu")
    with gpu_lock:
        clock.to("lock")
        moves, values, ties, beliefs = pending.outputs()
        clock.to("gpu")
    session.submit_move_logits(encoding, moves, values, beliefs, ties)
    clock.to("cpu")


def alternate(sessions: list[pe.SelfPlaySession], networks: list, encoding: pe.Encoding,
              device: torch.device, gpu_lock, launching, clock: _Clock | None = None,
              route=None):
    """Sessions taking turns, so the CPU and the GPU work at the same time:
    while the GPU evaluates one session's batch, the CPU prepares the next
    one's and feeds the previous results in. Yields each session as its
    batch's results go in, with the batch's size. New batches are launched
    while `launching()`; once it's false, what's in flight is collected and
    it stops, leaving the sessions with nothing pending. `clock`, if given,
    gets the time split (TIMES); `route`, as _launch's."""
    clock = clock if clock is not None else _Clock(dict.fromkeys(TIMES, 0.0))
    pending: list[_Pending | None] = [None] * len(sessions)
    current = 0
    while launching() or any(p is not None for p in pending):
        if pending[current] is None and launching():
            # the CPU work outside the lock, queueing the GPU's inside
            pending[current] = _launch(networks, sessions[current], encoding, device,
                                       gpu_lock, clock, route)
        other = (current + 1) % len(sessions)
        waiting = pending[other]
        if waiting is not None:
            _collect(sessions[other], encoding, waiting, gpu_lock, clock)
            pending[other] = None
            yield sessions[other], waiting.size
            clock.to("cpu")
        current = other


class SelfPlay:
    """Continuous self-play: games keep going between calls, so a call ends
    as soon as enough games have finished, without waiting for the slowest
    (game lengths are heavy-tailed). A finished game's slot starts a new one
    at once, so batches stay full. Games carry on across calls with whatever
    network is passed next."""

    def __init__(self, encoding: pe.Encoding, device: torch.device,
                 config: pe.SelfPlayConfig, parallel: int = 64, seed: int = 0, gpu_lock=None):
        self.encoding, self.device = encoding, device
        # shared with training when both run at once, around GPU work
        self.gpu_lock = gpu_lock if gpu_lock is not None else contextlib.nullcontext()
        # effectively endless: games are taken as they finish
        endless = 1 << 30
        self.sessions = [pe.SelfPlaySession(config, parallel, endless, seed * 2 + i)
                         for i in range(2)]
        # running totals over every call (TIMES)
        self.times = dict.fromkeys(TIMES, 0.0)
        # the evaluation cache's lookups and hits, running totals
        self.cache = [0, 0]
        # decisions searched and those with a policy target, running totals
        # (games still playing included)
        self.decisions = [0, 0]

    def clear_caches(self):
        """Forget cached evaluations: for a new network."""
        for session in self.sessions:
            session.clear_cache()

    def set_fog_share(self, share: float):
        """The share of games started from now on that have fog."""
        for session in self.sessions:
            session.set_fog_share(share)

    def set_style_draw(self, share: float, weights: list[float],
                       mirror_weights: list[float] | None = None):
        """The share of one-sided style games started from now on, their
        styles' weights (the opponent pool's draw: SelfPlayConfig.style_weights)
        and the mirrors' (SelfPlayConfig.mirror_weights; None: the usual draw)."""
        for session in self.sessions:
            session.set_style_draw(share, weights, mirror_weights or [])

    def set_army_spending(self, spending: list[float]):
        """What style games started from now on draw from (per unit type, the
        recent armies' spending on it: SelfPlayConfig.army_spending)."""
        for session in self.sessions:
            session.set_army_spending(spending)

    def play(self, model: Network, games: int, progress=None,
             progress_seconds: float = 30.0) -> tuple[list[pe.GameRecord], dict[str, float]]:
        """Plays until at least `games` more have finished (games finishing in
        the same batch all come back), with this network. Returns those
        records, and stats: positions evaluated, batches, seconds."""
        return self._play([model], games, progress, progress_seconds)

    def _play(self, networks: list, games: int, progress=None,
              progress_seconds: float = 30.0,
              route=None) -> tuple[list[pe.GameRecord], dict[str, float]]:
        """play, with one network for every side, one per side, or per
        `route` (_launch's)."""
        for network in networks:
            network.eval()
        encoding, device, sessions = self.encoding, self.device, self.sessions
        records = []
        evaluated = batches = 0
        start = reported = time.perf_counter()
        clock = _Clock(self.times)
        # once enough games are in, only what's in flight is collected
        for session, size in alternate(sessions, networks, encoding, device, self.gpu_lock,
                                       lambda: len(records) < games, clock, route):
            evaluated += size
            batches += 1
            lookups, hits = session.cache_stats()
            self.cache[0] += lookups
            self.cache[1] += hits
            decisions, targets = session.decision_stats()
            self.decisions[0] += decisions
            self.decisions[1] += targets
            records.extend(session.take_finished())
            now = time.perf_counter()
            if progress is not None and now - reported >= progress_seconds:
                reported = now
                progress({"finished": len(records), "games": games,
                          "evaluated": evaluated, "batches": batches,
                          "seconds": now - start})
        return records, {"evaluated": evaluated, "batches": batches,
                         "seconds": time.perf_counter() - start}


class PoolPlay(SelfPlay):
    """Opponent-pool games, continuously (as SelfPlay, two sessions taking
    turns): the current network against earlier ones, with self-play's
    settings but no handicaps; only the current network's moves get training
    targets. Games come in pairs, as gates' do (the same map and tribes, the
    current network in each seat), and each pair plays one opponent from
    start to end, drawn when it first needs one: with hundreds of games in
    flight, an opponent shared by all of them would change many times within
    each game, and its results would go to whichever was drawn last."""

    def __init__(self, encoding: pe.Encoding, device: torch.device,
                 config: pe.SelfPlayConfig, parallel: int = 64, seed: int = 0, gpu_lock=None):
        config = config.copy()
        config.handicap_share = 0.0
        config.style_mirror_share = 0.0
        config.style_share = 0.0
        config.sides = ["network", "network"]
        config.paired = True
        config.train_sides = [True, False]
        super().__init__(encoding, device, config, parallel, seed, gpu_lock)
        self._model = None
        # each pair's opponent, by its game seed (shared by the pair), and
        # its games finished so far
        self._opponents: dict[int, tuple[str, Network]] = {}
        self._finished: dict[int, int] = {}

    def play(self, model: Network, draw,
             games: int) -> tuple[list[pe.GameRecord], list[str | None], int]:
        """Plays until at least `games` more have finished, a new pair's
        opponent from `draw()`, a (name, network). Returns those records,
        each one's opponent by name (None if it ended before the opponent's
        first move), and the positions evaluated."""
        if self._model != id(model):
            # cached answers came from another network (or older weights,
            # cleared by the caller's clear_caches)
            self.clear_caches()
            self._model = id(model)

        def route(sides: np.ndarray, games_of: np.ndarray):
            group_of = np.zeros(len(sides), np.int64)
            networks, group = [model], {}
            theirs = np.nonzero(sides == 1)[0]
            seeds, inverse = np.unique(games_of[theirs], return_inverse=True)
            for k, seed in enumerate(seeds.tolist()):
                if seed not in self._opponents:
                    self._opponents[seed] = draw()
                network = self._opponents[seed][1]
                if id(network) not in group:
                    group[id(network)] = len(networks)
                    networks.append(network)
                group_of[theirs[inverse == k]] = group[id(network)]
            return group_of, networks

        records, stats = self._play([model], games, route=route)
        names = []
        for r in records:
            seed = r.game_seed
            names.append(self._opponents[seed][0] if seed in self._opponents else None)
            # a pair's opponent is kept until both its games are done
            self._finished[seed] = self._finished.get(seed, 0) + 1
            if self._finished[seed] == 2:
                self._opponents.pop(seed, None)
                del self._finished[seed]
        return records, names, int(stats["evaluated"])


def play(model: Network, encoding: pe.Encoding, device: torch.device,
         games: int, config: pe.SelfPlayConfig, parallel: int = 64, seed: int = 0,
         progress=None,
         progress_seconds: float = 30.0) -> tuple[list[pe.GameRecord], dict[str, float]]:
    """`games` self-play games from scratch with these settings (see SelfPlay
    for continuous self-play). Returns the records, and stats."""
    runner = SelfPlay(encoding, device, config, parallel=parallel, seed=seed)
    return runner.play(model, games, progress, progress_seconds)
