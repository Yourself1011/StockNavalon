#include "bots/randomBot.h"
#include "doctest/doctest.h"
#include "encoding.h"
#include "helpers.h"
#include "legalMoves.h"
#include "mapgen.h"
#include "tribeInference.h"
#include "view.h"
#include <algorithm>
#include <map>
#include <numeric>
#include <set>
#include <sstream>

using namespace UnitTypes;

namespace {

struct Encoded {
    std::vector<float> planes, globals;
};

Encoded encode(const Game &game, int player, const EncodingConfig &config) {
    Encoded out{std::vector<float>(planeCount(config) * config.mapSize *
                                   config.mapSize),
                std::vector<float>(globalCount(config))};
    encodeState(game, player, config, out.planes.data(), out.globals.data());
    return out;
}

// an 11x11 field map with capitals at (2,2) and (8,8), in that seat order or
// swapped
std::string tinyMap(bool swapped = false) {
    std::vector<std::string> tokens(121, "F");
    tokens[2 * 11 + 2] = swapped ? "F1" : "F0";
    tokens[8 * 11 + 8] = swapped ? "F0" : "F1";
    std::string out = "11 1\n";
    for (const std::string &t : tokens) {
        out += t + " ";
    }
    return out;
}

// Changes everything `viewer` can't know: unexplored tiles, enemy units they
// can't see, every opponent's stars, techs and exploration (except of the
// lighthouses the viewer found, which show who else did).
Game scrambleHidden(const Game &game, int viewer) {
    Game other = game;
    for (int t = 0; t < other.size * other.size; t++) {
        Tile &tile = other.tiles[t];
        if (tile.exploredBy(viewer)) {
            continue;
        }
        // land stays land and water water: the shore can show which
        if (tile.unit < 0 && tile.building == ImprovementTypes::NONE) {
            using namespace TerrainTypes;
            tile.terrain = tile.terrain == FOREST  ? MOUNTAIN
                           : tile.terrain == WATER ? OCEAN
                           : tile.terrain == OCEAN ? WATER
                                                   : FOREST;
        }
        tile.resource = tile.resource == ResourceTypes::NONE
                            ? ResourceTypes::METAL
                            : ResourceTypes::NONE;
        tile.climate = (tile.climate + 1) % TribeTypes::TRIBE_SIZE;
    }
    for (Unit &unit : other.units) {
        if (unit.alive && unit.owner != viewer && !other.canSee(viewer, unit)) {
            unit.hp = std::max(1, unit.hp - 5);
            unit.kills += 2;
        }
    }
    for (std::size_t p = 0; p < other.players.size(); p++) {
        if (static_cast<int>(p) == viewer) {
            continue;
        }
        Player &player = other.players[p];
        player.stars += 17;
        player.techs.flip();
        player.techs.set(TechTypes::BASIC);
        player.kills += 3;
        const std::uint32_t bit = std::uint32_t{1} << p;
        auto sharedLighthouse = [&](const Tile &tile) {
            return tile.building == ImprovementTypes::LIGHTHOUSE && tile.exploredBy(viewer);
        };
        bool shown = std::any_of(other.tiles.begin(), other.tiles.end(), [&](const Tile &tile) {
            return sharedLighthouse(tile) && (tile.explored & bit);
        });
        // a tribe not met yet is hidden too (its climate stays put), unless a
        // lighthouse shows it
        if (!other.players[viewer].hasMet(static_cast<int>(p)) && !shown) {
            player.tribe = player.tribe == TribeTypes::XINXI
                               ? TribeTypes::LUXIDOOR
                               : TribeTypes::XINXI;
        }
        for (Tile &tile : other.tiles) {
            if (!sharedLighthouse(tile)) {
                tile.explored |= bit;
            }
        }
    }
    return other;
}

} // namespace

TEST_CASE("encoding sizes follow the spec") {
    EncodingConfig config;
    CHECK(planeCount(config) == 107);
    // the bans: a tech each per relative player, last
    CHECK(globalCount(config) == 149 + 2 * UnitTypes::UNIT_TYPE_SIZE + 2 * (StyleKinds::STYLE_KIND_SIZE - 1));
    CHECK(actionCount(config) == 26410);
    CHECK(EncodingSlots::PER_TILE == 218);
}

TEST_CASE("the map type is a one-hot near the global vector's end") {
    EncodingConfig config;
    const int G = globalCount(config), types = MapTypes::MAP_TYPE_SIZE;
    for (int type = 0; type < types; type++) {
        CAPTURE(type);
        MapGenSettings settings{.size = 11,
                                .type = static_cast<MapTypes::MapType>(type),
                                .tribes = {TribeTypes::XINXI, TribeTypes::BARDUR},
                                .seed = 5};
        Game game(generateMap(settings), settings.tribes, {.seed = 5});
        for (int player : {0, 1}) {
            Encoded e = encode(game, player, config);
            for (int t = 0; t < types; t++) {
                // before the six city-danger values, the two head starts,
                // the two capital incomes and the two players' bans
                CHECK(e.globals[G - 10 - 2 * UnitTypes::UNIT_TYPE_SIZE - 2 * (StyleKinds::STYLE_KIND_SIZE - 1) - types + t] ==
                      (t == type ? 1.0f : 0.0f));
            }
        }
    }
}

