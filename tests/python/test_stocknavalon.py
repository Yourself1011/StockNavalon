import argparse
import contextlib
import math
import os

import numpy as np

import pytest

torch = pytest.importorskip("torch")

import polyengine as pe
import stocknavalon as sn
from stocknavalon.train import losses, to_device


@pytest.fixture(scope="module")
def buffer():
    games = pe.play_games(pe.self_play_config(search=dict(simulations=20), max_turns=4), 4,
                          seed=2, threads=2)
    buf = pe.ReplayBuffer(100_000)
    buf.add(games)
    return buf


def on_map(planes: torch.Tensor, size: int | None = None) -> torch.Tensor:
    """Random planes with the map's real tiles marked: the top-left `size`
    square (all of it by default), the rest padding at 0."""
    size = size or planes.shape[-1]
    planes[:, :, size:] = 0
    planes[:, :, :, size:] = 0
    planes[:, pe.ON_MAP_PLANE] = 0
    planes[:, pe.ON_MAP_PLANE, :size, :size] = 1
    return planes


def test_network_shapes():
    enc = pe.Encoding()
    model = sn.Network(enc, channels=16, blocks=2)
    planes = torch.zeros(3, enc.plane_count, 11, 11)
    planes[:, pe.ON_MAP_PLANE] = 1
    globals_ = torch.zeros(3, enc.global_count)
    out = model(planes, globals_)
    assert out["policy"].shape == (3, enc.action_count)
    assert out["value"].shape == (3,)
    assert out["hidden_unit_here"].shape == (3, 1, 121)


def test_weights_saved_before_the_global_vector_grew_load_and_play_the_same():
    from stocknavalon.model import load_weights
    enc = pe.Encoding()
    torch.manual_seed(0)
    old = sn.Network(enc, channels=16, blocks=2).eval()
    new_inputs = pe.MAP_TYPE_COUNT
    with torch.no_grad():
        old.globals.weight[:, -new_inputs:] = 0
    # saved before the map type was added: fewer global inputs
    saved = old.state_dict()
    saved["globals.weight"] = saved["globals.weight"][:, :-new_inputs].clone()
    model = sn.Network(enc, channels=16, blocks=2).eval()
    assert load_weights(model, saved) == ["globals.weight"]
    planes = on_map(torch.randn(2, enc.plane_count, 11, 11))
    globals_ = torch.randn(2, enc.global_count)
    with torch.no_grad():
        a, b = old(planes, globals_), model(planes, globals_)
    assert torch.equal(a["policy"], b["policy"]) and torch.equal(a["value"], b["value"])


def test_weights_saved_before_the_shore_planes_load_and_play_the_same():
    from stocknavalon.model import load_weights
    enc = pe.Encoding()
    torch.manual_seed(1)
    old = sn.Network(enc, channels=16, blocks=2).eval()
    with torch.no_grad():
        old.stem.weight[:, -2:] = 0
    saved = old.state_dict()
    saved["stem.weight"] = saved["stem.weight"][:, :-2].clone()
    model = sn.Network(enc, channels=16, blocks=2).eval()
    assert load_weights(model, saved) == ["stem.weight"]
    planes = on_map(torch.randn(2, enc.plane_count, 11, 11))
    globals_ = torch.randn(2, enc.global_count)
    with torch.no_grad():
        a, b = old(planes, globals_), model(planes, globals_)
    assert torch.equal(a["policy"], b["policy"]) and torch.equal(a["value"], b["value"])


def test_weights_saved_before_aquacrop_load_and_play_the_same():
    # encoding version 16: one more input plane (last), and one more
    # resource in the unexplored head, whose old weights are dropped
    from stocknavalon.model import load_weights
    enc = pe.Encoding()
    torch.manual_seed(2)
    old = sn.Network(enc, channels=16, blocks=2).eval()
    with torch.no_grad():
        old.stem.weight[:, -1:] = 0
    saved = old.state_dict()
    saved["stem.weight"] = saved["stem.weight"][:, :-1].clone()
    for key in ("unexplored.weight", "unexplored.bias"):
        saved[key] = saved[key][:-1].clone()
    model = sn.Network(enc, channels=16, blocks=2).eval()
    assert sorted(load_weights(model, saved)) == ["stem.weight", "unexplored.bias",
                                                  "unexplored.weight"]
    planes = on_map(torch.randn(2, enc.plane_count, 11, 11))
    globals_ = torch.randn(2, enc.global_count)
    with torch.no_grad():
        a, b = old(planes, globals_), model(planes, globals_)
    assert torch.equal(a["policy"], b["policy"]) and torch.equal(a["value"], b["value"])


def test_weights_saved_before_the_size_scaled_mean_load_and_play_the_same():
    # the layers reading the pooled board gained the size-scaled mean (0 at
    # 11x11): saved networks get zeros for it and compute what they did, at
    # any size
    from stocknavalon.model import POOLED, load_weights
    enc = pe.Encoding(map_size=14)
    torch.manual_seed(3)
    old = sn.Network(enc, channels=16, blocks=2).eval()
    saved = old.state_dict()
    for key in old.pooled_inputs:
        with torch.no_grad():
            old.state_dict()[key][:, 2 * 16:] = 0
        saved[key] = saved[key][:, :2 * 16].clone()
    assert POOLED == 3
    model = sn.Network(enc, channels=16, blocks=2).eval()
    assert sorted(load_weights(model, saved)) == sorted(old.pooled_inputs)
    for size in (11, 14):
        planes = on_map(torch.randn(2, enc.plane_count, 14, 14), size)
        globals_ = torch.randn(2, enc.global_count)
        with torch.no_grad():
            a, b = old(planes, globals_), model(planes, globals_)
        assert torch.equal(a["policy"], b["policy"]) and torch.equal(a["value"], b["value"])


def test_resuming_keeps_the_weight_average_when_layers_were_only_widened():
    # a checkpoint from before the size-scaled mean (narrower pooled layers)
    # and before a newer head: the average keeps what it averaged, and only
    # the new head comes from the training network
    from stocknavalon.model import load_weights
    from stocknavalon.run import load_average
    enc = pe.Encoding()
    torch.manual_seed(6)
    trained, averaged = sn.Network(enc, 16, 1), sn.Network(enc, 16, 1)
    old = lambda net: {k: (v[:, :32].clone() if k in net.pooled_inputs else v)
                       for k, v in net.state_dict().items() if not k.startswith("turns_left.")}
    model, average = sn.Network(enc, 16, 1), sn.Network(enc, 16, 1)
    load_weights(model, old(trained))
    assert load_average(model, average, old(averaged)) == ["turns_left.weight",
                                                           "turns_left.bias"]
    for key in ("value.0.weight", "trunk.0.conv1.weight"):
        width = averaged.state_dict()[key].shape[1] if key.startswith("trunk") else 32
        assert torch.equal(average.state_dict()[key][:, :width],
                           averaged.state_dict()[key][:, :width]), key
    assert torch.equal(average.state_dict()["turns_left.weight"],
                       model.state_dict()["turns_left.weight"])


def test_a_map_padded_to_a_larger_encoding_is_seen_as_at_its_own_size():
    # pooling over the real tiles, and the padding's activations kept at 0
    # (KataGo's masking): an 11x11 game encoded at 14 gives what it gives at 11
    torch.manual_seed(4)
    e11, e14 = pe.Encoding(), pe.Encoding(map_size=14)
    model = sn.Network(e11, channels=16, blocks=3).eval()
    with torch.no_grad():
        for m in model.modules():
            if isinstance(m, torch.nn.BatchNorm2d):
                m.running_mean.uniform_(-0.5, 0.5)
                m.running_var.uniform_(0.5, 2.0)
    games = pe.play_games(pe.self_play_config(search=dict(simulations=6, samples=1), max_turns=4),
                          2, seed=4, threads=1)
    p11, g11, p14, g14 = [], [], [], []
    for r in games:
        game = r.start()
        for c in r.commands[:12]:
            for enc, planes, globals_ in ((e11, p11, g11), (e14, p14, g14)):
                x, y = enc.encode_state(game, game.current_player)
                planes.append(x)
                globals_.append(y)
            game.apply(c)
    with torch.no_grad():
        small = model(torch.from_numpy(np.stack(p11)), torch.from_numpy(np.stack(g11)))
        large = model(torch.from_numpy(np.stack(p14)), torch.from_numpy(np.stack(g14)))
    for name in ("value", "score_end", "turns_left", "tribe", "techs"):
        assert torch.allclose(small[name], large[name], atol=1e-4), name
    slots = pe.SLOTS_PER_TILE
    tiles = large["policy"][:, :slots * 196].reshape(-1, slots, 14, 14)[:, :, :11, :11]
    assert torch.allclose(small["policy"][:, :slots * 121].reshape(-1, slots, 11, 11), tiles,
                          atol=1e-4)
    assert torch.allclose(small["policy"][:, slots * 121:], large["policy"][:, slots * 196:],
                          atol=1e-4)


