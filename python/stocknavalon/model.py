"""stockNavalon's network: one trunk, with policy, value and belief heads.

The layout of every input and output is docs/encoding.md; the design is
docs/stockNavalon.md section 2. Sizes come from the encoding, so the same code
builds a network for any map size or player count.
"""

from __future__ import annotations

import torch
from torch import nn
import torch.nn.functional as F

import polyengine as pe

# the belief heads read from pooled features, and those read per tile
POOLED_HEADS = ("tribe", "techs", "hidden_unit_count", "exploration")
TILE_HEADS = ("hidden_unit_here", "hidden_unit_type")
# a mixture of negative binomials for the opponent's stars (encoding.md 8.3):
# a weight, mean and spread for each component, as the engine decodes it
STAR_COMPONENTS = pe.STAR_COMPONENTS


def pick_device() -> torch.device:
    """MPS on Apple Silicon when there's a GPU to use, otherwise the CPU."""
    if torch.backends.mps.is_available():
        return torch.device("mps")
    if torch.cuda.is_available():
        return torch.device("cuda")
    return torch.device("cpu")


# The map size the size-scaled mean is centred on: the size networks were
# first trained at, where it's 0, so they compute what they did
POOL_BASE_SIZE = 11
# the pooled vector's length, in channels: mean, max, size-scaled mean
POOLED = 3


def pool(x: torch.Tensor, on_map: torch.Tensor) -> torch.Tensor:
    """The board's real tiles (`on_map` [B, N, N], true on them) pooled,
    KataGo's way: per channel the mean, the max, and the
    mean scaled by the map's size, (side - 11) / 10, so the network knows the
    scale a mean is on. [B, C, N, N] -> [B, 3C]."""
    mask = on_map[:, None].to(x.dtype)
    area = mask.sum(dim=(2, 3))
    mean = (x * mask).sum(dim=(2, 3)) / area
    top = x.masked_fill(mask == 0, float("-inf")).amax(dim=(2, 3))
    scale = (area.sqrt() - POOL_BASE_SIZE) / 10
    return torch.cat([mean, top, mean * scale], dim=1)


class Block(nn.Module):
    """A residual block. With global pooling (KataGo), the board pooled after
    the first convolution comes back as a per-channel bias, so information
    crosses the board in one block. Activations on the padding are kept at 0,
    as KataGo does, so a map padded to a larger encoding is seen exactly as at
    its own size (the convolutions' own padding is 0 too)."""

    def __init__(self, channels: int, global_pooling: bool):
        super().__init__()
        self.conv1 = nn.Conv2d(channels, channels, 3, padding=1, bias=False)
        self.bn1 = nn.BatchNorm2d(channels)
        self.conv2 = nn.Conv2d(channels, channels, 3, padding=1, bias=False)
        self.bn2 = nn.BatchNorm2d(channels)
        self.pooled = nn.Linear(POOLED * channels, channels) if global_pooling else None

    def forward(self, x: torch.Tensor, on_map: torch.Tensor) -> torch.Tensor:
        mask = on_map[:, None].to(x.dtype)
        y = F.relu(self.bn1(self.conv1(x)))
        if self.pooled is not None:
            y = y + self.pooled(pool(y, on_map))[:, :, None, None]
        y = self.bn2(self.conv2(y * mask))
        return F.relu(x + y) * mask


