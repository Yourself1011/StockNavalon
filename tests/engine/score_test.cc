#include "doctest/doctest.h"
#include "helpers.h"
#include "view.h"

using namespace TribeTypes;
using CommandTypes::EXAMINERUINS;
using CommandTypes::MOVE;

TEST_CASE("starting scores match GAME.md section 3") {
    struct Case {
        Tribe tribe;
        int score;
    };
    for (Case c : {Case{XINXI, 515}, Case{IMPERIUS, 515}, Case{BARDUR, 515},
                   Case{KICKOO, 515}, Case{LUXIDOOR, 515}, Case{OUMAJI, 520},
                   Case{ZEBASI, 615}, Case{YADAKK, 615}, Case{QUETZALI, 620},
                   Case{HOODRICK, 620}, Case{VENGIR, 730}, Case{AIMO, 730}}) {
        CAPTURE(tribeData[c.tribe].name);
        Game game = makeFogGame(bigMap(), {c.tribe, BARDUR});
        CHECK(game.score(0) == c.score);
    }
}

TEST_CASE("score follows cities, temples, techs and units") {
    Game game = makeFogGame(bigMap());
    int start = game.score(0);
    int capital = game.players[0].capital;

    SUBCASE("each level above 1 is 50, each population point 5") {
        game.addPopulation(capital, 1);
        CHECK(game.score(0) == start + 5);
        game.addPopulation(capital, 1);
        REQUIRE(game.cities[capital].level == 2);
        CHECK(game.score(0) == start + 50);
    }
    SUBCASE("parks are 250") {
        game.cities[capital].parks = 1;
        CHECK(game.score(0) == start + 250);
    }
    SUBCASE("100 a tier of each tech") {
        game.players[0].techs.set(TechTypes::TRADE);
        CHECK(game.score(0) == start + 300);
    }
    SUBCASE("temples gain 100 a level every 2 turns, up to 5") {
        game.players[0].stars = 100;
        game.players[0].techs.set(TechTypes::FREESPIRIT);
        game.placeBuilding(0, game.index(3, 3), ImprovementTypes::TEMPLE);
        start = game.score(0) - 100;
        auto rounds = [&](int n) {
            for (int i = 0; i < 2 * n; i++) {
                game.apply({CommandTypes::ENDTURN});
            }
        };
        rounds(2);
        CHECK(game.score(0) == start + 200);
        rounds(20);
        CHECK(game.score(0) == start + 500);
    }
    SUBCASE("units count for whoever first had them") {
        clearUnits(game);
        CHECK(game.score(0) == start - 10);
        int giant = addUnit(game, 1, UnitTypes::GIANT, 5, 5);
        int before = game.score(1);
        game.units[giant].owner = 0; // converted
        CHECK(game.score(1) == before);
        game.units[giant].alive = false;
        game.tiles[game.index(5, 5)].unit = -1;
        CHECK(game.score(1) == before - 50);
    }
}

TEST_CASE("the star bonus for meeting a tribe") {
    CHECK(Rules::meetingBonus(515) == 3);
    CHECK(Rules::meetingBonus(1000) == 3);
    CHECK(Rules::meetingBonus(1001) == 5);
    CHECK(Rules::meetingBonus(4500) == 11);
    CHECK(Rules::meetingBonus(9000) == 11);

    Game game = makeFogGame(bigMap());
    clearUnits(game);
    int stars = game.players[0].stars;
    // hidden, so player 1 can't see it back
    int cloak = addUnit(game, 0, UnitTypes::CLOAK, 6, 8);
    game.units[cloak].hidden = true;

    // from (6, 8) it sees (8, 8) inside player 1's borders, but a border tile
    // isn't enough
    game.checkMeetings();
    CHECK_FALSE(game.players[0].hasMet(1));

    // from (7, 9) it sees their city at (9, 9)
    game.tiles[game.index(6, 8)].unit = -1;
    game.tiles[game.index(7, 9)].unit = cloak;
    game.units[cloak].tile = game.index(7, 9);
    game.revealForUnit(cloak);
    int theirScore = game.score(1);
    game.checkMeetings();
    CHECK(game.players[0].hasMet(1));
    CHECK(game.players[0].stars == stars + Rules::meetingBonus(theirScore));
    // only the player who saw the other meets it
    CHECK_FALSE(game.players[1].hasMet(0));

    game.checkMeetings();
    CHECK(game.players[0].stars == stars + Rules::meetingBonus(theirScore));
}

