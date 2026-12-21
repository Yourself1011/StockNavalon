#include "search.h"
#include "profile.h"
#include "view.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <map>
#include <numeric>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_set>

namespace {
// A Gumbel(0, 1) draw for a command, from the seed and the command alone, so
// every tree of a game draws the same noise for the same move
double gumbelNoise(std::uint64_t seed, const Command &command) {
    std::uint64_t x = seed;
    for (int v : {static_cast<int>(command.type), command.from, command.to, command.arg}) {
        // splitmix64, mixing in each field
        x += 0x9e3779b97f4a7c15ULL + static_cast<std::uint32_t>(v);
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        x ^= x >> 31;
    }
    double u = (static_cast<double>(x >> 11) + 0.5) * 0x1.0p-53;
    return -std::log(-std::log(u));
}

double logit(float prior) { return std::log(std::max(prior, 1e-12f)); }

// Gumbel search's sigma(completed Q) for each root move: a visited move's
// mean value, an unvisited one's the mixed value (the root's own estimate
// blended with the visited moves' values, weighted by their priors), all
// rescaled to [0, 1] across the moves, then scaled up as visits grow
std::vector<double> sigmaQ(const std::vector<float> &prior,
                           const std::vector<int> &visits,
                           const std::vector<double> &total, double rootValue,
                           const SearchConfig &config) {
    std::size_t n = prior.size();
    double visited = 0, weighted = 0, weights = 0;
    int most = 0;
    for (std::size_t a = 0; a < n; a++) {
        if (visits[a] > 0) {
            double q = total[a] / visits[a];
            weighted += prior[a] * q;
            weights += prior[a];
            visited += visits[a];
            most = std::max(most, visits[a]);
        }
    }
    double mixed = weights > 0 ? (rootValue + visited * weighted / weights) / (visited + 1)
                               : rootValue;
    std::vector<double> q(n);
    for (std::size_t a = 0; a < n; a++) {
        q[a] = visits[a] > 0 ? total[a] / visits[a] : mixed;
    }
    if (n == 0) {
        return q;
    }
    auto [low, high] = std::minmax_element(q.begin(), q.end());
    double lo = *low, range = std::max(*high - *low, 1e-8);
    double scale = (config.gumbelVisitScale + most) * config.gumbelValueScale;
    for (double &v : q) {
        v = scale * (v - lo) / range;
    }
    return q;
}
} // namespace

std::vector<double> regularizedPolicy(const std::vector<double> &prior,
                                      const std::vector<double> &q, double lambda) {
    const std::size_t n = prior.size();
    std::vector<double> out(n, 0.0);
    double top = -1e300;
    for (std::size_t a = 0; a < n; a++) {
        if (prior[a] > 0) {
            top = std::max(top, q[a]);
        }
    }
    if (n == 0 || top == -1e300) {
        return out;
    }
    if (!(lambda > 0)) {
        // all on the best
        for (std::size_t a = 0; a < n; a++) {
            if (prior[a] > 0 && q[a] == top) {
                out[a] = 1;
                break;
            }
        }
        return out;
    }
    // alpha between where the sum is at least 1 and at most 1 (the sum
    // falls as alpha grows), found by bisection
    double low = -1e300, high = top + lambda;
    for (std::size_t a = 0; a < n; a++) {
        if (prior[a] > 0) {
            low = std::max(low, q[a] + lambda * prior[a]);
        }
    }
    auto sum = [&](double alpha) {
        double s = 0;
        for (std::size_t a = 0; a < n; a++) {
            if (prior[a] > 0) {
                s += lambda * prior[a] / (alpha - q[a]);
            }
        }
        return s;
    };
    for (int i = 0; i < 50 && high - low > 1e-12; i++) {
        double mid = 0.5 * (low + high);
        (sum(mid) > 1 ? low : high) = mid;
    }
    double alpha = high, total = 0;
    for (std::size_t a = 0; a < n; a++) {
        if (prior[a] > 0) {
            out[a] = lambda * prior[a] / (alpha - q[a]);
            total += out[a];
        }
    }
    for (double &p : out) {
        p /= total;
    }
    return out;
}

void ScoreEvaluator::evaluate(const std::vector<EvalRequest> &requests,
                              std::vector<Evaluation> &results) {
    results.resize(requests.size());
    for (std::size_t i = 0; i < requests.size(); i++) {
        const EvalRequest &r = requests[i];
        const Game &game = *r.game;
        Evaluation &e = results[i];
        std::size_t n = r.moves ? r.moves->size() : 0;
        e.priors.assign(n, n ? 1.0f / static_cast<float>(n) : 0.0f);
        if (game.gameOver()) {
            e.value = game.winner == r.player ? 1.0f : -1.0f;
            continue;
        }
        int best = 0;
        for (std::size_t p = 0; p < game.players.size(); p++) {
            if (static_cast<int>(p) != r.player) {
                best = std::max(best, game.score(static_cast<int>(p)));
            }
        }
        e.value = static_cast<float>(
            std::tanh((game.score(r.player) - best) / scale));
    }
}

Command SearchResult::choose(double temperature, std::mt19937_64 &rng) const {
    if (chosen >= 0) {
        return moves[chosen];
    }
    if (temperature <= 0) {
        auto most = std::max_element(visits.begin(), visits.end());
        return moves[most - visits.begin()];
    }
    std::vector<double> weights;
    for (int v : visits) {
        weights.push_back(std::pow(static_cast<double>(v), 1.0 / temperature));
    }
    std::discrete_distribution<std::size_t> pick(weights.begin(), weights.end());
    return moves[pick(rng)];
}

namespace {
// adds the time from its making to its end to `out` (DepthStats' timings)
struct Stopwatch {
    std::int64_t &out;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~Stopwatch() {
        out += std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now() - start)
                   .count();
    }
};
} // namespace

BatchedSearch::BatchedSearch(const std::vector<const Game *> &gameList,
                             const std::vector<Beliefs> &beliefs,
                             const SearchConfig &config, std::uint64_t seed)
    : config(config), games(static_cast<int>(gameList.size())) {
    Stopwatch watch{depthStats.searchNanos};
    std::mt19937_64 seeds(seed);
    unsampled.assign(games, 0);
    drawn.assign(games, {});
    if (informationSets()) {
        // one tree for the budget of the trees it replaces
        this->config.simulations *= std::max(1, config.samples);
        beliefsOf = beliefs;
    }
    for (int i = 0; i < games; i++) {
        const Game &real = *gameList[i];
        std::vector<Game> guesses;
        if (config.fullInformation) {
            // the real game, but not its future dice
            Game copy = real;
            copy.settings.seed = seeds();
            copy.rng = seeds();
            Tree tree{.game = i, .rng = std::mt19937_64(seeds())};
            tree.nodes.reserve(config.simulations + 2);
            LegalMoves legal(copy);
            addRoot(tree, makeNode(std::move(copy), legal, 0));
            trees.push_back(std::move(tree));
            continue;
        }
        const int draws = informationSets() ? std::max(1, config.guesses) : config.samples;
        for (int k = 0; k < draws; k++) {
            std::optional<Game> sample = drawGuess(i, real, beliefs.at(i), seeds());
            if (!sample) {
                unsampled[i]++;
                continue;
            }
            if (informationSets()) {
                guesses.push_back(std::move(*sample));
                continue;
            }
            Tree tree{.game = i, .rng = std::mt19937_64(seeds())};
            tree.nodes.reserve(config.simulations + 2);
            LegalMoves legal(*sample);
            addRoot(tree, makeNode(std::move(*sample), legal, 0));
            trees.push_back(std::move(tree));
        }
        if (!guesses.empty()) {
            // ISMCTS: the root from the first guess, its moves the real
            // game's, the simulations over all the guesses
            Tree tree{.game = i, .rng = std::mt19937_64(seeds())};
            tree.nodes.reserve(this->config.simulations + 2);
            LegalMoves legal(guesses[0]);
            addRoot(tree, makeNode(guesses[0], legal, 0));
            tree.guesses = std::move(guesses);
            matchRoot(tree, real);
            trees.push_back(std::move(tree));
        }
    }
    // drawn last, so a search without Gumbel noise draws as before
    for (int i = 0; i < games; i++) {
        gumbelSeeds.push_back(config.gumbel ? seeds() : 0);
    }
}

std::optional<Game> BatchedSearch::drawGuess(int i, const Game &real, const Beliefs &beliefs,
                                             std::uint64_t seed) {
    Stopwatch watch{depthStats.drawNanos};
    // Beyond the player's own turn, the opponent's stars and techs matter,
    // so their score has to be matched too
    Detail detail = config.horizon > 0 ? Detail::EVERYTHING : Detail::TILES_AND_UNITS;
    std::optional<Game> sample = determinize(real, real.currentPlayer, beliefs, seed, detail,
                                             config.determinizeTries, &drawn[i]);
    if (!sample && detail == Detail::EVERYTHING) {
        // no sample matched their score: the tiles and units at least
        sample = determinize(real, real.currentPlayer, beliefs, seed, Detail::TILES_AND_UNITS,
                             config.determinizeTries, &drawn[i]);
    }
    return sample;
}

void BatchedSearch::addMove(Node &node, const Command &move, float prior) {
    node.moves.push_back(move);
    node.prior.push_back(prior);
    node.visits.push_back(0);
    node.total.push_back(0);
    node.utilityTotal.push_back(0);
    node.child.push_back(-1);
    if (!node.available.empty()) {
        node.available.push_back(0);
    }
}

void BatchedSearch::matchRoot(Tree &tree, const Game &real) {
    Node &root = tree.nodes[0];
    if (root.terminal || root.atHorizon) {
        return;
    }
    tree.realMoves.clear();
    float least = 1.0f;
    for (float p : root.prior) {
        least = std::min(least, p);
    }
    const LegalMoves legal(real);
    for (const Command &c : legal.commands()) {
        if (c.type == CommandTypes::RESIGN || c.type == CommandTypes::STAY) {
            continue;
        }
        tree.realMoves.push_back(c);
        if (std::find(root.moves.begin(), root.moves.end(), c) == root.moves.end()) {
            // before its evaluation, an even prior as makeNode's (the
            // evaluation then gives it one)
            addMove(root, c, root.evaluated ? least / 2 : 0.0f);
        }
    }
    if (!root.evaluated) {
        root.prior.assign(root.moves.size(), 1.0f / static_cast<float>(root.moves.size()));
    }
}

