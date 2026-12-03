"""Which judges positions best: the network's raw value, or a search's value
at the same budget, command search or turn search? From a run's held-out
self-play games, decided by capture: at the start of turns, each source's
value for the player to move against how the game ended. A search whose
values predict results better than the raw network's finds something the
network doesn't, and could teach it (positions reanalysed by that search
as the value's target); one that doesn't adds nothing a value target could
use. Changes no training.

    python -m stocknavalon.valuesource runs/command-lambda1-better --network runs/ninth/best.pt
"""

from __future__ import annotations

import argparse
import copy
import os
import random

import numpy as np
import torch

import polyengine as pe

from .crazy import evaluator
from .model import DTYPES, as_input, pick_device
from .play import load
from .worker import records_encoding

PHASES = [(0, 10), (10, 25), (25, 1000)]


def turn_starts(record: pe.GameRecord):
    """The game at the start of each player turn, before its first command."""
    game = record.start()
    turn = None
    for c in record.commands:
        if game.game_over:
            return
        if (game.turn, game.current_player) != turn:
            turn = (game.turn, game.current_player)
            yield game
        game.apply(c)


def positions(records: list[pe.GameRecord], count: int, seed: int) -> list[tuple[pe.Game, float]]:
    """Up to `count` turn starts drawn evenly from the decided games, each
    with the result for its player to move (+1 a win, -1 a loss)."""
    decided = [r for r in records if r.winner >= 0 and not r.stalled]
    sizes = [sum(1 for _ in turn_starts(r)) for r in decided]
    rng = random.Random(seed)
    chosen = set(rng.sample(range(sum(sizes)), min(count, sum(sizes))))
    out, index = [], 0
    for r in decided:
        for game in turn_starts(r):
            if index in chosen:
                out.append((copy.copy(game), 1.0 if r.winner == game.current_player else -1.0))
            index += 1
    return out


def search_value(found) -> float:
    """A search's value of the position for the player to move: its moves'
    values, weighted by visits (as playTurn takes it)."""
    _, visits, values = found[0], found[1], found[2]
    total = sum(visits)
    return sum(v * n for v, n in zip(values, visits)) / total if total else 0.0


def report(name: str, preds: np.ndarray, results: np.ndarray, turns: np.ndarray,
           raw: np.ndarray | None = None):
    error = np.mean((preds - results) ** 2)
    bias = np.mean(preds - results)
    phases = []
    for lo, hi in PHASES:
        m = (turns >= lo) & (turns < hi)
        phases.append(f"{np.mean((preds[m] - results[m]) ** 2):.3f}" if m.any() else "-")
    spans = "/".join(f"{lo}-{hi}" if hi < 1000 else f"{lo}+" for lo, hi in PHASES)
    print(f"  {name:<34} squared error {error:.3f}, bias {bias:+.3f}; by turns "
          f"{spans}: {' / '.join(phases)}", flush=True)
    if raw is not None:
        # paired on the same positions: much tighter than the two errors apart
        gain = (raw - results) ** 2 - (preds - results) ** 2
        spread = 2 * gain.std(ddof=1) / np.sqrt(len(gain)) if len(gain) > 1 else float("nan")
        print(f"  {'':<34} better than the raw value by {gain.mean():+.3f} ± {spread:.3f}",
              flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("run", help="a run directory: its holdout.txt")
    parser.add_argument("--network", help="the network judging (a run directory or .pt); "
                                          "by default the run's best")
    parser.add_argument("--positions", type=int, default=300)
    parser.add_argument("--evaluations", type=int, default=256,
                        help="each search's budget in network evaluations a decision")
    parser.add_argument("--command-visits", type=int, default=8,
                        help="turn search's commandVisits (search.h)")
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--device", default=None)
    parser.add_argument("--dtype", default="float16", choices=sorted(DTYPES))
    parser.add_argument("--channels", type=int, default=64)
    parser.add_argument("--blocks", type=int, default=6)
    args = parser.parse_args()

    device = torch.device(args.device) if args.device else pick_device()
    model = load(args.network or args.run, device, args.channels, args.blocks).eval()
    if device.type != "cpu":
        model = model.to(DTYPES[args.dtype])
    records = pe.load_records(os.path.join(args.run, "holdout.txt"))
    encoding = records_encoding(records)
    evaluate = evaluator(model, device, encoding)
    sample = positions(records, args.positions, args.seed)
    print(f"{len(sample)} turn starts from {len(records)} held-out games, "
          f"{args.evaluations} evaluations a search", flush=True)

    budget = dict(simulations=args.evaluations, samples=1, count_evaluations=True)
    searches = {
        "command search, transpositions": pe.search_config(**budget, transpositions=True),
        f"turn search ({args.command_visits})": pe.search_config(
            **budget, turn_search=True, command_visits=args.command_visits, horizon=3),
    }
    results = np.array([r for _, r in sample], dtype=np.float64)
    turns = np.array([g.turn for g, _ in sample])
    raw = []
    for game, _ in sample:
        planes, globals_ = encoding.encode_state(game, game.current_player)
        with torch.no_grad():
            out = model(as_input(planes[None], model, device), as_input(globals_[None], model, device))
        raw.append(float(out["value"].float().cpu().numpy().reshape(-1)[0]))
    raw = np.array(raw)
    report("raw value", raw, results, turns)
    for name, config in searches.items():
        values = [search_value(pe.search(game, encoding, evaluate, config,
                                         network_beliefs=True, seed=args.seed + i))
                  for i, (game, _) in enumerate(sample)]
        report(name, np.array(values), results, turns, raw)


if __name__ == "__main__":
    main()