TEST_CASE("every legal command has its own slot, and decodes back") {
    struct Case {
        int size, mapSize;
    };
    // Tiny maps at their own size, Small ones padded to 16
    for (Case c : {Case{11, 11}, Case{14, 16}}) {
        EncodingConfig config{.mapSize = c.mapSize};
        for (int type = 0; type < MapTypes::MAP_TYPE_SIZE; type++) {
            CAPTURE(c.size);
            CAPTURE(type);
            std::vector<TribeTypes::Tribe> tribes = {
                static_cast<TribeTypes::Tribe>(type * 2 % TribeTypes::TRIBE_SIZE),
                static_cast<TribeTypes::Tribe>((type * 2 + 5) %
                                               TribeTypes::TRIBE_SIZE)};
            Game game(generateMap({.size = c.size,
                                   .type = static_cast<MapTypes::MapType>(type),
                                   .tribes = tribes,
                                   .seed = static_cast<std::uint64_t>(type),
                                   .candidates = 1}),
                      tribes, {.seed = static_cast<std::uint64_t>(type)});
            LegalMoves legal(game);
            RandomBot bot(type);
            std::vector<std::uint8_t> mask(actionCount(config)),
                fromLegalMoves(actionCount(config));
            for (int step = 0; step < 400 && !game.gameOver(); step++) {
                // a richer game reaches more of the commands
                if (step % 50 == 0) {
                    Game before = game;
                    for (Player &p : game.players) {
                        p.stars += 20;
                    }
                    legal.update(before, game);
                }
                std::vector<Command> commands = game.legalCommands();
                std::set<int> indices;
                for (const Command &command : commands) {
                    int index = encodeCommand(game, command, config);
                    REQUIRE(index >= 0);
                    REQUIRE(index < actionCount(config));
                    REQUIRE(indices.insert(index).second);
                    REQUIRE(decodeCommand(game, index, config) == command);
                }
                legalMask(game, config, mask.data());
                CHECK(std::count(mask.begin(), mask.end(), 1) ==
                      static_cast<long>(commands.size()));
                legalMask(legal.commands(), game, config, fromLegalMoves.data());
                CHECK(mask == fromLegalMoves);
                legal.apply(game, bot.choose(game));
            }
        }
    }
}

TEST_CASE("the encoding only depends on what the player knows") {
    EncodingConfig config;
    for (std::uint64_t seed = 0; seed < 6; seed++) {
        CAPTURE(seed);
        std::vector<TribeTypes::Tribe> tribes = {TribeTypes::IMPERIUS,
                                                 TribeTypes::BARDUR};
        auto type = static_cast<MapTypes::MapType>(seed);
        Game game(generateMap({.size = 11,
                               .type = type,
                               .tribes = tribes,
                               .seed = seed,
                               .candidates = 1}),
                  tribes, {.seed = seed});
        RandomBot bot(seed);
        for (int step = 0; step < 600 && !game.gameOver(); step++) {
            if (step % 25 == 0) {
                for (int viewer = 0; viewer < 2; viewer++) {
                    Encoded real = encode(game, viewer, config);
                    Encoded scrambled =
                        encode(scrambleHidden(game, viewer), viewer, config);
                    REQUIRE(real.planes == scrambled.planes);
                    REQUIRE(real.globals == scrambled.globals);
                }
            }
            game.applyUnchecked(bot.choose(game));
        }
    }
}

TEST_CASE("features land where they should") {
    EncodingConfig config;
    Game game = makeGame(tinyMap());
    const int N = config.mapSize;
    Encoded start = encode(game, 0, config);
    auto plane = [&](const Encoded &e, int index, int x, int y) {
        return e.planes[(index * N + y) * N + x];
    };
    // board: everything explored, field, the cities' tiles
    CHECK(plane(start, 0, 10, 10) == 1);   // on map
    CHECK(plane(start, 1, 5, 5) == 1);     // explored
    CHECK(plane(start, 2, 5, 5) == 1);     // field
    // climate: (2,2) is Imperius country, (8,8) Bardur
    CHECK(plane(start, 38 + TribeTypes::IMPERIUS, 2, 2) == 1);
    CHECK(plane(start, 38 + TribeTypes::BARDUR, 8, 8) == 1);
    // territory: (2,2) is ours, (8,8) theirs
    CHECK(plane(start, 50 + 0, 2, 2) == 1);
    CHECK(plane(start, 50 + 1, 8, 8) == 1);

    // an enemy Rider at (5,3)
    clearUnits(game);
    addUnit(game, 1, RIDER, 5, 3);
    Encoded e = encode(game, 0, config);
    const int unitOwner = 50 + 2 + 2 + 4;
    CHECK(plane(e, unitOwner + 1, 5, 3) == 1);
    CHECK(plane(e, unitOwner + 2 + RIDER, 5, 3) == 1);
    // the threats come just before the two shore, two reach, lethal, AquaCrop
    // and lighthouse planes
    const int threat = planeCount(config) - 10;
    // it can move 2 and attack 1 further, but not 4 away
    CHECK(plane(e, threat, 2, 3) == doctest::Approx(0.25));
    CHECK(plane(e, threat, 5, 3) == 0);
    CHECK(plane(e, threat, 10, 10) == 0);
    // against a full-HP Warrior: 2 vs 2, so 5 HP
    CHECK(plane(e, threat + 1, 4, 4) == doctest::Approx(5.0 / 15));

    // our Warrior next to it: it can attack the Rider
    addUnit(game, 0, WARRIOR, 4, 3);
    e = encode(game, 0, config);
    CHECK(plane(e, threat + 2, 5, 3) == doctest::Approx(0.25));
}