def test_a_network_made_at_one_map_size_loads_and_plays_at_another():
    # the explored-tile count head is sized by the encoding: cut or padded
    # (counts it never had start out impossible) on load and at play
    from stocknavalon.model import UNSEEN_COUNT_LOGIT, belief_outputs, load_weights
    torch.manual_seed(5)
    e11, e14 = pe.Encoding(), pe.Encoding(map_size=14)
    small = sn.Network(e11, channels=16, blocks=1).eval()
    large = sn.Network(e14, channels=16, blocks=1).eval()
    assert "belief_pooled.exploration.weight" in load_weights(large, small.state_dict())
    planes = on_map(torch.randn(2, e14.plane_count, 14, 14), 11)
    globals_ = torch.randn(2, e14.global_count)
    with torch.no_grad():
        a, b = small(planes, globals_), large(planes, globals_)
    assert torch.allclose(a["value"], b["value"])
    assert torch.allclose(b["exploration"][..., :122], a["exploration"])
    assert torch.all(b["exploration"][..., 122:] == UNSEEN_COUNT_LOGIT)
    # back down, and the small one playing at the larger encoding
    assert "belief_pooled.exploration.weight" in load_weights(small, large.state_dict())
    rows = torch.tensor([0, 1])
    assert belief_outputs(a, rows, e14).shape == (2, e14.belief_output_count)


def test_a_session_counts_its_decisions_as_they_are_made():
    # measure.py's rates: decisions and policy targets counted as they're
    # made, which for finished games are their records' searched moves
    from stocknavalon.selfplay import SelfPlay
    enc = pe.Encoding()
    runner = SelfPlay(enc, torch.device("cpu"),
                      pe.self_play_config(search=dict(simulations=6, samples=1), max_turns=3,
                                          quick_simulations=2, full_share=0.5),
                      parallel=4, seed=6)
    records, _ = runner.play(sn.Network(enc, channels=16, blocks=1), 4)
    decisions, targets = runner.decisions
    assert decisions >= targets > 0
    # games still playing count too
    assert targets >= sum(len(r.searched) for r in records)


def test_crazy_games_take_the_sizes_in_turn_each_through_every_map_type():
    from stocknavalon import crazy
    settings = crazy.Settings(sizes=(11, 14))
    games = range(4 * len(crazy.MAP_TYPES))
    seen = [(crazy.map_type_of(settings, g), crazy.map_size_of(settings, g)) for g in games]
    # a pair shares its type and size; every type meets every size
    assert all(seen[g] == seen[g + 1] for g in range(0, len(seen), 2))
    assert set(seen) == {(t, s) for t in crazy.MAP_TYPES for s in (11, 14)}
    # one type: the sizes alternate by pair
    one = crazy.Settings(type="lakes", sizes=(11, 14))
    assert [crazy.map_size_of(one, g) for g in range(8)] == [11, 11, 14, 14] * 2
    assert crazy.match_encoding(settings).map_size == 14


def test_self_play_draws_map_sizes_and_trains_them_padded_to_the_largest():
    config = pe.self_play_config(search=dict(simulations=6, samples=1), max_turns=3,
                                 map_sizes=[11, 14], paired=True)
    games = pe.play_games(config, 8, seed=5, threads=2)
    assert {r.map_size for r in games} == {11, 14}
    # a pair's two games share their map
    by_seed = {}
    for r in games:
        by_seed.setdefault(r.game_seed, set()).add(r.map_size)
    assert all(len(sizes) == 1 for sizes in by_seed.values())
    buf = pe.ReplayBuffer(100_000)
    buf.add(games)
    enc = pe.Encoding(map_size=14)
    examples = buf.sample_examples(enc, 32, 0, per_game=1, augment=True)
    model = sn.Network(enc, channels=16, blocks=1)
    result = losses(model, model(*[torch.from_numpy(examples[k]) for k in ("planes", "globals")]),
                    to_device(examples, torch.device("cpu")))
    assert all(math.isfinite(v.item()) for v in result.values())


def test_losses_are_finite_and_fall_on_a_fixed_batch(buffer):
    torch.manual_seed(0)
    enc = pe.Encoding()
    model = sn.Network(enc, channels=16, blocks=2)
    batch = to_device(buffer.encode(enc, buffer.sample(32, 1)), torch.device("cpu"))
    optimizer = torch.optim.Adam(model.parameters(), lr=3e-3)
    totals = []
    for _ in range(40):
        result = losses(model, model(batch["planes"], batch["globals"]), batch)
        for name, value in result.items():
            assert math.isfinite(value.item()), name
        optimizer.zero_grad()
        result["total"].backward()
        optimizer.step()
        totals.append(result["total"].item())
    assert totals[-1] < totals[0]


def test_trainer_and_network_self_play(buffer):
    enc = pe.Encoding()
    model = sn.Network(enc, channels=16, blocks=2)
    trainer = sn.Trainer(model, enc, torch.device("cpu"))
    stats = trainer.step(buffer, 16)
    assert math.isfinite(stats["total"])
    records, info = sn.play(model, enc, torch.device("cpu"), 2,
                            pe.self_play_config(search=dict(simulations=10), max_turns=2),
                            parallel=2)
    # games finishing in the same batch all come back
    assert len(records) >= 2 and info["evaluated"] > 0
    # games the turn limit cuts off keep each seat's last network value, the
    # value target in place of a draw
    for r in records:
        if r.winner < 0:
            assert len(r.final_values) == 2
            assert all(-1 <= v <= 1 for v in r.final_values)
            assert r.value(0) == pytest.approx(r.final_values[0])


def test_gate_judges_on_decided_games_only():
    from stocknavalon.evaluate import gate_verdict
    # games cut off by the turn limit count for neither side
    assert gate_verdict({"captures": 12, "was_captured": 8}) == "pass"
    assert gate_verdict({"captures": 10, "was_captured": 10}) == "fail"
    assert gate_verdict({"captures": 9, "was_captured": 1}) == "inconclusive"
    assert gate_verdict({"captures": 0, "was_captured": 0}, min_decided=0) == "inconclusive"


def test_side_targets_one_territory_class_per_tile_under_symmetries(buffer):
    import numpy as np
    enc = pe.Encoding()
    n2 = enc.map_size ** 2
    for augment in (False, True):
        x = buffer.sample_examples(enc, 32, 5, augment=augment)
        assert x["side_targets"].shape == (32, enc.side_target_count)
        t = x["side_targets"][:, pe.SIDE_TERRITORY:].reshape(32, pe.TERRITORY_CLASSES, n2)
        m = x["side_masks"][:, pe.SIDE_TERRITORY:].reshape(32, pe.TERRITORY_CLASSES, n2)[:, 0]
        # every map tile has exactly one class; the masks cover the map
        assert np.all(t.sum(axis=1)[m == 1] == 1)
        assert m.sum() == 32 * n2
        assert np.all(np.abs(x["side_targets"][:, :2]) <= 1)
    # the side losses are there and finite
    model = sn.Network(enc, channels=16, blocks=2)
    batch = to_device(x, torch.device("cpu"))
    result = losses(model, model(batch["planes"], batch["globals"]), batch)
    for name in ("score_soon", "score_end", "territory"):
        assert math.isfinite(result[name].item())