class Network(nn.Module):
    def __init__(self, encoding: pe.Encoding, channels: int = 64, blocks: int = 6,
                 pooling_blocks: tuple[int, ...] = (2, 4)):
        super().__init__()
        self.n = encoding.map_size
        self.tile_slots = pe.SLOTS_PER_TILE
        self.global_slots = encoding.action_count - self.tile_slots * self.n * self.n
        self.heads = {name: (offset, size) for name, opponent, offset, size
                      in encoding.target_heads if opponent == 1}
        # heads about the map rather than an opponent
        self.map_heads = {name: (offset, size) for name, opponent, offset, size
                          in encoding.target_heads if opponent == 0}
        self.opponents = encoding.players - 1

        self.stem = nn.Conv2d(encoding.plane_count, channels, 3, padding=1, bias=False)
        self.stem_bn = nn.BatchNorm2d(channels)
        # the global vector, as a bias on every tile
        self.globals = nn.Linear(encoding.global_count, channels)
        self.trunk = nn.ModuleList([Block(channels, i in pooling_blocks)
                                    for i in range(blocks)])
        pooled = POOLED * channels

        self.policy_tiles = nn.Conv2d(channels, self.tile_slots, 1)
        self.policy_global = nn.Linear(pooled, self.global_slots)
        self.value = nn.Sequential(nn.Linear(pooled, 64), nn.ReLU(),
                                   nn.Linear(64, 1))

        # belief heads, per opponent
        k = self.opponents
        self.belief_pooled = nn.ModuleDict({
            name: nn.Linear(pooled, k * self.heads[name][1])
            for name in POOLED_HEADS})
        self.stars = nn.Linear(pooled, k * 3 * STAR_COMPONENTS)
        self.unit_here = nn.Conv2d(channels, k, 1)
        # the type head's targets are [types][N][N]
        self.unit_types = self.heads["hidden_unit_type"][1] // (self.n * self.n)
        self.unit_type = nn.Conv2d(channels, k * self.unit_types, 1)

        # side heads, never read by the search: the score lead soon and at
        # the end, the player's stars and income ahead, and each tile's final
        # owner (docs/encoding.md section 8.5)
        self.score_lead = nn.Linear(pooled, 2)
        # the player's own stars and income some turns ahead, scaled
        self.economy = nn.Linear(pooled, 2)
        # short-term values (KataGo's): the player's own search values over
        # the coming turns, one per horizon
        self.short_term = nn.Linear(pooled, len(pe.SHORT_TERM_HORIZONS))
        # turns until the game ends, scaled (Leela Chess Zero's moves left):
        # with the final score lead, the search's tie-breaks
        self.turns_left = nn.Linear(pooled, 1)
        # added to trained networks: starting at 0 they don't jolt the trunk
        # with large errors, and the economy head has no squash to bound them
        for head in (self.economy, self.short_term, self.turns_left):
            nn.init.zeros_(head.weight)
            nn.init.zeros_(head.bias)
        self.territory = nn.Conv2d(channels, pe.TERRITORY_CLASSES, 1)
        # the unexplored tiles: terrain, resource and feature, per tile
        self.unexplored = nn.Conv2d(channels, pe.UNEXPLORED_LAYERS, 1)
        # the layers reading the pooled board, whose inputs grew at their end
        # (the size-scaled mean; load_weights)
        self.pooled_inputs = (
            [f"trunk.{i}.pooled.weight" for i, b in enumerate(self.trunk)
             if b.pooled is not None]
            + [f"belief_pooled.{name}.weight" for name in self.belief_pooled]
            + ["policy_global.weight", "value.0.weight", "stars.weight", "score_lead.weight",
               "economy.weight", "short_term.weight", "turns_left.weight"])

    def forward(self, planes: torch.Tensor,
                globals_: torch.Tensor) -> dict[str, torch.Tensor]:
        # the real tiles (1 on them, 0 on the padding)
        on_map = planes[:, pe.ON_MAP_PLANE] > 0.5
        x = F.relu(self.stem_bn(self.stem(planes)) + self.globals(globals_)[:, :, None, None])
        x = x * on_map[:, None].to(x.dtype)
        for block in self.trunk:
            x = block(x, on_map)
        pooled = pool(x, on_map)
        b = x.shape[0]

        out = {
            # per-tile slots first (slot, y, x), then the global ones
            "policy": torch.cat([self.policy_tiles(x).reshape(b, -1),
                                 self.policy_global(pooled)], dim=1),
            "value": torch.tanh(self.value(pooled)).squeeze(1),
        }
        k = self.opponents
        for name, layer in self.belief_pooled.items():
            out[name] = layer(pooled).reshape(b, k, -1)
        out["stars"] = self.stars(pooled).reshape(b, k, 3, STAR_COMPONENTS)
        out["hidden_unit_here"] = self.unit_here(x).reshape(b, k, -1)
        # the map size the input was encoded at, which may differ from the
        # one the network was made with: no weight depends on it
        out["hidden_unit_type"] = self.unit_type(x).reshape(b, k, self.unit_types, -1)
        lead = torch.tanh(self.score_lead(pooled))
        out["score_soon"], out["score_end"] = lead[:, 0], lead[:, 1]
        economy = self.economy(pooled)
        out["stars_ahead"], out["income_ahead"] = economy[:, 0], economy[:, 1]
        out["short_term_value"] = torch.tanh(self.short_term(pooled))
        out["turns_left"] = self.turns_left(pooled).squeeze(1)
        out["territory"] = self.territory(x).reshape(b, pe.TERRITORY_CLASSES, -1)
        out["unexplored"] = self.unexplored(x).reshape(b, pe.UNEXPLORED_LAYERS, -1)
        return out


# heads added after networks were already trained: weights saved before them
# load without them, and these start fresh
NEWER_HEADS = ("score_lead.", "territory.", "unexplored.", "economy.", "short_term.",
               "turns_left.")
# layers reading the input, which grows at its end (the map type in the
# global vector, encoding version 6; the shore planes, version 9): weights
# saved before get zeros for the new inputs, so the network computes exactly
# what it did. The same for the layers reading the pooled board
# (Network.pooled_inputs), which gained the size-scaled mean: 0 at 11x11.
WIDER_INPUTS = ("globals.weight", "stem.weight")
# global vectors whose last inputs have since been dropped: the banned and
# gifted techs (encoding versions 18 and 19), 0 in every ordinary game, so
# without their columns the network computes what it did there. By the saved
# width (two players), the inputs kept; the new ones are then widened in.
DROPPED_GLOBALS = {201: 149, 253: 149}