TEST_CASE("score features split what the player can account for") {
    EncodingConfig config;
    // Bardur starts at 515: a capital (100), 9 border tiles (180), a Warrior
    // (10), Hunting (100) and 25 explored tiles (125)
    Game game = makeGame(tinyMap());
    PlayerView view = makeView(game, 0);
    CHECK(view.scores[1] == 515);
    CHECK(explainedScore(view, 1) == 100 + 180 + 10);
    Encoded e = encode(game, 0, config);
    const int scoreFeatures = 3 + 12 * 2 + 12 + 12 + 3 * 2;
    CHECK(e.globals[scoreFeatures] == doctest::Approx(0.515));        // starting
    CHECK(e.globals[scoreFeatures + 1] == doctest::Approx(0.29));     // explained
    CHECK(e.globals[scoreFeatures + 2] == doctest::Approx(0.225));    // unexplained
    CHECK(e.globals[scoreFeatures + 3] == 0);                         // last change

    // killing their Warrior: still in their published score, but no longer
    // unexplained
    clearUnits(game);
    addUnit(game, 1, WARRIOR, 5, 5);
    int attacker = addUnit(game, 0, KNIGHT, 4, 5);
    game.units[game.tiles[game.index(5, 5)].unit].hp = 10;
    game.apply({CommandTypes::ATTACK, game.index(4, 5), game.index(5, 5)});
    REQUIRE_FALSE(game.unitAt(game.index(5, 5))->owner == 1);
    view = makeView(game, 0);
    CHECK(view.effectsSincePublished[1] == -10);
    e = encode(game, 0, config);
    CHECK(e.globals[scoreFeatures + 2] == doctest::Approx(0.225));
    (void)attacker;
}

TEST_CASE("an opponent's tribe is unknown until met") {
    EncodingConfig config;
    Game game = makeFogGame(tinyMap(), {TribeTypes::VENGIR, TribeTypes::AIMO});
    PlayerView view = makeView(game, 0);
    CHECK(view.tribes[0] == TribeTypes::VENGIR);
    CHECK_FALSE(view.tribes[1].has_value());
    // their starting score is public: 730 means Vengir or Ai-Mo
    CHECK(view.scoreHistory[1].player == 1);
    CHECK(view.scoreHistory[1].score == 730);
    Encoded e = encode(game, 0, config);
    const int opponentTribe = 3 + TribeTypes::TRIBE_SIZE;
    for (int t = 0; t < TribeTypes::TRIBE_SIZE; t++) {
        CHECK(e.globals[opponentTribe + t] == 0);
    }
    game.players[0].met = ~std::uint32_t{0};
    CHECK(makeView(game, 0).tribes[1] == TribeTypes::AIMO);
    CHECK(encode(game, 0, config).globals[opponentTribe + TribeTypes::AIMO] == 1);
}

TEST_CASE("one encoding serves both seats") {
    EncodingConfig config;
    std::vector<TribeTypes::Tribe> tribes = {TribeTypes::OUMAJI,
                                             TribeTypes::KICKOO};
    Game a = makeFogGame(tinyMap(), tribes);
    // the same position with the seats swapped
    Game b = makeFogGame(tinyMap(true), {tribes[1], tribes[0]});
    b.apply({CommandTypes::ENDTURN});
    REQUIRE(b.currentPlayer == 1);
    Encoded fromA = encode(a, 0, config), fromB = encode(b, 1, config);
    CHECK(fromA.planes == fromB.planes);
    // The one difference: in the second seat, the opponent has already
    // played their turn 0, and that's evidence (a +0 change).
    const int openingSeen = 3 + 12 * 2 + 12 + 12 + 3 * 2 + 4 + OPENING_CHANGES;
    CHECK(fromA.globals[openingSeen] == 0);
    CHECK(fromB.globals[openingSeen] == 1);
    fromB.globals[openingSeen] = 0;
    CHECK(fromA.globals == fromB.globals);
}

TEST_CASE("a smaller map is padded into the top-left corner") {
    Game game = makeFogGame(tinyMap());
    Encoded small = encode(game, 0, {.mapSize = 11});
    Encoded big = encode(game, 0, {.mapSize = 16});
    const int planes = planeCount({});
    for (int p = 0; p < planes; p++) {
        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x++) {
                float value = big.planes[(p * 16 + y) * 16 + x];
                if (x < 11 && y < 11) {
                    REQUIRE(value == small.planes[(p * 11 + y) * 11 + x]);
                } else {
                    REQUIRE(value == 0);
                }
            }
        }
    }
    CHECK(small.globals == big.globals);
    CHECK_THROWS_AS(encode(makeFogGame(bigMap()), 0, {.mapSize = 11}),
                    std::invalid_argument);
}

TEST_CASE("the opening and the capital it implies are encoded per opponent") {
    EncodingConfig config;
    const int opening = 3 + 12 * 2 + 12 + 12 + 3 * 2 + 4;
    const int capital = opening + 2 * OPENING_CHANGES;
    std::vector<TribeTypes::Tribe> lineup = {TribeTypes::IMPERIUS, TribeTypes::OUMAJI};
    Game game(generateMap({.size = 11, .type = MapTypes::LAKES, .tribes = lineup, .seed = 5}),
              lineup, {.seed = 5});
    RandomBot bot(5);

    // before their first turn ends: nothing seen yet, but the capital
    // position for each tribe their starting score allows
    Encoded e = encode(game, 0, config);
    PlayerView view = makeView(game, 0);
    for (int n = 0; n < 2 * OPENING_CHANGES; n++) {
        CHECK(e.globals[opening + n] == 0);
    }
    TribeSet possible = possibleTribes(view, 1);
    for (int t = 0; t < TribeTypes::TRIBE_SIZE; t++) {
        int explored = startingExplored(static_cast<TribeTypes::Tribe>(t), view.scores[1]);
        CHECK(e.globals[capital + t] ==
              doctest::Approx(possible.test(t) ? explored / 25.0 : 0.0));
    }

    for (int turn = 0; turn < 6; turn++) {
        bot.playTurn(game);
        bot.playTurn(game);
    }
    e = encode(game, 0, config);
    view = makeView(game, 0);
    std::vector<int> changes;
    int last = -1;
    for (std::size_t r = 0; r < view.scoreHistory.size(); r++) {
        if (view.scoreHistory[r].player != 1) {
            continue;
        }
        if (last >= 0) {
            changes.push_back(view.scoreHistory[r].score - last - view.effectsInChanges[r]);
        }
        last = view.scoreHistory[r].score;
    }
    REQUIRE(changes.size() >= OPENING_CHANGES);
    for (int n = 0; n < OPENING_CHANGES; n++) {
        CHECK(e.globals[opening + n] == doctest::Approx(changes[n] / 500.0));
        CHECK(e.globals[opening + OPENING_CHANGES + n] == 1);
    }
}

