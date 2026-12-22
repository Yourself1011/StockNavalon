#include "bots/randomBot.h"
#include "determinize.h"
#include "doctest/doctest.h"
#include "encoding.h"
#include "helpers.h"
#include "mapgen.h"
#include "tribeInference.h"
#include "view.h"
#include <numeric>

using namespace TribeTypes;

namespace {
struct Encoded {
    std::vector<float> planes, globals;
    bool operator==(const Encoded &) const = default;
};
Encoded encode(const Game &game, int player) {
    EncodingConfig config{.mapSize = std::max(11, game.size)};
    Encoded out{std::vector<float>(planeCount(config) * config.mapSize *
                                   config.mapSize),
                std::vector<float>(globalCount(config))};
    encodeState(game, player, config, out.planes.data(), out.globals.data());
    return out;
}

// everything in the game, for comparing two samples
bool sameGame(const Game &a, const Game &b) {
    bool players = a.players.size() == b.players.size();
    for (std::size_t i = 0; players && i < a.players.size(); i++) {
        const Player &p = a.players[i], &o = b.players[i];
        players &= p.tribe == o.tribe && p.stars == o.stars &&
                   p.techs == o.techs && p.capital == o.capital &&
                   p.alive == o.alive && p.lighthousesFound == o.lighthousesFound &&
                   p.met == o.met && p.tasksDone == o.tasksDone &&
                   p.monumentsBuilt == o.monumentsBuilt && p.kills == o.kills &&
                   p.peacefulTurns == o.peacefulTurns &&
                   p.attackedThisTurn == o.attackedThisTurn &&
                   p.attackedOnTurns == o.attackedOnTurns && p.peace == o.peace &&
                   p.peaceRequests == o.peaceRequests && p.embassies == o.embassies;
    }
    return players && a.tiles == b.tiles && a.units == b.units &&
           a.cities == b.cities && a.rng == b.rng &&
           a.settings.seed == b.settings.seed &&
           a.firstOccupied == b.firstOccupied &&
           a.scoreHistory == b.scoreHistory && a.turn == b.turn &&
           a.currentPlayer == b.currentPlayer;
}

Game randomGame(std::uint64_t seed, int commands, std::vector<PlayerStyle> styles = {}) {
    std::vector<Tribe> lineup = {static_cast<Tribe>(seed % TRIBE_SIZE),
                                 static_cast<Tribe>((seed * 5 + 2) % TRIBE_SIZE)};
    Game game(generateMap({.size = 11,
                           .type = static_cast<MapTypes::MapType>(seed % 6),
                           .tribes = lineup,
                           .seed = seed}),
              lineup, {.seed = seed, .styles = styles});
    RandomBot bot(seed);
    for (int i = 0; i < commands && !game.gameOver(); i++) {
        game.apply(bot.choose(game));
    }
    return game;
}
} // namespace