def test_fog_free_self_play_trains_without_belief_targets():
    enc = pe.Encoding()
    model = sn.Network(enc, channels=16, blocks=2)
    records, _ = sn.play(model, enc, torch.device("cpu"), 2,
                         pe.self_play_config(search=dict(simulations=6), max_turns=3,
                                             fog_share=0.0), parallel=2)
    assert all(not r.fog for r in records)
    buf = pe.ReplayBuffer(10_000)
    buf.add(records)
    x = buf.sample_examples(enc, 8, 1)
    # nothing hidden, so no belief head trains on these
    assert x["target_masks"].sum() == 0


def test_fog_schedule_starts_once_ramps_by_steps_and_only_pauses():
    from stocknavalon.fog import FogSchedule
    fog = FogSchedule(trigger=0.5, ramp_steps=1000, brake_failures=2)
    # no fog until the trigger, which needs a full window of games
    assert fog.update(100, 0.9, window_full=False) is None
    assert fog.update(200, 0.3, window_full=True) is None
    assert fog.share(200) == 0
    assert fog.update(300, 0.6, window_full=True) == "start"
    assert fog.share(800) == pytest.approx(0.5)
    # once started, play no longer matters: it never goes back
    fog.update(800, 0.0, window_full=True)
    assert fog.share(800) == pytest.approx(0.5)
    # two failed gates pause it; steps while paused don't count
    fog.gate("fail")
    fog.gate("inconclusive")
    fog.gate("fail")
    assert fog.braking(800)
    fog.update(1000, 0.0, window_full=True)
    assert fog.share(1000) == pytest.approx(0.5)
    # a pass resumes it from where it paused
    fog.gate("pass")
    fog.update(1100, 0.0, window_full=True)
    assert fog.share(1100) == pytest.approx(0.6)
    assert fog.share(10_000) == 1.0
    # and it survives a restart through its state
    again = FogSchedule(ramp_steps=1000)
    for key in ("start_step", "paused_steps", "failures", "last_step"):
        setattr(again, key, fog.state()[key])
    assert again.share(1100) == pytest.approx(0.6)


def test_network_beliefs_in_fogged_self_play_and_matches():
    from stocknavalon.evaluate import match
    from stocknavalon.model import belief_outputs
    enc = pe.Encoding()
    model = sn.Network(enc, channels=16, blocks=2)
    # the raw outputs fill the layout the engine decodes
    out = model(torch.zeros(2, enc.plane_count, 11, 11), torch.zeros(2, enc.global_count))
    raw = belief_outputs(out, torch.tensor([1]), enc)
    assert raw.shape == (1, enc.belief_output_count)
    records, info = sn.play(model, enc, torch.device("cpu"), 2,
                            pe.self_play_config(search=dict(simulations=6), max_turns=3,
                                                network_beliefs=True), parallel=2)
    assert len(records) >= 2 and info["evaluated"] > 0
    result = match(model, sn.Network(enc, channels=16, blocks=2), enc,
                   torch.device("cpu"), games=2, parallel=2,
                   search=pe.search_config(simulations=4, samples=2),
                   max_turns=2, network_beliefs=True)
    assert result["games"] == 2


def test_a_match_splits_its_games_over_two_sessions():
    from stocknavalon.evaluate import match
    enc = pe.Encoding()
    model = sn.Network(enc, channels=16, blocks=1)
    keep: list = []
    result = match(model, sn.Network(enc, channels=16, blocks=1), enc, torch.device("cpu"),
                   games=8, parallel=8, search=pe.search_config(simulations=4, samples=1),
                   max_turns=2, sessions=2, keep=keep)
    assert result["games"] == 8
    # every game once: four maps, each played from both seats
    assert len({(r.game_seed, r.seat_zero_side) for r in keep}) == 8
    assert len({r.game_seed for r in keep}) == 4
    # both sessions' searches count
    assert all(d["simulations"] > 0 and d["mean_depth"] > 0 for d in result["depth"])


def test_learning_rate_warms_up_when_fresh_then_cosines_to_a_floor():
    from stocknavalon.train import learning_rate as lr
    peak, floor = 2e-4, 5e-5
    # a fresh optimizer starts near 0 and reaches the peak after the warm-up
    assert lr(0, 0, peak, floor, 100_000, 1000) < 1e-6
    assert lr(999, 999, peak, floor, 100_000, 1000) == pytest.approx(peak, rel=1e-3)
    # a loaded one doesn't warm up
    assert lr(0, None, peak, floor, 100_000, 1000) == pytest.approx(peak)
    # halfway down, then held at the floor
    assert lr(50_000, None, peak, floor, 100_000, 1000) == pytest.approx((peak + floor) / 2)
    assert lr(300_000, None, peak, floor, 100_000, 1000) == pytest.approx(floor)


def test_gate_stops_once_its_verdict_cannot_change():
    from stocknavalon.evaluate import gate_settled

    class Game:
        def __init__(self, winner, seat_zero_side=0):
            self.winner, self.seat_zero_side, self.final_scores = winner, seat_zero_side, [0, 0]

    settled = gate_settled(threshold=0.55, min_decided=20)
    wins = lambda n: [Game(0) for _ in range(n)]
    losses = lambda n: [Game(1) for _ in range(n)]
    # 2 won, 15 lost, 10 to go: even winning them all gives 12 of 27, under 55%
    assert settled(wins(2) + losses(15), 10)
    # 18 won, 2 lost, 5 to go: even losing them all leaves 18 of 25, over 55%
    assert settled(wins(18) + losses(2), 5)
    # 10 and 9 with 20 to go: still open
    assert not settled(wins(10) + losses(9), 20)
    # too few decided games possible: inconclusive whatever happens
    assert settled(wins(3) + losses(3), 5)


def test_fresh_games_are_measured_by_kind_and_shown_on_the_status_line():
    from types import SimpleNamespace
    from stocknavalon.run import fresh_kind, pretty
    game = lambda pool=-1, leader=-1, catch_up=False, styled=False, mirror=False: SimpleNamespace(
        pool_opponent_seat=pool, handicap_leader=leader, catch_up=catch_up, styled=styled,
        mirror=mirror)
    assert fresh_kind(game()) == "self"
    assert fresh_kind(game(pool=1)) == "pool"
    assert fresh_kind(game(leader=0)) == "handicap"
    assert fresh_kind(game(leader=0, catch_up=True)) is None
    assert fresh_kind(game(styled=True)) == "styled"
    assert fresh_kind(game(styled=True, mirror=True)) == "mirror"
    line = pretty({"time": "00:00:00", "event": "status", "steps": 1, "steps_per_minute": 1,
                   "ms_per_step": 1, "training_waited": 0, "games_per_minute": 1,
                   "positions_per_second": 1,
                   "fresh": {"value": 0.6, "value_bias": -0.01, "games": 200},
                   "fresh_pool": {"value": 0.7, "value_bias": -0.12, "games": 40}})
    assert "fresh games: value 0.600, bias -0.010 (of 200), pool value 0.700, bias -0.120 (of 40)" in line
    assert "handicap" not in line.split("fresh games")[1]


def test_a_style_per_side_from_the_flags():
    import argparse
    from stocknavalon.settings import add_search_arguments, side_count, side_searches
    p = argparse.ArgumentParser()
    add_search_arguments(p, simulations=8, samples=1)
    args = p.parse_args(["--style", "knight:0.3", "none"])
    assert side_count(args) == 2
    styled, free = side_searches(args, 2)
    assert styled.style_unit == pe.UnitType.KNIGHT and styled.style_strength == 0.3
    assert free.style_unit is None and free.style_strength == 0
    with pytest.raises(SystemExit):
        side_searches(p.parse_args(["--style", "knight"]), 1)
    game = pe.Game(pe.generate_map([pe.Tribe.IMPERIUS, pe.Tribe.BARDUR], size=11, seed=1),
                   [pe.Tribe.IMPERIUS, pe.Tribe.BARDUR], seed=1)
    assert pe.style_progress(game, 0, pe.UnitType.WARRIOR) >= 0.5