bool BatchedSearch::rootLegal(const Tree &tree, int a) const {
    return tree.realMoves.empty() ||
           std::find(tree.realMoves.begin(), tree.realMoves.end(), tree.nodes[0].moves[a]) !=
               tree.realMoves.end();
}

bool BatchedSearch::mergeKey(const Tree &tree, const Game &game, int crossed, int turnCommands,
                             std::uint64_t &key) const {
    if (!merging()) {
        return false;
    }
    if (!informationSets()) {
        key = game.positionHash();
        return true;
    }
    // the searcher: the root's player (the root itself when it's the first)
    const int searcher = tree.nodes.empty() ? game.currentPlayer : tree.nodes[0].toMove;
    if (game.currentPlayer != searcher) {
        return false;
    }
    key = viewHash(makeView(game, searcher)) ^
          (static_cast<std::uint64_t>(crossed) * 0x9e3779b97f4a7c15ULL +
           static_cast<std::uint64_t>(turnCommands) * 0xbf58476d1ce4e5b9ULL);
    return true;
}

void BatchedSearch::addRoot(Tree &tree, Node root) {
    if (mergeKey(tree, root.game, root.crossed, root.turnCommands, root.hash)) {
        tree.positions[root.hash] = 0;
    }
    tree.nodes.push_back(std::move(root));
}

double BatchedSearch::meanUtility(const Node &node) const {
    double sum = node.utility;
    for (std::size_t a = 0; a < node.moves.size(); a++) {
        sum += node.utilityTotal[a];
    }
    return sum / (1 + node.parentVisits);
}

BatchedSearch::Node BatchedSearch::makeNode(Game game, LegalMoves legal,
                                            int crossed) const {
    Node node{.game = std::move(game), .legal = std::move(legal),
              .toMove = 0, .crossed = crossed};
    node.toMove = node.game.currentPlayer;
    if (node.game.gameOver()) {
        node.terminal = node.evaluated = true;
        node.value = node.game.winner == node.toMove ? 1.0f : -1.0f;
        // over, with the whole lead, now
        node.utility = utilityOf(node.value, node.value, 0);
        node.backedValue = node.value;
        node.backedUtility = node.utility;
        return node;
    }
    if (crossed > config.horizon) {
        node.atHorizon = true;
        return node;
    }
    for (const Command &c : node.legal.commands()) {
        // giving up and doing nothing aren't worth searching
        if (c.type != CommandTypes::RESIGN && c.type != CommandTypes::STAY) {
            node.moves.push_back(c);
        }
    }
    std::size_t n = node.moves.size();
    node.prior.assign(n, n ? 1.0f / static_cast<float>(n) : 0.0f);
    node.visits.assign(n, 0);
    node.total.assign(n, 0);
    node.utilityTotal.assign(n, 0);
    node.child.assign(n, -1);
    return node;
}

bool BatchedSearch::descend(Tree &tree) {
    profiling::Timer timer(profiling::DESCEND);
    // a simulation carrying on within a turn finishes, even past the budget
    while (tree.resume >= 0 || budgetLeft(tree)) {
        int n = 0;
        if (tree.resume >= 0) {
            // carrying on from a node just evaluated within a turn
            n = std::exchange(tree.resume, -1);
        } else {
            tree.path.clear();
            tree.chosenEnds.clear();
            if (informationSets() && !tree.guesses.empty()) {
                // a new simulation, the next guess
                tree.simGuess = static_cast<int>(tree.nextGuess++ % tree.guesses.size());
                tree.sim = tree.guesses[tree.simGuess];
                tree.simLegal.emplace(*tree.sim);
            }
        }
        while (true) {
            Node &node = tree.nodes[n];
            if (tree.sim && tree.sim->gameOver() && !node.terminal) {
                // over in this guess, not in the node's own: this guess's result
                const float v = tree.sim->winner == node.toMove ? 1.0f : -1.0f;
                noteLeaf(tree, n);
                backup(tree, n, v, utilityOf(v, v, 0));
                tree.simulations++;
                break;
            }
            if (!node.evaluated) {
                tree.waiting = n;
                return true;
            }
            if (tree.sim && !node.terminal) {
                node.passes++;
                if (wantsView(tree, n)) {
                    tree.waiting = n;
                    tree.reevaluating = true;
                    return true;
                }
            }
            if (node.terminal || node.atHorizon || node.moves.empty()) {
                noteLeaf(tree, n);
                backup(tree, n, node.value, node.utility);
                tree.simulations++;
                break;
            }
            int best = 0;
            // with ISMCTS, the moves this simulation's guess allows
            const std::vector<char> ok =
                tree.sim ? availableMoves(tree, n) : std::vector<char>(node.moves.size(), 1);
            const double doubt = tree.sim ? priorDoubt(node) : 0.0;
            depthStats.doubtedSteps += doubt > 0;
            auto firstAllowed = [&](int a) {
                if (ok[a]) {
                    return a;
                }
                // the most likely move the guess allows
                int pick = -1;
                for (std::size_t b = 0; b < node.moves.size(); b++) {
                    if (ok[b] && (pick < 0 || node.prior[b] > node.prior[pick])) {
                        pick = static_cast<int>(b);
                    }
                }
                return pick;
            };
            if (policyPicks(node, n)) {
                // (priors from a world this guess isn't: drawn from them
                // shrunk, not the likeliest)
                best = doubt > 0 ? sampleMove(tree, node, &ok, doubt) : policyMove(tree, n, &ok);
                best = best >= 0 ? firstAllowed(best) : -1;
            } else if (n == 0 && config.gumbel) {
                best = gumbelRootMove(tree);
                if (!ok[best]) {
                    // a candidate this guess doesn't allow: the least visited
                    // one it does, or else its most likely move
                    int pick = -1;
                    for (int a : tree.remaining) {
                        if (ok[a] && (pick < 0 || node.visits[a] < node.visits[pick])) {
                            pick = a;
                        }
                    }
                    best = pick >= 0 ? pick : firstAllowed(best);
                }
            } else {
                // PUCT: the most promising move, balancing value and prior
                // (with ISMCTS, its exploration over the simulations it was
                // a candidate in)
                double scale = config.exploration *
                               std::sqrt(std::max(1, node.parentVisits));
                auto scaleOf = [&](std::size_t a) {
                    return tree.sim ? config.exploration *
                                          std::sqrt(std::max(1, node.available[a]))
                                    : scale;
                };
                // what a move not tried yet counts as: the node's value so far
                // (its own evaluation and everything backed up through it),
                // less a reduction growing with the prior already explored
                double explored = 0, sum = node.utility;
                for (std::size_t a = 0; a < node.moves.size(); a++) {
                    if (node.visits[a]) {
                        explored += node.prior[a];
                        sum += node.utilityTotal[a];
                    }
                }
                double estimate = config.backup == SearchConfig::Backup::MEAN
                                      ? sum / (1 + node.parentVisits)
                                      : node.backedUtility;
                double untried = estimate - config.fpuReduction * std::sqrt(explored);
                // with end-of-turn options, the moves share their priors with
                // the ends found through them
                std::vector<double> share, endPrior;
                const bool ends = config.turnEnds && !node.ends.empty();
                if (ends) {
                    endPriors(tree, node, share, endPrior);
                }
                double bestScore = -1e9;
                best = -1;
                for (std::size_t a = 0; a < node.moves.size(); a++) {
                    if (!ok[a]) {
                        continue;
                    }
                    double q = node.visits[a]
                                   ? edgeUtility(tree, node, static_cast<int>(a))
                               : config.firstPlayUrgency ? untried
                                                         : 0.0;
                    double prior = (doubt > 0 ? shrunkPrior(node, a, doubt) : node.prior[a]) *
                                   (ends ? 1 - share[a] : 1.0);
                    double u = scaleOf(a) * prior / (1 + node.visits[a]);
                    if (q + u > bestScore) {
                        bestScore = q + u;
                        best = static_cast<int>(a);
                    }
                }
                int chosenEnd = -1;
                for (std::size_t i = 0; ends && i < node.ends.size(); i++) {
                    const Line &line = tree.lines[node.ends[i].line];
                    if (!ok[line.steps[node.ends[i].step].second]) {
                        continue;  // its first move isn't allowed in this guess
                    }
                    double q = endUtility(tree, node, node.ends[i]);
                    double u = scale * endPrior[i] / (1 + node.ends[i].visits);
                    if (q + u > bestScore) {
                        bestScore = q + u;
                        chosenEnd = static_cast<int>(i);
                    }
                }
                if (chosenEnd >= 0) {
                    // the end of a turn found before: its line replayed from
                    // here, and the simulation goes on from where it ends
                    // (with ISMCTS, from where this guess stops allowing it)
                    const Line &line = tree.lines[node.ends[chosenEnd].line];
                    tree.chosenEnds.push_back({n, chosenEnd});
                    int at = line.end;
                    for (std::size_t k = node.ends[chosenEnd].step; k < line.steps.size(); k++) {
                        auto [sn, sa] = line.steps[k];
                        if (tree.sim && !simulationAllows(tree, sn, sa)) {
                            at = sn;
                            break;
                        }
                        if (tree.sim) {
                            playInSimulation(tree, sn, sa);
                        }
                        tree.path.push_back(line.steps[k]);
                    }
                    n = at;
                    continue;
                }
                if (best < 0) {
                    best = firstAllowed(0);
                }
            }
            if (best < 0) {
                // (a guess allowing none of the node's moves: none of its own
                // either, or availableMoves would have added them)
                noteLeaf(tree, n);
                backup(tree, n, node.value, node.utility);
                tree.simulations++;
                break;
            }
            if (tree.sim) {
                playInSimulation(tree, n, best);
            }
            if (tree.nodes[n].child[best] < 0) {
                profiling::Timer nodeTimer(profiling::NEW_NODE);
                profiling::Laps laps;
                // with ISMCTS, the simulation's game, the move already played
                Game game = tree.sim ? *tree.sim : node.game;
                LegalMoves legal = tree.sim ? *tree.simLegal : node.legal;
                laps.mark(profiling::NODE_COPY);
                if (!tree.sim) {
                    // the parent's game is the "before": no copy of its own
                    // (LegalMoves::apply would make one)
                    game.applyUnchecked(node.moves[best]);
                    legal.update(node.game, game);
                }
                laps.mark(profiling::NODE_APPLY);
                // a position another order of commands already reached:
                // that node, unless it's on this simulation's own path (no
                // line within a turn comes back to a position, but if one
                // did, a cycle would never end)
                bool newTurn = game.currentPlayer != node.toMove;
                int crossed = node.crossed + newTurn;
                int turnCommands = newTurn ? 0 : node.turnCommands + 1;
                std::uint64_t hash = 0;
                bool merges = mergeKey(tree, game, crossed, turnCommands, hash);
                auto known = merges ? tree.positions.find(hash) : tree.positions.end();
                if (known != tree.positions.end() && known->second != n &&
                    std::none_of(tree.path.begin(), tree.path.end(),
                                 [&](const auto &step) { return step.first == known->second; })) {
                    node.child[best] = known->second;
                    depthStats.merged++;
                } else {
                    Node made = makeNode(std::move(game), std::move(legal), crossed);
                    made.hash = hash;
                    made.turnStart = newTurn;
                    made.turnCommands = turnCommands;
                    // a game over counts as the style fully done for its
                    // winner, so winning is never worth less than a styled
                    // position on the way (they're nudged in expand)
                    if (made.terminal && config.styled()) {
                        int searcher = tree.nodes[0].toMove;
                        double nudge =
                            made.game.winner == searcher ? config.styleStrength : 0.0;
                        made.utility += static_cast<float>(made.toMove == searcher ? nudge : -nudge);
                        made.backedUtility = made.utility;
                    }
                    // node may move with the push (a turn search simulation
                    // makes a node per command): only n from here
                    tree.nodes.push_back(std::move(made));
                    depthStats.made++;
                    laps.mark(profiling::NODE_MAKE);
                    int index = static_cast<int>(tree.nodes.size()) - 1;
                    if (merges) {
                        tree.positions.try_emplace(hash, index);
                    }
                    tree.nodes[n].child[best] = index;
                }
            }
            tree.path.push_back({n, best});
            n = tree.nodes[n].child[best];
        }
    }
    return false;
}