TEST_CASE("belief targets only cover what the player can't see") {
    EncodingConfig config;
    const int N = config.mapSize, area = N * N;
    CHECK(targetCount(config) == 12 + 25 + 1 + area +
                                     UnitTypes::UNIT_TYPE_SIZE * area +
                                     HIDDEN_UNIT_COUNT_CAP + 1 + area + 1 +
                                     UnexploredHead::LAYERS * area);
    std::map<std::string, TargetHead> head;
    for (const TargetHead &h : targetHeads(config)) {
        head[h.name] = h;
    }

    std::vector<float> targets(targetCount(config));
    std::vector<std::uint8_t> masks(targetCount(config));
    int checked = 0, hiddenSeen = 0;
    for (std::uint64_t seed = 0; seed < 6; seed++) {
        std::vector<TribeTypes::Tribe> lineup = {
            static_cast<TribeTypes::Tribe>(seed), static_cast<TribeTypes::Tribe>(seed + 4)};
        Game game(generateMap({.size = 11,
                               .type = static_cast<MapTypes::MapType>(seed),
                               .tribes = lineup,
                               .seed = seed}),
                  lineup, {.seed = seed});
        RandomBot bot(seed);
        for (int step = 0; step < 600 && !game.gameOver(); step++) {
            game.apply(bot.choose(game));
            for (int player = 0; player < 2; player++) {
                int q = 1 - player;
                // a dead opponent has nothing left to learn about
                if (!game.players[q].alive) {
                    continue;
                }
                encodeTargets(game, player, config, targets.data(), masks.data());
                PlayerView view = makeView(game, player);
                auto t = [&](const std::string &name, int i) {
                    return targets[head[name].offset + i];
                };
                auto m = [&](const std::string &name, int i) {
                    return masks[head[name].offset + i];
                };

                // tribe: trained only while unmet, over the possible tribes,
                // which include the real one
                int tribe = game.players[q].tribe;
                for (int i = 0; i < TribeTypes::TRIBE_SIZE; i++) {
                    CHECK(t("tribe", i) == (view.tribes[q] ? 0 : i == tribe));
                    if (view.tribes[q]) {
                        CHECK(m("tribe", i) == 0);
                    }
                }
                CHECK(m("tribe", tribe) == !view.tribes[q]);

                // hidden units: never on a tile the player sees a unit on,
                // and the per-tile targets add up to the count
                int here = 0;
                for (int tile = 0; tile < area; tile++) {
                    int x = tile % N, y = tile / N;
                    bool onMap = x < game.size && y < game.size;
                    bool seen = onMap && view.tiles[y * game.size + x].unit >= 0;
                    CHECK(m("hidden_unit_here", tile) == (onMap && !seen));
                    here += t("hidden_unit_here", tile) == 1;
                    float types = 0;
                    for (int u = 0; u < UnitTypes::UNIT_TYPE_SIZE; u++) {
                        types += t("hidden_unit_type", u * area + tile);
                        CHECK(m("hidden_unit_type", u * area + tile) ==
                              t("hidden_unit_here", tile));
                    }
                    CHECK(types == t("hidden_unit_here", tile));
                }
                hiddenSeen += here;
                CHECK(t("hidden_unit_count", std::min(here, HIDDEN_UNIT_COUNT_CAP)) == 1);

                int explored = 0;
                for (int tile = 0; tile < game.size * game.size; tile++) {
                    explored += game.explored(q, tile);
                }
                CHECK(t("exploration", explored) == 1);
                CHECK(t("stars", 0) == game.players[q].stars);
                checked++;
            }
        }
    }
    MESSAGE(checked << " positions, " << hiddenSeen << " hidden units");
    CHECK(hiddenSeen > 0);
}