def test_a_gifted_tech_path_is_paid_for_by_a_one_turn_bonus_and_replays():
    # a styled side given its unit's techs: the stars as a one-turn income
    # bonus in the record, then the researches played; the game replays
    from stocknavalon.evaluate import match
    enc = pe.Encoding()
    net = sn.Network(enc, channels=16, blocks=1)
    shared = pe.search_config(simulations=6, samples=1)
    styled = pe.configure(shared.copy(), style_unit=pe.UnitType.KNIGHT, style_strength=2.0)
    records = []
    match(net, net, enc, torch.device("cpu"), games=2, parallel=2, search=shared,
          side_search=[styled, shared], gift_turns=(1, -1), max_turns=5, fog_share=0.0,
          network_beliefs=False, threads=1, max_minutes=1e9, seed=4, keep=records)
    for r in records:
        seat = 0 if r.seat_zero_side == 0 else 1
        bonuses = [b for b in r.income_bonuses if b[0] == seat]
        assert len(bonuses) == 2 and bonuses[0][2] > 0 and bonuses[1][2] == -bonuses[0][2]
        assert bonuses[1][1] == bonuses[0][1] + 1
        assert r.replays_legally()
        game = r.start()
        for c in r.commands:
            game.apply(c)
        assert pe.style_progress(game, seat, pe.UnitType.KNIGHT) >= 0.5


def test_a_crazy_game_is_recorded_and_replays_exactly():
    # a game against the real game's Crazy bot, recorded as it's played: its
    # own map, the outcomes the real game drew, our moves with the search's
    # targets and Crazy's without; replayed from its text it's the same game
    from stocknavalon import crazy
    if crazy.mirror is None or not os.path.exists(crazy.Settings().oracle):
        pytest.skip("the oracle isn't built")
    enc = pe.Encoding()
    net = sn.Network(enc, channels=16, blocks=1).eval()
    search = pe.SearchConfig()
    search.simulations = 8
    o = crazy.play_game(net, torch.device("cpu"), search, 7, 1,
                        crazy.Settings(type="archipelago", max_turns=5),
                        map_type="archipelago", record=True)
    assert o.verdict.startswith("no differences"), o.verdict
    r = o.record
    assert r.seat_zero_side == 1 and r.pool_opponent_seat == 0 and r.turns == o.turns
    text = pe.records_to_text([r])
    assert " map " in text.splitlines()[0]
    back = pe.records_from_text(text)[0]
    assert back.replays_legally()
    game = back.start()
    for i in range(back.move_count):
        back.apply_move(game, i)
    assert [game.score(p) for p in range(2)] == list(r.final_scores)
    # targets on our side's moves only
    searched = set(back.searched)
    start = back.start()
    players = []
    for i in range(back.move_count):
        players.append(start.current_player)
        back.apply_move(start, i)
    assert searched and all(players[i] == 1 for i in searched)


def test_crazy_is_a_pool_opponent_whose_games_train(tmp_path):
    # the worker's Crazy pool: games against the real game's bot, a pool
    # entry PFSP draws like the networks, recorded for training
    import queue
    import time
    from stocknavalon import crazy
    from stocknavalon.run import parser
    from stocknavalon.worker import Worker
    if crazy.mirror is None or not os.path.exists(crazy.Settings().oracle):
        pytest.skip("the oracle isn't built")
    args = parser().parse_args([
        "--dir", str(tmp_path), "--device", "cpu", "--channels", "16", "--blocks", "1",
        "--inference-dtype", "float32", "--simulations", "4", "--max-turns", "4",
        "--pool-share", "1", "--pool-crazy", "handicap", "fair", "--pool-crazy-parallel", "2",
        "--no-pool-styles", "--turn-search", "off", "--self-play", "best"])
    enc = pe.Encoding()
    torch.save({"model": sn.Network(enc, channels=16, blocks=1).state_dict(), "steps": 1},
               tmp_path / "best.pt")
    worker = Worker(args, seed=3, decided=[])
    assert worker.crazy is not None and worker.crazy.entries == ["crazy", "crazy (no handicap)"]
    outbox = queue.Queue()
    deadline = time.time() + 300
    records = []
    while len(records) < 2 and time.time() < deadline:
        worker.crazy.step(outbox)
        while not outbox.empty():
            message = outbox.get()
            if message[0] == "games":
                records += pe.records_from_text(message[1])
        time.sleep(0.5)
    worker.crazy.close()
    assert len(records) >= 2, worker.crazy.measures()
    for r in records:
        assert r.pool_opponent_seat >= 0 and r.searched and r.replays_legally()
        assert " map " in pe.records_to_text([r]).splitlines()[0]
    assert set(worker._against) <= {"crazy", "crazy (no handicap)"} and worker._against
    assert worker.measures(worker_runner_stub())["crazy_pool"]["games"] >= 2


def worker_runner_stub():
    from types import SimpleNamespace
    return SimpleNamespace(times={}, cache=[0, 0])


def test_fresh_losses_average_the_latest_games_weighed_by_games():
    from stocknavalon.run import FRESH_GAMES, FreshLosses
    fresh = FreshLosses()
    assert fresh.mean() is None
    fresh.add(10, None)
    assert fresh.mean() is None
    fresh.add(30, {"value": 0.6, "value_bias": 0.1})
    fresh.add(10, {"value": 0.2})
    mean = fresh.mean()
    assert mean["games"] == 40 and mean["value"] == pytest.approx(0.5)
    assert mean["value_bias"] == pytest.approx(0.1)
    # older lines drop out once the newer ones cover the window
    fresh.add(FRESH_GAMES, {"value": 0.9})
    mean = fresh.mean()
    assert mean["games"] == FRESH_GAMES and mean["value"] == pytest.approx(0.9)


def test_ratings_put_networks_on_one_scale():
    from stocknavalon.rating import fit
    # b beats a 3 to 1, c beats b 3 to 1; a beats random 10 to 0
    ratings = fit([("a", "random", 10, 0), ("b", "a", 30, 10), ("c", "b", 30, 10)])
    assert ratings["random"] == 0
    assert 0 < ratings["a"] < ratings["b"] < ratings["c"]
    # 3 to 1 is about 190 Elo; the virtual draw pulls it in a little
    assert 150 < ratings["b"] - ratings["a"] < 200
    assert abs((ratings["c"] - ratings["b"]) - (ratings["b"] - ratings["a"])) < 15


def test_a_step_with_a_loss_that_is_not_finite_is_skipped(buffer, monkeypatch):
    import stocknavalon.train as train
    enc = pe.Encoding()
    model = sn.Network(enc, channels=16, blocks=2)
    trainer = train.Trainer(model, enc, torch.device("cpu"))
    # the trained weights (the forward pass still updates BatchNorm's statistics)
    before = {k: v.clone() for k, v in model.named_parameters()}
    real = train.losses

    def broken(*args, **kwargs):
        result = real(*args, **kwargs)
        result["total"] = result["total"] * float("inf")
        return result

    monkeypatch.setattr(train, "losses", broken)
    assert trainer.step(buffer, 8) == {}
    assert trainer.skipped == 1
    assert all(torch.equal(before[k], v) for k, v in model.named_parameters())
    monkeypatch.setattr(train, "losses", real)
    assert trainer.step(buffer, 8)
    assert all(torch.isfinite(v).all() for v in model.state_dict().values() if v.is_floating_point())


def test_per_side_networks_give_the_same_batch_as_one_network():
    import copy
    from stocknavalon.selfplay import TIMES, _Clock, _launch
    enc = pe.Encoding()
    net = sn.Network(enc, channels=16, blocks=1).eval()
    twin = copy.deepcopy(net)
    session = pe.SelfPlaySession(
        pe.self_play_config(search=dict(simulations=8, samples=1), max_turns=8,
                            network_beliefs=True, paired=True), 4, 4, 5)
    clock = _Clock(dict.fromkeys(TIMES, 0.0))
    cpu = torch.device("cpu")
    one = _launch([net], session, enc, cpu, contextlib.nullcontext(), clock)
    each = _launch([net, twin], session, enc, cpu, contextlib.nullcontext(), clock)
    # paired games: both sides have positions waiting
    assert set(session.pending_sides()) == {0, 1}
    assert one is not None and one.size == each.size
    # moves, values, tie-breaks and beliefs, each copied back in one transfer
    for a, b in zip(one.outputs(), each.outputs()):
        assert (a is None) == (b is None)
        if a is not None:
            assert a.shape == b.shape and np.allclose(a, b, atol=1e-5)
    assert one.outputs()[3] is not None  # network beliefs were asked for