TEST_CASE("a sample agrees with everything the player knows") {
    int samples = 0, boats = 0, lighthouses = 0;
    DeterminizeStats stats;
    for (std::uint64_t seed = 0; seed < 24; seed++) {
        for (int commands : {0, 40, 150, 400}) {
            Game real = randomGame(seed, commands);
            if (real.gameOver()) {
                continue;
            }
            int player = real.currentPlayer, q = 1 - player;
            // population held back by a level-up, in a city of each player:
            // a sample renumbers it with the cities, or drops it with one
            int mine = real.players[player].capital, theirs = real.players[q].capital;
            real.populationQueue = {{mine, 1}, {theirs, 1}};
            int mineTile = real.cities[mine].tile;
            Beliefs beliefs = priorBeliefs(makeView(real, player));
            for (Detail detail : {Detail::TILES_AND_UNITS, Detail::EVERYTHING}) {
                std::optional<Game> sample = determinize(
                    real, player, beliefs, seed * 7 + commands, detail, 50, &stats);
                if (!sample) {
                    continue;
                }
                samples++;
                checkInvariants(*sample);
                for (auto [city, step, capital] : sample->populationQueue) {
                    REQUIRE(city >= 0);
                    REQUIRE(city < static_cast<int>(sample->cities.size()));
                }
                CHECK(sample->cities[sample->populationQueue.at(0).city].tile == mineTile);
                PlayerView sampleView = makeView(*sample, player);
                for (const Unit &u : sample->units) {
                    boats += u.alive && u.owner == q && u.isNaval() &&
                             !sampleView.tiles[u.tile].explored;
                }
                // the player's input can't tell the sample from the real game
                CHECK(encode(*sample, player) == encode(real, player));
                // nor can the lighthouses they've found
                PlayerView realView = makeView(real, player);
                for (std::size_t t = 0; t < realView.tiles.size(); t++) {
                    const auto &finders = realView.tiles[t].lighthouseFinders;
                    lighthouses += std::accumulate(finders.begin(), finders.end(), 0) > 1;
                    CHECK(sampleView.tiles[t].lighthouseFinders ==
                          realView.tiles[t].lighthouseFinders);
                }
                if (detail == Detail::EVERYTHING) {
                    CHECK(sample->score(q) == real.publishedScore(q) +
                                                  real.effectsSincePublished(player, q));
                }
                // and it plays on like any game
                RandomBot bot(seed);
                for (int i = 0; i < 100 && !sample->gameOver(); i++) {
                    sample->apply(bot.choose(*sample));
                    checkInvariants(*sample);
                }
            }
        }
    }
    MESSAGE(samples << " samples; " << stats.rejected << " of " << stats.tries
                    << " draws rejected; " << boats << " boats sampled in the fog; "
                    << lighthouses << " lighthouses shown found by both");
    CHECK(samples > 100);
}

TEST_CASE("a sample doesn't depend on anything the player can't see") {
    int compared = 0;
    for (std::uint64_t seed = 0; seed < 24; seed++) {
        Game real = randomGame(seed, 150);
        if (real.gameOver()) {
            continue;
        }
        int player = real.currentPlayer, q = 1 - player;
        PlayerView view = makeView(real, player);
        Game other = real;

        // their stars and techs
        other.players[q].stars += 7;
        for (int t = 1; t < TechTypes::TECH_TYPE_SIZE; t++) {
            if (!other.players[q].techs.test(t)) {
                other.players[q].techs.set(t);
                break;
            }
        }
        // unexplored terrain, and one of their units moved within the fog
        bool moved = false;
        for (int t = 0; t < real.size * real.size; t++) {
            if (view.tiles[t].explored) {
                continue;
            }
            Tile &tile = other.tiles[t];
            if (tile.unit < 0 && tile.building == ImprovementTypes::NONE &&
                tile.terrain == TerrainTypes::FIELD) {
                tile.terrain = TerrainTypes::FOREST;
            }
        }
        for (Unit &u : other.units) {
            if (moved || !u.alive || u.owner != q || view.tiles[u.tile].explored) {
                continue;
            }
            for (int t = 0; t < real.size * real.size && !moved; t++) {
                if (!view.tiles[t].explored && other.tiles[t].unit < 0 &&
                    other.canEnterTerrain(u, t)) {
                    other.tiles[t].unit = other.tiles[u.tile].unit;
                    other.tiles[u.tile].unit = -1;
                    u.tile = t;
                    moved = true;
                }
            }
        }

        Beliefs beliefs = priorBeliefs(view);
        for (Detail detail : {Detail::TILES_AND_UNITS, Detail::EVERYTHING}) {
            std::optional<Game> a = determinize(real, player, beliefs, seed, detail, 50);
            std::optional<Game> b = determinize(other, player, beliefs, seed, detail, 50);
            REQUIRE(a.has_value() == b.has_value());
            if (a) {
                CHECK(sameGame(*a, *b));
                compared++;
            }
        }
    }
    MESSAGE(compared << " pairs compared");
    CHECK(compared > 20);
}