TEST_CASE("hidden units don't count for meeting") {
    Game game = makeFogGame(bigMap());
    clearUnits(game);
    int cloak = addUnit(game, 1, UnitTypes::CLOAK, 4, 3);
    game.units[cloak].hidden = true;
    game.checkMeetings();
    CHECK_FALSE(game.players[0].hasMet(1));
    game.units[cloak].hidden = false;
    game.checkMeetings();
    CHECK(game.players[0].hasMet(1));
}

TEST_CASE("examining a ruin") {
    Game game = makeGame(bigMap({"4 4 FR"}));
    clearUnits(game);
    int unit = addUnit(game, 0, UnitTypes::DEFENDER, 3, 4);
    game.apply({MOVE, game.index(3, 4), game.index(4, 4)});
    Command examine{EXAMINERUINS, game.index(4, 4)};
    // not on the turn it got there
    CHECK_FALSE(hasCommand(game, examine));
    game.apply({CommandTypes::ENDTURN});
    game.apply({CommandTypes::ENDTURN});
    REQUIRE(hasCommand(game, examine));
    // and reveals the examiner (game)
    game.units[unit].hidden = true;
    game.apply(examine);
    CHECK_FALSE(game.units[unit].hidden);
    CHECK(game.tiles[game.index(4, 4)].building == ImprovementTypes::NONE);
    CHECK_FALSE(game.units[unit].canMove);
    CHECK_FALSE(game.units[unit].canAttack);
    CHECK_FALSE(hasCommand(game, examine));
}

TEST_CASE("ruin rewards and their conditions") {
    Game game = makeGame(bigMap({"5 5 FR", "7 2 OR", "6 1 W", "7 1 W", "8 1 W",
                                 "6 2 W", "8 2 W", "6 3 W", "7 3 W", "8 3 W"}));
    clearUnits(game);
    int unit = addUnit(game, 0, UnitTypes::WARRIOR, 5, 5);
    using G = Game;

    // everything is explored, so there's no Explorer
    CHECK(game.ruinRewards(unit) ==
          std::vector<G::RuinReward>{G::RUIN_TECH, G::RUIN_STARS,
                                     G::RUIN_POPULATION, G::RUIN_UNIT});

    SUBCASE("stars") {
        int stars = game.players[0].stars;
        game.giveRuinReward(unit, G::RUIN_STARS);
        CHECK(game.players[0].stars == stars + 10);
    }
    SUBCASE("a free researchable tech") {
        TechSet before = game.players[0].techs;
        game.giveRuinReward(unit, G::RUIN_TECH);
        CHECK(game.players[0].techs.count() == before.count() + 1);
        CHECK(game.players[0].stars == 5);
    }
    SUBCASE("population in the capital") {
        game.giveRuinReward(unit, G::RUIN_POPULATION);
        int capital = game.players[0].capital;
        CHECK(game.cities[capital].level == 2);
        // the third point waits on the level-up's reward (POPULATION_STACK)
        CHECK(game.cities[capital].population == 0);
        game.apply({CommandTypes::CITYREWARD, game.cities[capital].tile, -1, CityRewards::WORKSHOP});
        CHECK(game.cities[capital].population == 1);
    }
    SUBCASE("a veteran Swordsman on the ruin, belonging to no city (game)") {
        int capital = game.players[0].capital;
        int count = game.unitCount(capital);
        game.giveRuinReward(unit, G::RUIN_UNIT);
        const Unit *swordsman = game.unitAt(game.index(5, 5));
        REQUIRE(swordsman);
        CHECK(swordsman->type == UnitTypes::SWORDSMAN);
        CHECK(swordsman->veteran);
        CHECK(swordsman->hp == 200);
        // no city, so no cap, on its owner's land or not (GAME_UNIT_HOMES)
        CHECK(swordsman->home == -1);
        CHECK(game.unitCount(capital) == count);
        game.tiles[game.index(5, 5)].territory = capital;
        game.giveRuinReward(game.tiles[game.index(5, 5)].unit, G::RUIN_UNIT);
        CHECK(game.units[game.tiles[game.index(5, 5)].unit].home == -1);
        // the examiner never moved, so it's pushed toward the centre
        CHECK(game.units[unit].tile == game.index(6, 6));
    }
    SUBCASE("an Explorer leaves the examiner on the ruin (game), but pushed it in 73-77") {
        Game older = game;
        game.giveRuinReward(unit, G::RUIN_EXPLORER);
        CHECK(game.units[unit].tile == game.index(5, 5));
        older.settings.rulesVersion = RuleVersions::RUIN_EXPLORER_STAYS - 1;
        older.giveRuinReward(unit, G::RUIN_EXPLORER);
        CHECK(older.units[unit].tile == game.index(6, 6));
    }
    SUBCASE("the examiner is pushed the way it faces") {
        game.units[unit].facing = 1;  // west
        game.giveRuinReward(unit, G::RUIN_UNIT);
        CHECK(game.units[unit].tile == game.index(4, 5));
    }
    SUBCASE("on water, a veteran Rammer carrying a Warrior") {
        int boat = addUnit(game, 0, UnitTypes::WARRIOR, 7, 2);
        game.units[boat].type = UnitTypes::RAFT;
        game.giveRuinReward(boat, G::RUIN_UNIT);
        const Unit *rammer = game.unitAt(game.index(7, 2));
        REQUIRE(rammer);
        CHECK(rammer->type == UnitTypes::RAMMER);
        CHECK(rammer->passenger == UnitTypes::WARRIOR);
        CHECK(rammer->hp == 150);
        // the raft is pushed onto water, the way it faces: from (7, 2) the
        // centre (6, 6) is nearest due +y
        CHECK(game.units[boat].tile == game.index(7, 3));
    }
}