def test_each_opponent_pool_pair_plays_one_opponent_throughout(monkeypatch):
    import collections
    import copy
    from stocknavalon.selfplay import PoolPlay
    enc = pe.Encoding()
    current = sn.Network(enc, channels=16, blocks=1).eval()
    earlier = [copy.deepcopy(current) for _ in range(3)]
    runner = PoolPlay(enc, torch.device("cpu"),
                      pe.self_play_config(search=dict(simulations=8, samples=1), max_turns=6,
                                          quick_simulations=4, full_share=1.0),
                      parallel=8, seed=3)
    # which game each opponent's positions came from: wrap each opponent so
    # its calls are seen, the games told apart by what route() gives it
    drawn = []

    def draw():
        k = len(drawn) % 3
        drawn.append(k)
        return f"earlier {k}", earlier[k]

    played = collections.defaultdict(set)
    real_launch = sn.selfplay._launch

    def launch(networks, session, encoding, device, gpu_lock, clock, route=None):
        if route is not None:
            def seen(sides, games):
                group_of, nets = route(sides, games)
                for g, n in zip(games.tolist(), group_of.tolist()):
                    if n > 0:
                        played[g].add(id(nets[n]))
                return group_of, nets
            return real_launch(networks, session, encoding, device, gpu_lock, clock, seen)
        return real_launch(networks, session, encoding, device, gpu_lock, clock, route)

    monkeypatch.setattr(sn.selfplay, "_launch", launch)
    games, names = [], []
    for _ in range(3):
        g, n, _ = runner.play(current, draw, 4)
        games += g
        names += n
    # every game's opponent moves came from one network, its pair's
    assert played and all(len(nets) == 1 for nets in played.values())
    # one draw per pair, and both games of a pair credited to it, the current
    # network in each seat
    assert len(drawn) == len(played)
    by_pair = collections.defaultdict(list)
    for g, name in zip(games, names):
        by_pair[g.game_seed].append((name, g.pool_opponent_seat))
    for results in by_pair.values():
        assert len({name for name, _ in results if name is not None}) <= 1
        if len(results) == 2:
            assert {seat for _, seat in results} == {0, 1}
    assert len({name for name in names if name}) > 1


def test_opponent_pool_games_train_only_the_current_network_at_either_seat(tmp_path):
    from stocknavalon.run import pool_snapshots
    from stocknavalon.selfplay import PoolPlay
    enc = pe.Encoding()
    current = sn.Network(enc, channels=16, blocks=1).eval()
    earlier = sn.Network(enc, channels=16, blocks=1).eval()
    runner = PoolPlay(enc, torch.device("cpu"),
                      pe.self_play_config(search=dict(simulations=8, samples=1), max_turns=8,
                                          quick_simulations=4, full_share=1.0),
                      parallel=8, seed=3)
    games, names, evaluated = runner.play(current, lambda: ("earlier", earlier), 6)
    assert len(games) >= 6 and evaluated > 0 and len(names) == len(games)
    assert {g.pool_opponent_seat for g in games} == {0, 1}
    # the earlier network's moves have no policy targets: only the current
    # network's train (the C++ tests check which moves those are)
    buf = pe.ReplayBuffer(100_000)
    buf.add(games)
    assert 0 < buf.positions

    # the pool: the latest earlier bests from both folders, not the current
    for folder, steps in (("checkpoints", (10, 30)), ("pool", (20, 30, 40))):
        (tmp_path / folder).mkdir()
        for s in steps:
            (tmp_path / folder / f"step_{s}.pt").touch()
    names = [p.split(os.sep)[-2:] for p in pool_snapshots(str(tmp_path), 2, 40)]
    assert [n[1] for n in names] == ["step_20.pt", "step_30.pt"]
    assert len(pool_snapshots(str(tmp_path), 8, None)) == 4
    assert pool_snapshots(str(tmp_path), 0, None) == []


def test_value_per_turn_trains_and_held_out_reports_the_bias(buffer):
    from stocknavalon.train import heldout_losses
    enc = pe.Encoding()
    model = sn.Network(enc, channels=16, blocks=2)
    trainer = sn.Trainer(model, enc, torch.device("cpu"), value_per_turn=True)
    stats = trainer.step(buffer, 16)
    assert math.isfinite(stats["total"]) and math.isfinite(stats["value"])
    examples = buffer.sample_examples(enc, 32, 1)
    assert (examples["turn_positions"] >= 1).all()
    held = heldout_losses(model, torch.device("cpu"), examples)
    assert -2 <= held["value_bias"] <= 2


def test_value_lambda_reanalyses_and_changes_the_targets(buffer):
    from stocknavalon.train import reanalyse
    enc = pe.Encoding()
    model = sn.Network(enc, channels=16, blocks=2).eval()
    games = pe.play_games(pe.self_play_config(search=dict(simulations=8), max_turns=5), 3,
                          seed=5, threads=1)
    buf = pe.ReplayBuffer(100_000)
    buf.add(games)
    plain = buf.sample_examples(enc, 32, 3)
    # not reanalysed yet: the plain result
    early = buf.sample_examples(enc, 32, 3, value_lambda=0.5)
    assert np.array_equal(plain["value"], early["value"])
    assert len(buf.game_seeds(without_estimates=True)) == 3
    count, positions = reanalyse(buf, model, enc, torch.device("cpu"))
    assert count == 3 and positions > 0
    assert len(buf.game_seeds(without_estimates=True)) == 0
    # new games only: none left
    assert reanalyse(buf, model, enc, torch.device("cpu"), new_only=True) == (0, 0)
    blended = buf.sample_examples(enc, 32, 3, value_lambda=0.5)
    assert not np.array_equal(plain["value"], blended["value"])
    assert (np.abs(blended["value"]) <= 1).all()
    trainer = sn.Trainer(model, enc, torch.device("cpu"), value_lambda=0.9)
    stats = trainer.step(buf, 16)
    assert math.isfinite(stats["total"]) and math.isfinite(stats["value"])


def test_a_runs_settings_bootstrap_self_play_and_gates(tmp_path):
    # the run's flags, at their defaults, become working settings: the
    # bootstrap plays with them (score evaluator), and gates search with them
    from stocknavalon.run import parser, self_play_settings
    from stocknavalon.settings import search_config
    args = parser().parse_args(["--dir", str(tmp_path)])
    settings = self_play_settings(args, fog_share=1.0)
    assert settings.search.root_noise and settings.search.gumbel
    # the budget in network evaluations (--evaluations 128)
    assert settings.search.simulations == args.evaluations == 128
    assert settings.search.count_evaluations
    bootstrap = settings.copy()
    bootstrap.network_beliefs = False
    bootstrap.search.simulations = 6
    bootstrap.max_turns = 3
    games = pe.play_games(bootstrap, 2, seed=1, threads=1)
    assert len(games) == 2
    gate = search_config(args, simulations=args.eval_simulations)
    # the run's search: turn search 8, the most likely command first,
    # transpositions
    assert gate.simulations == args.eval_simulations and gate.turn_search
    assert gate.command_visits == 8 and gate.replies == pe.Replies.LIKELY_FIRST
    assert gate.transpositions
    # the fog schedule by default, by training step; a share fixes it
    assert args.fog_share is None and args.self_play == "latest" and args.value_lambda == 1.0
    assert parser().parse_args(["--dir", "x", "--fog-share", "1"]).fog_share == 1.0
    turns = search_config(parser().parse_args(["--dir", str(tmp_path), "--turn-search", "0",
                                               "--evaluations", "100"]))
    assert turns.turn_search and turns.command_visits == 0 and turns.horizon == 3
    assert turns.count_evaluations and turns.simulations == 100
    assert turns.replies == pe.Replies.LIKELY_FIRST and turns.backup == pe.Backup.PBAR_OPPONENT