TEST_CASE("a hidden unit the player was warned of is resampled next to the warning") {
    // 12x12, capitals at (2,2) and (9,9): player 0 has explored x, y <= 4
    Game real = makeFogGame(bigMap());
    clearUnits(real);
    addUnit(real, 0, UnitTypes::WARRIOR, 3, 3);
    real.revealAround(0, real.index(3, 3), 1);
    real.players[1].techs.set(TechTypes::DIPLOMACY);
    real.players[1].techs.set(TechTypes::FREESPIRIT);
    auto withCloakAt = [&](int x, int y) {
        Game g = real;
        int cloak = addUnit(g, 1, UnitTypes::CLOAK, x, y);
        g.units[cloak].hidden = true;
        return g;
    };
    Game a = withCloakAt(4, 4), b = withCloakAt(2, 4);
    REQUIRE(makeView(a, 0).tiles[a.index(4, 4)].explored);
    REQUIRE(makeView(a, 0).tiles[a.index(4, 4)].unit < 0);
    auto warned = [](const PlayerView &view) {
        return std::any_of(view.units.begin(), view.units.end(),
                           [&](const PlayerView::UnitView &u) {
                               return u.owner == view.player && u.hiddenEnemyNear;
                           });
    };
    REQUIRE(warned(makeView(a, 0)));

    Beliefs beliefs = priorBeliefs(makeView(a, 0));
    for (std::uint64_t seed = 0; seed < 20; seed++) {
        std::optional<Game> sa =
            determinize(a, 0, beliefs, seed, Detail::TILES_AND_UNITS);
        std::optional<Game> sb =
            determinize(b, 0, beliefs, seed, Detail::TILES_AND_UNITS);
        REQUIRE(sa);
        REQUIRE(sb);
        // the warning stays, wherever the unit went
        checkInvariants(*sa);
        CHECK(warned(makeView(*sa, 0)));
        CHECK(encode(*sa, 0) == encode(a, 0));
        // and where it really was doesn't matter
        CHECK(sameGame(*sa, *sb));
    }
}

TEST_CASE("an enemy in the fog whose zone of control the player's moves show is placed there") {
    // player 0 has explored x, y <= 4, and the Rider at (4,0) the tiles around
    // it; water at (3,1) leaves it one way south, past (4,1), beside the
    // Warrior at (5,2) in the fog, the only tile a blocker could be on
    Game real = makeFogGame(bigMap({"3 1 W"}));
    clearUnits(real);
    int rider = addUnit(real, 0, UnitTypes::RIDER, 4, 0);
    Game open = real;
    addUnit(real, 1, UnitTypes::WARRIOR, 5, 2);
    REQUIRE_FALSE(makeView(real, 0).tiles[real.index(5, 2)].explored);
    auto reaches = [&](const Game &g, int x, int y) {
        std::vector<int> t = g.moveTargets(g.tiles[real.units[rider].tile].unit);
        return std::find(t.begin(), t.end(), g.index(x, y)) != t.end();
    };
    REQUIRE(reaches(open, 4, 2));
    REQUIRE_FALSE(reaches(real, 4, 2));

    Beliefs beliefs = priorBeliefs(makeView(real, 0));
    DeterminizeStats stats;
    for (std::uint64_t seed = 0; seed < 20; seed++) {
        std::optional<Game> sample =
            determinize(real, 0, beliefs, seed, Detail::TILES_AND_UNITS, 20, &stats);
        REQUIRE(sample);
        checkInvariants(*sample);
        CHECK_FALSE(reaches(*sample, 4, 2));
        // one of theirs can stand there: a draw that made it water or a
        // mountain made it a field instead
        CHECK(sample->unitAt(sample->index(5, 2)));
    }
    CHECK(stats.rejected == 0);

    // beliefs that (5,2) is likely a mountain: where the sample gives them
    // no Climbing, its terrain is drawn again from the ones a unit of theirs
    // can stand on, by the same beliefs, so a forest (never a field)
    const int tiles = real.size * real.size;
    beliefs.terrain.assign(tiles, {});
    beliefs.resource.assign(tiles, {});
    beliefs.feature.assign(tiles, {});
    for (int t = 0; t < tiles; t++) {
        beliefs.terrain[t][TerrainTypes::FIELD] = 1;
        beliefs.resource[t][ResourceTypes::NONE] = 1;
        beliefs.feature[t][static_cast<int>(TileFeature::NONE)] = 1;
    }
    beliefs.terrain[real.index(5, 2)] = {};
    beliefs.terrain[real.index(5, 2)][TerrainTypes::MOUNTAIN] = 0.9f;
    beliefs.terrain[real.index(5, 2)][TerrainTypes::FOREST] = 0.1f;
    int forests = 0;
    for (std::uint64_t seed = 0; seed < 20; seed++) {
        std::optional<Game> sample =
            determinize(real, 0, beliefs, seed, Detail::TILES_AND_UNITS, 1);
        REQUIRE(sample);
        TerrainTypes::TerrainType terrain = sample->tiles[sample->index(5, 2)].terrain;
        if (sample->players[1].hasTech(TechTypes::CLIMBING)) {
            CHECK((terrain == TerrainTypes::MOUNTAIN || terrain == TerrainTypes::FOREST));
        } else {
            CHECK(terrain == TerrainTypes::FOREST);
            forests++;
        }
        CHECK(sample->unitAt(sample->index(5, 2)));
    }
    CHECK(forests > 0);
}

