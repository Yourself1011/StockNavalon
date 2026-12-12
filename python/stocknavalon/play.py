"""Play against a trained network in the terminal: the engine's CLI (README
"Run"), with the network's search in the seats given with --bot. It searches
on determinized games, so it only knows what its own player could. Without
--seed, each game gets a random one, printed so it can be played again.

    python -m stocknavalon.play runs/second lakes Imperius Bardur --size 11 --bot 1

To watch it play itself, make every seat a bot and add --watch (Enter for
each turn) or --delay SECONDS; --pov shows each bot's own view, through its
fog, after its turn:

    python -m stocknavalon.play runs/ninth lakes Imperius Bardur --size 11 --bot 0 --bot 1 --watch

With --crazy SEAT, that seat is the real game's own Crazy bot, through the
oracle (stocknavalon.crazy.CrazySeat): the game starts on the real game's
map, every command goes to the real game first, and the rules are checked as
it goes (the first difference is shown). Against the network, or a person:

    python -m stocknavalon.play runs/ninth lakes Imperius Bardur --size 11 --bot 0 --crazy 1
    python -m stocknavalon.play runs/ninth lakes Imperius Bardur --size 11 --crazy 1

Each game is saved as a record (--save, game/played by default; '' not
to), so a position can be looked at again: its file holds one game, replayable
with pe.load_records (commands only, not the bot's search visits).

The first argument is a run directory (its best network) or a .pt file,
such as a snapshot in checkpoints/. Everything after it goes to the CLI, apart
from these options.
"""

from __future__ import annotations

import argparse
import os
import random
import sys
import time

import torch

import polyengine as pe

from . import crazy
from .model import Network, load_weights, pick_device
from .settings import add_search_arguments, side_count, side_searches


def load(path: str, device: torch.device, channels: int, blocks: int) -> Network:
    """The network in a run directory or a .pt file. A run directory's is its
    best network (best.pt, the one self-play plays and gates promote), sized
    by its checkpoint. Snapshots don't record their size, so `channels` and
    `blocks` are for those."""
    config = {}
    if os.path.isdir(path):
        checkpoint = os.path.join(path, "checkpoint.pt")
        config = torch.load(checkpoint, map_location="cpu").get("config", {})
        best = os.path.join(path, "best.pt")
        path = best if os.path.exists(best) else checkpoint
    state = torch.load(path, map_location=device)
    config = state.get("config", config)
    model = Network(pe.Encoding(), config.get("channels", channels),
                    config.get("blocks", blocks)).to(device)
    load_weights(model, state["model"])
    print(f"{path}: {state.get('steps', '?')} training steps", file=sys.stderr)
    return model.eval()