TEST_CASE("a pushed examiner with nowhere to go next to it is destroyed (the houdini)") {
    // the ruin is a forest tile ringed by mountains, without Climbing
    std::vector<std::string> ring;
    for (int y = 4; y <= 6; y++) {
        for (int x = 4; x <= 6; x++) {
            if (x != 5 || y != 5) {
                ring.push_back(std::to_string(x) + " " + std::to_string(y) +
                               " M");
            }
        }
    }
    ring.push_back("5 5 TR");
    for (bool adjacent : {true, false}) {
        CAPTURE(adjacent);
        Game game = makeGame(bigMap(ring));
        game.settings.rulesVersion =
            adjacent ? RuleVersions::LATEST : RuleVersions::ADJACENT_PUSHES - 1;
        clearUnits(game);
        int unit = addUnit(game, 0, UnitTypes::WARRIOR, 5, 5);
        game.giveRuinReward(unit, Game::RUIN_UNIT);
        REQUIRE(game.unitAt(game.index(5, 5)));
        CHECK(game.unitAt(game.index(5, 5))->type == UnitTypes::SWORDSMAN);
        int warriors = 0;
        for (const Unit &u : game.units) {
            warriors += u.alive && u.type == UnitTypes::WARRIOR;
        }
        if (adjacent) {
            CHECK(warriors == 0);
        } else {
            // games recorded before: toward the centre, two tiles out
            CHECK(warriors == 1);
            REQUIRE(game.unitAt(game.index(7, 7)));
            CHECK(game.unitAt(game.index(7, 7))->type == UnitTypes::WARRIOR);
        }
    }
}

TEST_CASE("an Explorer from a ruin needs fog nearby") {
    Game game = makeFogGame(bigMap({"5 2 FR"}));
    clearUnits(game);
    int unit = addUnit(game, 0, UnitTypes::WARRIOR, 5, 2);
    std::vector<Game::RuinReward> rewards = game.ruinRewards(unit);
    CHECK(std::find(rewards.begin(), rewards.end(), Game::RUIN_EXPLORER) !=
          rewards.end());
}