void BatchedSearch::playInSimulation(Tree &tree, int n, int a) {
    Game before = *tree.sim;
    tree.sim->applyUnchecked(tree.nodes[n].moves[a]);
    tree.simLegal->update(before, *tree.sim);
}

bool BatchedSearch::simulationAllows(const Tree &tree, int n, int a) const {
    const std::vector<Command> &legal = tree.simLegal->commands();
    return std::find(legal.begin(), legal.end(), tree.nodes[n].moves[a]) != legal.end();
}

std::vector<char> BatchedSearch::availableMoves(Tree &tree, int n) {
    Node &node = tree.nodes[n];
    std::vector<char> ok(node.moves.size(), 0);
    float least = 1.0f;
    for (float p : node.prior) {
        least = std::min(least, p);
    }
    for (const Command &c : tree.simLegal->commands()) {
        if (c.type == CommandTypes::RESIGN || c.type == CommandTypes::STAY) {
            continue;
        }
        auto at = std::find(node.moves.begin(), node.moves.end(), c);
        if (at != node.moves.end()) {
            ok[at - node.moves.begin()] = 1;
            continue;
        }
        // a move this guess allows that the node's own didn't: added, with
        // a small prior (the network never saw it here)
        addMove(node, c, least / 2);
        ok.push_back(1);
    }
    node.available.resize(node.moves.size(), 0);
    bool differs = false;
    for (std::size_t a = 0; a < ok.size(); a++) {
        node.available[a] += ok[a];
        // one of the moves it was evaluated with missing, or one it wasn't
        differs = differs || (a < node.baseMoves) != (ok[a] != 0);
    }
    if (tree.simGuess >= 0 && tree.simGuess < 64) {
        const std::uint64_t bit = std::uint64_t{1} << tree.simGuess;
        if (!(node.guessesPassed & bit)) {
            node.guessesPassed |= bit;
            if (differs) {
                node.guessesOff |= bit;
            }
        }
    }
    return ok;
}

double BatchedSearch::priorDoubt(const Node &node) {
    const int passed = std::popcount(node.guessesPassed);
    return passed ? static_cast<double>(std::popcount(node.guessesOff)) / passed : 0.0;
}

double BatchedSearch::shrunkPrior(const Node &node, std::size_t a, double doubt) {
    return (1 - doubt) * node.prior[a] + doubt / static_cast<double>(node.moves.size());
}

bool BatchedSearch::budgetLeft(const Tree &tree) const {
    // In evaluations, simulations count too: one ending at a result already
    // known (a won game, a horizon already scored) costs no evaluation, so
    // a search down such a line would otherwise never end. They rarely bind:
    // a simulation usually costs at least one evaluation.
    return tree.simulations < config.simulations &&
           (!config.countEvaluations || tree.evaluations < config.simulations);
}

int BatchedSearch::simulationsLeft(const Tree &tree) const {
    if (!config.countEvaluations) {
        return config.simulations - tree.simulations;
    }
    // what a simulation has cost so far
    double each = tree.simulations > 0
                      ? std::max(1.0, static_cast<double>(tree.evaluations) / tree.simulations)
                      : 1.0;
    return std::min(config.simulations - tree.simulations,
                    static_cast<int>((config.simulations - tree.evaluations) / each));
}

void BatchedSearch::noteLeaf(const Tree &tree, int n) {
    const Node &node = tree.nodes[n];
    depthStats.simulations++;
    depthStats.depth += static_cast<std::int64_t>(tree.path.size());
    depthStats.reachedOpponent += node.crossed > 0;
    depthStats.turns += node.crossed;
}

bool BatchedSearch::policyPicks(const Node &node, int n) const {
    return config.turnSearch && n != 0 && node.parentVisits < config.commandVisits;
}

bool BatchedSearch::carriesOn(const Node &node, int n) const {
    return config.turnSearch && n != 0 && !node.turnStart && !node.terminal &&
           !node.atHorizon && !node.moves.empty();
}

int BatchedSearch::policyMove(Tree &tree, int n, const std::vector<char> *ok) {
    const Node &node = tree.nodes[n];
    auto allowed = [&](std::size_t a) { return !ok || (*ok)[a]; };
    if (node.turnCommands >= config.maxTurnCommands) {
        // long enough
        for (std::size_t a = 0; a < node.moves.size(); a++) {
            if (node.moves[a].type == CommandTypes::ENDTURN && allowed(a)) {
                return static_cast<int>(a);
            }
        }
    }
    if (config.replies == SearchConfig::Replies::SAMPLED ||
        (config.replies == SearchConfig::Replies::LIKELY_FIRST && node.parentVisits > 0)) {
        return sampleMove(tree, node, ok);
    }
    if (node.parentVisits == 0) {
        // the most likely (of those allowed)
        int best = -1;
        for (std::size_t a = 0; a < node.moves.size(); a++) {
            if (allowed(a) && (best < 0 || node.prior[a] > node.prior[best])) {
                best = static_cast<int>(a);
            }
        }
        return best;
    }
    auto [cost, a] = cheapestDeviation(tree, node);
    return a >= 0 && allowed(a) ? a : sampleMove(tree, node, ok);
}

int BatchedSearch::sampleMove(Tree &tree, const Node &node, const std::vector<char> *ok,
                              double doubt) const {
    std::vector<double> weights(node.moves.size(), 0.0);
    double sum = 0;
    for (std::size_t a = 0; a < node.moves.size(); a++) {
        if (ok && !(*ok)[a]) {
            continue;
        }
        double p = std::max(0.0, doubt > 0 ? shrunkPrior(node, a, doubt)
                                           : static_cast<double>(node.prior[a]));
        weights[a] = config.turnTemperature == 1.0 ? p : std::pow(p, 1.0 / config.turnTemperature);
        sum += weights[a];
    }
    if (!(sum > 0)) {
        weights.assign(node.moves.size(), 1.0);
    }
    std::discrete_distribution<int> pick(weights.begin(), weights.end());
    return pick(tree.rng);
}

std::pair<double, int> BatchedSearch::cheapestDeviation(const Tree &tree,
                                                        const Node &node) const {
    std::pair<double, int> out{INFINITY, -1};
    if (!node.evaluated || node.moves.empty()) {
        return out;
    }
    double top = std::log(*std::max_element(node.prior.begin(), node.prior.end()));
    for (std::size_t a = 0; a < node.moves.size(); a++) {
        if (!(node.prior[a] > 0)) {
            continue;
        }
        double cost = top - std::log(node.prior[a]);
        if (node.visits[a] > 0) {
            // through a command tried before, to a deviation further on in
            // the same turn
            const Node &c = tree.nodes[node.child[a]];
            if (c.turnStart || c.toMove != node.toMove) {
                continue;
            }
            cost += c.deviation;
        }
        if (cost < out.first) {
            out = {cost, static_cast<int>(a)};
        }
    }
    return out;
}

double BatchedSearch::edgeUtility(const Tree &tree, const Node &node, int a) const {
    const Node &child = tree.nodes[node.child[a]];
    if (config.backup == SearchConfig::Backup::MEAN && merging()) {
        // the child's own average, from every line into it (for a child with
        // this one parent, the same as the edge's)
        double mean = meanUtility(child);
        return child.toMove == node.toMove ? mean : -mean;
    }
    if (config.backup == SearchConfig::Backup::MEAN) {
        return node.utilityTotal[a] / node.visits[a];
    }
    return child.toMove == node.toMove ? child.backedUtility : -child.backedUtility;
}

double BatchedSearch::endUtility(const Tree &tree, const Node &node,
                                 const Node::EndOption &option) const {
    const Node &end = tree.nodes[tree.lines[option.line].end];
    double u = config.backup == SearchConfig::Backup::MEAN ? meanUtility(end) : end.backedUtility;
    return end.toMove == node.toMove ? u : -u;
}

