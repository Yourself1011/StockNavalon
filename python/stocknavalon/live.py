"""stockNavalon in the real game (docs/live.md): the app's AI seats played by
the network. The app runs with src/live's library loaded, which hands each of
its AI's decisions here over a socket; this follows the app's game on a copy
in the oracle and on our engine (mirror.Lockstep), searches on ours, and
answers with the command to play. Seats it doesn't play (the person's,
nature's) are passed back to the app.

    python -m stocknavalon.live runs/followlatest

Start it before or after the app; while it isn't connected the app's own AI
plays. Ctrl-C hands the seats back to the app's AI.
"""

from __future__ import annotations

import argparse
import json
import os
import socket
import sys
import time

import torch

import polyengine as pe

from . import crazy
from .model import pick_device
from .settings import add_search_arguments, side_searches

sys.path.insert(0, os.path.join(crazy.ROOT, "src", "oracle"))
import mapstats  # noqa: E402
import mirror  # noqa: E402

SOCKET = "/tmp/stocknavalon-live.sock"


class App:
    """The app's side of the socket: its decisions, and its answers to
    requests in the oracle's terms (initial, commands, state, legal)."""

    def __init__(self, path: str = SOCKET, wait: bool = True):
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.connect(path)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                self.sock.close()
                if not wait:
                    raise
                time.sleep(1)
        self.file = self.sock.makefile("rw", buffering=1, encoding="utf-8", newline="\n")

    def decision(self) -> dict | None:
        """The next decision the app's AI asks for; None once it's gone."""
        line = self.file.readline()
        return json.loads(line) if line else None

    def ask(self, request: str):
        self.file.write(request + "\n")
        self.file.flush()
        line = self.file.readline()
        if not line:
            raise ConnectionError("the app went away")
        reply = json.loads(line)
        if isinstance(reply, dict) and "error" in reply:
            raise RuntimeError(f"the app couldn't answer {request.split()[0]}: {reply['error']}")
        return reply

    def answer(self, word: str):
        """Ends the decision: "play k", "pass" (the app's AI decides) or
        "none" (no trigger: the AI's move is asked next)."""
        self.file.write(word + "\n")
        self.file.flush()

    def close(self):
        self.sock.close()


def map_type(state: dict) -> str:
    """Our map type for the game's MapPreset."""
    preset = state["Settings"]["mapPreset"].lower()
    return {v: k for k, v in mapstats.PRESETS.items()}.get(preset, preset)


class Session:
    """One of the app's games, followed: its starting state read back in the
    oracle (mirror.LoadedGame), then every command the app played, on that
    copy and on our engine, in lockstep (random outcomes fixed from the copy,
    the two compared before each command as in the mirror)."""

    def __init__(self, initial: dict, oracle: str, build: str, log=print):
        self.initial = initial["state"]
        self.log = log
        self.real = mirror.LoadedGame(oracle, build, initial["version"], initial["state"])
        self.oracle, self.build = oracle, build
        # commands already in the starting state aren't replayed
        self.done = self.real.ask("commands 0 0")["count"]
        self.lockstep = None
        self.checking = True
        # the game's over on both: nothing more to follow or decide
        self.over = False
        # (before its StartMatchCommand a game is Unknown or Lobby)
        if self.real.state()["CurrentState"] in ("Started", "FinalTurn", "Ended"):
            self._start()

    def _start(self):
        state = self.real.state()
        tribes = [p["tribe"].lower() for p in state["PlayerStates"] if p["Id"] != mirror.NATURE]
        args = argparse.Namespace(oracle=self.oracle, build=self.build, type=map_type(state),
                                  size=state["Settings"]["MapSize"], history=6, save=None)
        self.lockstep = mirror.Lockstep(args, state["Seed"], tribes, real=self.real)
        self.log(f"following a {args.type} game, {' against '.join(tribes)}")

    @property
    def game(self) -> pe.Game:
        return self.lockstep.game

    def legal(self) -> list:
        """The real legal list now, our game compared with the copy first
        (a difference is shown once, then no longer checked)."""
        step = self.lockstep
        step.finish_reward(step.game)
        legal = step.legal()
        if step.over(step.game, legal):
            self.over = True
        elif self.checking:
            try:
                step.check(step.game, legal)
            except mirror.Difference as d:
                self.checking = False
                self.log(f"rules check: {d.verdict} (not checked from here on)")
                for line in d.detail:
                    self.log("    " + line)
        return legal

    def follow(self, commands: list[dict]):
        """The app's commands since the last call, played on both."""
        for c in commands:
            command = c["command"]
            self.done += 1
            if self.lockstep is None:
                reply = self.real.apply(("run", c["hex"]))
                if reply:
                    raise RuntimeError(f"the copy rejected {command['$type']}: {reply}")
                if command["$type"] == "StartMatchCommand":
                    self._start()
                continue
            if self.over or command.get("PlayerId") == mirror.NATURE:
                continue  # (the lockstep ends nature's turns itself)
            self.legal()
            if self.over:
                continue
            ours = mirror.to_command(command, self.game, self.lockstep.seat_of)
            self.lockstep.play(self.game, ("run", c["hex"]), command, ours)


def same_command(a: dict, b: dict) -> bool:
    return json.dumps(a, sort_keys=True) == json.dumps(b, sort_keys=True)


