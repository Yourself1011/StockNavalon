"""One network, two search settings, played against each other at the same
number of simulations, in seat-swapped pairs with fog and the network's
beliefs, as the run plays. Judged on decided games, as gates are. Changes no
training.

    python -m stocknavalon.searches runs/ninth                       # Gumbel against PUCT
    python -m stocknavalon.searches runs/ninth --candidates 16 8     # Gumbel's candidates
    python -m stocknavalon.searches runs/ninth --exploration 1.5 0.75
    python -m stocknavalon.searches runs/ninth --candidates 16 8 --exploration 1.5 0.75
    python -m stocknavalon.searches runs/ninth --side-simulations 64 512 --games 64
    python -m stocknavalon.searches runs/ninth --turn-search off 8 --evaluations 1024
    python -m stocknavalon.searches runs/ninth --turn-search 8 --replies sampled discrepancy \
        --backup pbar --evaluations 200
    python -m stocknavalon.searches runs/ninth --plan bridge none --map-types continents
    python -m stocknavalon.searches runs/ninth --style knight:0.3 none --evaluations 128
    python -m stocknavalon.searches runs/ninth --style knight:2 none --gift-turn 8 -1
    python -m stocknavalon.searches runs/ninth --ban-a archery --evaluations 128
    python -m stocknavalon.searches runs/crazypool --evaluations 128 1024 --turn-search 8 \
        --replies likely

Turn search (notes/design.md section 9): "off" is command search, a number
is turn search with that many commandVisits (0: PUCT at every node, large:
the policy picks nearly every command), to --turn-horizon turns.
--evaluations sets the budget in network evaluations a decision: one for both
sides, so the comparison is at equal cost, or one each, for whether more search
pays (--side-simulations does the same in simulations, with Gumbel search). --replies (how the policy picks commands, for
either side) and --backup (how values are backed up) as in the other tools'
search flags (stocknavalon/settings.py). The per-side flags take one value
for both sides or one each, and combine: the sides differ in each that has
two values. --plan forces a side's opening (plans.h; notes/design.md,
"Forced openings"): `--plan bridge none` is a bridge rush by side A against
the free network, before --plan-turns; --map-types limits the maps. --style
gives a side a style (SearchConfig::styleUnit): `--style knight:0.3 none`
has side A choose its moves as if positions were worth 0.3 x its progress
toward fielding knights more, and the report says how many of the unit each
side trained. --gift-turn gives a styled side its unit's tech path on that
turn (the stars for it as a one-turn income bonus, then each research played
as soon as it's affordable; -1 for none). --ban-a / --ban-b: techs a side
may not research (nor anything beyond them), and the report gives each
side's unit mix, to see what it plays instead and what the ban costs.

Side A is the first value given, side B the second. Each match also reports
how deep each side's searches went: mean depth in commands below the root,
and the share of simulations that reached the opponent's turn.
"""

from __future__ import annotations

import argparse
import math

import torch

import polyengine as pe

from .evaluate import clear_progress, match, show_progress
from .model import DTYPES, pick_device
from .play import load
from .settings import BACKUPS, REPLIES, WIN_SOONER, modified, per_side, style_value, turn_search_values


def side_of_seat(r: pe.GameRecord, seat: int) -> int:
    """Which side (0: A, 1: B) played a seat in a match's game."""
    return seat if r.seat_zero_side == 0 else 1 - seat


def searched_decisions(records: list[pe.GameRecord]) -> list[int]:
    """Per side, the decisions searched (every move, in a match)."""
    counts = [0, 0]
    for r in records:
        game = r.start()
        for c in r.commands:
            counts[side_of_seat(r, game.current_player)] += 1
            game.apply(c)
    return counts


def city_levels(records: list[pe.GameRecord]) -> list[tuple[float, float]]:
    """Per side, over its cities at the end of each of its turns: the share
    one population short of their next level (population = level, the next
    needing level + 1), and their mean level."""
    short, levels, cities = [0, 0], [0, 0], [0, 0]
    for r in records:
        game = r.start()
        cmds = r.commands
        i = 0
        while i < len(cmds):
            p = game.current_player
            while i < len(cmds) and game.current_player == p:
                if cmds[i].type == pe.CommandType.ENDTURN:
                    side = side_of_seat(r, p)
                    for c in game.cities:
                        if c.owner == p:
                            cities[side] += 1
                            short[side] += c.population == c.level
                            levels[side] += c.level
                game.apply(cmds[i])
                i += 1
    return [(short[k] / cities[k], levels[k] / cities[k]) if cities[k]
            else (float("nan"), float("nan")) for k in (0, 1)]