void BatchedSearch::endPriors(const Tree &tree, const Node &node, std::vector<double> &share,
                              std::vector<double> &endPrior) const {
    const int slots = std::max(1, config.commandVisits);
    // per move, the ends found through it; per end, its line's geometric-mean
    // prior after that move (1 for a line ending there)
    std::vector<int> found(node.moves.size(), 0);
    std::vector<double> weight(node.ends.size(), 1.0), weights(node.moves.size(), 0.0);
    for (std::size_t i = 0; i < node.ends.size(); i++) {
        const Line &line = tree.lines[node.ends[i].line];
        const int step = node.ends[i].step;
        const int a = line.steps[step].second;
        double logs = 0;
        int count = 0;
        for (std::size_t k = step + 1; k < line.steps.size(); k++) {
            logs += line.logPrior[k];
            count++;
        }
        weight[i] = count ? std::exp(logs / count) : 1.0;
        found[a]++;
        weights[a] += weight[i];
    }
    // the k ends through a move hold k / commandVisits of its prior
    share.assign(node.moves.size(), 0.0);
    for (std::size_t a = 0; a < node.moves.size(); a++) {
        share[a] = static_cast<double>(std::min(found[a], slots)) / slots;
    }
    endPrior.assign(node.ends.size(), 0.0);
    for (std::size_t i = 0; i < node.ends.size(); i++) {
        const Line &line = tree.lines[node.ends[i].line];
        const int a = line.steps[node.ends[i].step].second;
        endPrior[i] = weights[a] > 0 ? node.prior[a] * share[a] * weight[i] / weights[a] : 0.0;
    }
}

void BatchedSearch::addTurnEnds(Tree &tree, int leaf) {
    const auto &path = tree.path;
    // the path's turns: each from its first step (the root's, or a turn
    // start's) to the node after its last step, the end of the turn
    std::size_t first = 0;
    for (std::size_t k = 0; k <= path.size(); k++) {
        const int at = k < path.size() ? path[k].first : leaf;
        const Node &node = tree.nodes[at];
        const bool end = k == path.size() ? node.turnStart || node.terminal || node.atHorizon
                                          : k > first && node.turnStart;
        if (!end) {
            continue;
        }
        // the line, made when a node of its turn doesn't have this end yet
        int line = -1;
        for (std::size_t s = first; s < k; s++) {
            const int n = path[s].first;
            if (n == 0) {
                continue;  // the root's options are Gumbel's
            }
            Node &owner = tree.nodes[n];
            if (std::any_of(owner.ends.begin(), owner.ends.end(),
                            [&](const Node::EndOption &o) { return tree.lines[o.line].end == at; })) {
                continue;
            }
            if (line < 0) {
                Line made;
                made.end = at;
                for (std::size_t q = first; q < k; q++) {
                    made.steps.push_back(path[q]);
                    const Node &step = tree.nodes[path[q].first];
                    made.logPrior.push_back(
                        std::log(std::max(step.prior[path[q].second], 1e-12f)));
                }
                line = static_cast<int>(tree.lines.size());
                tree.lines.push_back(std::move(made));
            }
            owner.ends.push_back({line, static_cast<int>(s - first), 0});
        }
        first = k;
    }
}

std::vector<double> BatchedSearch::rootUtilityTotals(const Tree &tree) const {
    const Node &root = tree.nodes[0];
    if (config.backup == SearchConfig::Backup::MEAN && !merging()) {
        return root.utilityTotal;
    }
    std::vector<double> out(root.moves.size(), 0.0);
    for (std::size_t a = 0; a < root.moves.size(); a++) {
        if (root.visits[a]) {
            out[a] = edgeUtility(tree, root, static_cast<int>(a)) * root.visits[a];
        }
    }
    return out;
}

void BatchedSearch::refresh(Tree &tree, int n) {
    Node &node = tree.nodes[n];
    if (!node.evaluated || node.terminal || node.atHorizon) {
        return;
    }
    // the visited moves: prior, visits, value and utility (for toMove)
    std::vector<double> prior, q, value;
    std::vector<int> visits;
    double unvisited = 0;
    int visited = 0;
    for (std::size_t a = 0; a < node.moves.size(); a++) {
        int v = node.visits[a];
        if (v == 0) {
            unvisited += node.prior[a];
            continue;
        }
        const Node &c = tree.nodes[node.child[a]];
        double sign = c.toMove == node.toMove ? 1.0 : -1.0;
        prior.push_back(node.prior[a]);
        q.push_back(sign * c.backedUtility);
        value.push_back(sign * c.backedValue);
        visits.push_back(v);
        visited += v;
    }
    if (visited == 0) {
        node.backedValue = node.value;
        node.backedUtility = node.utility;
        return;
    }
    std::vector<double> weight;
    bool weighed = config.backup == SearchConfig::Backup::PBAR ||
                   node.toMove != tree.nodes[0].toMove;
    if (weighed) {
        // the moves not tried yet as one, at what an untried move counts as
        // (first-play urgency, as in descend)
        double explored = 1 - unvisited;
        double untried = config.firstPlayUrgency
                             ? node.backedUtility - config.fpuReduction * std::sqrt(explored)
                             : 0.0;
        prior.push_back(unvisited);
        q.push_back(untried);
        double lambda = config.exploration * std::sqrt(static_cast<double>(visited)) /
                        (static_cast<double>(node.moves.size()) + visited);
        weight = regularizedPolicy(prior, q, lambda);
        weight.pop_back();
        prior.pop_back();
        q.pop_back();
    } else {
        weight.assign(visits.begin(), visits.end());
    }
    // the weights over the visited moves, then blended with the node's own
    // evaluation as visits would be
    double total = std::accumulate(weight.begin(), weight.end(), 0.0);
    double meanValue = 0, meanUtility = 0;
    for (std::size_t i = 0; i < weight.size(); i++) {
        double w = total > 0 ? weight[i] / total : 1.0 / weight.size();
        meanValue += w * value[i];
        meanUtility += w * q[i];
    }
    node.backedValue = static_cast<float>((node.value + visited * meanValue) / (1 + visited));
    node.backedUtility =
        static_cast<float>((node.utility + visited * meanUtility) / (1 + visited));
}

bool upgradedBoat(UnitTypes::UnitType unit) {
    return isRaftFamily(unit) && unit != Rules::UPGRADABLE_BOAT;
}

namespace {
// the techs a style's unit needs: its own tech's path, and for an upgraded
// boat the Port's too
TechSet styleTechs(UnitTypes::UnitType unit) {
    TechSet techs;
    auto add = [&](TechTypes::TechType t) {
        for (; t != TechTypes::BASIC; t = techData[t].parent) {
            techs.set(t);
        }
    };
    add(unitInfo(unit).tech);
    if (upgradedBoat(unit)) {
        add(improvementInfo(ImprovementTypes::PORT).tech);
    }
    return techs;
}
} // namespace

bool advancesStyle(const Command &command, UnitTypes::UnitType unit) {
    switch (command.type) {
    case CommandTypes::TRAIN:
        return command.arg == unit;
    case CommandTypes::RESEARCH:
        return command.arg >= 0 && command.arg < TechTypes::TECH_TYPE_SIZE &&
               styleTechs(unit).test(command.arg);
    case CommandTypes::BUILD:
        return upgradedBoat(unit) && command.arg == ImprovementTypes::PORT;
    case CommandTypes::UPGRADE:
        return upgradedBoat(unit) && command.arg == unit;
    default:
        return false;
    }
}

bool advancesStyle(const Game &game, const Command &command, const PlayerStyle &style) {
    switch (style.kind) {
    case StyleKinds::UNIT:
        return advancesStyle(command, style.unit);
    case StyleKinds::EXPANSION:
        return (command.type == CommandTypes::CAPTURE && command.from >= 0 &&
                game.tiles[command.from].building == ImprovementTypes::VILLAGE) ||
               (command.type == CommandTypes::MOVE && command.to >= 0 &&
                game.tiles[command.to].building == ImprovementTypes::VILLAGE);
    default:
        return false;
    }
}

StrategyTally::StrategyTally(const Game &game)
    : claims(game.players.size(), 0), peak(game.players.size(), 0) {
    for (const Tile &tile : game.tiles) {
        villages += tile.building == ImprovementTypes::VILLAGE;
    }
    for (const City &city : game.cities) {
        villages += city.capitalOf < 0;
    }
}

int StrategyTally::built(const Game &game, int player) const {
    int income = game.income(player);
    for (const auto &[city, taken] : captured) {
        if (taken.first == player && game.cities[city].owner == player) {
            income -= taken.second;
        }
    }
    return income;
}

void StrategyTally::sample(const Game &game) {
    for (int p = 0; p < static_cast<int>(peak.size()); p++) {
        peak[p] = std::max(peak[p], built(game, p));
    }
}

void StrategyTally::before(const Game &game, const Command &command) {
    taking = -1;
    if (command.type != CommandTypes::CAPTURE || command.from < 0) {
        return;
    }
    if (game.tiles[command.from].building == ImprovementTypes::VILLAGE) {
        claims[game.currentPlayer]++;
    } else {
        taking = game.cityAt(command.from);
    }
}

void StrategyTally::after(const Game &game, int player) {
    if (taking >= 0 && game.cities[taking].owner == player) {
        captured[taking] = {player, game.cityIncome(taking)};
    }
}

double StrategyTally::progress(int player, StyleKinds::StyleKind kind) const {
    if (kind == StyleKinds::EXPANSION) {
        return villages ? static_cast<double>(claims[player]) / villages : 0.0;
    }
    int total = 0;
    for (int p : peak) {
        total += std::max(0, p);
    }
    return total ? static_cast<double>(std::max(0, peak[player])) / total : 0.0;
}

double StrategyTally::progressNow(const Game &game, int player, StyleKinds::StyleKind kind) const {
    if (kind == StyleKinds::EXPANSION) {
        double standing = 0;
        for (const Tile &tile : game.tiles) {
            standing += tile.building == ImprovementTypes::VILLAGE && tile.unit >= 0 &&
                        game.units[tile.unit].owner == player;
        }
        return villages ? (claims[player] + 0.5 * standing) / villages : 0.0;
    }
    int total = 0;
    for (int p = 0; p < static_cast<int>(game.players.size()); p++) {
        total += std::max(0, built(game, p));
    }
    return total ? static_cast<double>(std::max(0, built(game, player))) / total : 0.0;
}

