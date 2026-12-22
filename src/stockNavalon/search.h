#pragma once

// stockNavalon's search, stage 1 (docs/stockNavalon.md sections 3
// and 4): PUCT over commands, across turn boundaries up to a horizon, on
// several determinized games at once, with positions handed to an evaluator
// in batches.

#include "command.h"
#include <array>
#include <cmath>
#include "determinize.h"
#include "encoding.h"
#include "game.h"
#include "legalMoves.h"
#include "plans.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <map>
#include <optional>
#include <random>
#include <utility>
#include <vector>

// A horizon no game reaches: no cutoff, the simulations go as deep as they
// pay (the budget limits depth anyway: few lines even reach the opponent's
// turn at 64 simulations)
constexpr int UNLIMITED_HORIZON = 1000;

struct SearchConfig {
    // simulations in each determinized game
    int simulations = 200;
    // determinized games per decision, their root visits added up
    int samples = 4;
    // c in Q + c * P * sqrt(N) / (1 + n)
    double exploration = 1.5;
    // First-play urgency (as in Leela and KataGo): a move not tried yet
    // counts as the node's own value estimate, less this times the square
    // root of the prior already explored, rather than as 0. With 0, in a
    // position that looks lost every untried move beat every tried one, so
    // the search kept sampling moves it knew nothing about.
    double fpuReduction = 0.2;
    // off: untried moves count as 0, the old behaviour (for comparisons)
    bool firstPlayUrgency = true;
    // How many turn changes a line may cross before it's scored without
    // looking further: 0 is the player's own turn only, 1 includes the
    // opponent's reply. No cutoff by default.
    int horizon = UNLIMITED_HORIZON;
    // Dirichlet noise on the root priors, for self-play; with Gumbel search,
    // Gumbel noise on the candidates' logits instead
    bool rootNoise = false;
    double noiseAlpha = 0.3, noiseWeight = 0.25;
    int determinizeTries = 20;
    // Search the real game instead of determinized samples, for training
    // without fog (docs/stockNavalon.md section 4): one tree, on a copy with
    // the random state reseeded, so chance (ruins, Explorer paths) stays
    // chance. The network's input is then encoded with full information.
    bool fullInformation = false;

    // Gumbel search at the root (Danihelka et al. 2022, notes/design.md):
    // `gumbelCandidates` moves sampled from the policy without replacement
    // (Gumbel-top-k; the most likely ones without root noise), the budget
    // spent on them by sequential halving, the last one standing played, and
    // the policy target the improved policy softmax(logit + sigma(completed
    // Q)) over every root move. Below the root, PUCT as before.
    bool gumbel = false;
    int gumbelCandidates = 16;
    // sigma(q) = (gumbelVisitScale + most visits of a root move) x
    // gumbelValueScale x q, with the completed Q rescaled to [0, 1] across the
    // root's moves (the paper's and mctx's defaults)
    double gumbelVisitScale = 50, gumbelValueScale = 0.1;
    // For self-play: this many of the Gumbel candidates are legal moves
    // picked at random instead of by the policy, so moves it has all but
    // ruled out (a bridge, say) still get tried. In the halving and the final
    // choice their logit is at least an even spread's, so a clearly better
    // one can win; the policy target keeps the real logits.
    int exploreCandidates = 0;

    // Tie-breaks for choosing moves, so the bot doesn't play aimlessly once a
    // game is decided (every move then looks equally won). Moves are ranked
    // by a utility: the value + scoreUtility x the predicted final score
    // lead, - winSooner x the value x the predicted turns left (preferring a
    // quicker win, or a slower loss). Only the choice of moves uses it; the
    // values the search reports, and trains on, stay pure chances of
    // winning. KataGo's score utility; Leela Chess Zero's moves-left head.
    double scoreUtility = 0, winSooner = 0;
    // A style for the searching player: moves are chosen as if each position
    // were worth `styleStrength` x the player's progress toward fielding
    // `styleUnit` (styleProgress) more, so it heads for that unit as far as
    // that outweighs what the value loses. Like the tie-breaks, only the
    // choice of moves uses it; the values stay pure. For opponents that make
    // the network meet strategies it doesn't play itself, and for style
    // games, whose styled sides train with the style in the network's input
    // (GameSettings::styles). With Gumbel, the style's own moves (advancesStyle)
    // are always root candidates. UNIT_TYPE_SIZE: none.
    // A strategy style (styleKind EXPANSION or ECONOMY) steers the same way
    // by its progress so far (StrategyTally::progressNow, tallied along the
    // line from the root), and over the longer run through the network: the
    // style input, and the value target's style term on its progress over
    // the game (ValueTarget::styleWeight).
    UnitTypes::UnitType styleUnit = UnitTypes::UNIT_TYPE_SIZE;
    double styleStrength = 0;
    StyleKinds::StyleKind styleKind = StyleKinds::UNIT;
    // the style as a PlayerStyle, and whether it steers the search (any
    // style with any strength)
    PlayerStyle style() const { return {styleUnit, styleStrength, styleKind}; }
    bool styled() const { return style().any() && styleStrength != 0; }