def villages_left(records: list[pe.GameRecord]) -> list[float]:
    """Per side, the share of its turns that started with a unclaimed village
    or ruin a unit could step onto, where no unit stepped onto, captured or
    examined one that turn."""
    free = (pe.ImprovementType.VILLAGE, pe.ImprovementType.RUIN)
    take = (pe.CommandType.CAPTURE, pe.CommandType.EXAMINERUINS)
    turns, left = [0, 0], [0, 0]
    for r in records:
        game = r.start()
        cmds = r.commands
        i = 0
        while i < len(cmds):
            p = game.current_player
            tiles = game.tiles
            available = any(c.type == pe.CommandType.MOVE and tiles[c.to_tile].building in free
                            for c in game.legal_commands())
            taken = False
            while i < len(cmds) and game.current_player == p:
                c = cmds[i]
                tiles = game.tiles
                taken |= ((c.type == pe.CommandType.MOVE and tiles[c.to_tile].building in free)
                          or c.type in take)
                game.apply(c)
                i += 1
            if available:
                side = side_of_seat(r, p)
                turns[side] += 1
                left[side] += not taken
    return [left[k] / turns[k] if turns[k] else float("nan") for k in (0, 1)]


def aggression(records: list[pe.GameRecord]) -> list[tuple[float, float, float]]:
    """Per side: bridges and ports built a game, and the mean turn of its
    first attack (the game's length when it never attacked)."""
    bridges, ports, first = [0, 0], [0, 0], [0.0, 0.0]
    for r in records:
        game = r.start()
        attacked = [None, None]
        for c in r.commands:
            side = side_of_seat(r, game.current_player)
            if c.type == pe.CommandType.BUILD and int(c.arg) == int(pe.ImprovementType.BRIDGE):
                bridges[side] += 1
            if c.type == pe.CommandType.BUILD and int(c.arg) == int(pe.ImprovementType.PORT):
                ports[side] += 1
            if c.type == pe.CommandType.ATTACK and attacked[side] is None:
                attacked[side] = game.turn
            game.apply(c)
        for side in (0, 1):
            first[side] += attacked[side] if attacked[side] is not None else r.turns
    n = max(1, len(records))
    return [(bridges[k] / n, ports[k] / n, first[k] / n) for k in (0, 1)]


def trained(records: list[pe.GameRecord], unit) -> list[tuple[float, float, float, float]]:
    """Per side: units of `unit` trained a game, their share of all it
    trained, the mean turn of the first, and the mean turn it could first
    train them (its progress toward them half done, pe.style_progress: the
    whole tech path); a turn is the game's length when it never happened."""
    count, total, first, able = [0, 0], [0, 0], [0.0, 0.0], [0.0, 0.0]
    for r in records:
        game = r.start()
        at, ready = [None, None], [None, None]
        for c in r.commands:
            p = game.current_player
            side = side_of_seat(r, p)
            if ready[side] is None and pe.style_progress(game, p, unit) >= 0.5:
                ready[side] = game.turn
            if c.type == pe.CommandType.TRAIN:
                total[side] += 1
                if int(c.arg) == int(unit):
                    count[side] += 1
                    if at[side] is None:
                        at[side] = game.turn
            game.apply(c)
        for side in (0, 1):
            first[side] += at[side] if at[side] is not None else r.turns
            able[side] += ready[side] if ready[side] is not None else r.turns
    n = max(1, len(records))
    return [(count[k] / n, count[k] / max(1, total[k]), first[k] / n, able[k] / n)
            for k in (0, 1)]


def unit_mix(records: list[pe.GameRecord]) -> list:
    """Per side, the units it trained by type (a Counter of names)."""
    import collections
    mix = [collections.Counter(), collections.Counter()]
    for r in records:
        game = r.start()
        for i, c in enumerate(r.commands):
            if c.type == pe.CommandType.TRAIN:
                mix[side_of_seat(r, game.current_player)][pe.UnitType(int(c.arg)).name] += 1
            r.apply_move(game, i)
    return mix