def test_per_side_search_flags_take_one_value_or_one_each():
    from stocknavalon.play import main as _  # noqa: F401  (play's flags import cleanly)
    from stocknavalon.settings import add_search_arguments, side_count, side_searches
    p = argparse.ArgumentParser()
    add_search_arguments(p, simulations=64, samples=1)
    args = p.parse_args(["--turn-search", "8", "--replies", "likely", "discrepancy",
                         "--backup", "pbar-opponent"])
    assert side_count(args) == 2
    a, b = side_searches(args, side_count(args))
    assert a.turn_search and b.turn_search and a.command_visits == b.command_visits == 8
    assert (a.replies, b.replies) == (pe.Replies.LIKELY_FIRST, pe.Replies.DISCREPANCY)
    assert a.backup == b.backup == pe.Backup.PBAR_OPPONENT
    with pytest.raises(SystemExit):
        side_searches(p.parse_args(["--backup", "mean", "pbar", "pbar"]), 2)


def test_a_gate_splits_its_games_among_several_bests():
    from stocknavalon.run import gate_split
    assert gate_split(128, 1, 0.5) == [128]
    assert gate_split(128, 3, 0.5) == [64, 32, 32]
    assert gate_split(128, 4, 0.5) == [64, 22, 22, 20]
    for opponents in (2, 3, 5):
        parts = gate_split(128, opponents, 0.5)
        assert sum(parts) == 128 and all(p % 2 == 0 for p in parts)
    # too few games for everyone: the best still plays
    assert gate_split(4, 4, 0.5)[0] >= 2 and sum(gate_split(4, 4, 0.5)) == 4


def test_ratings_read_each_part_of_a_gate_against_several_bests(tmp_path):
    import json
    from stocknavalon.rating import results_from_log
    path = tmp_path / "log.txt"
    entries = [
        {"event": "gate", "steps": 10, "best": 8, "captures": 30, "was_captured": 20},
        {"event": "gate match", "steps": 12, "against": 10, "captures": 20, "was_captured": 10},
        {"event": "gate match", "steps": 12, "against": 8, "captures": 9, "was_captured": 5},
        {"event": "gate", "steps": 12, "best": 10, "captures": 29, "was_captured": 15,
         "opponents": {"10": [20, 10], "8": [9, 5]}},
    ]
    path.write_text("".join(json.dumps(e) + "\n" for e in entries))
    assert sorted(results_from_log(str(path))) == [
        ("10", "8", 30, 20), ("12", "10", 20, 10), ("12", "8", 9, 5)]


def test_pool_draws_favour_the_opponents_the_current_network_struggles_with(tmp_path):
    import collections
    from types import SimpleNamespace
    from stocknavalon.worker import Worker
    player = Worker.__new__(Worker)
    player.args = SimpleNamespace(pool_weighting="pfsp")
    player._against = {"easy": collections.deque([1.0] * 20), "hard": collections.deque([0.0] * 20)}
    weights = player._pool_weights(["easy", "hard", "new"])
    assert weights[1] > weights[2] > weights[0]
    assert abs(weights.sum() - 1) < 1e-9
    player.args.pool_weighting = "uniform"
    assert list(player._pool_weights(["easy", "hard", "new"])) == [1 / 3] * 3


def test_a_waiting_gate_goes_before_the_anchors_once(tmp_path):
    import threading
    from stocknavalon.run import EvaluationThread, parser
    args = parser().parse_args(["--dir", str(tmp_path), "--channels", "16", "--blocks", "1"])
    thread = EvaluationThread(
        args, pe.Encoding(), torch.device("cpu"), threading.Lock(), {"model": {}, "steps": 0},
        str(tmp_path / "best.pt"), on_new_best=lambda w, s: None, fog_share=lambda: 1.0,
        on_gate=lambda v: None, on_games=lambda g: None, fog_state=lambda: {})
    ran = []

    def gate(weights, steps):
        ran.append(f"gate {steps}")
        # a new candidate comes in while each gate plays
        if steps < 3:
            thread._gate = ({}, steps + 1)

    def anchors():
        ran.append("anchors")
        thread.stop.set()

    thread._run_gate, thread._run_anchors = gate, anchors
    thread._gate, thread._anchors = ({}, 1), 1
    thread.run()
    assert thread.error is None
    # the gate waiting with the anchors first, then the anchors, though
    # another gate is waiting by then
    assert ran == ["gate 1", "anchors"]


def test_a_gate_against_several_bests_plays_each_and_judges_the_total(tmp_path):
    import json
    import threading
    from stocknavalon.run import EvaluationThread, parser
    enc = pe.Encoding()
    args = parser().parse_args([
        "--dir", str(tmp_path), "--channels", "16", "--blocks", "1",
        "--gate-opponents", "3", "--gate-games", "8", "--gate-max-turns", "4",
        "--eval-simulations", "4", "--samples", "1", "--gate-min-decided", "1",
        "--gate-threshold", "0", "--session-threads", "1", "--inference-dtype", "float32",
        "--no-network-beliefs"])
    torch.manual_seed(0)
    nets = {s: sn.Network(enc, 16, 1).state_dict() for s in (6, 8, 10, 12)}
    (tmp_path / "pool").mkdir()
    for s in (6, 8):
        torch.save({"model": nets[s], "steps": s}, tmp_path / "pool" / f"step_{s}.pt")
    promoted, verdicts, trained = [], [], []
    gate = EvaluationThread(
        args, enc, torch.device("cpu"), threading.Lock(), {"model": nets[10], "steps": 10},
        str(tmp_path / "best.pt"), on_new_best=lambda w, s: promoted.append(s),
        fog_share=lambda: 1.0, on_gate=verdicts.append, on_games=trained.extend,
        fog_state=lambda: {"start_step": 0, "paused_steps": 0, "failures": 0, "last_step": 12})
    gate._run_gate(nets[12], 12)
    entries = [json.loads(l) for l in (tmp_path / "log.txt").read_text().splitlines()]
    parts = [e for e in entries if e["event"] == "gate match"]
    # the best, then the bests before it, newest first, the games split 4-2-2
    assert [p["against"] for p in parts] == [10, 8, 6]
    assert [p["games"] for p in parts] == [4, 2, 2]
    final = [e for e in entries if e["event"] == "gate"][-1]
    assert final["games"] == 8 and set(final["opponents"]) == {"10", "8", "6"}
    assert final["captures"] == sum(p["captures"] for p in parts)
    # the better side's moves train: every game's candidate moves if it passed,
    # else the best's in the games against it
    passed = final["verdict"] == "pass"
    assert len(trained) == (8 if passed else 4)
    if passed:
        # a promoted network keeps the fog schedule's state with it, for --init
        saved = torch.load(tmp_path / "best.pt")
        assert saved["steps"] == 12 and saved["fog_schedule"]["last_step"] == 12
    for r in trained:
        side = 0 if passed else 1
        seat = 0 if r.seat_zero_side == side else 1
        assert r.pool_opponent_seat == 1 - seat
        searched, game = set(r.searched), r.start()
        for i, c in enumerate(r.commands):
            if i in searched:
                assert game.current_player == seat
            game.apply(c)
    # threshold 0: it passes, and becomes the best
    assert verdicts == [final["verdict"]]
    if final["verdict"] == "pass":
        assert promoted == [12] and gate.best["steps"] == 12


def test_offline_training_compares_sizes_on_the_same_games(tmp_path, monkeypatch):
    import json
    import sys
    from stocknavalon import offline
    cfg = pe.self_play_config(search=dict(simulations=6), max_turns=5)
    pe.save_records(pe.play_games(cfg, 8, seed=1, threads=2), str(tmp_path / "records.txt"), False)
    pe.save_records(pe.play_games(cfg, 4, seed=9, threads=2), str(tmp_path / "holdout.txt"), False)
    monkeypatch.setattr(sys, "argv", [
        "offline", "--dir", str(tmp_path), "--sizes", "16x1", "24x2", "--steps", "2",
        "--eval-every", "1", "--batch", "8", "--device", "cpu", "--heldout-positions", "16",
        "--value-lambda", "0.9"])
    offline.main()
    entries = [json.loads(l) for l in (tmp_path / "offline" / "log.jsonl").read_text().splitlines()]
    assert [(e["steps"], e["size"]) for e in entries] == [
        (1, "16x1"), (1, "24x2"), (2, "16x1"), (2, "24x2")]
    assert all(math.isfinite(e["total"]) for e in entries)
    saved = torch.load(tmp_path / "offline" / "24x2.pt")
    assert saved["config"] == {"channels": 24, "blocks": 2} and saved["steps"] == 2


