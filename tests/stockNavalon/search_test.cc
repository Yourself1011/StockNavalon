#include "doctest/doctest.h"
#include "helpers.h"
#include "search.h"
#include "view.h"
#include <stdexcept>

using namespace CommandTypes;

namespace {
// An 8x8 field map, capitals at (1,1) and (6,6), everything explored.
// Without stars there's no research or training, so the player's turn is
// narrow enough for the score evaluator to see the opponent's reply: with
// uniform priors, a wide turn spreads the simulations within it, and lines
// that haven't ended their turn can't see a loss coming (the trained value
// head is what will).
Game emptyGame() {
    Game game = makeGame(fieldMap());
    clearUnits(game);
    for (Player &p : game.players) {
        p.stars = 0;
    }
    return game;
}

SearchResult searchFor(const Game &game, int horizon, std::uint64_t seed = 1) {
    ScoreEvaluator evaluator;
    SearchConfig config{.simulations = 300, .samples = 2, .horizon = horizon};
    return search(game, priorBeliefs(makeView(game, game.currentPlayer)),
                  evaluator, config, seed);
}

double valueOf(const SearchResult &r, CommandType type) {
    for (std::size_t i = 0; i < r.moves.size(); i++) {
        if (r.moves[i].type == type) {
            return r.values[i];
        }
    }
    return -2;
}

Command best(const SearchResult &r) {
    std::mt19937_64 rng(0);
    return r.choose(0, rng);
}
} // namespace

TEST_CASE("the search takes a win on the spot") {
    Game game = emptyGame();
    addUnit(game, 0, UnitTypes::WARRIOR, 6, 6);
    REQUIRE(hasCommand(game, {CAPTURE, game.index(6, 6)}));
    for (int horizon : {0, 1}) {
        SearchResult r = searchFor(game, horizon);
        CHECK(best(r).type == CAPTURE);
        CHECK(valueOf(r, CAPTURE) == doctest::Approx(1));
    }
}

TEST_CASE("looking into the opponent's turn sees a loss coming") {
    // their warrior stands on the player's capital, and nothing can stop it
    // capturing next turn
    Game game = emptyGame();
    addUnit(game, 1, UnitTypes::WARRIOR, 1, 1);
    SearchResult own = searchFor(game, 0), ahead = searchFor(game, 1);
    // the player's own turn alone can't see it
    CHECK(valueOf(own, ENDTURN) > -0.5);
    // a turn further, every line ends in the capture
    for (double v : ahead.values) {
        CHECK(v < -0.5);
    }
}

TEST_CASE("looking into the opponent's turn finds the move that stops the loss") {
    Game game = emptyGame();
    int intruder = addUnit(game, 1, UnitTypes::WARRIOR, 1, 1);
    game.units[intruder].hp = 10;
    addUnit(game, 0, UnitTypes::WARRIOR, 2, 2);
    REQUIRE(hasCommand(game, {ATTACK, game.index(2, 2), game.index(1, 1)}));
    SearchResult r = searchFor(game, 1);
    Command chosen = best(r);
    CHECK(chosen.type == ATTACK);
    CHECK(valueOf(r, ATTACK) > valueOf(r, ENDTURN));
}

TEST_CASE("search bookkeeping") {
    Game game = emptyGame();
    addUnit(game, 0, UnitTypes::WARRIOR, 3, 3);
    addUnit(game, 1, UnitTypes::WARRIOR, 5, 5);
    SearchResult a = searchFor(game, 1, 7), b = searchFor(game, 1, 7);
    int visits = 0;
    for (int v : a.visits) {
        visits += v;
    }
    CHECK(a.samples == 2);
    // the first simulation of each tree evaluates its root
    CHECK(visits == 2 * (300 - 1));
    CHECK(a.moves == b.moves);
    CHECK(a.visits == b.visits);
}

TEST_CASE("first-play urgency: in a position that looks lost, the search stays with what it knows") {
    // a network that likes one move and thinks every position is lost
    struct Gloomy : Evaluator {
        void evaluate(const std::vector<EvalRequest> &requests,
                      std::vector<Evaluation> &results) override {
            results.resize(requests.size());
            for (std::size_t i = 0; i < requests.size(); i++) {
                std::size_t n = requests[i].moves ? requests[i].moves->size() : 0;
                results[i].priors.assign(n, n > 1 ? 0.5f / (n - 1) : 1.0f);
                if (n > 1) {
                    results[i].priors[0] = 0.5f;
                }
                results[i].value = -0.6f;
            }
        }
    } network;
    Game game = makeGame(bigMap());
    game.players[0].stars = 30;
    REQUIRE(game.legalCommands().size() > 10);
    struct Spread {
        double favourite;
        int tried;
    };
    auto spread = [&](bool urgency) {
        SearchConfig config{.simulations = 200, .samples = 1,
                            .firstPlayUrgency = urgency, .horizon = 0};
        // (the mover's view at End Turn: this network's -0.6 for the
        // opponent there, as tuned; from the searcher's view it's -0.6 too)
        config.searcherValues = false;
        SearchResult r = search(game, priorBeliefs(makeView(game, 0)), network, config, 3);
        int total = 0, tried = 0;
        for (int v : r.visits) {
            total += v;
            tried += v > 0;
        }
        return Spread{static_cast<double>(r.visits[0]) / total, tried};
    };
    // untried moves count a little below the position's value, so the
    // favourite keeps its share of the visits; counted optimistically (as 0
    // used to), the untried moves beat it until each had its turn, and it
    // ended up with hardly any (4% against 30% here)
    Spread urgent = spread(true), optimistic = spread(false);
    MESSAGE("favourite's share " << urgent.favourite << " against " << optimistic.favourite
                                 << ", moves tried " << urgent.tried << " against "
                                 << optimistic.tried);
    CHECK(urgent.favourite > optimistic.favourite + 0.1);
}

TEST_CASE("tree reuse continues from the played move's subtree, within the budget") {
    Game game = makeGame(bigMap());
    game.players[0].stars = 30;
    ScoreEvaluator evaluator;
    SearchConfig config{.simulations = 120, .samples = 1, .horizon = 1,
                        .fullInformation = true};
    BatchedSearch search({&game}, {Beliefs{}}, config, 5);
    run(search, evaluator);
    SearchResult first = search.result(0);
    // the most visited move that keeps it the player's turn
    int best = -1;
    for (std::size_t i = 0; i < first.moves.size(); i++) {
        if (first.moves[i].type != CommandTypes::ENDTURN &&
            (best < 0 || first.visits[i] > first.visits[best])) {
            best = static_cast<int>(i);
        }
    }
    REQUIRE(best >= 0);
    REQUIRE(first.visits[best] > 1);
    Command played = first.moves[best];
    // a move never explored, or the end of the turn, can't be continued from
    {
        BatchedSearch other({&game}, {Beliefs{}}, config, 5);
        run(other, evaluator);
        CHECK_FALSE(other.reuse({CommandTypes::ENDTURN}, config));
    }
    REQUIRE(search.reuse(played, config));
    Game after = game;
    after.apply(played);
    CHECK(search.rootGame(0).currentPlayer == after.currentPlayer);
    // the kept visits are there before any new simulation
    SearchResult kept = search.result(0);
    int keptVisits = 0;
    for (int v : kept.visits) {
        keptVisits += v;
    }
    CHECK(keptVisits == first.visits[best] - 1);
    // and the search finishes at the same budget, counting them
    run(search, evaluator);
    SearchResult second = search.result(0);
    int total = 0;
    for (int v : second.visits) {
        total += v;
    }
    CHECK(total == config.simulations - 1);
}