    // Turn search (notes/design.md section 9), experimental: a simulation
    // ends only at the start of a turn (or the game's end, or the horizon),
    // never within one, so every line is scored at a turn boundary and the
    // horizon is in whole turns: 3 sees the opponent's reply, the player's
    // next turn, and the opponent's position after it. A node below the root,
    // whichever side is to move, has the policy pick its command (`replies`)
    // until `commandVisits` simulations have gone through it, and PUCT after.
    // Every position on the way is a node with its own evaluation, so a node
    // going over to PUCT keeps the visits the policy's lines gave its moves,
    // and lines sharing their first commands share those nodes.
    // commandVisits 0: PUCT everywhere.
    bool turnSearch = false;
    int commandVisits = 8;
    // the temperature of the policy commands are drawn from
    double turnTemperature = 1.0;
    // a node this many commands into its turn has the policy pick End Turn
    int maxTurnCommands = 60;
    // The budget (`simulations`) in network evaluations instead of
    // simulations, for comparing searches at equal cost: a sampled turn
    // costs an evaluation per command
    bool countEvaluations = false;

    // Turn search: how the policy picks the command at a node below
    // commandVisits, for either side (notes/design.md section 9). SAMPLED:
    // drawn from the policy at the turn temperature. LIKELY_FIRST: a node's
    // first simulation takes its most likely command, later ones draw, so a
    // node's first line is the most likely rest of the turn. DISCREPANCY: the
    // first takes the most likely; later ones the cheapest command not tried
    // yet within the turn below the node, a command's cost the probability it
    // gives up against its node's most likely (-log), summed with those of
    // the tried commands leading to it (limited discrepancy search), so
    // competing obvious turns are each tried and none twice; drawn once none
    // are left.
    enum class Replies { SAMPLED, LIKELY_FIRST, DISCREPANCY };
    Replies replies = Replies::SAMPLED;
    // How a node's value comes from its children. MEAN: the average of the
    // simulations through it, MCTS's usual. PBAR: its own evaluation blended
    // with its children's values weighted by the policy the search is
    // heading toward (regularizedPolicy), so it leans toward the best move
    // found as fast as the evidence separates them, with no constant of its
    // own. PBAR_OPPONENT: that only where the root player's opponent is to
    // move, the visit-weighted mean of the children's values elsewhere. The
    // moves are chosen by these values; the values reported
    // (SearchResult::values) stay means. PBAR_OPPONENT by default since
    // 2026-12-22: with values from the searcher's view, it leans on the
    // opponent's best reply, and converted leads better (65% against 50%).
    enum class Backup { MEAN, PBAR, PBAR_OPPONENT };
    Backup backup = Backup::PBAR_OPPONENT;
    // One node per position in a tree, whichever order of commands reached
    // it (Game::positionHash; notes/design.md section 11): a simulation
    // reaching a position already searched carries on below it, and a move's
    // value is its child's own average, from every line into it. With turn
    // search, sampled turns ending in the same position are one turn, and a
    // turn ending in a position the tree has elsewhere shares its node.
    bool transpositions = false;
    // Turn search, end-of-turn options (notes/design.md section 12): each end
    // of a turn a line reached (the position the next turn starts from, or a
    // finished game) becomes an option at every node of that turn above it
    // but the root, chosen by PUCT beside the node's commands once the node
    // has commandVisits simulations through it. Choosing one replays its
    // line, so a promising turn can be searched on into the reply, by either
    // side. Its prior is a share of the prior of the command its line takes
    // from the node: the k ends found through that command hold k /
    // commandVisits of it, split by their lines' geometric-mean priors after
    // it; the command keeps the rest.
    bool turnEnds = false;
    // ISMCTS (notes/design.md section 2, "The plan"), with fog: one tree per
    // decision instead of one per sample, and each simulation plays a guess
    // of its own from a pool of `guesses` determinizations drawn for the
    // decision, in turn. A node is the position as its player knows it after
    // its line of commands; a simulation applies each command to its own
    // guess's game as it walks, and only the moves legal in that game are
    // candidates. Each move counts how often it was a candidate, which takes
    // the place of the node's visits in PUCT's exploration term. A node's
    // priors come from the guess of the simulation that made it; a move a
    // later guess allows is added with a small prior. The root's moves are
    // the real game's legal ones. The tree's budget is `simulations` x
    // `samples`, the same as the trees it replaces. With transpositions,
    // the searcher's own nodes merge by what they see (viewHash), the
    // opponent's don't merge. Without fog, the search is as before.
    bool ismcts = false;
    int guesses = 16;
    // Values from the searcher's own view (notes/runs.md, 2026-12-19): at a
    // node where another player is to move, the value backed up is the
    // network's for the searcher, the position encoded from the searcher's
    // view, rather than the mover's negated; the mover's priors (how they
    // play) still come from theirs, in the same network call. With fog the
    // mover's view leaves out what the searcher did out of their sight (a
    // unit stepping onto a village in their fog is no gain at all to it). A
    // node is counted once in the budget; the extra encodings are in
    // DepthStats::searcherEvaluations. On by default: it beat the mover's view
    // 63% at equal evaluations and 62% at equal network inputs (2026-12-19).
    bool searcherValues = true;
};