TEST_CASE("two enemies in the fog that block a tile only together are placed together") {
    // mountains leave the Rider at (5,5) two ways to (5,7): past (4,6),
    // beside a Warrior at (3,6), or past (6,6), beside one at (7,6); both
    // in the fog. Either alone leaves the other way open
    std::vector<std::string> mountains;
    for (auto [x, y] : std::vector<std::pair<int, int>>{
             {4, 4}, {5, 4}, {6, 4}, {4, 5}, {6, 5}, {5, 6}, {3, 5}, {3, 7}, {4, 7},
             {7, 5}, {7, 7}, {6, 7}}) {
        mountains.push_back(std::to_string(x) + " " + std::to_string(y) + " M");
    }
    Game real = makeGame(bigMap(mountains));
    clearUnits(real);
    int rider = addUnit(real, 0, UnitTypes::RIDER, 5, 5);
    for (auto [x, y] : std::vector<std::pair<int, int>>{{3, 6}, {7, 6}}) {
        addUnit(real, 1, UnitTypes::WARRIOR, x, y);
        real.tiles[real.index(x, y)].explored &= ~std::uint32_t{1};
    }
    auto reaches = [&](const Game &g, int x, int y) {
        std::vector<int> t = g.moveTargets(g.tiles[real.units[rider].tile].unit);
        return std::find(t.begin(), t.end(), g.index(x, y)) != t.end();
    };
    REQUIRE_FALSE(reaches(real, 5, 7));
    Game one = real;
    one.units[one.tiles[one.index(7, 6)].unit].alive = false;
    one.tiles[one.index(7, 6)].unit = -1;
    REQUIRE(reaches(one, 5, 7));

    Beliefs beliefs = priorBeliefs(makeView(real, 0));
    DeterminizeStats stats;
    for (std::uint64_t seed = 0; seed < 20; seed++) {
        std::optional<Game> sample =
            determinize(real, 0, beliefs, seed, Detail::TILES_AND_UNITS, 20, &stats);
        REQUIRE(sample);
        CHECK_FALSE(reaches(*sample, 5, 7));
        CHECK(sample->unitAt(sample->index(3, 6)));
        CHECK(sample->unitAt(sample->index(7, 6)));
    }
    CHECK(stats.rejected == 0);
}