TEST_CASE("the CLI bot asks for its beliefs once a turn when told to") {
    // the score evaluator, answering belief requests with the prior
    struct Asking : Evaluator {
        ScoreEvaluator score;
        int asked = 0;
        void evaluate(const std::vector<EvalRequest> &requests,
                      std::vector<Evaluation> &results) override {
            std::vector<EvalRequest> rest;
            for (const EvalRequest &r : requests) {
                if (r.wantsBeliefs) {
                    CHECK(r.moves == nullptr);
                    asked++;
                } else {
                    rest.push_back(r);
                }
            }
            score.evaluate(rest, results);
            for (std::size_t i = 0; i < requests.size(); i++) {
                if (requests[i].wantsBeliefs) {
                    Evaluation e;
                    e.beliefs = priorBeliefs(makeView(*requests[i].game, requests[i].player));
                    results.insert(results.begin() + static_cast<std::ptrdiff_t>(i), e);
                }
            }
        }
    };
    SearchConfig config{.simulations = 20, .samples = 1};
    for (bool network : {false, true}) {
        CAPTURE(network);
        Game game = makeGame(fieldMap());
        Asking evaluator;
        std::mt19937_64 rng(3);
        for (int turn = 0; turn < 4; turn++) {
            float value = 5;
            REQUIRE(!playTurn(game, evaluator, config, rng, network, &value).empty());
            // the last search's value, for the CLI to show
            CHECK(std::abs(value) <= 1);
        }
        CHECK(evaluator.asked == (network ? 4 : 0));
    }
}

TEST_CASE("Gumbel search spends its budget on its candidates, halving them, and plays the last one") {
    // a network with uneven priors, so the candidates aren't a tie
    struct Leaning : Evaluator {
        void evaluate(const std::vector<EvalRequest> &requests,
                      std::vector<Evaluation> &results) override {
            results.resize(requests.size());
            for (std::size_t i = 0; i < requests.size(); i++) {
                std::size_t n = requests[i].moves ? requests[i].moves->size() : 0;
                results[i].priors.resize(n);
                double sum = 0;
                for (std::size_t a = 0; a < n; a++) {
                    sum += results[i].priors[a] = 1.0f / static_cast<float>(a + 1);
                }
                for (float &p : results[i].priors) {
                    p = static_cast<float>(p / sum);
                }
                results[i].value = 0.1f;
            }
        }
    } network;
    Game game = makeGame(bigMap());
    game.players[0].stars = 30;
    REQUIRE(game.legalCommands().size() > 10);
    for (bool noise : {false, true}) {
        CAPTURE(noise);
        SearchConfig config{.simulations = 64, .samples = 1, .horizon = 0,
                            .rootNoise = noise, .gumbel = true, .gumbelCandidates = 8};
        SearchResult r = search(game, priorBeliefs(makeView(game, 0)), network, config, 3);
        int total = 0, tried = 0, most = 0;
        for (int v : r.visits) {
            total += v;
            tried += v > 0;
            most = std::max(most, v);
        }
        CHECK(total == config.simulations - 1);
        CHECK(tried == 8);
        // the last one standing had the most visits, and is played
        REQUIRE(r.chosen >= 0);
        CHECK(r.visits[r.chosen] == most);
        std::mt19937_64 rng(0);
        CHECK(r.choose(1.0, rng) == r.moves[r.chosen]);
        // the policy target covers every move
        REQUIRE(r.policy.size() == r.moves.size());
        double sum = 0;
        for (double p : r.policy) {
            CHECK(p > 0);
            sum += p;
        }
        CHECK(sum == doctest::Approx(1));
        // the same seed, the same search
        SearchResult again = search(game, priorBeliefs(makeView(game, 0)), network, config, 3);
        CHECK(again.visits == r.visits);
        CHECK(again.chosen == r.chosen);
    }
    // without noise the candidates are the most likely moves
    SearchConfig config{.simulations = 64, .samples = 1, .horizon = 0,
                        .gumbel = true, .gumbelCandidates = 8};
    SearchResult r = search(game, priorBeliefs(makeView(game, 0)), network, config, 3);
    for (std::size_t a = 0; a < r.visits.size(); a++) {
        CHECK((r.visits[a] > 0) == (a < 8));
    }
}

TEST_CASE("Gumbel search takes a win on the spot, and its policy target says so") {
    Game game = emptyGame();
    addUnit(game, 0, UnitTypes::WARRIOR, 6, 6);
    ScoreEvaluator evaluator;
    for (int simulations : {16, 64}) {
        CAPTURE(simulations);
        SearchConfig config{.simulations = simulations, .samples = 2, .horizon = 1,
                            .rootNoise = true, .gumbel = true};
        SearchResult r = search(game, priorBeliefs(makeView(game, 0)), evaluator, config, 1);
        CHECK(best(r).type == CAPTURE);
        // the priors are uniform; the improved policy puts the capture first
        int capture = static_cast<int>(
            std::find_if(r.moves.begin(), r.moves.end(),
                         [](const Command &c) { return c.type == CAPTURE; }) -
            r.moves.begin());
        REQUIRE(capture < static_cast<int>(r.moves.size()));
        CHECK(r.policy[capture] == *std::max_element(r.policy.begin(), r.policy.end()));
        CHECK(r.policy[capture] > 2.0 / static_cast<double>(r.moves.size()));
    }
}

TEST_CASE("a styled side still takes a win on the spot") {
    // its army all Warriors, the style's progress already full: every
    // position on the way is nudged up by the whole strength, and a win must
    // be too, or the search would rather not finish
    Game game = emptyGame();
    addUnit(game, 0, UnitTypes::WARRIOR, 6, 6);
    ScoreEvaluator evaluator;
    REQUIRE(styleProgress(game, 0, UnitTypes::WARRIOR) == doctest::Approx(1.0));
    for (bool gumbel : {false, true}) {
        CAPTURE(gumbel);
        SearchConfig config{.simulations = 64, .samples = 2, .horizon = 1,
                            .rootNoise = gumbel, .gumbel = gumbel};
        config.styleUnit = UnitTypes::WARRIOR;
        config.styleStrength = 2.0;
        SearchResult r = search(game, priorBeliefs(makeView(game, 0)), evaluator, config, 1);
        CHECK(best(r).type == CAPTURE);
    }
}