// The policy PUCT approximately heads toward (Grill et al. 2020, "Monte-Carlo
// Tree Search as Regularized Policy Optimization"): argmax over policies y of
// q.y - lambda KL(prior, y), which is lambda prior(a) / (alpha - q(a)) with
// alpha making it sum to 1. With lambda = exploration x sqrt(N) / (moves + N)
// it's the target of PUCT's visit counts. A large lambda keeps it near the
// prior; a small one puts it on the best q.
std::vector<double> regularizedPolicy(const std::vector<double> &prior,
                                      const std::vector<double> &q, double lambda);

// A position to evaluate, for the player to move in it
struct EvalRequest {
    const Game *game;
    int player;
    // the commands to give priors for; empty when only the value is needed
    // (a position at the horizon)
    const std::vector<Command> *moves;
    // encode with full information (SearchConfig::fullInformation)
    bool fullInformation = false;
    // only the network's beliefs are wanted, not an evaluation: a
    // self-play decision about to be searched (SelfPlayConfig::networkBeliefs)
    bool wantsBeliefs = false;
};

struct Evaluation {
    // one per move of the request, summing to 1
    std::vector<float> priors;
    // the expected result for the player to move, in [-1, 1]
    float value = 0;
    // for the tie-breaks (SearchConfig::scoreUtility, winSooner): the
    // predicted final score lead, in [-1, 1], and turns left, scaled
    // (SideTargets::TURNS_LEFT_SCALE); 0 without them
    float scoreLead = 0, turnsLeft = 0;
    // for a request that wants beliefs: the network's, decoded
    std::optional<Beliefs> beliefs;
};

class Evaluator {
  public:
    virtual ~Evaluator() = default;
    virtual void evaluate(const std::vector<EvalRequest> &requests,
                          std::vector<Evaluation> &results) = 0;
};

// Until there's a network: uniform priors, and the score lead as the value,
// squashed into [-1, 1]. A finished game is +1 or -1.
class ScoreEvaluator : public Evaluator {
  public:
    // a lead of this much is worth about 0.76
    explicit ScoreEvaluator(double scale = 500) : scale(scale) {}
    void evaluate(const std::vector<EvalRequest> &requests,
                  std::vector<Evaluation> &results) override;

  private:
    double scale;
};

// Where a simulation ended, for SearchResult's leaf counts: in the searching
// player's own turn, in an opponent's, back in the searching player's own
// turn after one, or at the end of the game
enum LeafKind { LEAF_OWN_TURN, LEAF_OPPONENT_TURN, LEAF_LATER_TURN, LEAF_GAME_OVER, LEAF_KINDS };

// The search's answer for one game: each root command, how often it was
// visited across the determinized games, and its average value for the
// player to move
struct SearchResult {
    std::vector<Command> moves;
    std::vector<int> visits;
    std::vector<double> values;
    // each move's value as the search chooses by it: with a backup other
    // than MEAN, its child's backed-up value (weighted by visits across the
    // trees), else the same as `values`
    std::vector<double> backed;
    // the policy target over the moves, summing to 1: the visit shares, or
    // with Gumbel search the improved policy
    std::vector<double> policy;
    // the network's prior for each move, averaged over the trees with it
    std::vector<double> priors;
    // Where each move's simulations ended (LeafKind), how often, and their
    // values summed, for the searching player: a diagnostic of which views
    // a move's value comes from
    std::vector<std::array<int, LEAF_KINDS>> leafCounts;
    std::vector<std::array<double, LEAF_KINDS>> leafValues;
    // with Gumbel search, the move to play (the last one standing); -1
    // otherwise
    int chosen = -1;
    // determinized games actually searched
    int samples = 0;