double styleProgress(const Game &game, int player, UnitTypes::UnitType unit) {
    const Player &me = game.players[player];
    const TechSet path = styleTechs(unit);
    int owned = 0;
    for (int t = 0; t < TechTypes::TECH_TYPE_SIZE; t++) {
        owned += path.test(t) && me.hasTech(static_cast<TechTypes::TechType>(t));
    }
    const bool boat = upgradedBoat(unit);
    // the army by its worth (the units' own costs, as the score counts them),
    // so a costly unit counts for what was put into it; for a boat, the
    // others of its family count half, being on the way to it
    int worth = 0;
    double theirs = 0;
    for (const Unit &u : game.units) {
        if (u.alive && u.owner == player) {
            int cost = unitScoreOf(u.type, u.passenger);
            worth += cost;
            theirs += u.type == unit || u.passenger == unit ? cost
                      : boat && isRaftFamily(u.type)        ? 0.5 * cost
                                                            : 0.0;
        }
    }
    double techs = path.any() ? static_cast<double>(owned) / path.count() : 1.0;
    double army = worth ? theirs / worth : 0.0;
    if (!boat) {
        return 0.5 * (techs + army);
    }
    bool port = false;
    for (int t = 0; t < static_cast<int>(game.tiles.size()) && !port; t++) {
        port = game.tiles[t].building == ImprovementTypes::PORT && game.tileOwner(t) == player;
    }
    return (techs + (port ? 1.0 : 0.0) + army) / 3.0;
}

float BatchedSearch::utilityOf(float value, float scoreLead, float turnsLeft) const {
    return static_cast<float>(value + config.scoreUtility * scoreLead -
                              config.winSooner * value * turnsLeft);
}

void BatchedSearch::backup(Tree &tree, int leaf, float value, float utility) {
    int mover = tree.nodes[leaf].toMove;
    if (config.turnEnds && config.turnSearch) {
        addTurnEnds(tree, leaf);
        for (auto [n, i] : tree.chosenEnds) {
            tree.nodes[n].ends[i].visits++;
        }
        tree.chosenEnds.clear();
    }
    if (!tree.path.empty()) {
        // where the simulation ended, for the root move it took
        const Node &root = tree.nodes[0], &end = tree.nodes[leaf];
        if (tree.leafCounts.size() != root.moves.size()) {
            // (resized: with ISMCTS, root moves a guess allows are added)
            tree.leafCounts.resize(root.moves.size(), {});
            tree.leafValues.resize(root.moves.size(), {});
        }
        int kind = end.terminal                 ? LEAF_GAME_OVER
                   : end.crossed == 0           ? LEAF_OWN_TURN
                   : end.toMove != root.toMove  ? LEAF_OPPONENT_TURN
                                                : LEAF_LATER_TURN;
        int a = tree.path[0].second;
        tree.leafCounts[a][kind]++;
        tree.leafValues[a][kind] += end.toMove == root.toMove ? value : -value;
    }
    for (auto [n, a] : tree.path) {
        Node &node = tree.nodes[n];
        // both are for the leaf's player to move; flip them for the other
        bool same = node.toMove == mover;
        node.visits[a]++;
        node.total[a] += same ? value : -value;
        node.utilityTotal[a] += same ? utility : -utility;
        node.parentVisits++;
    }
    if (config.backup != SearchConfig::Backup::MEAN) {
        // from the leaf up, each node's value from its children's
        for (auto it = tree.path.rbegin(); it != tree.path.rend(); ++it) {
            refresh(tree, it->first);
        }
    }
    if (config.turnSearch && config.replies == SearchConfig::Replies::DISCREPANCY) {
        // from the leaf up, each node's cheapest deviation from its children's
        for (auto it = tree.path.rbegin(); it != tree.path.rend(); ++it) {
            Node &node = tree.nodes[it->first];
            node.deviation = cheapestDeviation(tree, node).first;
        }
    }
    tree.path.clear();
}

bool BatchedSearch::wantsView(Tree &tree, int n) {
    Node &node = tree.nodes[n];
    const std::size_t k = node.views.size();
    // a leaf at the horizon, where a simulation would end on the node's
    // value at no cost, on every new view; others as they're reached more
    const int needed = node.atHorizon ? 0 : static_cast<int>((k + 1) * (k + 1));
    if (k == 0 || node.poolViews >= std::max(1, config.samples) || node.passes < needed) {
        return false;
    }
    // each guess's view here is checked once (beyond 64 guesses, each time)
    const std::uint64_t bit = tree.simGuess < 64 ? std::uint64_t{1} << tree.simGuess : 0;
    if (node.guessesSeen & bit) {
        return false;
    }
    node.guessesSeen |= bit;
    const std::uint64_t view = viewHash(makeView(*tree.sim, node.toMove));
    if (std::find(node.views.begin(), node.views.end(), view) != node.views.end()) {
        return false;
    }
    tree.waitingView = view;
    return true;
}

double BatchedSearch::styleNow(const Tree &tree, int n, const Game &game) const {
    const int searcher = tree.nodes[0].toMove;
    if (config.styleKind == StyleKinds::UNIT) {
        return styleProgress(game, searcher, config.styleUnit);
    }
    // the strategy's tally along the simulation's line to node n
    StrategyTally tally(tree.nodes[0].game);
    for (std::size_t k = 0; k < tree.path.size(); k++) {
        const auto [m, a] = tree.path[k];
        const Game &before = tree.nodes[m].game;
        const int next = k + 1 < tree.path.size() ? tree.path[k + 1].first : n;
        tally.before(before, tree.nodes[m].moves[a]);
        tally.after(tree.nodes[next].game, before.currentPlayer);
    }
    return tally.progressNow(game, searcher, config.styleKind);
}

void BatchedSearch::reevaluate(Tree &tree, int n, const Evaluation &evaluation) {
    Node &node = tree.nodes[n];
    const float k = static_cast<float>(node.views.size());
    node.views.push_back(tree.waitingView);
    node.poolViews++;
    if (tree.simGuess >= 0 && tree.simGuess < 64) {
        node.guessesOff &= ~(std::uint64_t{1} << tree.simGuess);
    }
    depthStats.reevaluations++;
    float utility = utilityOf(evaluation.value, evaluation.scoreLead, evaluation.turnsLeft);
    if (config.styled()) {
        int searcher = tree.nodes[0].toMove;
        double nudge = config.styleStrength * styleNow(tree, n, *tree.sim);
        utility += static_cast<float>(node.toMove == searcher ? nudge : -nudge);
    }
    node.value = (node.value * k + evaluation.value) / (k + 1);
    node.utility = (node.utility * k + utility) / (k + 1);
    if (std::all_of(node.visits.begin(), node.visits.end(), [](int v) { return v == 0; })) {
        // nothing backed up from below yet: its own
        node.backedValue = node.value;
        node.backedUtility = node.utility;
    }
    if (!node.moves.empty() && evaluation.priors.size() == node.moves.size()) {
        double sum = 0;
        for (float p : evaluation.priors) {
            sum += std::max(0.0f, p);
        }
        for (std::size_t a = 0; a < node.moves.size() && sum > 0; a++) {
            float p = static_cast<float>(std::max(0.0f, evaluation.priors[a]) / sum);
            node.prior[a] = (node.prior[a] * k + p) / (k + 1);
        }
    }
    if (carriesOn(node, n)) {
        tree.resume = n;
        return;
    }
    // this simulation's leaf: its own guess's value
    noteLeaf(tree, n);
    backup(tree, n, evaluation.value, utility);
    tree.simulations++;
}

void BatchedSearch::expand(Tree &tree, int n, const Evaluation &evaluation) {
    if (std::exchange(tree.reevaluating, false)) {
        reevaluate(tree, n, evaluation);
        return;
    }
    Node &node = tree.nodes[n];
    node.evaluated = true;
    if (informationSets()) {
        // the view it was evaluated in, its guess's (it was made in this
        // simulation, or is the root, from the first guess)
        node.views.push_back(viewHash(makeView(node.game, node.toMove)));
        node.poolViews++;
        node.baseMoves = node.moves.size();
        if (tree.simGuess >= 0 && tree.simGuess < 64) {
            node.guessesSeen |= std::uint64_t{1} << tree.simGuess;
        }
    }
    node.value = evaluation.value;
    node.utility = utilityOf(evaluation.value, evaluation.scoreLead, evaluation.turnsLeft);
    if (config.styled()) {
        // the searching player's style, from the node's mover's side
        int searcher = tree.nodes[0].toMove;
        double nudge = config.styleStrength * styleNow(tree, n, node.game);
        node.utility += static_cast<float>(node.toMove == searcher ? nudge : -nudge);
    }
    node.backedValue = node.value;
    node.backedUtility = node.utility;
    if (!node.moves.empty()) {
        if (evaluation.priors.size() == node.moves.size()) {
            double sum = 0;
            for (float p : evaluation.priors) {
                sum += std::max(0.0f, p);
            }
            for (std::size_t a = 0; a < node.moves.size(); a++) {
                node.prior[a] = sum > 0
                                    ? static_cast<float>(std::max(0.0f, evaluation.priors[a]) / sum)
                                    : 1.0f / static_cast<float>(node.moves.size());
            }
        }
        if (n == 0 && config.gumbel) {
            startGumbel(tree);
        } else if (n == 0 && config.rootNoise) {
            addRootNoise(tree);
        }
    }
    if (carriesOn(node, n)) {
        // within a turn: the simulation goes on from here, and its own
        // evaluation counts only for itself (in its value, as any node's)
        tree.resume = n;
        return;
    }
    noteLeaf(tree, n);
    backup(tree, n, node.value, node.utility);
    tree.simulations++;
}