TEST_CASE("a game's decisions one after another reuse the trees when the move showed nothing new") {
    ScoreEvaluator evaluator;
    SearchConfig config{.simulations = 120, .samples = 1, .horizon = 1,
                        .fullInformation = true};
    auto bestMove = [](const SearchResult &r) {
        int best = -1;
        for (std::size_t i = 0; i < r.moves.size(); i++) {
            if (r.moves[i].type != CommandTypes::ENDTURN &&
                (best < 0 || r.visits[i] > r.visits[best])) {
                best = static_cast<int>(i);
            }
        }
        REQUIRE(best >= 0);
        return r.moves[best];
    };
    auto total = [](const SearchResult &r) {
        int n = 0;
        for (int v : r.visits) {
            n += v;
        }
        return n;
    };
    Game start = makeGame(bigMap());
    start.players[0].stars = 30;

    // the move played, and the game the same as the tree saw it: continued,
    // at the same budget
    Game game = start;
    DecisionSearch decisions;
    Command played = bestMove(decisions.decide(game, evaluator, config, false, 5));
    CHECK_FALSE(decisions.reused());
    decisions.played(played);
    game.apply(played);
    SearchResult second = decisions.decide(game, evaluator, config, false, 6);
    CHECK(decisions.reused());
    CHECK(total(second) == config.simulations - 1);

    // without the command played: a fresh search
    CHECK(total(decisions.decide(game, evaluator, config, false, 7)) > 0);
    CHECK_FALSE(decisions.reused());

    // something the tree didn't see (stars from nowhere, as a revealed ruin
    // might give): a fresh search
    {
        Game other = start;
        DecisionSearch d;
        Command move = bestMove(d.decide(other, evaluator, config, false, 5));
        d.played(move);
        other.apply(move);
        other.players[0].stars += 5;
        d.decide(other, evaluator, config, false, 6);
        CHECK_FALSE(d.reused());
    }

    // a forced plan's restricted root: never continued
    {
        Game other = start;
        DecisionSearch d;
        std::vector<Command> allowed{bestMove(d.decide(other, evaluator, config, false, 5))};
        Command move = bestMove(d.decide(other, evaluator, config, false, 6));
        allowed.push_back({CommandTypes::ENDTURN});
        d.decide(other, evaluator, config, false, 7, &allowed);
        CHECK_FALSE(d.reused());
        d.played(move);
        other.apply(move);
        d.decide(other, evaluator, config, false, 8);
        CHECK_FALSE(d.reused());
    }

    // after the turn ends: a fresh search for the next player
    {
        Game other = start;
        DecisionSearch d;
        d.decide(other, evaluator, config, false, 5);
        d.played({CommandTypes::ENDTURN});
        other.apply({CommandTypes::ENDTURN});
        d.decide(other, evaluator, config, false, 6);
        CHECK_FALSE(d.reused());
    }
}

TEST_CASE("a style's progress: the unit's tech path, then the share of the army") {
    Game game = makeGame(fieldMap());
    using namespace TechTypes;
    const UnitTypes::UnitType knight = UnitTypes::KNIGHT;
    // the starting Warrior, none of the path
    CHECK(styleProgress(game, 0, knight) == doctest::Approx(0.0));
    std::vector<TechType> path;
    for (TechType t = unitInfo(knight).tech; t != BASIC; t = techData[t].parent) {
        path.push_back(t);
    }
    REQUIRE(path.size() >= 2);
    game.players[0].techs.set(path.back());
    CHECK(styleProgress(game, 0, knight) == doctest::Approx(0.5 / path.size()));
    for (TechType t : path) {
        game.players[0].techs.set(t);
    }
    CHECK(styleProgress(game, 0, knight) == doctest::Approx(0.5));
    // a unit needing no tech has its path done
    CHECK(styleProgress(game, 1, UnitTypes::WARRIOR) == doctest::Approx(1.0));
}

TEST_CASE("an upgraded boat's style: the techs, a Port, then the boat") {
    Game game = makeGame(fieldMap());
    using namespace TechTypes;
    const UnitTypes::UnitType rammer = UnitTypes::RAMMER;
    REQUIRE(upgradedBoat(rammer));
    CHECK_FALSE(upgradedBoat(Rules::UPGRADABLE_BOAT));
    CHECK_FALSE(upgradedBoat(UnitTypes::KNIGHT));
    CHECK(styleProgress(game, 0, rammer) == doctest::Approx(0.0));
    // its path and the Port's, a third
    for (TechType t = unitInfo(rammer).tech; t != BASIC; t = techData[t].parent) {
        game.players[0].techs.set(t);
    }
    for (TechType t = improvementInfo(ImprovementTypes::PORT).tech; t != BASIC;
         t = techData[t].parent) {
        game.players[0].techs.set(t);
    }
    CHECK(styleProgress(game, 0, rammer) == doctest::Approx(1.0 / 3));
    // a Port in its territory, another third
    int port = -1;
    for (int t = 0; t < static_cast<int>(game.tiles.size()) && port < 0; t++) {
        if (game.tileOwner(t) == 0 && game.tiles[t].unit < 0) {
            port = t;
        }
    }
    REQUIRE(port >= 0);
    game.tiles[port].building = ImprovementTypes::PORT;
    CHECK(styleProgress(game, 0, rammer) == doctest::Approx(2.0 / 3));
    // the style's moves: the Port, the techs, the upgrade
    CHECK(advancesStyle({CommandTypes::BUILD, port, -1, ImprovementTypes::PORT}, rammer));
    CHECK(advancesStyle({CommandTypes::UPGRADE, port, -1, rammer}, rammer));
    CHECK_FALSE(advancesStyle({CommandTypes::UPGRADE, port, -1, UnitTypes::SCOUT}, rammer));
    CHECK_FALSE(advancesStyle({CommandTypes::BUILD, port, -1, ImprovementTypes::PORT},
                              UnitTypes::KNIGHT));
    CHECK(advancesStyle({CommandTypes::RESEARCH, -1, -1, improvementInfo(ImprovementTypes::PORT).tech},
                        rammer));
}