def test_a_run_logs_its_settings_at_the_start(tmp_path):
    from stocknavalon.run import parser, pretty, start_entry
    args = parser().parse_args(["--dir", str(tmp_path), "--gate-threshold", "0.55",
                                "--turn-search", "off"])
    entry = start_entry(args)
    assert entry["settings"]["gate_threshold"] == 0.55 and entry["settings"]["batch"] == 256
    assert entry["changed"] == {"gate_threshold": 0.55, "turn_search": ["off"]}
    assert entry["rules_version"] == pe.RULES_VERSION
    line = pretty({"time": "00:00:00", **entry})
    assert "--gate-threshold 0.55" in line and "--batch" not in line


def test_a_games_decisions_continue_the_last_trees_as_self_play_does():
    # the Crazy and live games search one decision at a time: a move that
    # showed nothing new continues the last decision's trees
    from stocknavalon import crazy
    tribes = [pe.Tribe.IMPERIUS, pe.Tribe.BARDUR]
    game = pe.Game(pe.generate_map(tribes, size=11, seed=3), tribes, seed=3)
    enc = pe.Encoding()
    evaluate = crazy.evaluator(sn.Network(enc, channels=16, blocks=1).eval(),
                               torch.device("cpu"), enc)
    config = pe.SearchConfig()
    config.simulations, config.samples, config.full_information = 32, 1, True
    decisions = pe.DecisionSearch()
    moves, visits, *_ = decisions.search(game, enc, evaluate, config, seed=1)
    assert not decisions.reused and sum(visits) == config.simulations - 1
    # the most visited move that keeps the turn
    played = max((m for m in zip(moves, visits) if m[0].type != pe.CommandType.ENDTURN),
                 key=lambda m: m[1])[0]
    decisions.played(played)
    game.apply(played)
    _, again, *_ = decisions.search(game, enc, evaluate, config, seed=2)
    assert decisions.reused and sum(again) == config.simulations - 1
    # a one-off search starts afresh, as before
    assert len(pe.search(game, enc, evaluate, config, seed=3)) == 6


def test_the_crazy_evaluator_feeds_a_float16_network_its_own_precision():
    # a run's network is float16 for inference; the anchor against Crazy
    # failed when its evaluator sent float32 inputs
    from stocknavalon import crazy
    enc = pe.Encoding()
    net = sn.Network(enc, channels=16, blocks=1).eval().to(torch.float16)
    session = pe.SelfPlaySession(pe.self_play_config(search=dict(simulations=4, samples=1)), 2, 2, 1)
    planes, globals_, _ = session.pending_inputs(enc, legal=False)
    rows, slots = session.pending_slots(enc)
    logits, values, _, ties = crazy.evaluator(net, torch.device("cpu"), enc)(
        planes, globals_, rows, slots, session.pending_belief_rows())
    assert logits.shape == (len(slots),) and values.shape == (len(planes),)
    assert logits.dtype == np.float32 and ties.shape == (len(planes), 2)


@pytest.mark.parametrize("process", [False, True])
def test_self_play_runs_in_a_worker_and_its_games_reach_the_buffer(tmp_path, process):
    # the run's self-play: a worker (a thread, or a process of its own) plays
    # the best network's games and sends them as text; the run's side writes
    # them to the record files and the buffers, and serves the measures
    import multiprocessing
    import threading
    import time
    from stocknavalon.run import SelfPlayThread, parser
    if process:
        try:
            multiprocessing.get_context("spawn").Queue()
        except PermissionError:
            pytest.skip("this environment doesn't allow multiprocessing's semaphores")
    args = parser().parse_args([
        "--dir", str(tmp_path), "--device", "cpu", "--channels", "16", "--blocks", "1",
        "--inference-dtype", "float32", "--parallel", "2", "--simulations", "4",
        "--quick-simulations", "2", "--max-turns", "3", "--pool-share", "0",
        "--handicap-share", "0", "--style-mirror-share", "0", "--no-pool-styles", "--holdout-every", "2", "--session-threads", "1",
        "--turn-search", "off", "--self-play", "best",
        "--self-play-process" if process else "--no-self-play-process"])
    enc = pe.Encoding()
    net = sn.Network(enc, channels=16, blocks=1)
    torch.save({"model": net.state_dict(), "steps": 7}, tmp_path / "best.pt")
    buffer, holdout = pe.ReplayBuffer(100_000), pe.ReplayBuffer(100_000)
    player = SelfPlayThread(args, buffer, str(tmp_path / "records.txt"), threading.Lock(),
                            seed=1, holdout=holdout, holdout_path=str(tmp_path / "holdout.txt"),
                            recent=[], best_steps=7)
    player.start()
    player.fog_share = 0.0
    deadline = time.time() + 120
    while (buffer.game_count < 2 or holdout.game_count < 1) and time.time() < deadline:
        assert player.error is None, player.error
        time.sleep(0.2)
    # a new best: the worker reloads best.pt and carries on
    torch.save({"model": net.state_dict(), "steps": 8}, tmp_path / "best.pt")
    player.publish({}, 8)
    before = buffer.game_count
    while buffer.game_count <= before and time.time() < deadline:
        time.sleep(0.2)
    player.stop.set()
    player.join(timeout=60)
    assert player.error is None, player.error
    assert buffer.game_count >= 2 and holdout.game_count >= 1 and player.best_steps == 8
    # the files hold the same games as the buffers
    assert len(pe.load_records(str(tmp_path / "records.txt"))) == buffer.game_count
    assert len(pe.load_records(str(tmp_path / "holdout.txt"))) == holdout.game_count
    window = player.take_window()
    assert window["games"] == buffer.game_count + holdout.game_count and window["evaluated"] > 0
    assert 0 <= player.decided_recent() <= 1
    # every game ordinary: all fresh, held-out ones too, taken once
    assert len(player.take_fresh()["self"]) == buffer.game_count + holdout.game_count
    assert all(games == [] for games in player.take_fresh().values())


@pytest.mark.parametrize("follows", ["best", "latest"])
def test_a_self_play_worker_that_fails_stops_the_run_with_its_reason(tmp_path, follows):
    import threading
    import time
    from stocknavalon.run import SelfPlayThread, parser
    # no network file: the worker can't load the network it should play
    # (best.pt, or following the training network selfplay.pt)
    args = parser().parse_args(["--dir", str(tmp_path), "--device", "cpu",
                                "--no-self-play-process", "--self-play", follows])
    player = SelfPlayThread(args, pe.ReplayBuffer(1000), str(tmp_path / "records.txt"),
                            threading.Lock(), seed=1, holdout=pe.ReplayBuffer(1000),
                            holdout_path=str(tmp_path / "holdout.txt"), recent=[], best_steps=0)
    player.start()
    player.join(timeout=60)
    assert isinstance(player.error, RuntimeError)
    assert ("best.pt" if follows == "best" else "selfplay.pt") in str(player.error)


def test_crazy_games_positions_are_evaluated_together_and_each_gets_its_own():
    # several games' searches ask at once: one network call, and each caller
    # gets exactly what the network gives for its own positions
    import threading
    from stocknavalon import crazy
    enc = pe.Encoding()
    net = sn.Network(enc, channels=16, blocks=1).eval()
    direct = crazy.evaluator(net, torch.device("cpu"), enc)
    calls = []

    def counted(*a):
        calls.append(len(a[0]))
        return direct(*a)
    batcher = crazy.Batcher(counted, wait_seconds=0.5)
    asks = []
    for seed in range(3):
        session = pe.SelfPlaySession(pe.self_play_config(
            search=dict(simulations=4, samples=1), network_beliefs=seed != 1), 2 + seed, 2 + seed, seed)
        planes, globals_, _ = session.pending_inputs(enc, legal=False)
        rows, slots = session.pending_slots(enc)
        asks.append((planes, globals_, rows, slots, session.pending_belief_rows()))
    results = [None] * len(asks)
    for _ in asks:
        batcher.started()

    def ask(i):
        results[i] = batcher(*asks[i])
    threads = [threading.Thread(target=ask, args=(i,)) for i in range(len(asks))]
    for t in threads:
        t.start()
    for t in threads:
        t.join(timeout=30)
    batcher.close()
    assert calls == [sum(len(a[0]) for a in asks)]  # one call for all three
    for ask_, got in zip(asks, results):
        want = direct(*ask_)
        for a, b in zip(got, want):
            assert (a is None) == (b is None)
            if a is not None:
                assert np.allclose(a, b, atol=1e-5)