TEST_CASE("a symmetry moves the whole position with the map") {
    using namespace EncodingSlots;
    // Tiny maps at their own size, and padded to 16
    for (int n : {11, 16}) {
        EncodingConfig config{.mapSize = n};
        const int area = n * n, size = 11, A = actionCount(config),
                  C = planeCount(config), T = targetCount(config);
        CAPTURE(n);

        // the 8 are distinct, and each has an inverse among them
        std::set<std::vector<std::pair<int, int>>> maps;
        std::vector<int> inverse(SYMMETRIES, -1);
        for (int s = 0; s < SYMMETRIES; s++) {
            std::vector<std::pair<int, int>> tiles;
            for (int y = 0; y < size; y++) {
                for (int x = 0; x < size; x++) {
                    tiles.push_back(transformTile(s, x, y, size));
                }
            }
            maps.insert(tiles);
            for (int t = 0; t < SYMMETRIES; t++) {
                bool back = true;
                for (int y = 0; y < size; y++) {
                    for (int x = 0; x < size; x++) {
                        auto [sx, sy] = transformTile(s, x, y, size);
                        back &= transformTile(t, sx, sy, size) == std::pair{x, y};
                    }
                }
                if (back) {
                    inverse[s] = t;
                }
            }
            REQUIRE(inverse[s] >= 0);
        }
        CHECK(maps.size() == SYMMETRIES);

        std::vector<TribeTypes::Tribe> lineup = {TribeTypes::IMPERIUS, TribeTypes::OUMAJI};
        Game game(generateMap({.size = size, .type = MapTypes::LAKES, .tribes = lineup,
                               .seed = 3}),
                  lineup, {.seed = 3});
        RandomBot bot(3);
        int checked = 0;
        for (int step = 0; step < 400 && !game.gameOver(); step++) {
            game.apply(bot.choose(game));
            if (step % 40 != 0) {
                continue;
            }
            int player = game.currentPlayer;
            std::vector<float> planes(C * area), globals(globalCount(config)),
                targets(T);
            std::vector<std::uint8_t> legal(A), masks(T);
            encodeState(game, player, config, planes.data(), globals.data());
            legalMask(game, config, legal.data());
            encodeTargets(game, player, config, targets.data(), masks.data());
            for (int s = 0; s < SYMMETRIES; s++) {
                CAPTURE(s);
                auto p = planes;
                auto l = legal;
                auto t = targets;
                auto m = masks;
                applySymmetry(s, size, config, p.data(), l.data(), nullptr, t.data(),
                              m.data());

                // every plane's tile moves where the map's does; padding stays
                for (int c = 0; c < C; c++) {
                    for (int y = 0; y < n; y++) {
                        for (int x = 0; x < n; x++) {
                            auto [tx, ty] = x < size && y < size
                                                ? transformTile(s, x, y, size)
                                                : std::pair{x, y};
                            REQUIRE(p[(c * n + ty) * n + tx] ==
                                    planes[(c * n + y) * n + x]);
                        }
                    }
                }

                // each legal command lands on its transformed tile, and a
                // move's slot points at the transformed destination
                CHECK(std::count(l.begin(), l.end(), 1) ==
                      std::count(legal.begin(), legal.end(), 1));
                for (const Command &command : game.legalCommands()) {
                    int index = encodeCommand(game, command, config);
                    if (index < 0) {
                        continue;
                    }
                    int expected = index;
                    if (index < PER_TILE * area) {
                        int slot = index / area;
                        auto [fx, fy] = transformTile(s, game.tileX(command.from),
                                                      game.tileY(command.from), size);
                        if (slot < UNIT_ACTION) {
                            auto [tx, ty] = transformTile(s, game.tileX(command.to),
                                                          game.tileY(command.to), size);
                            slot = (ty - fy + OFFSET_RADIUS) * OFFSET_SIDE +
                                   (tx - fx + OFFSET_RADIUS);
                        }
                        expected = slot * area + fy * n + fx;
                    }
                    REQUIRE(l[expected] == 1);
                }

                // the per-tile beliefs move too, the rest stay
                for (const TargetHead &head : targetHeads(config)) {
                    for (int i = 0; i < head.size; i++) {
                        int to = i;
                        if (head.tileLayers > 0 && i % area / n < size &&
                            i % area % n < size) {
                            auto [tx, ty] = transformTile(s, i % area % n,
                                                          i % area / n, size);
                            to = i / area * area + ty * n + tx;
                        }
                        REQUIRE(t[head.offset + to] == targets[head.offset + i]);
                        REQUIRE(m[head.offset + to] == masks[head.offset + i]);
                    }
                }

                // and the inverse brings it all back
                applySymmetry(inverse[s], size, config, p.data(), l.data(), nullptr,
                              t.data(), m.data());
                CHECK(p == planes);
                CHECK(l == legal);
                CHECK(t == targets);
                CHECK(m == masks);
                checked++;
            }
        }
        CHECK(checked >= 40);
    }
}

TEST_CASE("full information shows every tile, keeps what was explored, and hides no targets") {
    // plane 1 is `explored`, planes 2 to 6 the terrain (docs/encoding.md section 3)
    const int explored = 1, terrain = 2, terrains = 5;
    EncodingConfig config;
    const int n = config.mapSize, area = n * n;
    std::vector<TribeTypes::Tribe> lineup = {TribeTypes::IMPERIUS, TribeTypes::BARDUR};
    Game game(generateMap({.size = 11, .type = MapTypes::LAKES, .tribes = lineup, .seed = 4}),
              lineup, {.seed = 4});
    RandomBot bot(4);
    for (int step = 0; step < 60; step++) {
        game.apply(bot.choose(game));
    }
    int player = game.currentPlayer;
    std::vector<float> fogged(planeCount(config) * area), full(planeCount(config) * area),
        g1(globalCount(config)), g2(globalCount(config));
    encodeState(game, player, config, fogged.data(), g1.data());
    encodeState(game, player, config, full.data(), g2.data(), true);
    int unexplored = 0;
    for (int t = 0; t < game.size * game.size; t++) {
        int at = game.tileY(t) * n + game.tileX(t);
        // `explored` is the same either way: the player's own exploration
        CHECK(full[explored * area + at] == fogged[explored * area + at]);
        CHECK(full[explored * area + at] == game.explored(player, t));
        // every tile's terrain shows with full information
        float shown = 0;
        for (int k = 0; k < terrains; k++) {
            shown += full[(terrain + k) * area + at];
        }
        CHECK(shown == 1);
        unexplored += !game.explored(player, t);
    }
    REQUIRE(unexplored > 0);
    // so the two differ, where the fog was
    CHECK(fogged != full);

    std::vector<float> targets(targetCount(config));
    std::vector<std::uint8_t> masks(targetCount(config));
    encodeTargets(game, player, config, targets.data(), masks.data(), true);
    CHECK(std::count(masks.begin(), masks.end(), 1) == 0);
}