class Player:
    """Answers the app's decisions: the seats it plays searched on our game,
    the others passed back."""

    def __init__(self, app: App, pick, seats: set[str] | None, oracle: str, build: str, log=print):
        self.app, self.pick, self.seats = app, pick, seats
        self.oracle, self.build, self.log = oracle, build, log
        self.session: Session | None = None
        # set once following the game failed: the app's AI plays it out
        self.given_up = False

    def plays(self, decision: dict) -> bool:
        player = decision["player"]
        if player in (mirror.NATURE, decision.get("local")):
            return False
        if self.seats is None:
            return True
        state = self.session.real.state() if self.session else self.app.ask("state")
        tribe = next((p["tribe"].lower() for p in state["PlayerStates"] if p["Id"] == player), None)
        return tribe in self.seats

    def catch_up(self):
        initial = self.app.ask("initial")
        if self.session is None or initial["state"] != self.session.initial:
            if self.session is not None:
                self.session.real.close()
            self.session = Session(initial, self.oracle, self.build, self.log)
            self.given_up = False
            app = self.app.ask("version")["version"]
            if app != self.session.real.version:
                self.log(f"the app is game version {app} and the oracle's pinned build "
                         f"{self.session.real.version}: rules may differ (src/oracle/setup.sh "
                         "pins the app's)")
        self.session.follow(self.app.ask(f"commands {self.session.done}")["commands"])

    def handle(self, decision: dict):
        if not self.plays(decision):
            self.app.answer("pass")
            return
        try:
            self.catch_up()
        except (mirror.Difference, RuntimeError, ValueError) as e:
            if not self.given_up:
                self.log(f"can't follow the game ({e}): the app's AI plays this game")
                self.given_up = True
        session = self.session
        if self.given_up or session is None or session.lockstep is None:
            self.app.answer("pass")
            return
        if decision["decide"] == "trigger":
            # its answer (a reward, a peace offer) comes as a move next
            self.app.answer("none")
            return
        game = session.game
        legal = session.legal()
        if session.over or game.current_player != session.lockstep.seat_of.get(decision["player"]):
            self.app.answer("pass")
            return
        command = self.pick(game)
        k = session.lockstep.find(game, legal, command)
        live = self.app.ask("legal")
        if len(live) != len(legal) or not same_command(live[k], legal[k]):
            # the same game should list the same commands in the same order
            matches = [i for i, c in enumerate(live) if same_command(c, legal[k])]
            if not matches:
                self.log(f"the app doesn't offer {game.describe(command)}: its AI decides")
                self.app.answer("pass")
                return
            k = matches[0]
        self.log(f"turn {game.turn}: {game.describe(command)}")
        self.app.answer(f"play {k}")

    def run(self):
        while (decision := self.app.decision()) is not None:
            try:
                self.handle(decision)
            except ConnectionError:
                raise
            except Exception:
                # never leave the app waiting: its AI takes this one
                import traceback
                self.log(traceback.format_exc().rstrip())
                self.log("(the app's AI decides this one)")
                self.app.answer("pass")


def searcher(model, device, search: pe.SearchConfig, network_beliefs: bool = True):
    """pick(game): the search's move on our game, a legal one (as the Crazy
    matches pick, crazy.play_game)."""
    encoding = pe.Encoding()
    evaluate = crazy.evaluator(model, device, encoding)
    moves = [0]

    def pick(game: pe.Game) -> pe.Command:
        found = pe.search(game, encoding, evaluate, search, network_beliefs=network_beliefs,
                          seed=moves[0])
        moves[0] += 1
        commands, visits, chosen = found[0], found[1], found[4]
        legal = {mirror.command_key(c) for c in game.legal_commands()}
        order = sorted(range(len(commands)), key=lambda i: (i != chosen, -visits[i]))
        return next((commands[i] for i in order if mirror.command_key(commands[i]) in legal),
                    game.legal_commands()[0])

    return pick


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("checkpoint", help="a run directory (its best network) or a .pt file")
    parser.add_argument("--seats", nargs="+", metavar="TRIBE",
                        help="the tribes to play; by default every seat but the person's")
    parser.add_argument("--socket", default=SOCKET)
    parser.add_argument("--oracle", default=crazy.Settings.oracle)
    parser.add_argument("--build", default=crazy.Settings.build)
    parser.add_argument("--device", default=None)
    parser.add_argument("--network-beliefs", action=argparse.BooleanOptionalAction, default=True)
    parser.add_argument("--channels", type=int, default=64)
    parser.add_argument("--blocks", type=int, default=6)
    # (each decision holds the app until it's searched: about 0.2 s at
    # --evaluations 128 --samples 1, 1.5 s at 512 and 2, 3 s at 200 and 4)
    add_search_arguments(parser, simulations=128, samples=2, turn_search=["8"],
                         replies=["likely"])
    args = parser.parse_args()

    from .play import load
    device = torch.device(args.device) if args.device else pick_device()
    model = load(args.checkpoint, device, args.channels, args.blocks)
    pick = searcher(model, device, side_searches(args, 1)[0], args.network_beliefs)
    seats = {s.lower() for s in args.seats} if args.seats else None
    print(f"waiting for the app on {args.socket}", flush=True)
    while True:
        app = App(args.socket)
        print("connected: the app's AI seats are stockNavalon's", flush=True)
        try:
            Player(app, pick, seats, args.oracle, args.build,
                   log=lambda s: print(s, flush=True)).run()
        except ConnectionError:
            pass
        finally:
            app.close()
        print("the app went away; waiting for it again", flush=True)


if __name__ == "__main__":
    main()