def main():
    parser = argparse.ArgumentParser(
        description="Play against a trained network; other arguments go to the CLI.")
    parser.add_argument("checkpoint", help="a run directory or a .pt file")
    # the run's search (run.py's defaults): turn search 8, the most likely
    # command first, transpositions
    add_search_arguments(parser, simulations=200, samples=4, turn_search=["8"],
                         replies=["likely"], transpositions=["on"])
    parser.add_argument("--explain", action="store_true",
                        help="after each bot turn, list its decisions: the command "
                             "played and the search's leading moves, with their "
                             "priors, visits and values (gives away the bot's "
                             "thinking, so for watching bots)")
    parser.add_argument("--plan", nargs="+", choices=["none", "bridge", "naval", "convert"],
                        help="a forced plan (notes/design.md, \"Forced openings\"): "
                             "one for every bot, or one per seat (seat 0 first)")
    parser.add_argument("--plan-turns", type=int, default=20,
                        help="turns a forced plan lasts, from its start")
    parser.add_argument("--plan-when-ahead", type=float,
                        help="start the plans once the seat's evaluation reaches this "
                             "(by default from the start)")
    parser.add_argument("--crazy", type=int, metavar="SEAT",
                        help="this seat is played by the real game's own Crazy bot "
                             "(stocknavalon.crazy; needs the oracle built and the game "
                             "set up), on the real game's map, in lockstep with ours "
                             "and its rules checked on the way")
    parser.add_argument("--crazy-save", default=os.path.join("game", "crazy"),
                        help="with --crazy, where the real state and ours are saved at a "
                             "rules difference (kept out of git, with the game's files)")
    parser.add_argument("--device", default=None)
    parser.add_argument("--network-beliefs", action=argparse.BooleanOptionalAction,
                        default=True,
                        help="sample the hidden state from the network's belief "
                             "heads, as in training with fog (else fixed priors)")
    parser.add_argument("--peace-treaties", action=argparse.BooleanOptionalAction,
                        default=False,
                        help="allow peace treaties (off, as in training)")
    parser.add_argument("--save", default=os.path.join("game", "played"),
                        help="where each game's record goes, a file a game ('' not to save)")
    parser.add_argument("--channels", type=int, default=64)
    parser.add_argument("--blocks", type=int, default=6)
    args, rest = parser.parse_known_args()
    # a new game each time unless a seed is given; printed, to play it again
    if "--seed" not in rest:
        seed = random.randrange(2**32)
        rest += ["--seed", str(seed)]
        print(f"seed {seed}", file=sys.stderr)
    if not args.peace_treaties:
        rest.append("--no-treaties")

    device = torch.device(args.device) if args.device else pick_device()
    model = load(args.checkpoint, device, args.channels, args.blocks)
    # an encoding of the game's map size
    encoding = pe.Encoding(map_size=cli_game(rest)[2])

    evaluate = crazy.evaluator(model, device, encoding)

    # the per-side flags (--turn-search, --replies, --backup): one value for
    # every bot, or one per seat (seat 0 first)
    seats = side_searches(args, side_count(args))
    hooks = {}
    crazy_seat = None
    # a game against Crazy starts on the real game's map, which can't be made
    # again: those aren't saved
    recorder = Recorder(rest) if args.save and args.crazy is None else None
    if recorder is not None:
        hooks = dict(before_command=recorder.before_command)
    if args.crazy is not None:
        crazy_seat = start_crazy(args.crazy, rest, args.crazy_save)
        hooks = dict(start=crazy_seat.start, before_command=crazy_seat.before_command,
                     outside_seats=[args.crazy], outside_turn=crazy_seat.turn)
    try:
        code = pe.run_cli(rest, encoding, evaluate, seats[0],
                          network_beliefs=args.network_beliefs, explain=args.explain,
                          seat_search=seats if len(seats) > 1 else [],
                          seat_plans=args.plan * 2 if args.plan and len(args.plan) == 1
                          else args.plan or [],
                          plan_turns=args.plan_turns,
                          plan_when_ahead=float("nan") if args.plan_when_ahead is None
                          else args.plan_when_ahead, **hooks)
    finally:
        if crazy_seat is not None:
            crazy_seat.close()
        if recorder is not None:
            recorder.save(args.save)
    sys.exit(code)


class Recorder:
    """The game the CLI plays, as a record (CLI hooks' before_command): its
    map made again from the arguments (cli_game), checked against the game's
    own, and every command as it's played."""

    def __init__(self, rest: list[str]):
        self.map_type, _, self.size, self.seed = cli_game(rest)
        self.record = None
        self.off = self.map_type.upper() not in pe.MapType.__members__
        if self.off:
            print("not saving: the game isn't on a generated map", file=sys.stderr)

    def before_command(self, game, command):
        if self.off:
            return
        if self.record is None:
            game_map = pe.generate_map([p.tribe for p in game.players],
                                       pe.MapType[self.map_type.upper()], self.size, self.seed)
            self.record = pe.record_start(game, game_map)
            start = self.record.start()
            if any(a.terrain != b.terrain for a, b in zip(start.tiles, game.tiles)):
                print("not saving: the map made again differs from the game's", file=sys.stderr)
                self.off, self.record = True, None
                return
        self.record.add_move(game, command, None)

    def save(self, folder: str):
        if self.off or self.record is None or not self.record.commands:
            return
        pe.complete_record(self.record)
        os.makedirs(folder, exist_ok=True)
        path = os.path.join(folder, time.strftime("%Y%m%d-%H%M%S") + f"-{self.seed}.txt")
        pe.save_records([self.record], path, append=False)
        print(f"saved {path} ({len(self.record.commands)} commands)", file=sys.stderr)


def cli_game(rest: list[str]) -> tuple[str, list[str], int, int]:
    """The game the CLI's arguments ask for: the map type and tribes
    (positional), --size and --seed, with the CLI's defaults."""
    cli = argparse.ArgumentParser(add_help=False)
    cli.add_argument("positional", nargs="*")
    cli.add_argument("--size", type=int, default=14)
    cli.add_argument("--seed", type=int, default=0)
    known, _ = cli.parse_known_args(rest)
    map_type = (known.positional or ["lakes"])[0].lower()
    tribes = [t.lower() for t in known.positional[1:]] or ["imperius", "bardur"]
    return map_type, tribes, known.size, known.seed


def start_crazy(seat: int, rest: list[str], save: str) -> crazy.CrazySeat:
    """The Crazy seat for the CLI's arguments (cli_game)."""
    map_type, tribes, size, seed = cli_game(rest)
    if len(tribes) != 2:
        raise SystemExit("--crazy plays two-player games")
    return crazy.CrazySeat(seat, tribes, seed,
                           crazy.Settings(type=map_type, sizes=(size,), save=save))

if __name__ == "__main__":
    main()