TEST_CASE("others see a score only when its player ends their turn") {
    Game game = makeFogGame(bigMap());
    int start = game.score(0);
    // everyone starts out seeing the starting scores
    CHECK(makeView(game, 1).scores[0] == start);
    REQUIRE(game.scoreHistory.size() == 2);

    // research changes player 0's live score, which only they see
    game.apply({CommandTypes::RESEARCH, -1, -1, TechTypes::RIDING});
    CHECK(game.score(0) == start + 100);
    CHECK(makeView(game, 0).scores[0] == start + 100);
    CHECK(makeView(game, 1).scores[0] == start);
    // with fog off, everything is live
    CHECK(makeView(game, 1, true).scores[0] == start + 100);

    game.apply({CommandTypes::ENDTURN});
    CHECK(makeView(game, 1).scores[0] == start + 100);
    REQUIRE(game.scoreHistory.size() == 3);
    CHECK(game.scoreHistory.back() == ScoreRecord{0, 0, start + 100});

    // player 1's own changes are live for them, hidden from player 0
    int theirs = game.score(1);
    game.players[1].techs.set(TechTypes::TRADE);
    CHECK(makeView(game, 1).scores[1] == theirs + 300);
    CHECK(makeView(game, 0).scores[1] == theirs);
    game.apply({CommandTypes::ENDTURN});
    CHECK(makeView(game, 0).scores[1] == theirs + 300);
    CHECK(makeView(game, 0).scoreHistory == game.scoreHistory);
}

TEST_CASE("a temple's level and next level-up are visible to everyone") {
    Game game = makeGame(bigMap());
    int tile = game.index(3, 3);
    game.players[0].stars = 100;
    game.players[0].techs.set(TechTypes::FREESPIRIT);
    game.placeBuilding(0, tile, ImprovementTypes::TEMPLE);
    auto rounds = [&](int n) {
        for (int i = 0; i < 2 * n; i++) {
            game.apply({CommandTypes::ENDTURN});
        }
    };
    for (int player : {0, 1}) {
        PlayerView::TileView t = makeView(game, player).tiles[tile];
        CHECK(t.level == 1);
        CHECK(t.turnsToLevelUp == 2);
    }
    rounds(3);
    CHECK(makeView(game, 1).tiles[tile].level == 2);
    CHECK(makeView(game, 1).tiles[tile].turnsToLevelUp == 1);
    rounds(20);
    CHECK(makeView(game, 1).tiles[tile].level == 5);
    CHECK(makeView(game, 1).tiles[tile].turnsToLevelUp == 0);
}

TEST_CASE("a captured temple keeps its level until its new owner's turn starts (game)") {
    // player 1's temple built in its turn 1; player 0 takes it in turn 2,
    // before player 1's turn 2 would have levelled it, so it stays at 1
    Game game = makeGame(fieldMap({"4 4 FV"}));
    clearUnits(game);
    int village = game.index(4, 4);
    int city = game.foundCity(village, 1);
    (void)city;
    int temple = game.index(4, 5);
    game.apply({CommandTypes::ENDTURN});
    game.players[1].stars = 100;
    game.players[1].techs.set(TechTypes::FREESPIRIT);
    game.placeBuilding(1, temple, ImprovementTypes::TEMPLE);
    REQUIRE(game.tileOwner(temple) == 1);
    int built = game.tiles[temple].builtTurn;
    game.apply({CommandTypes::ENDTURN});
    game.apply({CommandTypes::ENDTURN});
    game.apply({CommandTypes::ENDTURN});
    REQUIRE(game.turn == built + 2);
    REQUIRE(game.currentPlayer == 0);
    addUnit(game, 0, UnitTypes::WARRIOR, 4, 4);
    game.apply({CommandTypes::CAPTURE, village});
    REQUIRE(game.tileOwner(temple) == 0);
    CHECK(game.templeLevel(temple) == 1);
    game.settings.rulesVersion = RuleVersions::TEMPLE_LEVEL_KEPT - 1;
    CHECK(game.templeLevel(temple) == 2);
}

TEST_CASE("a player knows where their units have stood, and when they were attacked") {
    Game game = makeGame(fieldMap());
    int capital = game.index(1, 1);
    PlayerView view = makeView(game, 0);
    CHECK(view.firstOccupied[capital] == 0);
    CHECK(view.firstOccupied[game.index(6, 6)] == -1);
    CHECK(view.attackedOnTurns.empty());

    clearUnits(game);
    int warrior = addUnit(game, 0, UnitTypes::WARRIOR, 3, 3);
    game.apply({MOVE, game.index(3, 3), game.index(4, 4)});
    CHECK(makeView(game, 0).firstOccupied[game.index(4, 4)] == 0);
    CHECK(makeView(game, 1).firstOccupied[game.index(4, 4)] == -1);

    // player 1 attacks it on their turn 0
    game.apply({CommandTypes::ENDTURN});
    int theirs = addUnit(game, 1, UnitTypes::WARRIOR, 5, 5);
    game.apply({CommandTypes::ATTACK, game.units[theirs].tile,
                game.units[warrior].tile});
    CHECK(makeView(game, 0).attackedOnTurns == std::vector<int>{0});
    CHECK(makeView(game, 1).attackedOnTurns.empty());
}