def conversions(records: list[pe.GameRecord], ahead: float = 0.5) -> list[dict]:
    """Per side: the games where its own search value first reached `ahead`
    before the other's did, and how they ended: won, lost or undecided, and
    the turns from then to a win."""
    out = [{"games": 0, "won": 0, "lost": 0, "undecided": 0, "turns": 0} for _ in (0, 1)]
    for r in records:
        values, game, leader, at = r.root_values, r.start(), None, 0
        for i, c in enumerate(r.commands):
            if (leader is None and i < len(values) and not math.isnan(values[i])
                    and values[i] >= ahead):
                leader, at = game.current_player, game.turn
            game.apply(c)
        if leader is None:
            continue
        o = out[side_of_seat(r, leader)]
        o["games"] += 1
        if r.winner == leader:
            o["won"] += 1
            o["turns"] += r.turns - at
        elif r.winner >= 0:
            o["lost"] += 1
        else:
            o["undecided"] += 1
    return out


def main():
    parser = argparse.ArgumentParser(description="Two search settings, one network.")
    parser.add_argument("checkpoint", help="a run directory (its best network) or a .pt file")
    parser.add_argument("--simulations", type=int, nargs="+", default=[64])
    parser.add_argument("--games", type=int, default=64)
    parser.add_argument("--candidates", type=int, nargs=2, metavar=("A", "B"),
                        help="Gumbel's root candidates for each side")
    parser.add_argument("--exploration", type=float, nargs=2, metavar=("A", "B"),
                        help="the exploration constant below the root for each side")
    parser.add_argument("--turn-search", nargs="+", metavar="off|N",
                        help="turn search: off, or its commandVisits; one for both "
                             "sides or one each")
    parser.add_argument("--replies", nargs="+", choices=list(REPLIES),
                        help="turn search: how the policy picks commands; one for "
                             "both sides or one each")
    parser.add_argument("--backup", nargs="+", choices=list(BACKUPS),
                        help="how values are backed up; one for both sides or one each")
    parser.add_argument("--transpositions", nargs="+", choices=["on", "off"],
                        help="one node per position (SearchConfig::transpositions); one for "
                             "both sides or one each, with --side-simulations too")
    parser.add_argument("--turn-ends", nargs="+", choices=["on", "off"],
                        help="turn search's end-of-turn options (SearchConfig::turnEnds); one "
                             "for both sides or one each")
    parser.add_argument("--ismcts", nargs="+", choices=["on", "off"],
                        help="with fog, one tree over the guesses, a guess per simulation "
                             "(SearchConfig::ismcts); one for both sides or one each")
    parser.add_argument("--searcher-values", nargs="+", choices=["on", "off"],
                        help="at nodes the opponent is to move, the value from the searcher's "
                             "view (SearchConfig::searcherValues); one for both sides or one each")
    parser.add_argument("--save", help="write the games here, as records, for the record "
                             "tools (with several --simulations, one file each, suffixed "
                             "by the simulations)")
    parser.add_argument("--no-tree-reuse", dest="tree_reuse", action="store_false",
                        help="every decision searched afresh, for both sides (by default a "
                             "decision continues the last one's tree within a turn)")
    parser.add_argument("--plan", nargs=2, metavar=("A", "B"), default=["none", "none"],
                        help="each side's forced plan: none, bridge, naval or convert")
    parser.add_argument("--style", nargs="+", metavar="none|UNIT:STRENGTH",
                        help="a side's style, e.g. knight:0.3 none (SearchConfig::styleUnit)")
    techs = [t.name.lower() for t in pe.TechType]
    parser.add_argument("--ban-a", nargs="+", default=[], choices=techs, metavar="TECH",
                        help="techs side A may not research")
    parser.add_argument("--ban-b", nargs="+", default=[], choices=techs, metavar="TECH",
                        help="techs side B may not research")
    parser.add_argument("--gift-turn", type=int, nargs=2, metavar=("A", "B"), default=[-1, -1],
                        help="a styled side's unit's tech path given on this turn (-1: none)")
    parser.add_argument("--plan-turns", type=int, default=20,
                        help="turns a forced plan lasts, from its start")
    parser.add_argument("--plan-when-ahead", type=float,
                        help="start the plans once the side's own search value reaches "
                             "this (by default from the start)")
    parser.add_argument("--map-types", nargs="+", type=str.upper,
                        choices=list(pe.MapType.__members__),
                        help="only these map types (by default all)")
    parser.add_argument("--turn-horizon", type=int, default=3,
                        help="turn changes a turn search looks across")
    parser.add_argument("--samples", type=int, default=1,
                        help="determinized games per decision, both sides (play uses 4)")
    parser.add_argument("--guesses", type=int, default=pe.SearchConfig().guesses,
                        help="ISMCTS: the guesses drawn per decision, both sides")
    parser.add_argument("--evaluations", type=int, nargs="+",
                        help="the budget in network evaluations a decision: one for both "
                             "sides, or one each")
    parser.add_argument("--side-simulations", type=int, nargs=2, metavar=("A", "B"),
                        help="each side's budget in simulations, both with Gumbel search and "
                             "--turn-search/--replies: whether more search pays (in "
                             "evaluations: --evaluations A B)")
    parser.add_argument("--gumbel-candidates", type=int, default=16)
    parser.add_argument("--score-utility", type=float, nargs="+", default=[0.05],
                        help="the tie-break toward a bigger score lead; one for both "
                             "sides or one each")
    parser.add_argument("--win-sooner", type=float, nargs="+", default=[WIN_SOONER],
                        help="the tie-break toward a quicker win (or a slower loss); "
                             "one for both sides or one each")
    parser.add_argument("--fog-share", type=float, default=1.0)
    parser.add_argument("--max-turns", type=int, default=150)
    parser.add_argument("--stall-turns", type=int, default=25)
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--seed", type=int,
                        help="the games' seed (maps, tribes); by default the budget")
    parser.add_argument("--device", default=None)
    parser.add_argument("--dtype", default="float16", choices=sorted(DTYPES))
    parser.add_argument("--channels", type=int, default=64)
    parser.add_argument("--blocks", type=int, default=6)
    args = parser.parse_args()
    # the budget in evaluations, per side (None: in simulations)
    evaluations = per_side(args.evaluations, 2, "--evaluations") if args.evaluations else None
    if evaluations and args.side_simulations:
        raise SystemExit("--side-simulations counts simulations; for a budget in evaluations "
                         "each, --evaluations A B")

    device = torch.device(args.device) if args.device else pick_device()
    print(f"device: {device}", flush=True)
    model = load(args.checkpoint, device, args.channels, args.blocks)
    if device.type != "cpu":
        model = model.to(DTYPES[args.dtype])
    encoding = pe.Encoding()
    # what each side changes from the shared search
    changes: list[dict] = [{}, {}]
    if args.side_simulations:
        names = [f"{n} simulations" for n in args.side_simulations]
        for k in (0, 1):
            changes[k] = dict(simulations=args.side_simulations[k])
        for k, t in enumerate(per_side(args.transpositions, 2, "--transpositions")):
            if t is not None:
                changes[k]["transpositions"] = t == "on"
        # the search both sides use, as the bot plays it (turn search, replies)
        for k, v in enumerate(per_side(turn_search_values(args.turn_search), 2, "--turn-search")
                              if args.turn_search else [None, None]):
            if v is not None:
                changes[k].update(turn_search=True, command_visits=v, horizon=args.turn_horizon)
        for k, r in enumerate(per_side(args.replies, 2, "--replies")):
            if r is not None:
                changes[k]["replies"] = REPLIES[r]
        for k, e in enumerate(per_side(args.turn_ends, 2, "--turn-ends")):
            if e is not None:
                changes[k]["turn_ends"] = e == "on"
        for k, i in enumerate(per_side(args.ismcts, 2, "--ismcts")):
            if i is not None:
                changes[k]["ismcts"] = i == "on"
        for k, v in enumerate(per_side(args.searcher_values, 2, "--searcher-values")):
            if v is not None:
                changes[k]["searcher_values"] = v == "on"
        # one match; --simulations doesn't apply
        args.simulations = [max(args.side_simulations)]
    else:
        # each side's changes, and how it's described
        parts: list[list[str]] = [[], []]
        if evaluations and evaluations[0] != evaluations[1]:
            for k in (0, 1):
                changes[k]["simulations"] = evaluations[k]
                parts[k].append(f"{evaluations[k]} evaluations")
        if args.replies and not args.turn_search:
            raise SystemExit("--replies: only with --turn-search")
        if args.turn_search:
            for k, v in enumerate(per_side(turn_search_values(args.turn_search), 2,
                                           "--turn-search")):
                parts[k].append("command search" if v is None else f"turn search ({v})")
                if v is not None:
                    changes[k].update(turn_search=True, command_visits=v,
                                      horizon=args.turn_horizon)
        for k, r in enumerate(per_side(args.replies, 2, "--replies")):
            if r is not None:
                changes[k]["replies"] = REPLIES[r]
                parts[k].append(f"{r} replies")
        for k, b in enumerate(per_side(args.backup, 2, "--backup")):
            if b is not None:
                changes[k]["backup"] = BACKUPS[b]
                parts[k].append(f"{b} backup")
        for k, t in enumerate(per_side(args.transpositions, 2, "--transpositions")):
            if t is not None:
                changes[k]["transpositions"] = t == "on"
                parts[k].append(f"transpositions {t}")
        for k, e in enumerate(per_side(args.turn_ends, 2, "--turn-ends")):
            if e is not None:
                changes[k]["turn_ends"] = e == "on"
                parts[k].append(f"end-of-turn options {e}")
        for k, i in enumerate(per_side(args.ismcts, 2, "--ismcts")):
            if i is not None:
                changes[k]["ismcts"] = i == "on"
                parts[k].append(f"ISMCTS {i}")
        for k, v in enumerate(per_side(args.searcher_values, 2, "--searcher-values")):
            if v is not None:
                changes[k]["searcher_values"] = v == "on"
                parts[k].append(f"searcher values {v}")
        for k in (0, 1):
            if args.candidates:
                changes[k]["gumbel_candidates"] = args.candidates[k]
                parts[k].append(f"{args.candidates[k]} candidates")
            if args.exploration:
                changes[k]["exploration"] = args.exploration[k]
                parts[k].append(f"exploration {args.exploration[k]}")
        for k, banned in enumerate((args.ban_a, args.ban_b)):
            if banned:
                parts[k].append("without " + ", ".join(banned))
            elif args.ban_a or args.ban_b:
                parts[k].append("no bans")
        for k, value in enumerate(per_side(args.style, 2, "--style")):
            unit, strength, kind = style_value(value)
            if kind is not None:
                changes[k].update(style_unit=unit, style_strength=strength, style_kind=kind)
                parts[k].append(f"{(unit or kind).name.lower()} style {strength:g}"
                                + (f", its techs given on turn {args.gift_turn[k]}"
                                   if args.gift_turn[k] >= 0 else ""))
            elif any(v not in (None, "none") for v in args.style or []):
                parts[k].append("no style")
        ties = per_side(args.score_utility, 2, "--score-utility")
        if ties[0] != ties[1]:
            for k in (0, 1):
                changes[k]["score_utility"] = ties[k]
                parts[k].append(f"score tie-break {ties[k]}")
        sooner = per_side(args.win_sooner, 2, "--win-sooner")
        if sooner[0] != sooner[1]:
            for k in (0, 1):
                changes[k]["win_sooner"] = sooner[k]
                parts[k].append(f"win sooner {sooner[k]}")
        for k in (0, 1):
            if args.plan[k] != "none":
                parts[k].append(f"{args.plan[k]} plan")
            elif args.plan[1 - k] != "none":
                parts[k].append("free")
        if parts[0] or parts[1]:
            names = [", ".join(p) for p in parts]
            if names[0] == names[1]:
                names = [f"A: {names[0]}", f"B: {names[1]}"]
        else:
            names = ["Gumbel", "PUCT"]
            changes[1] = dict(gumbel=False)
    if evaluations:
        # a side with its own budget has it in its changes
        args.simulations = [max(evaluations)]
    for simulations in args.simulations:
        shared = pe.search_config(simulations=simulations, samples=args.samples,
                                  guesses=args.guesses, gumbel=True,
                                  gumbel_candidates=args.gumbel_candidates,
                                  score_utility=args.score_utility[0],
                                  win_sooner=args.win_sooner[0],
                                  count_evaluations=bool(args.evaluations))
        records: list[pe.GameRecord] = []
        result = match(model, model, encoding, device, games=args.games,
                       parallel=args.games, search=shared,
                       side_search=[modified(shared, **c) for c in changes],
                       max_turns=args.max_turns, stall_turns=args.stall_turns,
                       fog_share=args.fog_share, network_beliefs=args.fog_share > 0,
                       peace_treaties=False, threads=args.threads,
                       max_minutes=1e9, seed=simulations if args.seed is None else args.seed,
                       plans=tuple(args.plan), plan_turns=args.plan_turns,
                       gift_turns=tuple(args.gift_turn),
                       banned_techs=([pe.TechType[t.upper()] for t in args.ban_a],
                                     [pe.TechType[t.upper()] for t in args.ban_b]),
                       plan_when_ahead=args.plan_when_ahead,
                       map_types=[pe.MapType.__members__[m] for m in args.map_types or []],
                       tree_reuse=args.tree_reuse, keep=records, progress=show_progress, progress_seconds=10)
        clear_progress()
        if args.save:
            path = args.save if len(args.simulations) == 1 else f"{args.save}.{simulations}"
            pe.save_records(records, path, append=False)
            print(f"games saved to {path}", flush=True)
        won, lost = result["captures"], result["was_captured"]
        decided = won + lost
        share = won / decided if decided else math.nan
        # a rough 95% interval on the share of decided games won
        margin = 1.96 * math.sqrt(share * (1 - share) / decided) if decided else math.nan
        own = args.side_simulations or (evaluations and evaluations[0] != evaluations[1])
        label = (("each its own budget, " + ("turn search" if args.turn_search else "command search"))
                 if own
                 else f"{simulations} evaluations a decision" if evaluations
                 else f"{simulations} simulations")
        paired = result["paired_margin"]
        by_pairs = f", by pairs ± {100 * paired:.0f}" if paired == paired else ""
        print(f"{label}: {names[0]} won {won}, {names[1]} won {lost} of "
              f"{decided} decided ({100 * share:.0f}% ± {100 * margin:.0f}{by_pairs}), "
              f"{result['games']} games, {result['seconds'] / 60:.1f} min", flush=True)
        decisions = searched_decisions(records)
        untaken = villages_left(records)
        city = city_levels(records)
        attacks = aggression(records)
        converted = conversions(records)
        if args.ban_a or args.ban_b:
            mix = unit_mix(records)
            for k, name in enumerate(names):
                total = sum(mix[k].values()) or 1
                top = ", ".join(f"{u.lower()} {100 * n / total:.0f}%"
                                for u, n in mix[k].most_common(5))
                print(f"  {name}: units trained {top} ({total / max(1, len(records)):.1f} a game)",
                      flush=True)
        styles = {style_value(v)[0] for v in args.style or []} - {None}
        for unit in sorted(styles, key=int):
            made = trained(records, unit)
            print("  " + "; ".join(
                f"{name}: {made[k][0]:.1f} {unit.name.lower()}s trained a game "
                f"({100 * made[k][1]:.0f}% of its units), its tech by turn {made[k][3]:.1f}, "
                f"the first on turn {made[k][2]:.1f}"
                for k, name in enumerate(names)), flush=True)
        for side, (name, d) in enumerate(zip(names, result["depth"])):
            if d.get("searcher_evaluations"):
                again = (f" (+{d['searcher_evaluations'] / max(1, decisions[side]):.0f} from its own "
                         f"view at the opponent's nodes)")
            else:
                again = ""
            again += (f" ({100 * d['reevaluations'] / max(1, d['evaluations']):.0f}% of them a "
                     f"node again in another view; {100 * d['doubted_steps'] / max(1, d['steps']):.0f}% "
                     f"of steps at a node with doubted priors)" if d.get("reevaluations") else "")
            hits = (f"{100 * d['transposition_hits']:.0f}% of new positions already in the "
                    f"tree; " if d.get("merged") else "")
            print(f"  {name}: mean depth {d['mean_depth']:.2f} moves, "
                  f"{100 * d['reached_opponent']:.0f}% of simulations reached the "
                  f"opponent's turn, {d['mean_turns']:.2f} turns ahead on average; {hits}"
                  f"{d['evaluations'] / max(1, decisions[side]):.0f} evaluations a decision{again}, "
                  f"{1000 * d['search_seconds'] / max(1, decisions[side]):.0f} ms of search "
                  f"CPU (drawing {1000 * d['draw_seconds'] / max(1, decisions[side]):.1f} ms, "
                  f"the network not counted); "
                  f"a village or ruin in reach left in {100 * untaken[side]:.0f}% of turns; "
                  f"{attacks[side][0]:.1f} bridges and {attacks[side][1]:.1f} ports a game, "
                  f"first attack turn {attacks[side][2]:.1f}; at its turns' ends "
                  f"{100 * city[side][0]:.0f}% of its cities one population short of the "
                  f"next level, their mean level {city[side][1]:.2f}",
                  flush=True)
            c = converted[side]
            if c["games"]:
                print(f"    once ahead (its value +0.5 first, {c['games']} games): won "
                      f"{100 * c['won'] / c['games']:.0f}%, lost {100 * c['lost'] / c['games']:.0f}%, "
                      f"undecided {100 * c['undecided'] / c['games']:.0f}%; "
                      f"{c['turns'] / max(1, c['won']):.1f} turns to a win", flush=True)


if __name__ == "__main__":
    main()