    // Gumbel search's move; otherwise the most visited command, or with a
    // temperature, one drawn in proportion to visits^(1 / temperature)
    Command choose(double temperature, std::mt19937_64 &rng) const;
};

// Searches many games at once, for the player to move in each. The
// evaluator is called with every waiting position at once:
//
//   BatchedSearch search(games, beliefs, config, seed);
//   while (!search.done()) {
//       search.submit(evaluate(search.pending()));
//   }
//
// or just run(search, evaluator).
class BatchedSearch {
  public:
    BatchedSearch(const std::vector<const Game *> &games,
                  const std::vector<Beliefs> &beliefs,
                  const SearchConfig &config, std::uint64_t seed);

    bool done() const;
    // The positions waiting for an evaluation. Valid until submit().
    const std::vector<EvalRequest> &pending();
    // their evaluations, in the same order
    void submit(const std::vector<Evaluation> &results);

    SearchResult result(int game) const;

    // Only these root moves are searched (a forced opening's, plans.h), in
    // every tree that has any of them; before the first pending()
    void restrictRoot(const std::vector<Command> &allowed);
    // Tree reuse, for a search of one game: after `played` was played, each
    // tree's root moves down to that move's child, keeping the subtree and
    // its visits, and the next decision is searched with `next` (its
    // simulations count the visits kept; root noise applied afresh). Only
    // within the same player's turn, and only if every tree has that child,
    // evaluated; false otherwise, and the search is then spent. The caller
    // checks the new roots against the real game (rootGame).
    bool reuse(const Command &played, const SearchConfig &next);
    int treeCount() const { return static_cast<int>(trees.size()); }
    // ISMCTS (SearchConfig::ismcts), after reuse: a new pool of guesses drawn
    // from the real game after the command played (with the decision's
    // beliefs), and the root's moves matched to its legal ones; how many
    // guesses were drawn, or -1 for a search without guesses
    int redrawGuesses(const Game &real);
    // Turn search: the turns below the root move's child, each its commands
    // to the end of that turn (after End Turn, the opponent's replies), in
    // the order first played out; empty if the child has none
    std::vector<std::vector<Command>> turns(int tree, const Command &move) const;

    // How deep the simulations went, since the last call: how many ended
    // (at a position to evaluate, a finished game or the horizon), their
    // total depth in commands below the root, how many
    // reached the opponent's turn, their turn changes in total, and the
    // network evaluations asked for
    struct DepthStats {
        std::int64_t simulations = 0, depth = 0, reachedOpponent = 0, turns = 0,
                     evaluations = 0;
        // with transpositions: positions reached that the tree already had
        // (merged into their node) and new ones (a node made)
        std::int64_t merged = 0, made = 0;
        // the search's own CPU time (not the network's), in nanoseconds:
        // all of it, and the determinizations drawn within it
        std::int64_t searchNanos = 0, drawNanos = 0;
        // ISMCTS: evaluations of a node in another view (included in
        // evaluations), and the steps taken at a node whose priors were
        // doubted (priorDoubt above 0)
        std::int64_t reevaluations = 0, doubtedSteps = 0;
        // SearchConfig::searcherValues: the evaluations from the searcher's
        // view at nodes another player is to move (not in evaluations)
        std::int64_t searcherEvaluations = 0;
        DepthStats &operator+=(const DepthStats &o) {
            simulations += o.simulations;
            depth += o.depth;
            reachedOpponent += o.reachedOpponent;
            turns += o.turns;
            evaluations += o.evaluations;
            merged += o.merged;
            made += o.made;
            searchNanos += o.searchNanos;
            drawNanos += o.drawNanos;
            reevaluations += o.reevaluations;
            doubtedSteps += o.doubtedSteps;
            searcherEvaluations += o.searcherEvaluations;
            return *this;
        }
    };
    DepthStats takeDepthStats() { return std::exchange(depthStats, {}); }
    // For measuring transpositions: `game`'s nodes, and how many distinct
    // positions they hold as the network sees them (the mover's input),
    // within the root player's turn and in all, and exactly
    // (Game::positionHash: facings and the like the input leaves out).
    // Positions only repeat within a tree, each its own determinization.
    struct PositionCounts {
        int ownTurnNodes = 0, ownTurnDistinct = 0, nodes = 0, distinct = 0, exact = 0;
    };
    PositionCounts positionCounts(int game, const EncodingConfig &encoding) const;
    const Game &rootGame(int tree) const { return trees.at(tree).nodes[0].game; }