TEST_CASE("an expansion style tips the search toward a village, and leaves the values pure") {
    // a warrior of the player's beside a village
    Game game = makeGame(bigMap({"5 5 FV"}));
    clearUnits(game);
    const int village = game.index(5, 5), beside = game.index(4, 5);
    REQUIRE(game.tiles[village].building == ImprovementTypes::VILLAGE);
    addUnit(game, 0, UnitTypes::WARRIOR, 4, 5);
    const Command step{CommandTypes::MOVE, beside, village};
    REQUIRE(hasCommand(game, step));
    // the village's progress: half for standing on it
    StrategyTally tally(game);
    Game after = game;
    after.apply(step);
    CHECK(tally.progressNow(after, 0, StyleKinds::EXPANSION) >
          tally.progressNow(game, 0, StyleKinds::EXPANSION));
    ScoreEvaluator evaluator;
    auto stepShare = [&](double strength) {
        SearchConfig config{.simulations = 200, .samples = 1, .horizon = 1,
                            .fullInformation = true};
        config.styleKind = StyleKinds::EXPANSION;
        config.styleStrength = strength;
        SearchResult r = search(game, Beliefs{}, evaluator, config, 3);
        int steps = 0, total = 0;
        for (std::size_t i = 0; i < r.moves.size(); i++) {
            total += r.visits[i];
            steps += r.moves[i] == step ? r.visits[i] : 0;
            // the values stay chances of winning
            CHECK(r.values[i] >= -1.0);
            CHECK(r.values[i] <= 1.0);
        }
        return static_cast<double>(steps) / std::max(1, total);
    };
    double free = stepShare(0), styled = stepShare(1.0);
    MESSAGE("stepping onto the village: " << free << " of the visits without a style, "
                                          << styled << " with one");
    CHECK(styled > free);
}

TEST_CASE("a style tips the search toward its unit, and leaves the values pure") {
    Game game = makeGame(bigMap());
    // the capitals empty, so they can train
    clearUnits(game);
    using namespace TechTypes;
    // Chivalry and Archery owned, stars for either unit
    for (TechType t = unitInfo(UnitTypes::KNIGHT).tech; t != BASIC; t = techData[t].parent) {
        game.players[0].techs.set(t);
    }
    game.players[0].techs.set(unitInfo(UnitTypes::ARCHER).tech);
    game.players[0].stars = 20;
    ScoreEvaluator evaluator;
    auto knightShare = [&](double strength) {
        SearchConfig config{.simulations = 200, .samples = 1, .horizon = 1,
                            .fullInformation = true};
        config.styleUnit = UnitTypes::KNIGHT;
        config.styleStrength = strength;
        SearchResult r = search(game, Beliefs{}, evaluator, config, 3);
        int knights = 0, total = 0;
        for (std::size_t i = 0; i < r.moves.size(); i++) {
            total += r.visits[i];
            if (r.moves[i].type == CommandTypes::TRAIN && r.moves[i].arg == UnitTypes::KNIGHT) {
                knights += r.visits[i];
            }
            // the values stay chances of winning
            CHECK(r.values[i] >= -1.0);
            CHECK(r.values[i] <= 1.0);
        }
        return static_cast<double>(knights) / std::max(1, total);
    };
    double free = knightShare(0), styled = knightShare(1.0);
    MESSAGE("training a knight: " << free << " of the visits without a style, " << styled
                                  << " with one");
    CHECK(styled > free);
    CHECK(styled > 0.3);
}

TEST_CASE("Gumbel search continues a reused tree within the budget") {
    Game game = makeGame(bigMap());
    game.players[0].stars = 30;
    ScoreEvaluator evaluator;
    SearchConfig config{.simulations = 64, .samples = 1, .horizon = 1,
                        .rootNoise = true, .fullInformation = true, .gumbel = true};
    BatchedSearch search({&game}, {Beliefs{}}, config, 5);
    run(search, evaluator);
    SearchResult first = search.result(0);
    Command played = first.moves[first.chosen];
    if (played.type == CommandTypes::ENDTURN || first.visits[first.chosen] < 2) {
        return; // nothing to continue from with this seed
    }
    REQUIRE(search.reuse(played, config));
    run(search, evaluator);
    SearchResult second = search.result(0);
    int total = 0;
    for (int v : second.visits) {
        total += v;
    }
    CHECK(total == config.simulations - 1);
    CHECK(second.chosen >= 0);
}

TEST_CASE("a search without trees can't be reused") {
    // no determinized game: what a failed determinization leaves
    Game game = emptyGame();
    ScoreEvaluator evaluator;
    for (bool gumbel : {false, true}) {
        CAPTURE(gumbel);
        SearchConfig config{.simulations = 16, .samples = 0, .gumbel = gumbel};
        BatchedSearch search({&game}, {priorBeliefs(makeView(game, 0))}, config, 1);
        run(search, evaluator);
        CHECK(search.treeCount() == 0);
        // nothing to choose from is an error, not an empty result
        CHECK_THROWS_AS(search.result(0), std::runtime_error);
        CHECK_FALSE(search.reuse({CommandTypes::ENDTURN}, config));
    }
}

TEST_CASE("tie-breaks pick between equally valued moves, and reported values stay pure") {
    // a network that thinks every position is won at 0.8; one square, (2,2),
    // is better by the tie-break being tested
    struct Flat : Evaluator {
        bool scoreBreak;
        explicit Flat(bool score) : scoreBreak(score) {}
        void evaluate(const std::vector<EvalRequest> &requests,
                      std::vector<Evaluation> &results) override {
            results.resize(requests.size());
            for (std::size_t i = 0; i < requests.size(); i++) {
                const Game &g = *requests[i].game;
                std::size_t n = requests[i].moves ? requests[i].moves->size() : 0;
                results[i].priors.assign(n, n ? 1.0f / static_cast<float>(n) : 0.0f);
                // player 0 is winning, whoever's turn it is
                float side = requests[i].player == 0 ? 1.0f : -1.0f;
                results[i].value = 0.8f * side;
                const Unit *u = g.unitAt(g.index(2, 2));
                bool there = u && u->owner == 0;
                // ahead on score there, or closer to the end
                results[i].scoreLead = scoreBreak && there ? 0.5f * side : 0.0f;
                results[i].turnsLeft = !scoreBreak && there ? 0.2f : 1.0f;
            }
        }
    };
    Game game = emptyGame();
    addUnit(game, 0, UnitTypes::WARRIOR, 1, 1);
    REQUIRE(hasCommand(game, {MOVE, game.index(1, 1), game.index(2, 2)}));
    for (bool score : {true, false}) {
        CAPTURE(score);
        Flat network(score);
        for (bool gumbel : {false, true}) {
            CAPTURE(gumbel);
            SearchConfig config{.simulations = 120, .samples = 1, .horizon = 0,
                                .gumbel = gumbel, .gumbelCandidates = 32,
                                .scoreUtility = score ? 0.05 : 0.0,
                                .winSooner = score ? 0.0 : 0.05};
            SearchResult r = search(game, priorBeliefs(makeView(game, 0)), network, config, 2);
            Command chosen = best(r);
            CHECK(chosen.type == MOVE);
            CHECK(chosen.to == game.index(2, 2));
            // what's reported is the pure value
            for (std::size_t i = 0; i < r.moves.size(); i++) {
                if (r.visits[i]) {
                    CHECK(r.values[i] == doctest::Approx(0.8));
                }
            }
        }
    }
}