TEST_CASE("the network's raw belief outputs decode into beliefs to sample from") {
    EncodingConfig config;
    const int n = config.mapSize, area = n * n;
    Game game = makeFogGame(tinyMap());
    PlayerView view = makeView(game, 0);
    std::vector<float> raw(beliefOutputCount(config), 0.0f);
    std::map<std::string, TargetHead> head;
    for (const TargetHead &h : beliefOutputHeads(config)) {
        head[h.name] = h;
    }
    // the layout is the targets' with the stars as the mixture's parameters
    CHECK(beliefOutputCount(config) ==
          targetCount(config) - 1 + 3 * STAR_COMPONENTS);
    raw[head["tribe"].offset + TribeTypes::VENGIR] = 8;
    raw[head["techs"].offset + TechTypes::ARCHERY - 1] = 8;
    raw[head["techs"].offset + TechTypes::CLIMBING - 1] = -8;
    // all three components around 10 stars, tightly
    for (int c = 0; c < STAR_COMPONENTS; c++) {
        raw[head["stars"].offset + STAR_COMPONENTS + c] = 10;
        raw[head["stars"].offset + 2 * STAR_COMPONENTS + c] = 50;
    }
    int tile = game.index(4, 6);
    raw[head["hidden_unit_here"].offset + 6 * n + 4] = 8;
    raw[head["hidden_unit_type"].offset + UnitTypes::RIDER * area + 6 * n + 4] = 8;
    raw[head["hidden_unit_count"].offset + 2] = 8;

    Beliefs beliefs = decodeBeliefs(view, config, raw.data());
    REQUIRE(beliefs.players.size() == 2);
    const OpponentBeliefs &b = beliefs.players[1];
    CHECK(b.tribe[TribeTypes::VENGIR] > 0.9);
    CHECK(b.tech[TechTypes::BASIC] == 1);
    CHECK(b.tech[TechTypes::ARCHERY] > 0.99);
    CHECK(b.tech[TechTypes::CLIMBING] < 0.01);
    // a distribution over 0 to the cap, peaked near 10
    float sum = std::accumulate(b.stars.begin(), b.stars.end(), 0.0f);
    CHECK(b.stars.size() == STAR_COUNT_CAP + 1);
    CHECK(sum == doctest::Approx(1).epsilon(0.01));
    CHECK(std::max_element(b.stars.begin(), b.stars.end()) - b.stars.begin() >= 8);
    CHECK(std::max_element(b.stars.begin(), b.stars.end()) - b.stars.begin() <= 11);
    CHECK(b.unitHere.size() == static_cast<std::size_t>(game.size * game.size));
    CHECK(b.unitHere[tile] > 0.99);
    CHECK(b.unitHere[game.index(5, 5)] == doctest::Approx(0.5));
    CHECK(b.unitType[tile][UnitTypes::RIDER] > 0.9);
    CHECK(b.hiddenUnitCount[2] > 0.9);
    // the player's own entry stays empty
    CHECK(beliefs.players[0].stars.empty());
}

TEST_CASE("the unexplored head's targets are the true contents of tiles the player hasn't explored") {
    using namespace UnexploredHead;
    EncodingConfig config;
    const int n = config.mapSize, area = n * n;
    std::vector<TribeTypes::Tribe> lineup = {TribeTypes::KICKOO, TribeTypes::ZEBASI};
    Game game(generateMap({.size = 11, .type = MapTypes::ARCHIPELAGO, .tribes = lineup, .seed = 9}),
              lineup, {.seed = 9});
    RandomBot bot(9);
    for (int step = 0; step < 80; step++) {
        game.apply(bot.choose(game));
    }
    TargetHead head;
    for (const TargetHead &h : targetHeads(config)) {
        if (h.name == "unexplored") {
            head = h;
        }
    }
    REQUIRE(head.opponent == 0);
    CHECK(head.tileLayers == LAYERS);
    std::vector<float> t(targetCount(config));
    std::vector<std::uint8_t> m(targetCount(config));
    int player = 0, trained = 0;
    encodeTargets(game, player, config, t.data(), m.data());
    for (int tile = 0; tile < game.size * game.size; tile++) {
        int at = game.tileY(tile) * n + game.tileX(tile);
        const Tile &real = game.tiles[tile];
        bool skip = game.explored(player, tile) || real.building == ImprovementTypes::CITY ||
                    isCornerTile(game.tileX(tile), game.tileY(tile), game.size);
        CHECK(m[head.offset + at] == !skip);
        if (skip) {
            continue;
        }
        trained++;
        CHECK(t[head.offset + (TERRAIN + real.terrain) * area + at] == 1);
        CHECK(t[head.offset + (RESOURCE + real.resource) * area + at] == 1);
        int feature = real.building == ImprovementTypes::VILLAGE ? 1
                      : real.building == ImprovementTypes::RUIN  ? 2
                                                                 : 0;
        CHECK(t[head.offset + (FEATURE + feature) * area + at] == 1);
    }
    CHECK(trained > 0);
}