  private:
    struct Node {
        Game game;
        LegalMoves legal;
        int toMove;
        // turn changes since the root
        int crossed;
        // its position's hash (Game::positionHash), with transpositions
        std::uint64_t hash = 0;
        // turn search: whether it starts toMove's turn (made by a turn
        // change), and how many commands into the turn it is
        bool turnStart = false;
        int turnCommands = 0;
        // a finished game, or a line at the horizon: scored, not searched
        bool terminal = false, atHorizon = false;
        // scored yet, and the value for toMove, and the utility moves are
        // chosen by (SearchConfig::scoreUtility)
        bool evaluated = false;
        float value = 0, utility = 0;
        // per move: the command, prior, visits, total value (for toMove)
        // and child node (-1 until visited)
        std::vector<Command> moves;
        std::vector<float> prior;
        std::vector<int> visits;
        std::vector<double> total, utilityTotal;
        std::vector<int> child;
        int parentVisits = 0;
        // ISMCTS: per move, the simulations through this node it was legal
        // in (a candidate for)
        std::vector<int> available;
        // ISMCTS: the mover's views evaluated here (viewHash; value and
        // priors are their mean), the guesses of the pool whose view here
        // was checked (bit per guess index), and the simulations reaching it
        std::vector<std::uint64_t> views;
        std::uint64_t guessesSeen = 0;
        int passes = 0;
        // of them, those evaluated since the pool was last drawn (the cap
        // is per pool: views from an earlier one don't hold it back)
        int poolViews = 0;
        // the moves it had when first evaluated (the first so many), and the
        // guesses of the pool that reached it, and of those, the ones whose
        // legal moves here differ from those and whose view it hasn't
        // evaluated (bit per guess index): their share is how far its
        // priors are doubted (priorDoubt)
        std::size_t baseMoves = 0;
        std::uint64_t guessesPassed = 0, guessesOff = 0;
        // turn search, SearchConfig::DISCREPANCY: the cost of the cheapest
        // command not tried yet within the turn below it (infinite if none)
        double deviation = INFINITY;
        // with a backup other than MEAN, the value and utility backed up to
        // it, for toMove
        float backedValue = 0, backedUtility = 0;
        // SearchConfig::turnEnds: the ends of this node's turn found below it
        // (Tree::lines), each by the line it was first found by and this
        // node's step on it, and how often it's been chosen here
        struct EndOption {
            int line = 0, step = 0, visits = 0;
        };
        std::vector<EndOption> ends;
    };
    // SearchConfig::turnEnds: a line within one turn, from its first node to
    // the end of the turn: its steps (node, move), where it ends, and each
    // step's log prior
    struct Line {
        std::vector<std::pair<int, int>> steps;
        int end = -1;
        std::vector<float> logPrior;
    };
    struct Tree {
        int game;
        std::vector<Node> nodes;
        int simulations = 0;
        // network evaluations asked for (SearchConfig::countEvaluations)
        int evaluations = 0;
        // turn search: the node the simulation in progress carries on from,
        // evaluated within a turn (-1: none)
        int resume = -1;
        // the path of the simulation in progress: node, move taken
        std::vector<std::pair<int, int>> path;
        // with transpositions: each node by its position's hash
        std::unordered_map<std::uint64_t, int> positions;
        // the node waiting for an evaluation, -1 if none
        int waiting = -1;
        std::mt19937_64 rng;
        // Gumbel search: the root moves' Gumbel noise, the candidates still
        // in (indices of root moves), and the visits each must reach before
        // the next halving
        std::vector<double> gumbel;
        std::vector<int> remaining;
        // per root move, whether it's an exploration candidate
        std::vector<char> exploring;
        int phaseTarget = 0;
        // per root move, its simulations' leaves (SearchResult::leafCounts)
        std::vector<std::array<int, LEAF_KINDS>> leafCounts;
        std::vector<std::array<double, LEAF_KINDS>> leafValues;
        // SearchConfig::turnEnds: the lines found, and the end-of-turn
        // options the simulation in progress chose (node, option)
        std::vector<Line> lines;
        std::vector<std::pair<int, int>> chosenEnds;
        // ISMCTS: the decision's guesses, the next one to play, and the
        // simulation in progress's game and legal moves
        std::vector<Game> guesses;
        std::size_t nextGuess = 0;
        std::optional<Game> sim;
        std::optional<LegalMoves> simLegal;
        // the simulation's guess (its index in the pool), and whether the
        // node waiting is evaluated again in it, and its view
        int simGuess = -1;
        bool reevaluating = false;
        std::uint64_t waitingView = 0;
        // the real game's legal root moves (empty: no restriction)
        std::vector<Command> realMoves;
    };