TEST_CASE("depth stats: a narrower search goes deeper") {
    // a network with a clear favourite at every node, so a low exploration
    // constant follows it down
    struct Peaked : Evaluator {
        void evaluate(const std::vector<EvalRequest> &requests,
                      std::vector<Evaluation> &results) override {
            results.resize(requests.size());
            for (std::size_t i = 0; i < requests.size(); i++) {
                std::size_t n = requests[i].moves ? requests[i].moves->size() : 0;
                results[i].priors.assign(n, n > 1 ? 0.3f / static_cast<float>(n - 1) : 1.0f);
                if (n > 1) {
                    results[i].priors[0] = 0.7f;
                }
                results[i].value = 0;
            }
        }
    } network;
    Game game = makeGame(bigMap());
    game.players[0].stars = 30;
    auto depth = [&](double exploration) {
        SearchConfig config{.simulations = 200, .samples = 1, .exploration = exploration};
        BatchedSearch search({&game}, {priorBeliefs(makeView(game, 0))}, config, 4);
        run(search, network);
        BatchedSearch::DepthStats d = search.takeDepthStats();
        CHECK(d.simulations == config.simulations);
        // taken: the next read starts from zero
        CHECK(search.takeDepthStats().simulations == 0);
        return static_cast<double>(d.depth) / d.simulations;
    };
    double wide = depth(3.0), narrow = depth(0.3);
    MESSAGE("mean depth " << wide << " wide, " << narrow << " narrow");
    CHECK(narrow > wide);
}

TEST_CASE("exploration candidates find a move the policy has all but ruled out") {
    // a winning capture the network rates at almost nothing
    struct Blind : Evaluator {
        void evaluate(const std::vector<EvalRequest> &requests,
                      std::vector<Evaluation> &results) override {
            results.resize(requests.size());
            for (std::size_t i = 0; i < requests.size(); i++) {
                const EvalRequest &r = requests[i];
                std::size_t n = r.moves ? r.moves->size() : 0;
                results[i].priors.assign(n, 1.0f);
                for (std::size_t a = 0; a < n; a++) {
                    if ((*r.moves)[a].type == CAPTURE) {
                        results[i].priors[a] = 1e-7f;
                    }
                }
                float sum = 0;
                for (float p : results[i].priors) {
                    sum += p;
                }
                for (float &p : results[i].priors) {
                    p /= sum;
                }
                const Game &g = *r.game;
                results[i].value = g.gameOver() ? (g.winner == r.player ? 1.0f : -1.0f) : 0.0f;
            }
        }
    } network;
    Game game = emptyGame();
    addUnit(game, 0, UnitTypes::WARRIOR, 6, 6);
    REQUIRE(hasCommand(game, {CAPTURE, game.index(6, 6)}));
    int found = 0, without = 0;
    for (std::uint64_t seed = 1; seed <= 12; seed++) {
        for (int explore : {0, 2}) {
            SearchConfig config{.simulations = 32, .samples = 1, .horizon = 0,
                                .rootNoise = true, .gumbel = true, .gumbelCandidates = 4,
                                .exploreCandidates = explore};
            SearchResult r = search(game, priorBeliefs(makeView(game, 0)), network, config, seed);
            bool captured = best(r).type == CAPTURE;
            (explore ? found : without) += captured;
            // the policy target keeps the network's real logits: a captured
            // win raises it, but it's still a target, not a ban lifted by fiat
            for (std::size_t i = 0; i < r.moves.size(); i++) {
                CHECK(r.policy[i] >= 0);
            }
        }
    }
    MESSAGE("capture played in " << found << " of 12 searches with exploration, " << without
                                 << " without");
    CHECK(without == 0);
    CHECK(found > 0);
}

namespace {
// the score evaluator, with a policy that knows to capture: what sampled
// turns rely on (with uniform priors a turn's capture is down to chance)
class CapturingEvaluator : public Evaluator {
  public:
    void evaluate(const std::vector<EvalRequest> &requests,
                  std::vector<Evaluation> &results) override {
        score.evaluate(requests, results);
        for (std::size_t i = 0; i < requests.size(); i++) {
            if (!requests[i].moves) {
                continue;
            }
            std::vector<float> &p = results[i].priors;
            float sum = 0;
            for (std::size_t a = 0; a < p.size(); a++) {
                p[a] = (*requests[i].moves)[a].type == CAPTURE ? 20.0f : 1.0f;
                sum += p[a];
            }
            for (float &x : p) {
                x /= sum;
            }
        }
    }

  private:
    ScoreEvaluator score;
};

SearchConfig turnSearchConfig(int commandVisits) {
    SearchConfig config{.simulations = 300, .samples = 1, .horizon = 3,
                        .fullInformation = true};
    config.turnSearch = true;
    config.commandVisits = commandVisits;
    return config;
}
} // namespace

TEST_CASE("turn search sees a win that only comes in the player's next turn") {
    // the player's warrior next to the enemy's empty capital: step on now,
    // capture next turn (a unit must start its turn there)
    Game game = emptyGame();
    addUnit(game, 0, UnitTypes::WARRIOR, 5, 5);
    Command step{MOVE, game.index(5, 5), game.index(6, 6)};
    REQUIRE(hasCommand(game, step));
    CapturingEvaluator evaluator;
    for (int commandVisits : {0, 4, 1000}) {
      for (bool ends : {false, true}) {
        CAPTURE(commandVisits);
        CAPTURE(ends);
        SearchConfig config = turnSearchConfig(commandVisits);
        config.turnEnds = ends;
        SearchResult r = search(game, Beliefs{}, evaluator, config, 3);
        CHECK(best(r) == step);
        double stepValue = -2;
        for (std::size_t i = 0; i < r.moves.size(); i++) {
            if (r.moves[i] == step) {
                stepValue = r.values[i];
            }
        }
        CHECK(stepValue > 0.5);
      }
    }
}

TEST_CASE("with end-of-turn options, more lines go on into the opponent's turn, within budget") {
    Game game = makeGame(bigMap());
    game.players[0].stars = 30;
    ScoreEvaluator evaluator;
    double meanTurns[2];
    for (int k = 0; k < 2; k++) {
        // (options come into play at nodes past commandVisits: at this
        // budget, only a low threshold gets there)
        SearchConfig config = turnSearchConfig(2);
        config.simulations = 300;
        config.gumbel = true;
        config.countEvaluations = true;
        config.replies = SearchConfig::Replies::LIKELY_FIRST;
        config.turnEnds = k == 1;
        BatchedSearch s({&game}, {Beliefs{}}, config, 11);
        run(s, evaluator);
        BatchedSearch::DepthStats d = s.takeDepthStats();
        REQUIRE(d.simulations > 0);
        meanTurns[k] = static_cast<double>(d.turns) / d.simulations;
        CHECK(d.evaluations >= config.simulations);
        CHECK(d.evaluations < config.simulations + config.maxTurnCommands);
        SearchResult r = s.result(0);
        REQUIRE(r.chosen >= 0);
        for (std::size_t i = 0; i < r.moves.size(); i++) {
            if (r.visits[i]) {
                CHECK(std::abs(r.backed[i]) <= 1.0 + 1e-6);
            }
        }
    }
    // (1.02 without, 1.55 with, when written)
    CHECK(meanTurns[1] > meanTurns[0] + 0.2);
}