TEST_CASE("only what nothing else explains proves a tech") {
    using namespace UnitTypes;
    // player 0 has explored x, y <= 4; their units there are visible
    auto game = [] {
        Game g = makeFogGame(bigMap(), {IMPERIUS, BARDUR});
        clearUnits(g);
        return g;
    };
    auto add = [](Game &g, UnitType type, int x, int y, bool veteran) {
        int unit = addUnit(g, 1, type, x, y);
        g.units[unit].veteran = veteran;
        REQUIRE(makeView(g, 0).tiles[g.index(x, y)].unit >= 0);
    };
    // how many of 40 samples give them the tech
    auto owning = [](const Game &g, TechTypes::TechType tech) {
        Beliefs beliefs = priorBeliefs(makeView(g, 0));
        int count = 0;
        for (std::uint64_t seed = 0; seed < 40; seed++) {
            std::optional<Game> s =
                determinize(g, 0, beliefs, seed, Detail::TILES_AND_UNITS);
            REQUIRE(s);
            count += s->players[1].techs.test(tech);
        }
        return count;
    };
    const TechTypes::TechType archery = unitInfo(ARCHER).tech,
                              smithery = unitInfo(SWORDSMAN).tech;

    SUBCASE("an Archer of theirs proves Archery, veteran or not") {
        Game g = game();
        add(g, ARCHER, 3, 4, true);
        CHECK(owning(g, archery) == 40);
    }
    SUBCASE("unless the player lost one to conversion") {
        Game g = game();
        add(g, ARCHER, 3, 4, false);
        g.players[0].convertedAway.push_back({ARCHER, ARCHER});
        CHECK(owning(g, archery) < 40);
        // but not two
        add(g, ARCHER, 4, 4, false);
        CHECK(owning(g, archery) == 40);
    }
    SUBCASE("veteran Swordsmen prove Smithery once there are more than ruins") {
        Game g = game();
        add(g, SWORDSMAN, 3, 4, true);
        CHECK(owning(g, smithery) < 40);
        // a plain one was trained
        Game plain = game();
        add(plain, SWORDSMAN, 3, 4, false);
        CHECK(owning(plain, smithery) == 40);
        // more veterans than ruins on the map
        Game many = game();
        int ruins = ruinCountForSize(many.size);
        for (int i = 0; i <= ruins; i++) {
            add(many, SWORDSMAN, i % 5, 3 + i / 5, true);
        }
        CHECK(owning(many, smithery) == 40);
    }
    SUBCASE("a road the player didn't build proves Roads") {
        const TechTypes::TechType roads =
            improvementData[ImprovementTypes::ROAD].tech;
        Game g = game();
        g.tiles[g.index(4, 4)].road = true;
        g.tiles[g.index(4, 4)].roadBuilder = 1;
        CHECK(owning(g, roads) == 40);
        Game own = game();
        own.tiles[own.index(4, 4)].road = true;
        own.tiles[own.index(4, 4)].roadBuilder = 0;
        CHECK(owning(own, roads) < 40);
    }
}

