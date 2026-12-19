"""The search's settings as command-line flags, defined once for every tool
(run, play, versus): each registers them with its own defaults and builds a
polyengine.SearchConfig from the parsed arguments. A new search setting is a
field in SearchConfig (search.h), its binding, and a flag here."""

from __future__ import annotations

import argparse

import polyengine as pe

# the per-side choices' names on the command line
REPLIES = {"sampled": pe.Replies.SAMPLED, "likely": pe.Replies.LIKELY_FIRST,
           "discrepancy": pe.Replies.DISCREPANCY}
BACKUPS = {"mean": pe.Backup.MEAN, "pbar": pe.Backup.PBAR,
           "pbar-opponent": pe.Backup.PBAR_OPPONENT}
# the tie-break toward a quicker win, every tool's default: at 0.05 winning 5
# turns sooner was worth 0.005, below the search's noise, and won games
# dragged on (notes/runs.md, "Winning sooner")
WIN_SOONER = 0.5


def add_search_arguments(parser: argparse.ArgumentParser, *, simulations: int,
                         samples: int, gumbel: bool = True, score_utility: float = 0.05,
                         win_sooner: float = WIN_SOONER, turn_search: list[str] | None = None,
                         replies: list[str] | None = None,
                         transpositions: list[str] | None = None,
                         turn_ends: list[str] | None = None,
                         ismcts: list[str] | None = None,
                         searcher_values: list[str] | None = None,
                         evaluations: int | None = None) -> None:
    """The search flags, with these defaults (the rest are SearchConfig's)."""
    defaults = pe.SearchConfig()
    g = parser.add_argument_group("search")
    g.add_argument("--simulations", type=int, default=simulations,
                   help="per determinized game")
    g.add_argument("--samples", type=int, default=samples,
                   help="determinized games per decision (with ISMCTS, the budget is as many "
                        "trees' worth)")
    g.add_argument("--guesses", type=int, default=defaults.guesses,
                   help="ISMCTS: the guesses drawn per decision, cycled over its simulations")
    g.add_argument("--horizon", type=int, default=None,
                   help="turn changes a search line may cross; by default no cutoff, "
                        "or 3 with --turn-search")
    g.add_argument("--exploration", type=float, default=defaults.exploration,
                   help="the exploration constant below the root: lower follows the "
                        "policy's favourites more closely")
    g.add_argument("--gumbel", action=argparse.BooleanOptionalAction, default=gumbel,
                   help="Gumbel search at the root (else PUCT)")
    g.add_argument("--gumbel-candidates", type=int, default=defaults.gumbel_candidates,
                   help="root moves Gumbel search considers")
    g.add_argument("--score-utility", type=float, default=score_utility,
                   help="tie-break toward a bigger predicted score lead")
    g.add_argument("--win-sooner", type=float, default=win_sooner,
                   help="tie-break toward a quicker win (or a slower loss) by the "
                        "predicted turns left")
    g.add_argument("--turn-search", nargs="+", default=turn_search, metavar="off|N",
                   help="turn search (notes/design.md section 9): lines end only at turn "
                        "boundaries; a node below the root, either side's, has the policy "
                        "pick its command until N simulations went through it, then PUCT "
                        "(0: PUCT everywhere), off for command search. One value for every "
                        "side, or one per side (or seat) where the tool has several")
    g.add_argument("--replies", nargs="+", default=replies, choices=list(REPLIES),
                   help="turn search: how the policy picks a node's command, for either "
                        "side: sampled, the likely one first then sampled, or the likely one "
                        "then the cheapest untried (search.h, SearchConfig::replies). One per "
                        "side, as --turn-search")
    g.add_argument("--backup", nargs="+", default=None, choices=list(BACKUPS),
                   help="how a node's value comes from its children: the mean of its "
                        "simulations, or weighted by the regularized policy everywhere or "
                        "where the opponent is to move (search.h, SearchConfig::backup). "
                        "One per side, as --turn-search")
    g.add_argument("--transpositions", nargs="+", default=transpositions, choices=["on", "off"],
                   help="one node per position, whichever order of commands reached it "
                        "(SearchConfig::transpositions; with turn search too). One per "
                        "side, as --turn-search")
    g.add_argument("--turn-ends", nargs="+", default=turn_ends, choices=["on", "off"],
                   help="turn search: the ends of turns lines found become options beside a "
                        "node's commands once it's past commandVisits, so promising turns are "
                        "searched into the reply (SearchConfig::turnEnds; notes/design.md "
                        "section 12). One per side, as --turn-search")
    g.add_argument("--ismcts", nargs="+", default=ismcts, choices=["on", "off"],
                   help="with fog, one tree over a pool of --guesses, a guess per simulation, "
                        "instead of a tree per sample, for the same budget "
                        "(SearchConfig::ismcts; notes/design.md section 2). One per side, "
                        "as --turn-search")
    g.add_argument("--searcher-values", nargs="+", default=searcher_values, choices=["on", "off"],
                   help="at nodes the opponent is to move, back up the value from the searcher's "
                        "view, the opponent's priors still from theirs "
                        "(SearchConfig::searcherValues). One per side, as --turn-search")
    g.add_argument("--style", nargs="+", default=None, metavar="none|UNIT:STRENGTH",
                   help="a style for the side's own choices: moves chosen as if each "
                        "position were worth STRENGTH x its progress toward fielding UNIT "
                        "more (knight:0.3; SearchConfig::styleUnit; the values stay pure), "
                        "or in a strategy (expansion:0.3, economy:0.3; styleKind). One per "
                        "side, as --turn-search")
    g.add_argument("--evaluations", type=int, default=evaluations,
                   help="the budget per determinized game in network evaluations "
                        "instead of --simulations (a sampled turn costs one per "
                        "command), for searches at equal cost")