TEST_CASE("turn search: lines reach further turns, within an evaluation budget") {
    Game game = makeGame(bigMap());
    game.players[0].stars = 30;
    ScoreEvaluator evaluator;
    SearchConfig base{.simulations = 400, .samples = 1, .horizon = 3, .fullInformation = true,
                      .gumbel = true};
    base.countEvaluations = true;
    SearchConfig turns = base;
    turns.turnSearch = true;
    turns.commandVisits = 4;
    double meanTurns[2];
    for (int k = 0; k < 2; k++) {
        BatchedSearch s({&game}, {Beliefs{}}, k ? turns : base, 9);
        run(s, evaluator);
        BatchedSearch::DepthStats d = s.takeDepthStats();
        REQUIRE(d.simulations > 0);
        meanTurns[k] = static_cast<double>(d.turns) / d.simulations;
        // the budget is in evaluations: a turn being sampled may finish past it
        CHECK(d.evaluations >= base.simulations);
        CHECK(d.evaluations < base.simulations + base.maxTurnCommands);
        SearchResult r = s.result(0);
        CHECK_FALSE(r.moves.empty());
    }
    // on average far more turns ahead (here about 0.04 against 0.7: every
    // node's first visit is still its own evaluation, in the player's turn)
    CHECK(meanTurns[0] < 0.2);
    CHECK(meanTurns[1] > 0.5);
}

TEST_CASE("turn search: tree reuse keeps the policy's lines below the played move as visits of its moves") {
    Game game = makeGame(bigMap());
    game.players[0].stars = 30;
    ScoreEvaluator evaluator;
    SearchConfig config = turnSearchConfig(2);
    config.simulations = 150;
    BatchedSearch search({&game}, {Beliefs{}}, config, 4);
    run(search, evaluator);
    SearchResult first = search.result(0);
    int best = -1;
    for (std::size_t i = 0; i < first.moves.size(); i++) {
        if (first.moves[i].type != ENDTURN &&
            (best < 0 || first.visits[i] > first.visits[best])) {
            best = static_cast<int>(i);
        }
    }
    REQUIRE(best >= 0);
    REQUIRE(first.visits[best] > 3);
    REQUIRE(search.reuse(first.moves[best], config));
    // every line through the played move went on within the turn, its first
    // ones picked by the policy: all of them are visits of the new root's
    // moves, none lost when it went over to PUCT
    SearchResult kept = search.result(0);
    int total = 0;
    for (int v : kept.visits) {
        total += v;
    }
    CHECK(total == first.visits[best]);
    run(search, evaluator);
    SearchResult second = search.result(0);
    total = 0;
    for (int v : second.visits) {
        total += v;
    }
    CHECK(total == config.simulations - 1);
}

TEST_CASE("a budget in evaluations ends even when every line ends in a known result") {
    // a capture that wins on the spot: once found, simulations down it need
    // no evaluation, so they must still count against the budget
    Game game = emptyGame();
    addUnit(game, 0, UnitTypes::WARRIOR, 6, 6);
    ScoreEvaluator evaluator;
    for (bool turns : {false, true}) {
        SearchConfig config{.simulations = 300, .samples = 1, .horizon = 3,
                            .fullInformation = true, .gumbel = true};
        config.countEvaluations = true;
        config.turnSearch = turns;
        SearchResult r = search(game, Beliefs{}, evaluator, config, 2);
        CHECK(best(r).type == CAPTURE);
    }
}

TEST_CASE("the regularized policy: the prior with no evidence, the best move with plenty") {
    std::vector<double> prior{0.5, 0.3, 0.2}, q{0.0, 0.5, -0.5};
    auto sum = [](const std::vector<double> &p) {
        double s = 0;
        for (double x : p) {
            s += x;
        }
        return s;
    };
    for (double lambda : {0.01, 0.1, 1.0, 10.0}) {
        CAPTURE(lambda);
        std::vector<double> p = regularizedPolicy(prior, q, lambda);
        CHECK(sum(p) == doctest::Approx(1));
        // better moves gain against the prior, worse ones lose
        CHECK(p[1] / prior[1] > p[0] / prior[0]);
        CHECK(p[0] / prior[0] > p[2] / prior[2]);
    }
    // equal values leave the prior as it is
    std::vector<double> even = regularizedPolicy(prior, {0.2, 0.2, 0.2}, 0.3);
    for (std::size_t a = 0; a < prior.size(); a++) {
        CHECK(even[a] == doctest::Approx(prior[a]));
    }
    // a large lambda (little evidence) stays near the prior; a small one
    // (much evidence) goes to the best move
    CHECK(regularizedPolicy(prior, q, 1000)[0] == doctest::Approx(0.5).epsilon(0.01));
    CHECK(regularizedPolicy(prior, q, 0.001)[1] > 0.99);
    // moves without prior get nothing
    CHECK(regularizedPolicy({1.0, 0.0}, {0.0, 1.0}, 0.5)[1] == 0);
}

TEST_CASE("backing up by the regularized policy leans toward the opponent's best reply") {
    // their warrior on the player's capital: of the opponent's replies, the
    // capture ends the game and the rest do nothing. With few simulations the
    // mean still counts the harmless replies; the regularized policy's value
    // is already close to the loss. (With many, it's regularized toward the
    // even prior and ends a little above the mean: here at 20 simulations
    // -0.76 against -0.54; at 160, -0.90 against -0.94.)
    Game game = emptyGame();
    addUnit(game, 1, UnitTypes::WARRIOR, 1, 1);
    ScoreEvaluator evaluator;
    double backed[3];
    int k = 0;
    for (SearchConfig::Backup backup : {SearchConfig::Backup::MEAN, SearchConfig::Backup::PBAR,
                                        SearchConfig::Backup::PBAR_OPPONENT}) {
        SearchConfig config{.simulations = 20, .samples = 1, .horizon = 1,
                            .fullInformation = true};
        config.backup = backup;
        SearchResult r = search(game, Beliefs{}, evaluator, config, 5);
        REQUIRE(r.moves.size() == r.backed.size());
        double value = -2;
        for (std::size_t i = 0; i < r.moves.size(); i++) {
            if (r.moves[i].type == ENDTURN) {
                value = r.backed[i];
                // the reported value stays the mean
                if (backup == SearchConfig::Backup::MEAN) {
                    CHECK(r.backed[i] == doctest::Approx(r.values[i]));
                }
            }
        }
        REQUIRE(value > -2);
        backed[k++] = value;
    }
    CHECK(backed[0] > -0.9);
    CHECK(backed[1] < backed[0] - 0.1);
    CHECK(backed[2] < backed[0] - 0.1);
}