TEST_CASE("the shore shows which unexplored tiles beside shallow water are land") {
    // player 0 has explored (3,3) only around it; (4,3) shallow water is
    // explored, with land at (5,3) and water at (4,2) beyond it, unexplored
    Game game = makeFogGame(bigMap({"4 3 W", "4 2 W", "5 3 F", "4 4 O"}));
    for (Tile &tile : game.tiles) {
        tile.explored = 0;
    }
    game.tiles[game.index(4, 3)].explored = 1;
    game.tiles[game.index(4, 4)].explored = 1;
    PlayerView view = makeView(game, 0);
    CHECK(view.tiles[game.index(5, 3)].knownLand == 1);
    CHECK(view.tiles[game.index(4, 2)].knownLand == 0);
    CHECK(view.tiles[game.index(3, 3)].knownLand == 1);
    // diagonals show nothing, and ocean shows no shore
    CHECK(view.tiles[game.index(5, 2)].knownLand == -1);
    CHECK(view.tiles[game.index(5, 4)].knownLand == -1);
    // explored tiles need none
    CHECK(view.tiles[game.index(4, 3)].knownLand == -1);
    EncodingConfig config{.mapSize = 12};
    Encoded e = encode(game, 0, config);
    const int n = config.mapSize, shore = planeCount(config) - 7;
    auto plane = [&](int p, int x, int y) { return e.planes[(p * n + y) * n + x]; };
    CHECK(plane(shore, 5, 3) == 1);
    CHECK(plane(shore + 1, 4, 2) == 1);
    CHECK(plane(shore, 4, 2) == 0);
    CHECK(plane(shore, 5, 2) + plane(shore + 1, 5, 2) == 0);
}

TEST_CASE("reach: where units can step, and the player's cities in danger") {
    // player 0's capital at (1,1); an enemy rider at (3,1) can step onto it,
    // and the player's warrior at (1,2) can too
    Game game = makeGame(fieldMap());
    clearUnits(game);
    int enemy = addUnit(game, 1, UnitTypes::RIDER, 3, 1);
    int own = addUnit(game, 0, UnitTypes::WARRIOR, 1, 2);
    EncodingConfig config;
    const int n = config.mapSize, reach = planeCount(config) - 5,
              G = globalCount(config) - 6 - 2 * UnitTypes::UNIT_TYPE_SIZE - 2 * (StyleKinds::STYLE_KIND_SIZE - 1);
    auto plane = [&](const Encoded &e, int p, int x, int y) {
        return e.planes[(p * n + y) * n + x];
    };
    Encoded e = encode(game, 0, config);
    CHECK(plane(e, reach, 1, 1) > 0);
    CHECK(plane(e, reach, 7, 7) == 0);
    // the player's warrior can step onto its capital this turn
    CHECK(plane(e, reach + 1, 1, 1) > 0);
    // one empty city an enemy can reach, and it's the capital
    CHECK(e.globals[G - 4] == 0);
    CHECK(e.globals[G - 3] == doctest::Approx(0.25));
    CHECK(e.globals[G - 2] == 0);
    CHECK(e.globals[G - 1] == 1);
    // defended: a unit of the player's on the capital, so it can't be entered
    game.apply({CommandTypes::MOVE, game.index(1, 2), game.index(1, 1)});
    REQUIRE(game.units[own].tile == game.index(1, 1));
    e = encode(game, 0, config);
    CHECK(plane(e, reach, 1, 1) == 0);
    CHECK(e.globals[G - 3] == 0);
    CHECK(e.globals[G - 1] == 0);
    // an enemy standing on the capital: captured next turn unless removed
    clearUnits(game);
    enemy = addUnit(game, 1, UnitTypes::WARRIOR, 1, 1);
    REQUIRE(game.units[enemy].tile == game.index(1, 1));
    e = encode(game, 0, config);
    CHECK(e.globals[G - 4] == doctest::Approx(0.25));
    CHECK(e.globals[G - 2] == 1);
}

TEST_CASE("reach: a road step, then one more with the half step left, for either side") {
    // roads at (4,5)-(5,5) and (1,3)-(2,3); an enemy warrior on the first,
    // the player's on the second, in ground the player has explored
    Game game = makeGame(fieldMap({"4 5 F=", "5 5 F=", "1 3 F=", "2 3 F="}));
    clearUnits(game);
    addUnit(game, 1, UnitTypes::WARRIOR, 4, 5);
    addUnit(game, 0, UnitTypes::WARRIOR, 1, 3);
    EncodingConfig config;
    const int n = config.mapSize, reach = planeCount(config) - 5;
    auto plane = [&](const Encoded &e, int p, int x, int y) {
        return e.planes[(p * n + y) * n + x];
    };
    Encoded e = encode(game, 0, config);
    // the enemy's: off the road's end, not two tiles past it
    CHECK(plane(e, reach, 6, 5) > 0);
    CHECK(plane(e, reach, 6, 6) > 0);
    CHECK(plane(e, reach, 7, 5) == 0);
    // the player's, the same as the engine moves it
    CHECK(plane(e, reach + 1, 3, 3) > 0);
    CHECK(plane(e, reach + 1, 4, 3) == 0);
}