def test_paired_margin_counts_each_map_pair_once():
    """Pairs that always split one each say little against each other when
    taken as independent games, and nothing varies between them, so their
    interval by pairs is 0; pairs won or lost together spread it more."""
    import math
    from types import SimpleNamespace
    from stocknavalon.evaluate import paired_margin

    def pair(seed, a_wins_first, a_wins_second):
        # side 0 in seat 0 in the first, seat 1 in the second
        return [SimpleNamespace(seat_zero_side=0, winner=0 if a_wins_first else 1, game_seed=seed,
                                map_type=0, tribes=[0, 1]),
                SimpleNamespace(seat_zero_side=1, winner=1 if a_wins_second else 0, game_seed=seed,
                                map_type=0, tribes=[0, 1])]

    split = [g for s in range(50) for g in pair(s, True, False)]
    assert paired_margin(split) == 0
    together = [g for s in range(50) for g in pair(s, s % 2 == 0, s % 2 == 0)]
    independent = 1.96 * math.sqrt(0.25 / 100)
    assert paired_margin(together) > independent


def test_paired_margin_counts_each_map_pair_once():
    """Pairs that always split one each say little against each other when
    taken as independent games, and nothing varies between them, so their
    interval by pairs is 0; pairs won or lost together spread it more."""
    import math
    from types import SimpleNamespace
    from stocknavalon.evaluate import paired_margin

    def pair(seed, a_wins_first, a_wins_second):
        # side 0 in seat 0 in the first, seat 1 in the second
        return [SimpleNamespace(seat_zero_side=0, winner=0 if a_wins_first else 1, game_seed=seed,
                                map_type=0, tribes=[0, 1]),
                SimpleNamespace(seat_zero_side=1, winner=1 if a_wins_second else 0, game_seed=seed,
                                map_type=0, tribes=[0, 1])]

    split = [g for s in range(50) for g in pair(s, True, False)]
    assert paired_margin(split) == 0
    together = [g for s in range(50) for g in pair(s, s % 2 == 0, s % 2 == 0)]
    independent = 1.96 * math.sqrt(0.25 / 100)
    assert paired_margin(together) > independent


def test_the_schedules_go_by_the_networks_own_training_step(tmp_path):
    from stocknavalon.fog import FogSchedule
    from stocknavalon.run import parser, run_learning_rate, starting_fog
    args = parser().parse_args(["--dir", str(tmp_path)])
    # the learning rate: a network past the decay sits at the floor, a fresh
    # optimizer warming up to it
    assert run_learning_rate(args, 0, None) == pytest.approx(args.lr)
    assert run_learning_rate(args, 320_000, None) == pytest.approx(args.lr_floor)
    assert run_learning_rate(args, 320_000, 0) < args.lr_floor / 100
    ramped = FogSchedule(start_step=10_000).state()
    # a new run: the schedule from the start
    fog, finished = starting_fog(args, {}, 0, resumed=False)
    assert fog.share(0) == 0 and not finished
    # resuming: the checkpoint's; a checkpoint of a run with fixed full fog
    # whose schedule never started counts as ramped
    fog, _ = starting_fog(args, {"fog_schedule": ramped}, 20_000, resumed=True)
    assert fog.start_step == 10_000
    unstarted = FogSchedule().state()
    fog, finished = starting_fog(args, {"fog_schedule": unstarted, "config": {"fog_share": 1.0}},
                                 340_000, resumed=True)
    assert finished and fog.share(340_000) == 1.0
    # --init from a network file: its own schedule, or from an older file
    # (none kept) taken as ramped; --start-step 0 starts over
    fog, _ = starting_fog(args, {"fog_schedule": ramped, "steps": 320_000}, 320_000, False)
    assert fog.start_step == 10_000
    fog, finished = starting_fog(args, {"steps": 320_000}, 320_000, resumed=False)
    assert finished and fog.share(320_000) == 1.0
    over = parser().parse_args(["--dir", str(tmp_path), "--start-step", "0"])
    fog, finished = starting_fog(over, {"fog_schedule": ramped, "steps": 320_000}, 0, False)
    assert fog.start_step is None and not finished


def test_style_entries_are_the_styleable_units_and_strategies():
    from stocknavalon.worker import style_entries
    names = dict(style_entries())
    for name in ("rider style", "knight style", "rammer style", "expansion style", "economy style"):
        assert name in names
    # no style heads for a unit that can't be trained or upgraded to
    for name in ("giant style", "raft style", "dagger style"):
        assert name not in names
    # each in its own place of the style draw's weights
    assert len(set(names.values())) == len(names)
    assert max(names.values()) < len(pe.UnitType) + 2


def test_the_pool_plays_its_style_entries_as_one_sided_style_games(tmp_path):
    # no earlier networks and no Crazy: every pool game is a style entry's,
    # played by the self-play sessions, its result the unstyled side's
    import threading
    import time
    from stocknavalon.run import SelfPlayThread, parser
    args = parser().parse_args([
        "--dir", str(tmp_path), "--device", "cpu", "--channels", "16", "--blocks", "1",
        "--inference-dtype", "float32", "--parallel", "2", "--simulations", "4",
        "--quick-simulations", "2", "--max-turns", "3", "--pool-share", "1",
        "--pool-crazy", "none", "--handicap-share", "0", "--style-mirror-share", "0",
        "--holdout-every", "0", "--session-threads", "1", "--turn-search", "off",
        "--self-play", "best", "--no-self-play-process"])
    enc = pe.Encoding()
    net = sn.Network(enc, channels=16, blocks=1)
    torch.save({"model": net.state_dict(), "steps": 7}, tmp_path / "best.pt")
    buffer = pe.ReplayBuffer(100_000)
    player = SelfPlayThread(args, buffer, str(tmp_path / "records.txt"), threading.Lock(),
                            seed=1, holdout=pe.ReplayBuffer(1000),
                            holdout_path=str(tmp_path / "holdout.txt"), recent=[], best_steps=7)
    player.start()
    player.fog_share = 0.0
    deadline = time.time() + 120
    pool = None
    while time.time() < deadline:
        assert player.error is None, player.error
        pool = player.measure("pool")
        if buffer.game_count >= 4 and pool and pool.get("hardest"):
            break
        time.sleep(0.2)
    player.stop.set()
    player.join(timeout=60)
    assert player.error is None, player.error
    assert pool and pool["games"] >= 1
    assert pool["hardest"]["name"].endswith(" style")
    # (the sessions' first games start before the pool's share is set)
    records = pe.load_records(str(tmp_path / "records.txt"))
    styled = [sum(s is not None for s in r.styles) for r in records]
    assert styled.count(1) >= len(records) / 2 and 2 not in styled


def test_mirrors_go_to_the_styles_the_network_plays_worst():
    # the reverse of the pool's draw: by the current network's win rate
    # against each style's entry, a unit's times 1 - its share of spending,
    # none above the cap
    from types import SimpleNamespace
    from stocknavalon.worker import MIRROR_CAP, Worker, style_entries
    entries = style_entries()
    rates = {name: 0.5 for name, _ in entries}
    rates["expansion style"] = 0.9   # the styled side wins 10%: played badly
    rates["knight style"] = 0.3      # the styled side wins 70%: played well
    spending = [0.0] * len(pe.UnitType)
    spending[int(pe.UnitType.ARCHER)] = 9.0   # the favourite
    spending[int(pe.UnitType.RIDER)] = 1.0
    fake = SimpleNamespace(_styles=entries, _spending=[spending],
                           _win_rate=lambda name: rates[name])
    weights = dict(zip([n for n, _ in entries],
                       [Worker.mirror_weights(fake)[k] for _, k in entries]))
    assert abs(sum(Worker.mirror_weights(fake)) - 1) < 1e-9
    assert max(weights.values()) <= MIRROR_CAP + 1e-9
    assert weights["expansion style"] == max(weights.values())
    assert weights["knight style"] < weights["rider style"] < weights["catapult style"]
    assert weights["archer style"] < weights["knight style"]