    SearchConfig config;
    int games;
    std::vector<Tree> trees;
    DepthStats depthStats;
    // per game, the seed of its root moves' Gumbel noise, so every
    // determinized tree of a game draws the same noise for the same command
    std::vector<std::uint64_t> gumbelSeeds;
    // per game, the samples no determinization matched, and why its draws
    // were turned down (for result's error)
    std::vector<int> unsampled;
    std::vector<DeterminizeStats> drawn;
    // ISMCTS: per game, the beliefs its guesses are drawn from
    std::vector<Beliefs> beliefsOf;
    std::vector<EvalRequest> requests;
    // the tree each request is for, and with searcherValues, whether the
    // request is a node's value from the searcher's view (it follows the
    // node's own request, whose value it replaces)
    std::vector<int> requestTree;
    std::vector<char> requestSearcherValue;

    Node makeNode(Game game, LegalMoves legal, int crossed) const;
    bool merging() const { return config.transpositions; }
    // whether a new node for `game` merges, and its key: the position hash,
    // or with ISMCTS the searcher's view hash (with where it stands in the
    // turns, so no line comes back to a node), and only on the searcher's
    // turns
    bool mergeKey(const Tree &tree, const Game &game, int crossed, int turnCommands,
                  std::uint64_t &key) const;
    // with transpositions: a node's own average utility for its player to
    // move, its evaluation and everything backed up through it
    double meanUtility(const Node &node) const;
    // a tree's first node, kept in its position table when merging
    void addRoot(Tree &tree, Node root);
    // runs the tree's current simulation until it needs an evaluation (true)
    // or completes without one (false)
    bool descend(Tree &tree);
    void addRootNoise(Tree &tree);
    // Gumbel search: the candidates, once the root is evaluated
    void startGumbel(Tree &tree);
    // the root move the next simulation takes, halving when a phase is done
    int gumbelRootMove(Tree &tree);
    // a root move's logit for the halving and the final choice
    // (SearchConfig::exploreCandidates)
    double choiceLogit(const Tree &tree, int a) const;
    void backup(Tree &tree, int leaf, float value, float utility);
    // SearchConfig::turnEnds: the ends of the turns on the simulation's path,
    // each an option at the nodes of its turn (before backup clears the path)
    void addTurnEnds(Tree &tree, int leaf);
    // ISMCTS: whether the search runs one tree over guesses, and its helpers:
    // the simulation's move a played from node n (its game and legal moves
    // follow), and which of node n's moves the simulation's game allows
    // (adding any it allows that the node doesn't have yet, and counting
    // them available)
    bool informationSets() const { return config.ismcts && !config.fullInformation; }
    void playInSimulation(Tree &tree, int n, int a);
    // ISMCTS: whether node n, already evaluated, is evaluated again in the
    // simulation's guess: a view of it the node hasn't evaluated, at most
    // `samples` a node for each pool drawn; at the horizon on every new view, elsewhere the
    // node's k-th at about k^2 simulations reaching it (notes/design.md
    // section 2, step 1b)
    bool wantsView(Tree &tree, int n);
    // its evaluation folded into the node's means, and backed up as this
    // simulation's leaf (or carried on from, within a turn)
    void reevaluate(Tree &tree, int n, const Evaluation &evaluation);
    // ISMCTS: how far a node's priors are doubted, in [0, 1]: the share of
    // the guesses reaching it whose legal moves differ from those it was
    // evaluated with, in a view it hasn't evaluated. Its priors are then
    // mixed with an even prior by that share (shrunkPrior), and the policy
    // samples its pick from them instead of taking the likeliest: a prior
    // from one world can't shut out a move another world allows
    static double priorDoubt(const Node &node);
    // a styled search's progress in its style at node n, whose position is
    // `game` (a unit style's styleProgress; a strategy's tallied along the
    // simulation's line from the root, StrategyTally::progressNow)
    double styleNow(const Tree &tree, int n, const Game &game) const;
    static double shrunkPrior(const Node &node, std::size_t a, double doubt);
    // a determinization for game i's search (std::nullopt if none matched)
    std::optional<Game> drawGuess(int i, const Game &real, const Beliefs &beliefs,
                                  std::uint64_t seed);
    // the tree's root moves matched to the real game's legal ones: the
    // missing added, the rest left out of the decision (rootLegal)
    void matchRoot(Tree &tree, const Game &real);
    bool rootLegal(const Tree &tree, int a) const;
    // a move added to a node after its evaluation, with this prior
    static void addMove(Node &node, const Command &move, float prior);
    bool simulationAllows(const Tree &tree, int n, int a) const;
    std::vector<char> availableMoves(Tree &tree, int n);
    // a node's end-of-turn options' priors: per move, the share of its prior
    // the ends found through it hold, and per option its prior
    void endPriors(const Tree &tree, const Node &node, std::vector<double> &share,
                   std::vector<double> &endPrior) const;
    // an end-of-turn option's utility for the node's player: its end's own
    // average (or backed-up utility), from every line into it
    double endUtility(const Tree &tree, const Node &node, const Node::EndOption &option) const;
    // the budget: whether any is left, and how many simulations it's worth
    // (SearchConfig::countEvaluations)
    bool budgetLeft(const Tree &tree) const;
    int simulationsLeft(const Tree &tree) const;
    // the end of a simulation, for the depth stats
    void noteLeaf(const Tree &tree, int node);
    // turn search: whether the policy picks node n's command (below the
    // root, fewer than commandVisits simulations through it), and which one
    // (SearchConfig::replies)
    bool policyPicks(const Node &node, int n) const;
    // (with ISMCTS, among the moves `ok` allows; -1 if none)
    int policyMove(Tree &tree, int n, const std::vector<char> *ok = nullptr);
    // turn search: whether a simulation carries on past node n once it's
    // evaluated (it's within a turn)
    bool carriesOn(const Node &node, int n) const;
    // a move drawn from the node's priors at the turn temperature
    // (with ISMCTS, from the priors shrunk by `doubt`)
    int sampleMove(Tree &tree, const Node &node, const std::vector<char> *ok = nullptr,
                   double doubt = 0) const;
    // SearchConfig::DISCREPANCY: the cost of the cheapest command not tried
    // yet within the turn below the node, and the move it's through (-1 if
    // there's none: infinite cost)
    std::pair<double, int> cheapestDeviation(const Tree &tree, const Node &node) const;
    // a move's utility for the node's player: the mean of the simulations
    // through it, or with a backup other than MEAN, its child's backed-up
    // utility. The move has been visited.
    double edgeUtility(const Tree &tree, const Node &node, int a) const;
    // the root's utility totals per move, as edgeUtility x visits
    std::vector<double> rootUtilityTotals(const Tree &tree) const;
    // with a backup other than MEAN, a node's backed-up value from its
    // children's
    void refresh(Tree &tree, int n);
    float utilityOf(float value, float scoreLead, float turnsLeft) const;
    void expand(Tree &tree, int node, const Evaluation &evaluation);
};