def style_value(value: str | None) -> tuple:
    """A --style value: (unit, strength, kind), the unit None for a strategy
    style (expansion, economy), or (None, 0, None) for none."""
    if value is None or value == "none":
        return None, 0.0, None
    name, _, strength = value.partition(":")
    try:
        if name.upper() in ("EXPANSION", "ECONOMY"):
            return None, float(strength), pe.StyleKind[name.upper()]
        return pe.UnitType[name.upper()], float(strength), pe.StyleKind.UNIT
    except (KeyError, ValueError):
        raise SystemExit(f"--style: {value!r} isn't UNIT:STRENGTH or "
                         f"expansion|economy:STRENGTH (e.g. knight:0.3)")


def turn_search_values(values: list[str] | None) -> list[int | None]:
    """--turn-search's values: each a commandVisits, or None for off."""
    return [None if v == "off" else int(v) for v in values or ["off"]]


def per_side(values: list | None, sides: int, flag: str) -> list:
    """A per-side flag's values, one for each of `sides` sides: one value for
    every side, or one per side (None for each when not given)."""
    if values is None:
        return [None] * sides
    if len(values) not in (1, sides):
        raise SystemExit(f"{flag}: one value, or one per side ({sides})")
    return list(values) * sides if len(values) == 1 else list(values)


def side_count(args: argparse.Namespace) -> int:
    """How many sides the per-side flags (--turn-search, --replies, --backup,
    --transpositions) give values for: 1 when each has one value or none."""
    return max(len(v) for v in (args.turn_search, args.replies, args.backup,
                                 getattr(args, "transpositions", None),
                                 getattr(args, "turn_ends", None),
                                 getattr(args, "ismcts", None),
                                 getattr(args, "searcher_values", None),
                                 getattr(args, "style", None), [None]) if v)


def side_searches(args: argparse.Namespace, sides: int, **overrides) -> list[pe.SearchConfig]:
    """The search of each of `sides` sides (or seats): the flags
    (add_search_arguments) with the per-side ones (--turn-search, --replies,
    --backup) one value for every side or one per side, and any fields in
    `overrides` on top. Without --horizon, a turn search looks 3 turn changes
    ahead and command search has no cutoff."""
    visits = per_side(turn_search_values(args.turn_search), sides, "--turn-search")
    replies = per_side(args.replies, sides, "--replies")
    backups = per_side(args.backup, sides, "--backup")
    merges = per_side(getattr(args, "transpositions", None), sides, "--transpositions")
    ends = per_side(getattr(args, "turn_ends", None), sides, "--turn-ends")
    ismcts = per_side(getattr(args, "ismcts", None), sides, "--ismcts")
    searcher = per_side(getattr(args, "searcher_values", None), sides, "--searcher-values")
    styles = per_side(getattr(args, "style", None), sides, "--style")
    out = []
    for side in range(sides):
        v = visits[side]
        horizon = (args.horizon if args.horizon is not None
                   else 3 if v is not None else pe.UNLIMITED_HORIZON)
        fields = dict(simulations=args.evaluations or args.simulations, samples=args.samples,
                      guesses=args.guesses,
                      horizon=horizon, exploration=args.exploration, gumbel=args.gumbel,
                      gumbel_candidates=args.gumbel_candidates,
                      score_utility=args.score_utility, win_sooner=args.win_sooner,
                      turn_search=v is not None, command_visits=v or 0,
                      count_evaluations=args.evaluations is not None)
        if replies[side] is not None:
            fields["replies"] = REPLIES[replies[side]]
        if backups[side] is not None:
            fields["backup"] = BACKUPS[backups[side]]
        if merges[side] is not None:
            fields["transpositions"] = merges[side] == "on"
        if ends[side] is not None:
            fields["turn_ends"] = ends[side] == "on"
        if ismcts[side] is not None:
            fields["ismcts"] = ismcts[side] == "on"
        if searcher[side] is not None:
            fields["searcher_values"] = searcher[side] == "on"
        unit, strength, kind = style_value(styles[side])
        if kind is not None:
            fields["style_unit"], fields["style_strength"] = unit, strength
            fields["style_kind"] = kind
        fields.update(overrides)
        out.append(pe.search_config(**fields))
    return out


def search_config(args: argparse.Namespace, **overrides) -> pe.SearchConfig:
    """The SearchConfig the flags (add_search_arguments) describe, for a tool
    with one search, with any fields in `overrides` set on top."""
    return side_searches(args, 1, **overrides)[0]


def modified(search: pe.SearchConfig, **fields) -> pe.SearchConfig:
    """A copy of `search` with these fields changed."""
    return pe.configure(search.copy(), **fields)