TEST_CASE("unexplored tiles sampled from beliefs follow the map generator's rules") {
    using namespace TerrainTypes;
    int checked = 0;
    for (std::uint64_t seed = 1; seed <= 6; seed++) {
        Game real = randomGame(seed, 40);
        int player = real.currentPlayer;
        PlayerView view = makeView(real, player);
        Beliefs beliefs = priorBeliefs(view);
        const int tiles = real.size * real.size;
        // beliefs that push everything at once: villages and ruins
        // everywhere, any terrain, every resource
        beliefs.terrain.assign(tiles, {1, 1, 1, 1, 1});
        beliefs.resource.assign(tiles, {1, 1, 1, 1, 1, 1, 1});
        beliefs.feature.assign(tiles, {0.2f, 1, 1});
        std::optional<Game> sample =
            determinize(real, player, beliefs, seed, Detail::TILES_AND_UNITS);
        REQUIRE(sample);
        auto dist = [&](int a, int b) {
            return std::max(std::abs(real.tileX(a) - real.tileX(b)),
                            std::abs(real.tileY(a) - real.tileY(b)));
        };
        std::vector<int> settlements;
        for (int t = 0; t < tiles; t++) {
            const Tile &tile = sample->tiles[t];
            if (tile.building == ImprovementTypes::VILLAGE ||
                tile.building == ImprovementTypes::CITY) {
                settlements.push_back(t);
            }
        }
        for (int t = 0; t < tiles; t++) {
            const Tile &tile = sample->tiles[t];
            bool corner = isCornerTile(real.tileX(t), real.tileY(t), real.size);
            if (view.tiles[t].explored) {
                // the player's knowledge is untouched
                CHECK(tile.terrain == real.tiles[t].terrain);
                continue;
            }
            checked++;
            CHECK(resourceFitsTerrain(tile.resource, tile.terrain));
            if (corner) {
                CHECK(tile.building == ImprovementTypes::LIGHTHOUSE);
            } else if (tile.building == ImprovementTypes::VILLAGE) {
                CHECK(tile.terrain == FIELD);
                CHECK(tile.resource == ResourceTypes::NONE);
                for (int s : settlements) {
                    if (s != t && sample->tiles[s].building == ImprovementTypes::VILLAGE &&
                        !view.tiles[s].explored) {
                        CHECK(dist(s, t) >= MapGenSettings{}.settlementSpacing);
                    }
                }
            } else if (tile.building == ImprovementTypes::RUIN) {
                // a ruin can stand on a resource, as in the real game
                CHECK(tile.terrain != WATER);
                CHECK(resourceFitsTerrain(tile.resource, tile.terrain));
            }
        }
        // a valid game, that plays on
        checkInvariants(*sample);
        Game played = *sample;
        RandomBot bot(seed);
        for (int i = 0; i < 100 && !played.gameOver(); i++) {
            played.apply(bot.choose(played));
            checkInvariants(played);
        }
        // the same beliefs and seed give the same sample: nothing hidden leaks
        // (tiles beside explored shallow water aren't hidden: the shore shows
        // land from water)
        Game other = real;
        for (int t = 0; t < tiles; t++) {
            if (!view.tiles[t].explored && view.tiles[t].knownLand < 0 &&
                !isCornerTile(real.tileX(t), real.tileY(t), real.size) &&
                other.tiles[t].building == ImprovementTypes::NONE &&
                other.unitAt(t) == nullptr) {
                other.tiles[t].terrain = OCEAN;
                other.tiles[t].resource = ResourceTypes::NONE;
            }
        }
        std::optional<Game> again =
            determinize(other, player, beliefs, seed, Detail::TILES_AND_UNITS);
        REQUIRE(again);
        for (int t = 0; t < tiles; t++) {
            CHECK(again->tiles[t].terrain == sample->tiles[t].terrain);
            CHECK(again->tiles[t].building == sample->tiles[t].building);
        }
    }
    CHECK(checked > 0);
}

TEST_CASE("a sample's opponent has met the player once the player sent them an embassy") {
    Game real = randomGame(3, 0);
    int player = real.currentPlayer, q = 1 - player;
    real.players[player].met |= std::uint32_t{1} << q;
    Beliefs beliefs = priorBeliefs(makeView(real, player));
    // at the start, they can't have seen the player
    std::optional<Game> before =
        determinize(real, player, beliefs, 1, Detail::TILES_AND_UNITS, 50);
    REQUIRE(before);
    CHECK_FALSE(before->players[q].hasMet(player));
    real.players[player].embassies |= std::uint32_t{1} << q;
    std::optional<Game> after =
        determinize(real, player, beliefs, 1, Detail::TILES_AND_UNITS, 50);
    REQUIRE(after);
    CHECK(after->players[q].hasMet(player));
}