# heads over a count up to the map's area (the opponent's explored tiles, a
# training target the search doesn't read): their size follows the
# encoding's map size, which a network may be loaded or played at other than
# the one it was made at. Counts it never had start out impossible.
AREA_COUNT_HEADS = ("exploration",)
UNSEEN_COUNT_LOGIT = -30.0


def fit_counts(t: torch.Tensor, size: int, fill: float, dim: int = 1) -> torch.Tensor:
    """`t` cut or padded (with `fill`) to `size` along `dim`."""
    have = t.shape[dim]
    if have >= size:
        return t.narrow(dim, 0, size)
    shape = list(t.shape)
    shape[dim] = size - have
    return torch.cat([t, t.new_full(shape, fill)], dim=dim)


def load_weights(model: nn.Module, weights: dict, widened_out: list | None = None) -> list[str]:
    """Loads saved weights, allowing only the heads in NEWER_HEADS to be
    missing or a different shape (the unexplored head gained AquaCrop,
    encoding version 16; those weights are dropped and relearned) and the
    layers in WIDER_INPUTS and the network's pooled_inputs to have fewer
    inputs (or, by DROPPED_GLOBALS, inputs since dropped), and the
    AREA_COUNT_HEADS to be made at another map size. Returns
    the keys not loaded as they are: missing, reshaped, or widened; those
    only widened or resized (their saved weights kept) also go into
    `widened_out` if given."""
    weights = dict(weights)
    current = model.state_dict()
    widened = []
    k = getattr(model, "opponents", 1)
    for name in AREA_COUNT_HEADS:
        for part, fill in (("weight", 0.0), ("bias", UNSEEN_COUNT_LOGIT)):
            key = f"belief_pooled.{name}.{part}"
            saved, now = weights.get(key), current.get(key)
            if saved is not None and now is not None and saved.shape[0] != now.shape[0]:
                rest = saved.shape[1:]
                weights[key] = fit_counts(saved.reshape(k, -1, *rest), now.shape[0] // k,
                                          fill).reshape(-1, *rest)
                widened.append(key)
    saved, now = weights.get("globals.weight"), current.get("globals.weight")
    if (saved is not None and now is not None and saved.shape[1] != now.shape[1]
            and saved.shape[1] in DROPPED_GLOBALS):
        weights["globals.weight"] = saved[:, :DROPPED_GLOBALS[saved.shape[1]]]
        widened.append("globals.weight")
    for key in WIDER_INPUTS + tuple(getattr(model, "pooled_inputs", ())):
        saved, now = weights.get(key), current.get(key)
        if (saved is not None and now is not None and saved.shape[0] == now.shape[0]
                and saved.shape[1] < now.shape[1]):
            weights[key] = torch.cat([saved, saved.new_zeros(
                (saved.shape[0], now.shape[1] - saved.shape[1], *saved.shape[2:]))], dim=1)
            widened.append(key)
    # widened first: a newer head that only grew keeps what it learnt
    for key in list(weights):
        if (key.startswith(NEWER_HEADS) and key in current
                and weights[key].shape != current[key].shape):
            del weights[key]
    missing, unexpected = model.load_state_dict(weights, strict=False)
    wrong = [k for k in missing if not k.startswith(NEWER_HEADS)]
    if wrong or unexpected:
        raise RuntimeError(f"Weights don't fit the network: missing {wrong}, "
                           f"unexpected {list(unexpected)}")
    if widened_out is not None:
        widened_out.extend(dict.fromkeys(widened))
    return list(dict.fromkeys(list(missing) + widened))


def belief_outputs(out: dict[str, torch.Tensor], rows: torch.Tensor,
                   encoding: pe.Encoding) -> torch.Tensor:
    """The raw belief outputs of the batch's `rows`, as the flat array the
    engine decodes into beliefs to sample from ([R, belief_output_count],
    laid out by encoding.belief_output_heads). Stays on the network's device."""
    first = out["tribe"]
    result = first.new_zeros((len(rows), encoding.belief_output_count))
    for name, opponent, offset, size in encoding.belief_output_heads:
        # opponent 0: a head about the map, not per opponent
        part = out[name][rows] if opponent == 0 else out[name][rows, opponent - 1]
        part = part.reshape(len(rows), -1)
        if name in AREA_COUNT_HEADS:
            # made at another map size than this encoding's
            part = fit_counts(part, size, UNSEEN_COUNT_LOGIT)
        result[:, offset:offset + size] = part
    return result


def tie_breaks(out: dict[str, torch.Tensor]) -> torch.Tensor:
    """Each position's predicted final score lead and turns left [B, 2], for
    the search's tie-breaks (score_utility, win_sooner)."""
    return torch.stack([out["score_end"], out["turns_left"]], dim=1)


# Inference precisions (training stays in float32)
DTYPES = {"float32": torch.float32, "float16": torch.float16, "bfloat16": torch.bfloat16}


def as_input(array, model: nn.Module, device: torch.device) -> torch.Tensor:
    """An input array on the model's device, in the model's precision."""
    return torch.from_numpy(array).to(device=device, dtype=next(model.parameters()).dtype)