TEST_CASE("the policy's turns: the most likely first, then distinct deviations from it") {
    // their warrior on the player's capital, the capture by far the likeliest
    // command: the most likely reply is the capture alone
    Game game = emptyGame();
    addUnit(game, 1, UnitTypes::WARRIOR, 1, 1);
    CapturingEvaluator evaluator;
    Command end{ENDTURN};
    for (SearchConfig::Replies replies :
         {SearchConfig::Replies::LIKELY_FIRST, SearchConfig::Replies::DISCREPANCY}) {
        CAPTURE(static_cast<int>(replies));
        // the policy picking every command below the root
        SearchConfig config = turnSearchConfig(1000);
        config.simulations = 40;
        config.replies = replies;
        BatchedSearch s({&game}, {Beliefs{}}, config, 3);
        run(s, evaluator);
        std::vector<std::vector<Command>> drawn = s.turns(0, end);
        REQUIRE(drawn.size() >= 3);
        CHECK(drawn[0] == std::vector<Command>{{CAPTURE, game.index(1, 1)}});
        if (replies == SearchConfig::Replies::DISCREPANCY) {
            // every one different, each leaving the capture for another first
            // command (the only step the capture turn has)
            for (std::size_t i = 1; i < drawn.size(); i++) {
                CHECK(drawn[i].front().type != CAPTURE);
                for (std::size_t j = 0; j < i; j++) {
                    CHECK(drawn[i] != drawn[j]);
                }
            }
        }
    }
}

TEST_CASE("turn search treats both sides alike: the opponent's well-visited reply goes command by command") {
    // their warrior on the player's capital, every command equally likely:
    // the policy alone mostly misses the capture, PUCT over the opponent's
    // commands finds it, as it would the player's own
    Game game = emptyGame();
    addUnit(game, 1, UnitTypes::WARRIOR, 1, 1);
    ScoreEvaluator evaluator;
    double value[2];
    int k = 0;
    for (int commandVisits : {1000, 2}) {
        CAPTURE(commandVisits);
        SearchConfig config = turnSearchConfig(commandVisits);
        config.simulations = 200;
        config.horizon = 1;
        SearchResult r = search(game, Beliefs{}, evaluator, config, 5);
        value[k++] = valueOf(r, ENDTURN);
    }
    MESSAGE("End Turn's value: " << value[0] << " with the policy only, " << value[1]
                                 << " going over to PUCT");
    CHECK(value[0] > -0.6);
    CHECK(value[1] < -0.8);
}

TEST_CASE("every way of drawing replies and backing up stays within budget, and reuses its trees") {
    Game game = makeGame(bigMap());
    game.players[0].stars = 30;
    ScoreEvaluator evaluator;
    for (SearchConfig::Replies replies :
         {SearchConfig::Replies::SAMPLED, SearchConfig::Replies::LIKELY_FIRST,
          SearchConfig::Replies::DISCREPANCY}) {
        for (SearchConfig::Backup backup :
             {SearchConfig::Backup::MEAN, SearchConfig::Backup::PBAR,
              SearchConfig::Backup::PBAR_OPPONENT}) {
          for (bool ends : {false, true}) {
            CAPTURE(static_cast<int>(replies));
            CAPTURE(static_cast<int>(backup));
            CAPTURE(ends);
            // (options need nodes past commandVisits: a low one at this budget)
            SearchConfig config = turnSearchConfig(ends ? 2 : 4);
            config.turnEnds = ends;
            config.simulations = 200;
            config.gumbel = true;
            config.countEvaluations = true;
            config.replies = replies;
            config.backup = backup;
            BatchedSearch s({&game}, {Beliefs{}}, config, 7);
            run(s, evaluator);
            BatchedSearch::DepthStats d = s.takeDepthStats();
            CHECK(d.evaluations >= config.simulations);
            CHECK(d.evaluations < config.simulations + config.maxTurnCommands);
            CHECK(d.reachedOpponent > 0);
            SearchResult r = s.result(0);
            REQUIRE(r.chosen >= 0);
            for (std::size_t i = 0; i < r.moves.size(); i++) {
                if (r.visits[i]) {
                    CHECK(std::abs(r.backed[i]) <= 1.0 + 1e-6);
                }
            }
            if (r.moves[r.chosen].type != ENDTURN) {
                CHECK(s.reuse(r.moves[r.chosen], config));
                run(s, evaluator);
                CHECK_FALSE(s.result(0).moves.empty());
            }
          }
        }
    }
}

TEST_CASE("with transpositions, a position reached in another order is one node, and the search goes deeper") {
    // four warriors that can each move: their moves commute, so the turn's
    // positions are reached in many orders
    Game game = emptyGame();
    for (auto [x, y] : std::vector<std::pair<int, int>>{{1, 3}, {3, 1}, {3, 3}, {2, 5}}) {
        addUnit(game, 0, UnitTypes::WARRIOR, x, y);
    }
    ScoreEvaluator evaluator;
    EncodingConfig encoding;
    Beliefs beliefs = priorBeliefs(makeView(game, 0));
    double depth[2];
    for (bool merge : {false, true}) {
        CAPTURE(merge);
        SearchConfig config{.simulations = 400, .samples = 1};
        config.transpositions = merge;
        BatchedSearch search({&game}, {beliefs}, config, 3);
        run(search, evaluator);
        BatchedSearch::PositionCounts counts = search.positionCounts(0, encoding);
        if (merge) {
            CHECK(counts.exact == counts.nodes);
        } else {
            CHECK(counts.exact < counts.nodes);
        }
        BatchedSearch::DepthStats stats = search.takeDepthStats();
        REQUIRE(stats.simulations > 0);
        depth[merge] = static_cast<double>(stats.depth) / stats.simulations;

        if (merge) {
            // tree reuse keeps it one node per position
            SearchResult result = search.result(0);
            Command played = result.moves[result.chosen >= 0 ? result.chosen : 0];
            if (search.reuse(played, config)) {
                run(search, evaluator);
                BatchedSearch::PositionCounts again = search.positionCounts(0, encoding);
                CHECK(again.exact == again.nodes);
            }
        }
    }
    MESSAGE("mean depth: " << depth[0] << " without, " << depth[1] << " with transpositions");
    CHECK(depth[1] > depth[0]);
}

TEST_CASE("turn search with transpositions: one node per position, within turns too") {
    Game game = emptyGame();
    for (auto [x, y] : std::vector<std::pair<int, int>>{{1, 3}, {3, 1}, {3, 3}, {2, 5}}) {
        addUnit(game, 0, UnitTypes::WARRIOR, x, y);
    }
    addUnit(game, 1, UnitTypes::WARRIOR, 6, 4);
    addUnit(game, 1, UnitTypes::WARRIOR, 4, 6);
    ScoreEvaluator evaluator;
    EncodingConfig encoding;
    Beliefs beliefs = priorBeliefs(makeView(game, 0));
    int nodes[2];
    for (bool merge : {false, true}) {
        CAPTURE(merge);
        SearchConfig config{.simulations = 300, .samples = 1, .horizon = 3};
        config.turnSearch = true;
        config.commandVisits = 8;
        config.transpositions = merge;
        BatchedSearch search({&game}, {beliefs}, config, 5);
        run(search, evaluator);
        BatchedSearch::PositionCounts counts = search.positionCounts(0, encoding);
        nodes[merge] = counts.nodes;
        if (merge) {
            CHECK(counts.exact == counts.nodes);
            SearchResult result = search.result(0);
            Command played = result.moves[result.chosen >= 0 ? result.chosen : 0];
            if (search.reuse(played, config)) {
                run(search, evaluator);
                BatchedSearch::PositionCounts again = search.positionCounts(0, encoding);
                CHECK(again.exact == again.nodes);
            }
        } else {
            CHECK(counts.exact < counts.nodes);
        }
    }
    MESSAGE("nodes: " << nodes[0] << " without, " << nodes[1] << " with transpositions");
}