void BatchedSearch::startGumbel(Tree &tree) {
    const Node &root = tree.nodes[0];
    const std::size_t all = root.moves.size();
    tree.gumbel.assign(all, 0);
    if (config.rootNoise) {
        for (std::size_t a = 0; a < all; a++) {
            tree.gumbel[a] = gumbelNoise(gumbelSeeds[tree.game], root.moves[a]);
        }
    }
    // Gumbel-top-k: k moves sampled from the policy without replacement
    std::vector<int> order(all);
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return tree.gumbel[a] + logit(root.prior[a]) > tree.gumbel[b] + logit(root.prior[b]);
    });
    // only moves legal in the real game (ISMCTS) are candidates: the rest
    // go last, out of reach
    std::stable_partition(order.begin(), order.end(), [&](int a) { return rootLegal(tree, a); });
    const std::size_t m = static_cast<std::size_t>(
        std::count_if(order.begin(), order.end(), [&](int a) { return rootLegal(tree, a); }));
    // no more than the simulations left can visit (the root's own
    // evaluation, if not done yet, is one of them)
    int left = simulationsLeft(tree) - (root.evaluated && tree.simulations == 0);
    std::size_t k = static_cast<std::size_t>(std::max(1, std::min(config.gumbelCandidates, left)));
    k = std::min(m, k);
    // some of them picked at random from the rest instead, for exploration
    std::size_t explore = config.exploreCandidates > 0 && k > 1 && m > k
                              ? std::min<std::size_t>(config.exploreCandidates, k - 1)
                              : 0;
    tree.exploring.assign(all, 0);
    if (explore > 0) {
        std::vector<int> rest(order.begin() + static_cast<std::ptrdiff_t>(k - explore),
                              order.begin() + static_cast<std::ptrdiff_t>(m));
        // a random order of the rest, the same for every tree of the game
        std::uint64_t seed = gumbelSeeds[tree.game] ^ 0x5bd1e9955bd1e995ULL;
        std::stable_sort(rest.begin(), rest.end(), [&](int a, int b) {
            return gumbelNoise(seed, root.moves[a]) > gumbelNoise(seed, root.moves[b]);
        });
        for (std::size_t j = 0; j < explore; j++) {
            order[k - explore + j] = rest[j];
            tree.exploring[rest[j]] = 1;
        }
    }
    if (config.styled()) {
        // the style's own moves are always candidates, in the lowest-ranked
        // places (the first stays), their logit floored as exploration's:
        // with a low prior they'd seldom be drawn, and the style is only
        // seen in the moves searched
        std::size_t place = k;
        for (std::size_t j = k; j < m && place > 1; j++) {
            if (!advancesStyle(root.game, root.moves[order[j]], config.style())) {
                continue;
            }
            // the lowest-ranked candidate that isn't one already
            while (place > 1 &&
                   advancesStyle(root.game, root.moves[order[place - 1]], config.style())) {
                place--;
            }
            if (place <= 1) {
                break;
            }
            place--;
            tree.exploring[order[place]] = 0;
            std::swap(order[place], order[j]);
            tree.exploring[order[place]] = 1;
        }
    }
    order.resize(k);
    tree.remaining = std::move(order);
    // no phase yet
    tree.phaseTarget = -1;
}

double BatchedSearch::choiceLogit(const Tree &tree, int a) const {
    const Node &root = tree.nodes[0];
    double l = logit(root.prior[a]);
    if (a < static_cast<int>(tree.exploring.size()) && tree.exploring[a]) {
        // no worse than an even spread over the moves
        l = std::max(l, -std::log(static_cast<double>(root.moves.size())));
    }
    return l;
}

int BatchedSearch::gumbelRootMove(Tree &tree) {
    const Node &root = tree.nodes[0];
    std::vector<int> &remaining = tree.remaining;
    if (remaining.empty()) {
        startGumbel(tree);
    }
    while (remaining.size() > 1) {
        // the candidate furthest from this phase's visits
        int pick = -1;
        for (int a : remaining) {
            if (root.visits[a] < tree.phaseTarget &&
                (pick < 0 || root.visits[a] < root.visits[pick])) {
                pick = a;
            }
        }
        if (pick >= 0) {
            return pick;
        }
        if (tree.phaseTarget >= 0) {
            // the phase is done: the better half stays in
            std::vector<double> sigma =
                sigmaQ(root.prior, root.visits, rootUtilityTotals(tree), root.utility, config);
            std::stable_sort(remaining.begin(), remaining.end(), [&](int a, int b) {
                return tree.gumbel[a] + choiceLogit(tree, a) + sigma[a] >
                       tree.gumbel[b] + choiceLogit(tree, b) + sigma[b];
            });
            remaining.resize((remaining.size() + 1) / 2);
            if (remaining.size() == 1) {
                break;
            }
        }
        // the next phase: the budget left, split evenly over the candidates
        // and the phases still to come
        int left = std::max(1, simulationsLeft(tree));
        int phases = static_cast<int>(std::ceil(std::log2(remaining.size())));
        int each = std::max(1, left / (static_cast<int>(remaining.size()) * phases));
        int least = root.visits[remaining[0]];
        for (int a : remaining) {
            least = std::min(least, root.visits[a]);
        }
        tree.phaseTarget = least + each;
    }
    // the last one standing takes whatever budget is left
    return remaining[0];
}

void BatchedSearch::addRootNoise(Tree &tree) {
    Node &node = tree.nodes[0];
    std::gamma_distribution<double> gamma(config.noiseAlpha, 1.0);
    std::vector<double> noise(node.moves.size());
    double sum = 0;
    for (double &x : noise) {
        x = gamma(tree.rng);
        sum += x;
    }
    for (std::size_t a = 0; a < node.moves.size(); a++) {
        node.prior[a] = static_cast<float>(
            (1 - config.noiseWeight) * node.prior[a] +
            config.noiseWeight * (sum > 0 ? noise[a] / sum : 0));
    }
}

void BatchedSearch::restrictRoot(const std::vector<Command> &allowed) {
    for (Tree &tree : trees) {
        Node &root = tree.nodes[0];
        std::vector<std::size_t> keep;
        for (std::size_t a = 0; a < root.moves.size(); a++) {
            if (std::find(allowed.begin(), allowed.end(), root.moves[a]) != allowed.end()) {
                keep.push_back(a);
            }
        }
        if (keep.empty() || keep.size() == root.moves.size()) {
            continue;
        }
        auto pick = [&](auto &v) {
            std::remove_reference_t<decltype(v)> out;
            for (std::size_t a : keep) {
                out.push_back(v[a]);
            }
            v = std::move(out);
        };
        pick(root.moves);
        // no evaluation yet: even priors, as makeNode gives
        root.prior.assign(keep.size(), 1.0f / static_cast<float>(keep.size()));
        root.visits.assign(keep.size(), 0);
        root.total.assign(keep.size(), 0);
        root.utilityTotal.assign(keep.size(), 0);
        root.child.assign(keep.size(), -1);
        root.available.clear();
    }
}

bool BatchedSearch::reuse(const Command &played, const SearchConfig &next) {
    Stopwatch watch{depthStats.searchNanos};
    // no trees (no determinized game matched what the player knows): nothing
    // to continue
    if (games != 1 || !done() || trees.empty()) {
        return false;
    }
    // every tree must have the child, evaluated, with the same player to move
    std::vector<int> roots;
    for (const Tree &tree : trees) {
        const Node &root = tree.nodes[0];
        auto it = std::find(root.moves.begin(), root.moves.end(), played);
        if (it == root.moves.end()) {
            return false;
        }
        int child = root.child[it - root.moves.begin()];
        if (child < 0) {
            return false;
        }
        const Node &c = tree.nodes[child];
        if (!c.evaluated || c.terminal || c.atHorizon || c.toMove != root.toMove ||
            c.crossed != 0) {
            return false;
        }
        roots.push_back(child);
    }
    config = next;
    if (informationSets()) {
        config.simulations *= std::max(1, config.samples);
    }
    if (config.gumbel) {
        // a new decision, new noise
        gumbelSeeds[0] = trees[0].rng();
    }
    for (std::size_t t = 0; t < trees.size(); t++) {
        Tree &tree = trees[t];
        // the subtree, renumbered from 0 in breadth-first order
        std::vector<int> order{roots[t]};
        std::vector<int> index(tree.nodes.size(), -1);
        index[roots[t]] = 0;
        for (std::size_t k = 0; k < order.size(); k++) {
            const Node &node = tree.nodes[order[k]];
            for (int c : node.child) {
                if (c >= 0 && index[c] < 0) {
                    index[c] = static_cast<int>(order.size());
                    order.push_back(c);
                }
            }
        }
        std::vector<Node> kept;
        kept.reserve(std::max<std::size_t>(order.size(), config.simulations + 2) +
                     config.simulations + 2);
        for (int n : order) {
            Node node = std::move(tree.nodes[n]);
            for (int &c : node.child) {
                c = c >= 0 ? index[c] : -1;
            }
            kept.push_back(std::move(node));
        }
        tree.nodes = std::move(kept);
        // the end-of-turn lines, renumbered: a line's steps above the new
        // root are dropped (a prefix: the rest lie below it), and its
        // options' steps move down by as many
        std::vector<int> lineIndex(tree.lines.size(), -1), dropped(tree.lines.size(), 0);
        std::vector<Line> lines;
        for (std::size_t i = 0; i < tree.lines.size() && config.turnEnds; i++) {
            const Line &line = tree.lines[i];
            std::size_t from = 0;
            while (from < line.steps.size() && index[line.steps[from].first] < 0) {
                from++;
            }
            if (from == line.steps.size() || line.end < 0 || index[line.end] < 0) {
                continue;
            }
            Line moved;
            moved.end = index[line.end];
            for (std::size_t k = from; k < line.steps.size(); k++) {
                moved.steps.push_back({index[line.steps[k].first], line.steps[k].second});
                moved.logPrior.push_back(line.logPrior[k]);
            }
            dropped[i] = static_cast<int>(from);
            lineIndex[i] = static_cast<int>(lines.size());
            lines.push_back(std::move(moved));
        }
        for (Node &node : tree.nodes) {
            std::vector<Node::EndOption> ends;
            for (Node::EndOption o : node.ends) {
                if (o.line < static_cast<int>(lineIndex.size()) && lineIndex[o.line] >= 0 &&
                    o.step >= dropped[o.line]) {
                    o.step -= dropped[o.line];
                    o.line = lineIndex[o.line];
                    ends.push_back(o);
                }
            }
            node.ends = std::move(ends);
        }
        tree.lines = std::move(lines);
        tree.chosenEnds.clear();
        tree.positions.clear();
        // ISMCTS: the guesses are drawn again (redrawGuesses)
        tree.guesses.clear();
        tree.nextGuess = 0;
        tree.sim.reset();
        tree.simLegal.reset();
        tree.realMoves.clear();
        if (merging()) {
            for (std::size_t k = 0; k < tree.nodes.size(); k++) {
                // (with ISMCTS, the opponent's nodes don't merge)
                if (informationSets() && tree.nodes[k].toMove != tree.nodes[0].toMove) {
                    continue;
                }
                tree.positions.try_emplace(tree.nodes[k].hash, static_cast<int>(k));
            }
        }
        // the visits kept count towards the next decision's simulations (and
        // their evaluations, at what a simulation cost so far)
        double each = tree.simulations > 0
                          ? static_cast<double>(tree.evaluations) / tree.simulations
                          : 1.0;
        tree.simulations = tree.nodes[0].parentVisits + 1;
        tree.evaluations = static_cast<int>(tree.simulations * each);
        tree.resume = -1;
        tree.path.clear();
        tree.waiting = -1;
        tree.reevaluating = false;
        tree.remaining.clear();
        if (config.gumbel) {
            if (!tree.nodes[0].moves.empty()) {
                startGumbel(tree);
            }
        } else if (config.rootNoise) {
            addRootNoise(tree);
        }
    }
    return true;
}