TEST_CASE("lethal: how close the player's units are to dying, and cities held by a doomed defender") {
    // the capital at (1,1) held by a player's warrior; enemy swordsmen next
    // to it
    Game game = makeGame(fieldMap());
    clearUnits(game);
    int defender = addUnit(game, 0, UnitTypes::WARRIOR, 1, 1);
    addUnit(game, 1, UnitTypes::SWORDSMAN, 2, 1);
    addUnit(game, 1, UnitTypes::SWORDSMAN, 2, 2);
    EncodingConfig config;
    const int n = config.mapSize, lethal = planeCount(config) - 3,
              G = globalCount(config) - 4 - 2 * UnitTypes::UNIT_TYPE_SIZE - 2 * (StyleKinds::STYLE_KIND_SIZE - 1);
    auto at = [&](const Encoded &e, int x, int y) { return e.planes[(lethal * n + y) * n + x]; };
    // a full-HP warrior survives one swordsman but not two
    Encoded e = encode(game, 0, config);
    float full = at(e, 1, 1);
    CHECK(full > 0);
    // at 5 HP it certainly dies
    game.units[defender].hp = 50;
    e = encode(game, 0, config);
    CHECK(at(e, 1, 1) == 1);
    CHECK(at(e, 1, 1) >= full);
    CHECK(e.globals[G - 2] == doctest::Approx(0.25));
    CHECK(e.globals[G - 1] == 1);
    // no enemies near, nothing doomed; only the player's units are marked
    clearUnits(game);
    addUnit(game, 0, UnitTypes::WARRIOR, 1, 1);
    addUnit(game, 1, UnitTypes::SWORDSMAN, 6, 6);
    e = encode(game, 0, config);
    CHECK(at(e, 1, 1) == 0);
    CHECK(at(e, 6, 6) == 0);
    CHECK(e.globals[G - 1] == 0);
}

TEST_CASE("a converter's threat: a unit it can convert next turn is lethal, the worst threat there") {
    Game game = makeGame(fieldMap());
    clearUnits(game);
    // the player's giant beside an enemy mind bender, another two tiles off
    addUnit(game, 0, UnitTypes::GIANT, 4, 4);
    addUnit(game, 0, UnitTypes::GIANT, 8, 4);
    addUnit(game, 1, UnitTypes::MINDBENDER, 5, 5);
    EncodingConfig config;
    const int n = config.mapSize, lethal = planeCount(config) - 3,
              damage = planeCount(config) - 9;
    auto at = [&](const Encoded &e, int p, int x, int y) {
        return e.planes[(p * n + y) * n + x];
    };
    Encoded e = encode(game, 0, config);
    // in range: converted whatever its HP
    CHECK(at(e, lethal, 4, 4) == 1);
    // out of range: it can't move and convert in one turn
    CHECK(at(e, lethal, 8, 4) == 0);
    // twice the giant's HP: the plane's cap, the worst threat
    CHECK(at(e, damage, 4, 4) == doctest::Approx(1.0));
    // with a swordsman in its place, the threat there is a swordsman's hit
    clearUnits(game);
    addUnit(game, 0, UnitTypes::GIANT, 4, 4);
    addUnit(game, 1, UnitTypes::SWORDSMAN, 5, 5);
    Encoded hit = encode(game, 0, config);
    CHECK(at(hit, damage, 4, 4) < at(e, damage, 4, 4));
    CHECK(at(hit, lethal, 4, 4) < 1);
}

TEST_CASE("the lighthouse plane: found by someone else too, in a mirror match as well") {
    EncodingConfig config;
    const int n = config.mapSize, finders = planeCount(config) - 1;
    for (TribeTypes::Tribe theirs : {TribeTypes::BARDUR, TribeTypes::IMPERIUS}) {
        CAPTURE(theirs);
        Game game = makeFogGame(fieldMap({"4 4 FL"}), {TribeTypes::IMPERIUS, theirs});
        int t = game.index(4, 4);
        auto at = [&](const Encoded &e) { return e.planes[(finders * n + 4) * n + 4]; };
        game.reveal(0, t);
        CHECK(at(encode(game, 0, config)) == 0);
        game.reveal(1, t);
        CHECK(at(encode(game, 0, config)) == 1);
    }
}

TEST_CASE("each player's style, last, from the player to move's side") {
    Game game = makeGame(fieldMap());
    using namespace UnitTypes;
    game.settings.styles = {PlayerStyle{}, PlayerStyle{KNIGHT, 0.3}};
    EncodingConfig config;
    const int G = globalCount(config), K = StyleKinds::STYLE_KIND_SIZE - 1;
    // the units' slots, then the strategies'
    const int units = G - 2 * UNIT_TYPE_SIZE - 2 * K, strategies = G - 2 * K;
    for (int player : {0, 1}) {
        Encoded e = encode(game, player, config);
        // relative players: the player to move first, then the other
        for (int k = 0; k < 2; k++) {
            const PlayerStyle &style = game.settings.styles[(player + k) % 2];
            for (int u = 0; u < UNIT_TYPE_SIZE; u++) {
                CHECK(e.globals[units + k * UNIT_TYPE_SIZE + u] ==
                      doctest::Approx(u == style.unit ? 0.3 : 0.0));
            }
            for (int i = 0; i < K; i++) {
                CHECK(e.globals[strategies + k * K + i] == 0);
            }
        }
    }
    // a strategy style: its slot, after the units'
    game.settings.styles = {PlayerStyle{.strength = 0.3, .kind = StyleKinds::ECONOMY}, PlayerStyle{}};
    Encoded e = encode(game, 0, config);
    for (int i = units; i < G; i++) {
        CHECK(e.globals[i] == doctest::Approx(i == strategies + StyleKinds::ECONOMY - 1 ? 0.3 : 0.0));
    }
    // without styles, nothing there
    game.settings.styles.clear();
    e = encode(game, 0, config);
    for (int i = units; i < G; i++) {
        CHECK(e.globals[i] == 0);
    }
}