TEST_CASE("an opponent's tribe no inference allows stops determinization, with what it read") {
    // a starting score no tribe could have: inference rules out every tribe
    // (as a disagreement between its arithmetic and the engine's would).
    // The sample once took tribe -1, and map generation crashed on it; now
    // it's an error naming the inputs, so a run stops rather than training on
    // it.
    Game real = randomGame(3, 0);
    int player = real.currentPlayer, q = 1 - player;
    for (ScoreRecord &r : real.scoreHistory) {
        if (r.player == q) {
            r.score = 1;
        }
    }
    PlayerView view = makeView(real, player);
    REQUIRE_FALSE(view.tribes[q]);
    REQUIRE(possibleTribes(view, q).none());
    Beliefs beliefs = priorBeliefs(view);
    for (Detail detail : {Detail::TILES_AND_UNITS, Detail::EVERYTHING}) {
        CHECK_THROWS_WITH_AS(determinize(real, player, beliefs, 1, detail),
                             doctest::Contains("no tribe fits"), std::runtime_error);
        CHECK_THROWS_WITH_AS(determinize(real, player, beliefs, 1, detail),
                             doctest::Contains("their published scores (turn:score): 0:1"),
                             std::runtime_error);
    }
}

TEST_CASE("a lighthouse in the opponent's starting square isn't found at the start, in a sample either") {
    // their capital at (9,9) with a lighthouse two tiles off, which the
    // player has found: the real game leaves it unexplored for them, so a
    // sample must too, not turn every draw down
    Game real = makeFogGame(bigMap({"11 11 FL"}));
    real.reveal(0, real.index(11, 11));
    // their capital seen, so samples keep it there
    real.reveal(0, real.index(9, 9));
    REQUIRE_FALSE(real.explored(1, real.index(11, 11)));
    Beliefs beliefs = priorBeliefs(makeView(real, 0));
    int fit = 0;
    for (std::uint64_t seed = 0; seed < 10; seed++) {
        std::optional<Game> sample =
            determinize(real, 0, beliefs, seed, Detail::TILES_AND_UNITS, 20);
        if (sample) {
            fit++;
            CHECK_FALSE(sample->explored(1, sample->index(11, 11)));
        }
    }
    CHECK(fit == 10);
}

TEST_CASE("a sample keeps each player's style") {
    int samples = 0;
    for (std::uint64_t seed = 0; seed < 6; seed++) {
        const std::vector<PlayerStyle> styles = {PlayerStyle{},
                                                 PlayerStyle{UnitTypes::RIDER, 0.3}};
        Game real = randomGame(seed, 100, styles);
        if (real.gameOver()) {
            continue;
        }
        const int player = 0;
        Beliefs beliefs = priorBeliefs(makeView(real, player));
        for (Detail detail : {Detail::TILES_AND_UNITS, Detail::EVERYTHING}) {
            std::optional<Game> sample = determinize(real, player, beliefs, seed, detail, 50);
            if (!sample) {
                continue;
            }
            samples++;
            CHECK(sample->settings.styles == styles);
            CHECK(encode(*sample, player) == encode(real, player));
        }
    }
    CHECK(samples > 3);
}

TEST_CASE("a sample never gives the opponent a tech it's banned from") {
    int samples = 0;
    for (std::uint64_t seed = 0; seed < 12; seed++) {
        Game real = randomGame(seed, 150);
        if (real.gameOver()) {
            continue;
        }
        int player = real.currentPlayer, q = 1 - player;
        // banned from every tech it doesn't own, though the beliefs say it
        // surely has them all
        TechSet banned = ~real.players[q].techs;
        real.settings.bannedTechs.assign(2, TechSet{});
        real.settings.bannedTechs[q] = banned;
        Beliefs beliefs = priorBeliefs(makeView(real, player));
        for (OpponentBeliefs &b : beliefs.players) {
            std::fill(b.tech.begin(), b.tech.end(), 1.0f);
        }
        for (Detail detail : {Detail::TILES_AND_UNITS, Detail::EVERYTHING}) {
            std::optional<Game> sample = determinize(real, player, beliefs, seed, detail, 50);
            if (!sample) {
                continue;
            }
            samples++;
            CHECK((sample->players[q].techs & banned).none());
        }
    }
    CHECK(samples > 5);
}