std::vector<std::vector<Command>> BatchedSearch::turns(int t, const Command &move) const {
    const Tree &tree = trees.at(t);
    const Node &root = tree.nodes[0];
    auto it = std::find(root.moves.begin(), root.moves.end(), move);
    if (it == root.moves.end() || root.child[it - root.moves.begin()] < 0) {
        return {};
    }
    int start = root.child[it - root.moves.begin()];
    int player = tree.nodes[start].toMove;
    // each line through visited moves to where the turn ends, by the node it
    // ends at: nodes are made in order, so the order first played out
    std::vector<std::pair<int, std::vector<Command>>> found;
    std::vector<Command> line;
    auto walk = [&](auto &self, int n) -> void {
        const Node &node = tree.nodes[n];
        for (std::size_t a = 0; a < node.moves.size(); a++) {
            if (!node.visits[a]) {
                continue;
            }
            int c = node.child[a];
            const Node &next = tree.nodes[c];
            line.push_back(node.moves[a]);
            if (next.turnStart || next.terminal || next.toMove != player ||
                static_cast<int>(line.size()) > config.maxTurnCommands) {
                found.push_back({c, line});
            } else {
                self(self, c);
            }
            line.pop_back();
        }
    };
    walk(walk, start);
    std::stable_sort(found.begin(), found.end(),
                     [](const auto &x, const auto &y) { return x.first < y.first; });
    std::vector<std::vector<Command>> out;
    for (auto &[end, commands] : found) {
        out.push_back(std::move(commands));
    }
    return out;
}

bool BatchedSearch::done() const {
    return std::all_of(trees.begin(), trees.end(), [&](const Tree &t) {
        return t.waiting < 0 && t.resume < 0 && !budgetLeft(t);
    });
}

const std::vector<EvalRequest> &BatchedSearch::pending() {
    Stopwatch watch{depthStats.searchNanos};
    requests.clear();
    requestTree.clear();
    requestSearcherValue.clear();
    for (std::size_t i = 0; i < trees.size(); i++) {
        Tree &tree = trees[i];
        if (tree.waiting < 0 && !descend(tree)) {
            continue;
        }
        const Node &node = tree.nodes[tree.waiting];
        // (evaluated again: in the simulation's guess)
        const Game *game = tree.reevaluating ? &*tree.sim : &node.game;
        requests.push_back({game, node.toMove, node.atHorizon ? nullptr : &node.moves,
                            config.fullInformation});
        requestTree.push_back(static_cast<int>(i));
        requestSearcherValue.push_back(0);
        const int searcher = tree.nodes[0].toMove;
        if (config.searcherValues && node.toMove != searcher && !game->gameOver()) {
            // the value from the searcher's view, alongside
            requests.push_back({game, searcher, nullptr, config.fullInformation});
            requestTree.push_back(static_cast<int>(i));
            requestSearcherValue.push_back(1);
        }
    }
    return requests;
}

void BatchedSearch::submit(const std::vector<Evaluation> &results) {
    Stopwatch watch{depthStats.searchNanos};
    for (std::size_t i = 0; i < requestTree.size() && i < results.size(); i++) {
        Tree &tree = trees[requestTree[i]];
        tree.evaluations++;
        depthStats.evaluations++;
        int n = std::exchange(tree.waiting, -1);
        if (i + 1 < requestSearcherValue.size() && requestSearcherValue[i + 1] &&
            i + 1 < results.size()) {
            // the mover's priors, the searcher's value (for the mover:
            // negated; turns left are the same for both)
            Evaluation combined = results[i];
            combined.value = -results[i + 1].value;
            combined.scoreLead = -results[i + 1].scoreLead;
            combined.turnsLeft = results[i + 1].turnsLeft;
            depthStats.searcherEvaluations++;
            expand(tree, n, combined);
            i++;
            continue;
        }
        expand(tree, n, results[i]);
    }
    requests.clear();
    requestTree.clear();
    requestSearcherValue.clear();
}

SearchResult BatchedSearch::result(int game) const {
    SearchResult out;
    auto before = [](const Command &x, const Command &y) {
        return std::tie(x.type, x.from, x.to, x.arg) <
               std::tie(y.type, y.from, y.to, y.arg);
    };
    std::map<Command, std::size_t, decltype(before)> index(before);
    std::vector<double> totals;
    // for Gumbel search: the priors (averaged over the trees with the
    // move), the root's own value (averaged), and the candidates still in
    std::vector<double> priorSum;
    std::vector<int> priorCount;
    std::vector<char> standing, exploring;
    // what moves are chosen by (SearchConfig::scoreUtility); the values
    // reported stay pure
    std::vector<double> utilities, backedTotals;
    double rootUtility = 0;
    for (const Tree &tree : trees) {
        if (tree.game != game) {
            continue;
        }
        out.samples++;
        const Node &root = tree.nodes[0];
        rootUtility += root.utility;
        const std::vector<double> rootUtilities = rootUtilityTotals(tree);
        for (std::size_t a = 0; a < root.moves.size(); a++) {
            if (!rootLegal(tree, static_cast<int>(a))) {
                continue;
            }
            auto [it, added] = index.try_emplace(root.moves[a], out.moves.size());
            if (added) {
                out.moves.push_back(root.moves[a]);
                out.visits.push_back(0);
                out.leafCounts.push_back({});
                out.leafValues.push_back({});
                totals.push_back(0);
                utilities.push_back(0);
                backedTotals.push_back(0);
                priorSum.push_back(0);
                priorCount.push_back(0);
                standing.push_back(0);
                exploring.push_back(0);
            }
            out.visits[it->second] += root.visits[a];
            if (a < tree.leafCounts.size()) {
                for (int k = 0; k < LEAF_KINDS; k++) {
                    out.leafCounts[it->second][k] += tree.leafCounts[a][k];
                    out.leafValues[it->second][k] += tree.leafValues[a][k];
                }
            }
            totals[it->second] += root.total[a];
            if (root.visits[a]) {
                const Node &c = tree.nodes[root.child[a]];
                backedTotals[it->second] +=
                    root.visits[a] * (config.backup == SearchConfig::Backup::MEAN
                                          ? root.total[a] / root.visits[a]
                                      : c.toMove == root.toMove ? c.backedValue
                                                                : -c.backedValue);
            }
            utilities[it->second] += rootUtilities[a];
            priorSum[it->second] += root.prior[a];
            priorCount[it->second]++;
        }
        for (int a : tree.remaining) {
            standing[index.at(root.moves[a])] = 1;
            if (a < static_cast<int>(tree.exploring.size()) && tree.exploring[a]) {
                exploring[index.at(root.moves[a])] = 1;
            }
        }
    }
    const std::size_t n = out.moves.size();
    if (n == 0) {
        // nothing to choose from: say why rather than play something
        int over = 0, stuck = 0;
        for (const Tree &tree : trees) {
            if (tree.game == game) {
                (tree.nodes[0].terminal ? over : stuck)++;
            }
        }
        std::string why;
        for (const auto &[reason, count] : drawn[game].reasons) {
            why += (why.empty() ? "" : ", ") + reason + " " + std::to_string(count);
        }
        throw std::runtime_error(
            "search: no moves for game " + std::to_string(game) + ": " +
            std::to_string(unsampled[game]) + " of its " + std::to_string(config.samples) +
            " samples matched no determinization (" +
            std::to_string(config.determinizeTries) + " tries each; draws turned down: " + why +
            "), " + std::to_string(over) + " were over, " + std::to_string(stuck) +
            " had only Stay or Resign");
    }
    for (std::size_t i = 0; i < n; i++) {
        out.values.push_back(out.visits[i] ? totals[i] / out.visits[i] : 0);
        out.backed.push_back(out.visits[i] ? backedTotals[i] / out.visits[i] : 0);
        out.priors.push_back(priorSum[i] / priorCount[i]);
    }
    if (!config.gumbel || out.samples == 0 || n == 0) {
        double sum = std::accumulate(out.visits.begin(), out.visits.end(), 0.0);
        for (int v : out.visits) {
            out.policy.push_back(sum > 0 ? v / sum : 1.0 / static_cast<double>(n));
        }
        return out;
    }
    std::vector<float> prior(n);
    for (std::size_t i = 0; i < n; i++) {
        prior[i] = static_cast<float>(priorSum[i] / priorCount[i]);
    }
    std::vector<double> sigma = sigmaQ(prior, out.visits, utilities, rootUtility / out.samples, config);
    // the improved policy: softmax(logit + sigma(completed Q))
    std::vector<double> score(n);
    for (std::size_t i = 0; i < n; i++) {
        score[i] = logit(prior[i]) + sigma[i];
    }
    double top = *std::max_element(score.begin(), score.end()), sum = 0;
    for (double s : score) {
        out.policy.push_back(std::exp(s - top));
        sum += out.policy.back();
    }
    for (double &p : out.policy) {
        p /= sum;
    }
    // the move played: the best of the last ones standing, with the noise
    // that picked the candidates
    double best = -1e300;
    for (std::size_t i = 0; i < n; i++) {
        double g = config.rootNoise ? gumbelNoise(gumbelSeeds[game], out.moves[i]) : 0;
        // an exploration candidate's logit no worse than an even spread's
        double choice = exploring[i]
                            ? std::max(logit(prior[i]), -std::log(static_cast<double>(n))) + sigma[i]
                            : score[i];
        if (standing[i] && g + choice > best) {
            best = g + choice;
            out.chosen = static_cast<int>(i);
        }
    }
    return out;
}

