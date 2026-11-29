"""Checks the live game's pieces without the app (docs/live.md): the oracle
stands in for it, with src/live's library loaded the same way. Its `ai`
requests call the game's AI.GetMove, as the app's bot does, so each is a
decision handed to stocknavalon.live's Player over the socket, which follows
the game (a copy read back from its starting state, and our engine) and plays
random legal moves. Reports how far each game got, whether our engine stayed
in step, and how many decisions were ours.

    python src/live/check.py --games 3 --steps 1500
"""

from __future__ import annotations

import argparse
import json
import os
import random
import subprocess
import sys
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "python"))

from stocknavalon import live  # noqa: E402


class StandIn(live.App):
    """The socket as the app's, except `initial`: the oracle has no app
    client to keep one, so it's the save made before the start."""

    def __init__(self, path, initial):
        super().__init__(path)
        self.initial = initial

    def ask(self, request):
        return self.initial if request == "initial" else super().ask(request)


def one(args, seed: int) -> str:
    # (a socket path is at most 104 bytes)
    path = os.path.relpath(os.path.join(ROOT, "build", "live-check.sock"))
    env = dict(os.environ, DYLD_INSERT_LIBRARIES=args.library, STOCKNAVALON_LIVE_SOCKET=path,
               STOCKNAVALON_LIVE_LOG=os.path.join(ROOT, "build", "live-check.log"))
    oracle = subprocess.Popen([args.oracle, args.build], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              text=True, bufsize=1, env=env)

    def ask(line):
        oracle.stdin.write(line + "\n")
        oracle.stdin.flush()
        reply = json.loads(oracle.stdout.readline())
        if isinstance(reply, dict) and "error" in reply:
            raise RuntimeError(f"{line.split()[0]}: {reply['error']}")
        return reply

    try:
        oracle.stdout.readline()
        rng = random.Random(seed)
        tribes = rng.sample(live.mapstats.TRIBES, 2)
        ask(f"new {args.type} {args.size} might easy {' '.join(tribes)}")
        initial = ask("save 0")
        ask("start 0 keep")
        app = StandIn(path, initial)
        playing = [c for c in live.pe.CommandType if c not in (live.pe.CommandType.RESIGN,
                                                                  live.pe.CommandType.STAY)]

        def pick(game):
            return rng.choice([c for c in game.legal_commands() if c.type in playing])

        logs = []
        player = live.Player(app, pick, None, args.oracle, args.build, log=logs.append)
        threading.Thread(target=player.run, daemon=True).start()
        played = 0
        for _ in range(args.steps):
            if not ask("legal 0"):
                break
            k = ask("ai 0")["index"]
            ask(f"apply 0 {k if k >= 0 else 'ai'}")
            played += 1
        session = player.session
        ours = sum(line.startswith("turn ") for line in logs)
        notes = [line for line in logs if not line.startswith("turn ") and not line.startswith("following")]
        state = ask("state 0")
        verdict = ("given up" if player.given_up else "a rules difference" if not session.checking
                   else "game over" if session.over else "in step")
        out = (f"{' against '.join(tribes)}: {played} commands to turn {state['CurrentTurn']}, "
               f"{ours} decided by stockNavalon; {verdict}")
        return "\n".join([out] + ["    " + line for line in notes[:args.history]])
    finally:
        oracle.kill()
        oracle.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--games", type=int, default=3)
    parser.add_argument("--steps", type=int, default=1000)
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--type", default="lakes")
    parser.add_argument("--size", type=int, default=11)
    parser.add_argument("--history", type=int, default=6, help="log lines shown per game")
    parser.add_argument("--library", default=os.path.join(ROOT, "build", "release", "liblive.dylib"))
    parser.add_argument("--oracle", default=os.path.join(ROOT, "build", "release", "oracle"))
    parser.add_argument("--build", default=os.path.join(ROOT, "game", "current"))
    args = parser.parse_args()
    for g in range(args.games):
        start = time.time()
        print(f"game {g}: {one(args, args.seed + g)} ({time.time() - start:.0f} s)", flush=True)


if __name__ == "__main__":
    main()