// runs a batched search to the end with this evaluator
void run(BatchedSearch &search, Evaluator &evaluator);

// the search's value of the position for the player to move: its root
// moves' values weighted by visits; NaN without visits
float rootValueOf(const SearchResult &result);

// one decision for the player to move in `game`
SearchResult search(const Game &game, const Beliefs &beliefs,
                    Evaluator &evaluator, const SearchConfig &config,
                    std::uint64_t seed);

// Whether a unit is a boat made by upgrading a Raft (Rules::UPGRADABLE_BOAT),
// so that fielding it goes by way of a Port and a Raft
bool upgradedBoat(UnitTypes::UnitType unit);
// A player's progress toward fielding `unit`, in [0, 1]: half the share of
// the techs on the unit's tech path they own (all of it when it needs none),
// half the share of their army's worth (the units' costs) in that unit (as a
// boat's passenger too). For an upgraded boat, a third each: the techs on its
// path and the Port's, owning a Port, and the army's worth in that boat (other
// Raft-family boats, on the way to it, counting half).
double styleProgress(const Game &game, int player, UnitTypes::UnitType unit);
// Whether a command is one of the style's own: training `unit`, or research
// on its tech path; for an upgraded boat also building a Port, research on
// the Port's path and upgrading to it. A styled Gumbel root always has these
// among its candidates.
bool advancesStyle(const Command &command, UnitTypes::UnitType unit);
// The same for any style: for expansion, capturing a village or stepping onto
// one; none for economy
bool advancesStyle(const Game &game, const Command &command, const PlayerStyle &style);

