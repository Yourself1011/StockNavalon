"""stockNavalon in the real game (docs/live.md): the app's AI seats played by
the network. The app runs with src/live's library loaded, which hands each of
its AI's decisions here over a socket; this follows the app's game on a copy
in the oracle and on our engine (mirror.Lockstep), searches on ours, and
answers with the command to play. Seats it doesn't play (the person's,
nature's) are passed back to the app.

    python -m stocknavalon.live runs/followlatest

Start it before or after the app; while it isn't connected the app's own AI
plays. Each game followed is saved as a record (--save, game/played by
default; '' not to), rewritten at each turn and when it ends, so a position
can be replayed and searched again. Ctrl-C hands the seats back to the app's AI. With --eval, each side's
evaluation is shown under the log, written over itself (Watcher): yours from
a short search on what you can see, refined step by step on your turns (not
during the AI's), and the AI's from its own last search.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import queue
import shutil
import socket
import sys
import threading
import time

import torch

import polyengine as pe

from . import crazy
from .model import as_input, pick_device
from .settings import add_search_arguments, modified, side_searches
from .valuesource import search_value

sys.path.insert(0, os.path.join(crazy.ROOT, "src", "oracle"))
import mapstats  # noqa: E402
import mirror  # noqa: E402

SOCKET = "/tmp/stocknavalon-live.sock"


class App:
    """The app's side of the socket: its decisions and events (its game, as
    it changes), in order, and its answers to requests in the oracle's terms
    (initial, commands, state, legal). A thread reads everything as it comes,
    so the app never waits on a full socket."""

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
        # decisions and events; and the answers to requests
        self.inbox: queue.Queue = queue.Queue()
        self.replies: queue.Queue = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        try:
            for line in self.file:
                message = json.loads(line)
                told = isinstance(message, dict) and ("decide" in message or "event" in message)
                (self.inbox if told else self.replies).put(message)
        except (OSError, ValueError):
            pass
        self.inbox.put(None)
        self.replies.put(None)

    def next(self, timeout: float | None = None) -> dict | None:
        """The next decision or event; None once the app's gone. With a
        timeout, queue.Empty if nothing came."""
        return self.inbox.get(timeout=timeout)

    def ask(self, request: str):
        """The app's answer (it answers during a decision)."""
        self.file.write(request + "\n")
        self.file.flush()
        reply = self.replies.get(timeout=300)
        if reply is None:
            raise ConnectionError("the app went away")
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

    def __init__(self, initial: dict, oracle: str, build: str, log=print, save: str = ""):
        self.initial = initial["state"]
        self.log = log
        # where the game's record goes ("" for nowhere), once it's started
        self.save_dir, self.save_path, self.saved_turn = save, None, -1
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
        if self.save_dir:
            self.lockstep.start_record()
            self.save_path = os.path.join(
                self.save_dir, time.strftime("%Y%m%d-%H%M%S") + f"-{state['Seed']}.txt")

    def save(self):
        """The game so far, as a record (Lockstep.record, completed), over the
        last save."""
        record = self.lockstep.record if self.lockstep is not None else None
        if self.save_path is None or record is None or not record.commands:
            return
        try:
            pe.complete_record(record)
            os.makedirs(self.save_dir, exist_ok=True)
            pe.save_records([record], self.save_path, append=False)
            self.saved_turn = self.game.turn
        except Exception as e:
            # saving is a nicety: the game goes on
            self.log(f"couldn't save the game: {e!r}")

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
        # kept up to date a turn at a time, and once it's over
        if self.lockstep is not None and (self.game.turn != self.saved_turn or self.over):
            self.save()


def same_command(a: dict, b: dict) -> bool:
    return json.dumps(a, sort_keys=True) == json.dumps(b, sort_keys=True)