BatchedSearch::PositionCounts BatchedSearch::positionCounts(int game,
                                                            const EncodingConfig &encoding) const {
    PositionCounts out;
    std::vector<float> planes(static_cast<std::size_t>(planeCount(encoding)) * encoding.mapSize *
                              encoding.mapSize),
        globals(globalCount(encoding));
    for (const Tree &tree : trees) {
        if (tree.game != game) {
            continue;
        }
        std::unordered_set<std::size_t> own, all;
        std::unordered_set<std::uint64_t> exact;
        for (const Node &node : tree.nodes) {
            exact.insert(node.game.positionHash());
            encodeState(node.game, node.toMove, encoding, planes.data(), globals.data(),
                        config.fullInformation);
            std::string key(reinterpret_cast<const char *>(planes.data()),
                            planes.size() * sizeof(float));
            key.append(reinterpret_cast<const char *>(globals.data()),
                       globals.size() * sizeof(float));
            std::size_t hash = std::hash<std::string>{}(key);
            out.nodes++;
            all.insert(hash);
            if (node.crossed == 0) {
                out.ownTurnNodes++;
                own.insert(hash);
            }
        }
        out.distinct += static_cast<int>(all.size());
        out.exact += static_cast<int>(exact.size());
        out.ownTurnDistinct += static_cast<int>(own.size());
    }
    return out;
}

void run(BatchedSearch &search, Evaluator &evaluator) {
    std::vector<Evaluation> results;
    while (!search.done()) {
        const std::vector<EvalRequest> &requests = search.pending();
        if (requests.empty()) {
            break;
        }
        evaluator.evaluate(requests, results);
        search.submit(results);
    }
}

float rootValueOf(const SearchResult &result) {
    double total = 0, visits = 0;
    for (std::size_t i = 0; i < result.moves.size(); i++) {
        total += result.values[i] * result.visits[i];
        visits += result.visits[i];
    }
    return visits > 0 ? static_cast<float>(total / visits) : std::nanf("");
}

SearchResult search(const Game &game, const Beliefs &beliefs,
                    Evaluator &evaluator, const SearchConfig &config,
                    std::uint64_t seed) {
    BatchedSearch batched({&game}, {beliefs}, config, seed);
    run(batched, evaluator);
    return batched.result(0);
}

namespace {

// whether the player to move sees `game` exactly as the real game
class ViewMatch {
  public:
    ViewMatch(const Game &real, bool fullInformation)
        : config{.mapSize = real.size, .players = static_cast<int>(real.players.size())},
          player(real.currentPlayer), full(fullInformation),
          realPlanes(planeCount(config) * real.size * real.size),
          realGlobals(globalCount(config)), planes(realPlanes.size()),
          globals(realGlobals.size()) {
        encodeState(real, player, config, realPlanes.data(), realGlobals.data(), full);
    }
    bool operator()(const Game &game) {
        encodeState(game, player, config, planes.data(), globals.data(), full);
        return planes == realPlanes && globals == realGlobals;
    }

  private:
    EncodingConfig config;
    int player;
    bool full;
    std::vector<float> realPlanes, realGlobals, planes, globals;
};

}  // namespace

int BatchedSearch::redrawGuesses(const Game &real) {
    Stopwatch watch{depthStats.searchNanos};
    if (!informationSets() || trees.empty()) {
        return -1;
    }
    int count = 0;
    for (Tree &tree : trees) {
        tree.guesses.clear();
        for (int k = 0; k < std::max(1, config.guesses); k++) {
            std::optional<Game> guess =
                drawGuess(tree.game, real, beliefsOf.at(tree.game), tree.rng());
            if (guess) {
                tree.guesses.push_back(std::move(*guess));
            }
        }
        tree.nextGuess = 0;
        count += static_cast<int>(tree.guesses.size());
        // a new pool: its guesses' views are checked afresh
        for (Node &node : tree.nodes) {
            node.guessesSeen = 0;
            node.poolViews = 0;
            node.guessesPassed = node.guessesOff = 0;
        }
        matchRoot(tree, real);
        // the candidates again, from the real game's moves
        tree.remaining.clear();
        if (config.gumbel && !tree.nodes[0].moves.empty()) {
            startGumbel(tree);
        }
    }
    return count;
}

bool sameView(BatchedSearch &search, const Game &real, bool fullInformation) {
    int drawn = search.redrawGuesses(real);
    if (drawn >= 0) {
        // ISMCTS: the tree goes on whatever the move showed, with guesses
        // drawn afresh from the real game
        return drawn > 0;
    }
    ViewMatch same(real, fullInformation);
    for (int t = 0; t < search.treeCount(); t++) {
        if (!same(search.rootGame(t))) {
            return false;
        }
    }
    return true;
}

SearchResult DecisionSearch::decide(const Game &game, Evaluator &evaluator,
                                    const SearchConfig &config, bool networkBeliefs,
                                    std::uint64_t seed, const std::vector<Command> *allowed) {
    int me = game.currentPlayer;
    // once a turn, as self-play asks
    if (!beliefs || beliefsTurn != game.turn || beliefsPlayer != me) {
        beliefs.reset();
        if (networkBeliefs) {
            std::vector<Evaluation> results;
            evaluator.evaluate({EvalRequest{.game = &game,
                                            .player = me,
                                            .moves = nullptr,
                                            .wantsBeliefs = true}},
                               results);
            beliefs = std::move(results.at(0).beliefs);
        }
        if (!beliefs) {
            beliefs = priorBeliefs(makeView(game, me));
        }
        beliefsTurn = game.turn;
        beliefsPlayer = me;
    }
    // reuse as self-play does (not for a plan's restricted root, or after one)
    std::unique_ptr<BatchedSearch> previous = std::move(last);
    reusedLast = !allowed && !lastRestricted && previous && lastPlayed &&
                 lastTurn == game.turn && lastPlayer == me &&
                 previous->reuse(*lastPlayed, config) &&
                 sameView(*previous, game, config.fullInformation);
    if (reusedLast) {
        last = std::move(previous);
    } else {
        last = std::make_unique<BatchedSearch>(std::vector<const Game *>{&game},
                                               std::vector<Beliefs>{*beliefs}, config, seed);
        if (allowed) {
            last->restrictRoot(*allowed);
        }
    }
    lastPlayed.reset();
    lastTurn = game.turn;
    lastPlayer = me;
    lastRestricted = allowed != nullptr;
    run(*last, evaluator);
    result = last->result(0);
    return result;
}

namespace {
// For playTurn's `explain`: the command played, then the root's leading
// moves (by visits, then prior) and End Turn, with prior, visits and value.
void explainDecision(const Game &game, const SearchResult &result, const Command &played,
                     double rootValue, std::string &out) {
    constexpr std::size_t SHOWN = 6;
    char line[256];
    std::snprintf(line, sizeof line, "%s  (value %+.2f, %zu moves)\n",
                  toString(game, played).c_str(), rootValue, result.moves.size());
    out += line;
    std::vector<std::size_t> order(result.moves.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return std::tie(result.visits[a], result.priors[a]) >
               std::tie(result.visits[b], result.priors[b]);
    });
    std::size_t shown = 0;
    for (std::size_t i : order) {
        bool endTurn = result.moves[i].type == CommandTypes::ENDTURN;
        if (shown >= SHOWN && !endTurn) {
            continue;
        }
        shown++;
        char value[16];
        if (result.visits[i]) {
            std::snprintf(value, sizeof value, "%+.2f", result.values[i]);
        } else {
            std::snprintf(value, sizeof value, "  -  ");
        }
        std::snprintf(line, sizeof line, "      prior %5.1f%%  visits %4d  value %s  %s\n",
                      100 * result.priors[i], result.visits[i], value,
                      toString(game, result.moves[i]).c_str());
        out += line;
    }
}
} // namespace

std::vector<Command> playTurn(Game &game, Evaluator &evaluator,
                              const SearchConfig &config, std::mt19937_64 &rng,
                              bool networkBeliefs, float *lastValue,
                              std::string *explain, Plan plan, int planTurns,
                              const std::function<void(Game &, const Command &)> &beforeApply) {
    auto apply = [&](const Command &command) {
        if (beforeApply) {
            beforeApply(game, command);
        }
        game.apply(command);
    };
    if (lastValue) {
        *lastValue = std::nanf("");
    }
    std::vector<Command> played;
    int me = game.currentPlayer;
    // beliefs once for the turn and tree reuse, as self-play does
    DecisionSearch decisions;
    // a turn always ends, but cap it in case
    while (!game.gameOver() && game.currentPlayer == me && played.size() < 200) {
        // a forced opening: only the plan's commands, played at once when
        // there's one
        std::vector<Command> allowed;
        bool restricted = false;
        if (plan != Plan::NONE && game.turn < planTurns) {
            std::vector<Command> legal;
            for (const Command &c : game.legalCommands()) {
                if (c.type != CommandTypes::RESIGN && c.type != CommandTypes::STAY) {
                    legal.push_back(c);
                }
            }
            allowed = planAllowed(plan, game, legal);
            if (allowed.size() == 1) {
                if (explain) {
                    *explain += toString(game, allowed[0]) + "  (the plan's only choice)\n";
                }
                apply(allowed[0]);
                played.push_back(allowed[0]);
                continue;
            }
            restricted = allowed.size() < legal.size();
        }
        SearchResult result = decisions.decide(game, evaluator, config, networkBeliefs, rng(),
                                               restricted ? &allowed : nullptr);
        // the root's value: its moves' values, weighted by visits
        float rootValue = rootValueOf(result);
        if (lastValue && !std::isnan(rootValue)) {
            *lastValue = rootValue;
        }
        Command command = result.choose(0, rng);
        if (!game.isLegal(command)) {
            command = game.legalCommands().front();
        }
        if (explain) {
            explainDecision(game, result, command, std::isnan(rootValue) ? 0 : rootValue,
                            *explain);
        }
        decisions.played(command);
        apply(command);
        played.push_back(command);
    }
    if (!game.gameOver() && game.currentPlayer == me) {
        apply({CommandTypes::ENDTURN});
        played.push_back({CommandTypes::ENDTURN});
    }
    return played;
}