TEST_CASE("within a turn, a tribe is met only by exploring a tile that shows it (game)") {
    Game game = makeFogGame(bigMap());
    clearUnits(game);
    // a tile player 0 has explored, with player 1's unit arriving on it
    int t = game.index(5, 5);
    game.reveal(0, t);
    REQUIRE_FALSE(game.players[0].hasMet(1));
    addUnit(game, 1, UnitTypes::WARRIOR, 5, 5);
    int mover = addUnit(game, 0, UnitTypes::WARRIOR, 3, 5);
    game.reveal(0, game.index(4, 5));
    game.apply({CommandTypes::MOVE, game.index(3, 5), game.index(4, 5)});
    CHECK_FALSE(game.players[0].hasMet(1));
    // the next turn's start looks over everything explored
    game.apply({CommandTypes::ENDTURN});
    game.apply({CommandTypes::ENDTURN});
    CHECK(game.players[0].hasMet(1));
    (void)mover;
}

TEST_CASE("a converted unit's score goes to its new owner (game)") {
    Game game = makeGame(bigMap());
    clearUnits(game);
    game.players[0].techs.set(TechTypes::PHILOSOPHY);
    addUnit(game, 0, UnitTypes::MINDBENDER, 5, 5);
    addUnit(game, 1, UnitTypes::WARRIOR, 6, 5);
    int mine = game.score(0), theirs = game.score(1);
    game.apply({CommandTypes::ATTACK, game.index(5, 5), game.index(6, 5)});
    REQUIRE(game.unitAt(game.index(6, 5))->owner == 0);
    int worth = Rules::unitScore(unitInfo(UnitTypes::WARRIOR).cost);
    CHECK(game.score(0) == mine + worth);
    CHECK(game.score(1) == theirs - worth);
    // facing each other: the converter east, the converted west
    CHECK(game.unitAt(game.index(5, 5))->facing == 5);
    CHECK(game.unitAt(game.index(6, 5))->facing == 1);
}

TEST_CASE("a banned tech can't be researched, nor what's beyond it, nor come from a ruin") {
    Game game = makeGame(bigMap({"5 5 FR"}));
    clearUnits(game);
    int unit = addUnit(game, 0, UnitTypes::WARRIOR, 5, 5);
    game.players[0].stars = 100;
    using namespace TechTypes;
    const TechType archery = unitInfo(UnitTypes::ARCHER).tech;
    const TechType parent = techData[archery].parent;
    REQUIRE(!game.players[0].hasTech(archery));
    auto researchable = [&](TechType t) {
        const std::vector<Command> legal = game.legalCommands();
        return std::find(legal.begin(), legal.end(), Command{CommandTypes::RESEARCH, -1, -1, t}) !=
               legal.end();
    };
    if (game.players[0].hasTech(parent)) {
        CHECK(researchable(archery));
    }
    // banning the parent leaves the whole branch out of reach
    game.settings.bannedTechs = {TechSet{}.set(parent), TechSet{}};
    CHECK_FALSE(game.canResearch(0, parent));
    CHECK_FALSE(researchable(parent));
    game.players[0].techs.set(parent);
    CHECK(game.canResearch(0, archery));
    game.settings.bannedTechs[0].set(archery);
    CHECK_FALSE(researchable(archery));
    CHECK_FALSE(game.isLegal({CommandTypes::RESEARCH, -1, -1, archery}));
    // the other player's research is untouched
    CHECK(game.settings.bannedTechs[1].none());
    // a ruin gives only what may be researched: everything banned but one
    TechSet all;
    all.set();
    TechType open = FISHING;
    REQUIRE(!game.players[0].hasTech(open));
    game.settings.bannedTechs[0] = all.reset(open);
    game.giveRuinReward(unit, Game::RUIN_TECH);
    CHECK(game.players[0].hasTech(open));
    // and with nothing left to research, no tech reward at all
    game.settings.bannedTechs[0].set();
    auto rewards = game.ruinRewards(unit);
    CHECK(std::find(rewards.begin(), rewards.end(), Game::RUIN_TECH) == rewards.end());
}