class Player:
    """Answers the app's decisions: the seats it plays searched on our game,
    the others passed back. Follows the app's events between them, and with
    a Watcher, shows the evaluations."""

    def __init__(self, app: App, pick, seats: set[str] | None, oracle: str, build: str, log=print,
                 watcher: Watcher | None = None, save: str = ""):
        self.app, self.pick, self.seats = app, pick, seats
        self.save = save
        self.oracle, self.build, self.log = oracle, build, log
        self.watcher = watcher
        self.session: Session | None = None
        # set once following the game failed: the app's AI plays it out
        self.given_up = False
        # the person's player id, as the app last said (-1: none)
        self.local = -1
        # the AI's own view: per seat, its value at its last move, and the turn
        self.ai_values: dict[int, tuple[float, int]] = {}

    def plays(self, decision: dict) -> bool:
        return self.plays_id(decision["player"], decision.get("local"))

    def plays_id(self, player: int, local) -> bool:
        if player in (mirror.NATURE, local):
            return False
        if self.seats is None:
            return True
        state = self.session.real.state() if self.session else self.app.ask("state")
        tribe = next((p["tribe"].lower() for p in state["PlayerStates"] if p["Id"] == player), None)
        return tribe in self.seats

    def on_event(self, event: dict):
        """The app's game, sent when it's new to us (a new game, or one under
        way when we connected: with its starting state) or has new commands:
        the ones not followed yet are followed now, so the game's followed
        between decisions (a gap waits for the next decision's catch_up)."""
        self.local = event.get("local", self.local)
        try:
            initial = event.get("initial")
            if initial is not None and (self.session is None or initial["state"] != self.session.initial):
                self.close_session()
                self.session = Session(initial, self.oracle, self.build, self.log, self.save)
                self.given_up = False
                self.ai_values.clear()
            if self.session is None or self.given_up:
                return
            skip = self.session.done - event["from"]
            commands = event["since"]["commands"]
            if skip < 0 or skip >= len(commands):
                return
            self.session.follow(commands[skip:])
        except (mirror.Difference, RuntimeError, ValueError) as e:
            if not self.given_up:
                self.log(f"can't follow the game ({e}): the app's AI plays this game")
                self.given_up = True
        if self.watcher is not None:
            self.watcher.moved()

    def close_session(self):
        """The game followed so far: saved, and its copy closed."""
        if self.session is not None:
            self.session.save()
            self.session.real.close()
            self.session = None

    def catch_up(self):
        initial = self.app.ask("initial")
        if self.session is None or initial["state"] != self.session.initial:
            self.close_session()
            self.session = Session(initial, self.oracle, self.build, self.log, self.save)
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
        if getattr(self.pick, "last_value", None) is not None:
            self.ai_values[decision["player"]] = (self.pick.last_value, game.turn)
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

    def yours(self) -> bool:
        """Whether it's the person's turn in the game followed (the time to
        evaluate: never during the AI's)."""
        s = self.session
        if s is None or s.lockstep is None or s.over or self.given_up:
            return False
        seat = s.lockstep.seat_of.get(self.local)
        return seat is not None and s.game.current_player == seat

    def run(self):
        while True:
            # with a Watcher, on your turns: its evaluation stepped on while
            # nothing comes
            searching = self.watcher is not None and self.yours() and self.watcher.wants_time()
            try:
                message = self.app.next(timeout=0 if searching else None)
            except queue.Empty:
                try:
                    self.watcher.step(self)
                except Exception as e:
                    # the evaluation is a nicety: this position goes without
                    self.log(f"evaluation failed: {e!r}")
                    self.watcher.next = len(self.watcher.steps)
                continue
            if message is None:
                break
            if "event" in message:
                self.on_event(message)
                continue
            self.local = message.get("local", self.local)
            try:
                self.handle(message)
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
    matches pick, crazy.play_game); pick.last_value its value of the
    position, for the player to move."""
    moves = [0]
    # beliefs once a turn and tree reuse, as self-play searches: one
    # DecisionSearch a game (its game object, which the session keeps), and
    # an encoding of its map's size
    current: list = [None, None, None, None]

    def pick(game: pe.Game) -> pe.Command:
        if current[0] is not game:
            encoding = pe.Encoding(map_size=game.size)
            current[:] = [game, pe.DecisionSearch(), encoding,
                          crazy.evaluator(model, device, encoding)]
        _, decisions, encoding, evaluate = current
        found = decisions.search(game, encoding, evaluate, search,
                                 network_beliefs=network_beliefs, seed=moves[0])
        moves[0] += 1
        pick.last_value = search_value(found)
        commands, visits, chosen = found[0], found[1], found[4]
        legal = {mirror.command_key(c) for c in game.legal_commands()}
        order = sorted(range(len(commands)), key=lambda i: (i != chosen, -visits[i]))
        command = next((commands[i] for i in order if mirror.command_key(commands[i]) in legal),
                       game.legal_commands()[0])
        decisions.played(command)
        return command

    pick.last_value = 0.0
    return pick


class Display:
    """The terminal: log lines, and under them a block written over itself
    (ANSI). Without a terminal, the block is only printed when final."""

    def __init__(self, stream=sys.stdout):
        self.stream = stream
        self.tty = stream.isatty()
        self.block: list[str] = []
        self.height = 0

    def _clear(self):
        if self.height:
            # up to the block's first line, and everything below cleared
            self.stream.write(f"\x1b[{self.height}F\x1b[J")
            self.height = 0

    def _draw(self):
        for line in self.block:
            self.stream.write(line + "\n")
        self.height = len(self.block)

    def log(self, text: str):
        if not self.tty:
            print(text, file=self.stream, flush=True)
            return
        self._clear()
        self.stream.write(text + "\n")
        self._draw()
        self.stream.flush()

    def show(self, lines: list[str], final: bool = True):
        if not self.tty:
            if final:
                print("\n".join(lines), file=self.stream, flush=True)
            return
        self._clear()
        # a wrapped line would throw the redraw off by a line
        width = max(20, shutil.get_terminal_size().columns - 1)
        self.block = [line[:width] for line in lines]
        self._draw()
        self.stream.flush()


def bar(p: float, width: int = 20) -> str:
    filled = max(0, min(width, round(p * width)))
    return "█" * filled + "░" * (width - filled)


class Watcher:
    """Each side's evaluation, shown under the log (Display): yours, on your
    turns, from searches on what you can see (your fogged view, so nothing
    hidden shows), at each budget of `steps` in turn, the display updated
    after each and started again after every command; the network's
    predicted final score lead and turns left with it, and the search's
    leading moves. The AI's from its own search at its last move. Nothing is
    searched during the AI's turns."""

    def __init__(self, model, device, search: pe.SearchConfig, steps: list[int], display: Display,
                 network_beliefs: bool = True, shown: int = 3):
        self.model, self.device = model, device
        self.searches = [modified(search, simulations=n) for n in steps]
        self.steps = steps
        self.display = display
        self.network_beliefs, self.shown = network_beliefs, shown
        self.encoding = self.evaluate = None
        self.next = 0
        self.heads = None

    def moved(self):
        """The position changed: from the first step again."""
        self.next = 0
        self.heads = None

    def wants_time(self) -> bool:
        return self.next < len(self.steps)

    def _fit(self, game: pe.Game):
        """An encoding of the game's map size (the app's games can be any)."""
        if self.encoding is None or self.encoding.map_size != game.size:
            self.encoding = pe.Encoding(map_size=game.size)
            self.evaluate = crazy.evaluator(self.model, self.device, self.encoding)

    @torch.no_grad()
    def _heads(self, game: pe.Game) -> tuple[float, float]:
        """The network's predicted final score lead (in points) and turns
        left, for the player to move, from their view."""
        planes, globals_ = self.encoding.encode_state(game, game.current_player)
        out = self.model(as_input(planes[None], self.model, self.device),
                         as_input(globals_[None], self.model, self.device))
        lead = float(out["score_end"].float().reshape(-1)[0])
        lead = pe.SCORE_SCALE * math.atanh(max(-0.999, min(0.999, lead)))
        return lead, float(out["turns_left"].float().reshape(-1)[0]) * pe.TURNS_LEFT_SCALE

    def step(self, player: Player):
        game = player.session.game
        self._fit(game)
        k = self.next
        self.next += 1
        if self.heads is None:
            self.heads = self._heads(game)
        found = pe.search(game, self.encoding, self.evaluate, self.searches[k],
                          network_beliefs=self.network_beliefs, seed=k)
        value = search_value(found)
        moves, visits, values = found[0], found[1], found[2]
        total = max(1, sum(visits))
        order = sorted(range(len(moves)), key=lambda i: -visits[i])[:self.shown]
        tribes = player.session.lockstep.seat_of
        name = {seat: t for seat, t in zip(range(len(game.players)), self._tribes(player))}
        lead, turns = self.heads
        lines = [f"── turn {game.turn} · your move ({name.get(game.current_player, '?')}) "
                 f"── search {self.steps[k]}{' ✓' if not self.wants_time() else ' …'}",
                 f"  you {bar((value + 1) / 2)} {50 * (value + 1):3.0f}%   "
                 f"final score lead {lead:+.0f}, ~{turns:.0f} turns left"]
        for pid, (v, turn) in sorted(player.ai_values.items()):
            seat = tribes.get(pid)
            lines.append(f"  AI  {bar((v + 1) / 2)} {50 * (v + 1):3.0f}%   "
                         f"{name.get(seat, '?')}'s own view, at its move on turn {turn}")
        for rank, i in enumerate(order):
            lines.append(f"  {'best' if rank == 0 else '    '}  {game.describe(moves[i]):34s} "
                         f"{100 * visits[i] / total:3.0f}%  {values[i]:+.2f}")
        self.display.show(lines, final=not self.wants_time())

    def _tribes(self, player: Player) -> list[str]:
        state = player.session.real.state()
        return [p["tribe"] for p in state["PlayerStates"] if p["Id"] != mirror.NATURE]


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
    parser.add_argument("--save", default=os.path.join("game", "played"),
                        help="where each game followed is saved, a file a game ('' not to)")
    parser.add_argument("--eval", action="store_true",
                        help="show each side's evaluation under the log, updated on your turns")
    parser.add_argument("--eval-steps", type=int, nargs="+", default=[32, 64, 128, 256, 512],
                        help="the budgets your evaluation's searches go through after each "
                             "command (simulations, or evaluations with --evaluations)")
    # (each decision holds the app until it's searched: about 0.2 s at
    # --evaluations 128 --samples 1, 1.5 s at 512 and 2 or at these defaults,
    # 3 s at 200 simulations and 4 samples)
    add_search_arguments(parser, simulations=128, samples=2, turn_search=["8"],
                         replies=["likely"])
    args = parser.parse_args()

    from .play import load
    device = torch.device(args.device) if args.device else pick_device()
    model = load(args.checkpoint, device, args.channels, args.blocks)
    search = side_searches(args, 1)[0]
    pick = searcher(model, device, search, args.network_beliefs)
    seats = {s.lower() for s in args.seats} if args.seats else None
    display = Display()
    watcher = (Watcher(model, device, search, args.eval_steps, display, args.network_beliefs)
               if args.eval else None)
    print(f"waiting for the app on {args.socket}", flush=True)
    while True:
        app = App(args.socket)
        display.log("connected: the app's AI seats are stockNavalon's")
        player = Player(app, pick, seats, args.oracle, args.build, log=display.log,
                        watcher=watcher, save=args.save)
        try:
            player.run()
        except ConnectionError:
            pass
        finally:
            # the game followed, saved as it stands (on Ctrl-C too)
            if player.session is not None:
                player.session.save()
            app.close()
        print("the app went away; waiting for it again", flush=True)


if __name__ == "__main__":
    main()