TEST_CASE("ISMCTS takes a win on the spot") {
    Game game = emptyGame();
    addUnit(game, 0, UnitTypes::WARRIOR, 6, 6);
    ScoreEvaluator evaluator;
    for (int horizon : {0, 1}) {
        SearchConfig config{.simulations = 150, .samples = 2, .horizon = horizon};
        config.ismcts = true;
        SearchResult r = search(game, priorBeliefs(makeView(game, game.currentPlayer)),
                                evaluator, config, 1);
        CHECK(r.samples == 1);
        CHECK(best(r).type == CAPTURE);
        CHECK(valueOf(r, CAPTURE) == doctest::Approx(1));
    }
}

TEST_CASE("ISMCTS: one tree over the guesses, within the budget, the real game's moves, and reused") {
    Game game = makeFogGame(bigMap());
    game.players[0].stars = 30;
    Beliefs beliefs = priorBeliefs(makeView(game, game.currentPlayer));
    ScoreEvaluator evaluator;
    int reused = 0;
    std::int64_t merged = 0, reevaluated = 0, doubted = 0;
    auto legalIn = [](const Game &g, const SearchResult &r) {
        for (const Command &c : r.moves) {
            if (!g.isLegal(c)) {
                return false;
            }
        }
        return true;
    };
    for (bool turnSearch : {false, true}) {
      for (bool ends : {false, true}) {
        for (bool transpositions : {false, true}) {
         for (int horizon : {0, 1}) {
          if (ends && !turnSearch) {
              continue;
          }
          CAPTURE(horizon);
          CAPTURE(turnSearch);
          CAPTURE(ends);
          CAPTURE(transpositions);
          SearchConfig config{.simulations = 50, .samples = 4, .horizon = horizon};
          config.ismcts = true;
          config.guesses = 6;
          config.turnSearch = turnSearch;
          config.commandVisits = 2;
          config.turnEnds = ends;
          config.transpositions = transpositions;
          config.gumbel = true;
          config.countEvaluations = true;
          BatchedSearch s({&game}, {beliefs}, config, 3);
          REQUIRE(s.treeCount() == 1);
          run(s, evaluator);
          BatchedSearch::DepthStats d = s.takeDepthStats();
          merged += d.merged;
          // nodes evaluated again in other views, within the budget
          reevaluated += d.reevaluations;
          doubted += d.doubtedSteps;
          CHECK(d.reevaluations < d.evaluations);
          // its own time, the guesses drawn within it
          CHECK(d.drawNanos > 0);
          CHECK(d.searchNanos > d.drawNanos);
          if (!transpositions) {
              CHECK(d.merged == 0);
          }
          // the budget of the four trees it replaces (simulations count too:
          // at horizon 0 those ending at a known turn's end cost none)
          CHECK(d.evaluations > 3 * config.simulations);
          CHECK(d.evaluations < 4 * config.simulations + config.maxTurnCommands);
          SearchResult r = s.result(0);
          REQUIRE(r.chosen >= 0);
          CHECK(legalIn(game, r));
          if (r.moves[r.chosen].type != ENDTURN) {
              Game next = game;
              next.applyUnchecked(r.moves[r.chosen]);
              REQUIRE(s.reuse(r.moves[r.chosen], config));
              // the guesses drawn again: the tree goes on whatever it showed
              REQUIRE(sameView(s, next, false));
              reused++;
              run(s, evaluator);
              SearchResult again = s.result(0);
              REQUIRE(again.chosen >= 0);
              CHECK(legalIn(next, again));
          }
         }
        }
      }
    }
    CHECK(reused > 0);
    // the searcher's own nodes merge by what it sees
    CHECK(merged > 0);
    CHECK(reevaluated > 0);
    // guesses disagreeing about a node's moves, which doubts its priors
    CHECK(doubted > 0);
}

TEST_CASE("a view's hash: the same for what the player can't see, different for what it can") {
    Game game = makeFogGame(bigMap());
    int hidden = -1;
    for (int t = 0; t < static_cast<int>(game.tiles.size()); t++) {
        if (!game.explored(0, t) && game.tiles[t].unit < 0 &&
            game.tiles[t].terrain == TerrainTypes::FIELD) {
            hidden = t;
            break;
        }
    }
    REQUIRE(hidden >= 0);
    const std::uint64_t before = viewHash(makeView(game, 0));
    Game other = game;
    addUnit(other, 1, UnitTypes::WARRIOR, hidden % game.size, hidden / game.size);
    other.players[1].stars += 5;
    CHECK(viewHash(makeView(other, 0)) == before);
    CHECK(other.positionHash() != game.positionHash());
    Game seen = game;
    seen.players[0].stars += 1;
    CHECK(viewHash(makeView(seen, 0)) != before);
}

TEST_CASE("values from the searcher's view: an extra evaluation at the opponent's nodes, the same search with a symmetric evaluator") {
    // the score evaluator's value is the score lead, so the searcher's view
    // of a node is exactly the mover's negated: the two searches must agree
    Game game = makeFogGame(bigMap());
    game.players[0].stars = 30;
    Beliefs beliefs = priorBeliefs(makeView(game, game.currentPlayer));
    ScoreEvaluator evaluator;
    for (bool turnSearch : {false, true}) {
        CAPTURE(turnSearch);
        SearchConfig config{.simulations = 120, .samples = 2, .horizon = 2};
        config.turnSearch = turnSearch;
        config.commandVisits = 4;
        config.gumbel = true;
        config.countEvaluations = true;
        SearchResult r[2];
        BatchedSearch::DepthStats d[2];
        for (int on : {0, 1}) {
            config.searcherValues = on;
            BatchedSearch s({&game}, {beliefs}, config, 5);
            run(s, evaluator);
            d[on] = s.takeDepthStats();
            r[on] = s.result(0);
        }
        CHECK(d[0].searcherEvaluations == 0);
        CHECK(d[1].searcherEvaluations > 0);
        CHECK(d[1].evaluations == d[0].evaluations);
        CHECK(r[1].moves == r[0].moves);
        CHECK(r[1].visits == r[0].visits);
        CHECK(r[1].chosen == r[0].chosen);
    }
}