// A player's progress in a strategy style, tallied over a line of commands
// played from `game`: the record's over a whole game (the value target's
// style term), the search's over the line from its root (the style's nudge).
// Expansion counts the villages a player claimed, of all the village sites
// (unclaimed villages and cities founded from them, so the same from a game's
// start or a search's root); economy the income a player built, its cities'
// less those it captured.
class StrategyTally {
  public:
    explicit StrategyTally(const Game &game);
    // call at each turn's start (the peaks of built income)
    void sample(const Game &game);
    // around each command: the game before it, and after it with its mover
    void before(const Game &game, const Command &command);
    void after(const Game &game, int player);
    // over the game, in [0, 1]: villages claimed, or the peak built income's
    // share of all players'
    double progress(int player, StyleKinds::StyleKind kind) const;
    // so far, in `game` (the line's last position), in [0, 1]: villages
    // claimed, a unit of the player's standing on an unclaimed village
    // counting half (it takes it next turn), or the built income's share now
    double progressNow(const Game &game, int player, StyleKinds::StyleKind kind) const;

  private:
    int built(const Game &game, int player) const;
    int villages = 0;
    std::vector<int> claims, peak;
    // each city captured from someone: its capturer, and its income then
    std::map<int, std::pair<int, int>> captured;
    int taking = -1;
};

// Whether the player to move sees each of the search's tree roots exactly as
// the real game (their encoded views are equal): the condition for
// continuing a search's trees after a move (tree reuse). With ISMCTS the
// tree goes on whatever the move showed, with its guesses drawn afresh
// (BatchedSearch::redrawGuesses): false only if none could be drawn.
bool sameView(BatchedSearch &search, const Game &real, bool fullInformation);

// The decisions of a game searched one at a time, outside self-play (the
// terminal game's bot, the matches against the real game's AI, live play), as
// self-play makes them: the hidden state sampled from beliefs asked once a
// turn (with networkBeliefs, else the priors), and the last decision's trees
// continued after the command played (BatchedSearch::reuse) when it's still
// that player's turn and the move showed nothing new (sameView; with ISMCTS
// whatever it showed).
class DecisionSearch {
  public:
    // a search for the player to move; with `allowed`, only those root moves
    // (a forced plan's), in a fresh search
    SearchResult decide(const Game &game, Evaluator &evaluator, const SearchConfig &config,
                        bool networkBeliefs, std::uint64_t seed,
                        const std::vector<Command> *allowed = nullptr);
    // the command played after the last decide(), for the next one's reuse
    void played(const Command &command) { lastPlayed = command; }
    // whether the last decide() continued the previous decision's trees
    bool reused() const { return reusedLast; }
    // the last decide()'s result
    const SearchResult &lastResult() const { return result; }

  private:
    std::unique_ptr<BatchedSearch> last;
    std::optional<Command> lastPlayed;
    int lastTurn = -1, lastPlayer = -1;
    bool lastRestricted = false, reusedLast = false;
    SearchResult result;
    std::optional<Beliefs> beliefs;
    int beliefsTurn = -1, beliefsPlayer = -1;
};

// Plays the whole of the current player's turn, each command the most
// visited of a search on what that player can see (DecisionSearch: tree reuse
// as in self-play); returns the commands. The CLI's bot, with whichever
// evaluator. With `networkBeliefs`, the hidden state is sampled from beliefs
// the evaluator gives for the turn's first position (a request that
// wantsBeliefs, as in self-play), else from priorBeliefs.
// With `lastValue`, the search's value of the position at its last decision
// of the turn, for the player whose turn it was (NaN if it never searched).
// With `explain`, a few lines per decision appended to it: the command
// played and the root's leading moves, with their priors, visits and values.
// With a `plan`, before turn `planTurns` the player only chooses among the
// commands it allows, as in self-play (SelfPlayConfig::sidePlans). With
// `beforeApply`, it's called with each command just before it's applied
// (to play the same command in a game elsewhere first, such as the real
// game's, which may fix its random outcome).
std::vector<Command> playTurn(Game &game, Evaluator &evaluator,
                              const SearchConfig &config, std::mt19937_64 &rng,
                              bool networkBeliefs = false, float *lastValue = nullptr,
                              std::string *explain = nullptr, Plan plan = Plan::NONE,
                              int planTurns = 0,
                              const std::function<void(Game &, const Command &)> &beforeApply = {});
