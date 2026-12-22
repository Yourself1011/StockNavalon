#pragma once

// Game records for training (docs/stockNavalon.md section 5). A record is
// the game's setup and its commands, not encoded positions: the engine is
// deterministic, so replaying the commands rebuilds every position exactly.
// That keeps a game to a few KB, and the records outlive encoding changes:
// positions are encoded when training reads them.

#include "command.h"
#include "encoding.h"
#include "game.h"
#include "mapgen.h"
#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Gumbel search's improved policy, stored as whole weights
constexpr int POLICY_WEIGHT_SCALE = 10000;

struct RecordedMove {
    int player;
    Command command;
    // the policy target's weights per root move, normalized when encoded:
    // the search's root visits, or with Gumbel search the improved policy in
    // units of 1 / POLICY_WEIGHT_SCALE; empty for a command the search didn't
    // choose (a random bot's)
    std::vector<std::pair<Command, int>> visits;
    // the search's value of the position for the player to move (its root
    // moves' values, weighted by visits), for the value target's search
    // term; NaN without one (a score evaluator's search, older records)
    float rootValue = std::nanf("");
    // the random part of its outcome, fixed (Game::forced) when another game
    // decided it (a game mirrored from the real one, whose ruins, Explorers
    // and conversions draw there): set again before the command on replay
    std::optional<Game::Forced> forced;
    // and tiles that game revealed for a player once the move was done (the
    // rest of an Explorer it finished later): revealed again after it
    std::optional<std::pair<int, std::vector<int>>> revealed;
};

struct GameRecord {
    MapGenSettings map;
    std::uint64_t gameSeed = 0;
    std::vector<RecordedMove> moves;
    // how it ended: the winner (-1 if the turn limit came first), the turn,
    // and each player's score
    int winner = -1, turns = 0;
    std::vector<int> finalScores;
    // For a game cut off by the turn limit, each seat's estimate of its
    // chances at the end: the root value of the search at its last decision
    // with the network, in [-1, 1]. NaN for a seat without one (a score
    // evaluator's searches estimate the score lead, not winning), and empty
    // for a decided game or an older record.
    std::vector<float> finalValues;
    // For the side targets (docs/encoding.md section 8.5), filled in when a
    // game ends; empty in older records:
    // the owner of each tile when the game ended, -1 for nobody (size x size)
    std::vector<int> finalTerritory;
    // each player's latest published score at each turn, turns x players
    std::vector<int> turnScores;
    // whether the game was played with fog; without it, its positions are
    // encoded with full information (SelfPlayConfig::fogShare)
    bool fog = true;
    // each player's stars and income at the start of each of their turns,
    // turns x players, -1 where they had no turn; for the side targets.
    // Empty in older records.
    std::vector<int> turnStars, turnIncome;
    // each player's mean root value over their decisions searched with the
    // network in each turn, turns x players, NaN where there were none; for
    // the short-term value targets. Empty in older records.
    std::vector<float> turnValues;
    // Reanalysis (ValueTarget::lambda): the training network's value of the
    // start of each player's turn, turns x players, NaN where none; filled in
    // the buffer (ReplayBuffer::setValueEstimates), never saved
    std::vector<float> valueEstimates;
    // whether peace treaties were allowed (GameSettings::peaceTreaties), so
    // a replay has the same legal commands
    bool peaceTreaties = true;
    // the rules the game was played by (GameSettings::rulesVersion): older
    // records replay by theirs
    int rulesVersion = RuleVersions::LATEST;
    // each player's head start in stars (GameSettings::headStart): a
    // handicap game's; empty for an ordinary game
    std::vector<int> headStart;
    // each player's capital income bonus (GameSettings::capitalIncome): a
    // handicap game's; empty for the usual
    std::vector<int> capitalIncome;
    // more capital income from a turn on (GameSettings::incomeBonuses): a
    // catch-up handicap game's
    std::vector<IncomeBonus> incomeBonuses;
    // each seat's banned techs (GameSettings::bannedTechs); empty for none
    std::vector<TechSet> bannedTechs;
    // each seat's style (GameSettings::styles); empty for none
    std::vector<PlayerStyle> styles;
    // a game with a strategy style: each seat's progress in its strategy
    // over the game, NaN for a seat without one; for the value target's
    // style term (ValueTarget::styleWeight). Expansion: the share of the
    // map's villages it claimed itself. Economy: its share of the players'
    // peak built income (its income less what each city it captured earned
    // when taken, while held). Empty otherwise.
    std::vector<float> finalStyleProgress;
    // a catch-up game, whether or not the boost was ever given: its value
    // targets only count from the boost on (valueCounts)
    bool catchUp = false;
    // in an opponent-pool game, the seat the earlier network played; -1 in an
    // ordinary game
    int poolOpponentSeat = -1;
    // each player's cities when the game ended, for the early city term of
    // the value target; empty in older records
    std::vector<int> finalCities;
    // in a match, the side that played seat 0 (the other side played seat
    // 1); saved since records kept it ("seat" in the header), else 0
    int seatZeroSide = 0;
    // ended by the stalemate cutoff (SelfPlayConfig::stallTurns) rather than
    // the turn limit; not saved with the record
    bool stalled = false;

    // the map itself, for a game whose map didn't come from our generator
    // (one mirrored from the real game); else the map is made from `map`
    std::optional<MapData> fixedMap;

    // the game before any command
    Game start() const;
    // plays move `i` on `game` (which must be just before it), its forced
    // outcome first if it had one
    void apply(Game &game, std::size_t i) const {
        const RecordedMove &m = moves[i];
        if (m.forced) {
            game.forced = *m.forced;
        }
        game.applyUnchecked(m.command);
        if (m.revealed) {
            game.revealRest(m.revealed->first, m.revealed->second);
        }
    }
    // Whether a position at this turn trains the value and the side heads
    // (everything about how the game went on). In a catch-up game, only from
    // the boost on: before it the position looks like an ordinary game's but
    // its future isn't (whoever falls behind gets help), so its result would
    // teach the value to expect rescues it can't see. The policy and belief
    // targets, about the position itself, always train.
    bool valueCounts(int turn) const {
        return !catchUp || (!incomeBonuses.empty() && turn >= incomeBonuses[0].fromTurn);
    }
    // whether every command is legal when replayed, and no player's stars go
    // below zero: a check that the record replays as it was played (a
    // mirrored game's Stay as the real game allowed it)
    bool replaysLegally() const;
    // +1 or -1 for a win or loss, 0 for a game cut off by the turn limit
    float result(int player) const;
    // The value target: the result if the game was decided; if it was cut
    // off, the player's final value, as a truncated game rather than a draw
    // (or 0 without one)
    float value(int player) const;
    // the final score lead, squashed into [-1, 1]
    float scoreValue(int player, double scale) const;
    // the final city lead: (the player's cities - the best opponent's) /
    // (their sum), in [-1, 1]; 0 without the counts
    float cityValue(int player) const;
    // a seat with a strategy style: its final progress in it, as 2 x
    // progress - 1, in [-1, 1]; NaN for a seat without one (or an older
    // record)
    float styleValue(int player) const;
};

// Keeps the search's visits (the policy target, and what makes a move a
// training position) on a random `share` of each record's moves, and drops
// them on the rest: a match's games, where every move had a full search, at
// self-play's density (SelfPlayConfig::fullShare)
void thinPolicyTargets(std::vector<GameRecord> &records, double share,
                       std::uint64_t seed);

// Drops the search's visits on every move but those of `side` (0 or 1, by
// seatZeroSide): of a match's games, only one side's moves to train on. The
// other seat is marked as an opponent pool game's is (poolOpponentSeat).
void keepSidePolicyTargets(std::vector<GameRecord> &records, int side);

// Records as text, one game after another; appends to the file, or replaces it
void saveRecords(const std::vector<GameRecord> &records, const std::string &path,
                 bool append = true);
std::vector<GameRecord> loadRecords(const std::string &path);
// the same text, as a string (games between processes)
// Fills in a record's outcome and targets from its moves (and their root
// values), by replaying it: the winner and turns, final scores, cities,
// territory and values, and per turn each player's stars and income as
// their turn started, published score and mean root value. What self-play
// records when a game ends, and what a game played elsewhere (a mirrored
// one) needs before it trains.
void completeRecord(GameRecord &record);

std::string recordsToText(const std::vector<GameRecord> &records);
std::vector<GameRecord> recordsFromText(const std::string &text);

// How the value target and its weight are made (docs/stockNavalon.md section
// 6). The target is about winning, GameRecord::value, blended with the final
// city lead only while `cityWeight` is above 0 (early in a run, while true
// results are scarce; cities are what a capture takes):
//   (1 - cityWeight) x value + cityWeight x GameRecord::cityValue.
// A position of a game cut off by the turn limit or a stalemate weighs
// `cutOffWeight`, a decided game's 1: cut-off targets carry little
// information but far outnumber real results.
struct ValueTarget {
    // The result part of the target, a lambda-return (Sutton and Barto):
    // from the game's value at the end back to the position, each of the
    // player's later turns blending in the training network's value of it
    // (GameRecord::valueEstimates, reanalysed), ret = (1 - lambda) x v +
    // lambda x ret. Over roughly the next 1 / (1 - lambda) turns, so a
    // capture that makes the next turns look better is credited at once, not
    // only through the result. 1: the result alone, as is a game not yet
    // reanalysed (the search values recorded come from the network that
    // played, whose biases the targets would learn). The position's own turn
    // is left out.
    double lambda = 1;
    double cityWeight = 0;
    // the share of the target from the position's own search value
    // (RecordedMove::rootValue), where there is one: (1 - searchWeight) x
    // the result + searchWeight x the search value, before the city term
    double searchWeight = 0;
    double cutOffWeight = 1;
    // For the positions of a seat with a strategy style: the share of the
    // target from how far it got in it, (1 - styleWeight) x the target above
    // + styleWeight x GameRecord::styleValue. The style is in the network's
    // input, so this teaches what a styled side's positions are worth to it
    // over the whole game (AlphaStar's pseudo-rewards for its strategy
    // statistics), where the search's nudge (SearchConfig::styleStrength)
    // only sees a turn or so ahead; ordinary positions keep pure results.
    double styleWeight = 0;
};

// The lambda-return for `player` from turn `from` on: the game's value
// (GameRecord::value), blended back through `values` (turns x players: the
// record's turnValues or valueEstimates) of the player's turns from..the end;
// a turn without one passes the return on. The game's value alone without
// values or with lambda 1.
double lambdaReturn(const GameRecord &record, int player, int from, double lambda,
                    const std::vector<float> &values);

// Training examples: positions picked as (record, move) pairs, each the
// position just before that move, for the player to move there. Arrays as
// in docs/encoding.md: planes [B][C][N][N], globals [B][G], legal [B][A],
// policy [B][A] (the visits, normalized), the value (GameRecord::value; about
// winning only, never the score: docs/stockNavalon.md section 6) and its
// weight [B], and the
// belief targets and masks [B][T].
struct ExampleArrays {
    float *planes, *globals;
    std::uint8_t *legal;
    float *policy, *value, *valueWeight, *targets;
    std::uint8_t *targetMasks;
    // the side targets and their masks [B][S]; skipped if null
    float *sideTargets = nullptr;
    std::uint8_t *sideMasks = nullptr;
    // [B]: how many positions with a policy target the position's player
    // had in that turn (counting itself), so training can weigh each player
    // turn the same however many moves it took; skipped if null
    float *turnPositions = nullptr;
};

// The side targets for `player` at game turn `turn` of a recorded game
// ([sideTargetCount] each): the score leads from its score table and final
// scores, the territory from its final map. Masked where the record has none.
void encodeSideTargets(const GameRecord &record, int turn, int player,
                       const EncodingConfig &config, float *targets,
                       std::uint8_t *masks);
// A styled seat's policy examples leave out its style's own moves
// (advancesStyle), and train no policy at all when less than this share of
// the target is left
constexpr double STYLE_TARGET_KEPT = 0.2;
// Each position's game is replayed to it, so the games are spread over
// `threads` threads. With `symmetries` (one per position), each example is
// seen through that symmetry of the map (applySymmetry).
void encodeExamples(const std::vector<GameRecord> &records,
                    const std::vector<std::pair<int, int>> &positions,
                    const EncodingConfig &config, const ExampleArrays &out,
                    int threads = 1,
                    const std::vector<int> &symmetries = {},
                    const ValueTarget &value = {});

// The recent games training draws from (docs/stockNavalon.md section 5):
// positions are sampled across all of them, so a minibatch isn't dominated
// by the neighbouring positions of one game, and the oldest games drop out
// as new ones come in.
//
// Safe to use from several threads (self-play adding while training reads).
// Indices from sample() only hold until the next add(), which can drop the
// oldest games, so a training thread uses encodeSample(), which does both at
// once.
class ReplayBuffer {
  public:
    explicit ReplayBuffer(std::size_t maxPositions) : maxPositions(maxPositions) {}

    void add(std::vector<GameRecord> games);
    // not while another thread adds
    const std::vector<GameRecord> &games() const { return records; }
    std::size_t gameCount() const;
    // positions with a policy target: moves the search chose
    std::size_t positions() const;
    // positions ever added, dropped ones included: the training throttle
    // counts against it
    std::size_t added() const;
    // the share of games decided by a capture rather than the turn limit
    double decidedShare() const;

    // `count` random positions with a policy target, in groups of `perGame`
    // from the same game: a game is replayed once for its whole group, and
    // positions far apart in a long game are rarely alike
    std::vector<std::pair<int, int>> sample(int count, std::uint64_t seed,
                                            int perGame = 1) const;
    void encode(const std::vector<std::pair<int, int>> &positions,
                const EncodingConfig &config, const ExampleArrays &out,
                int threads = 1, const ValueTarget &value = {}) const;
    // writes exactly the buffer's games to `path`, replacing it
    void save(const std::string &path) const;
    // sample() and encode() together, with no add() in between; with
    // `augment`, each example through a random symmetry of the map. With
    // `drawn`, also which positions they were, as (game seed, move): stable
    // while games come and go, so the same positions can be encoded again.
    void encodeSample(int count, std::uint64_t seed, int perGame,
                      const EncodingConfig &config, const ExampleArrays &out,
                      int threads = 1, bool augment = false,
                      const ValueTarget &value = {},
                      std::vector<std::pair<std::uint64_t, int>> *drawn = nullptr) const;

    // Reanalysis (ValueTarget::lambda), safe while games are added. The
    // seeds of the games held: all, or those without value estimates yet.
    std::vector<std::uint64_t> gameSeeds(bool withoutEstimates = false) const;
    // The position at the start of each player turn (its first decision) of
    // those games still held, encoded for the player to move as in training
    // (planes and globals, one after another), and which each is.
    struct TurnStart {
        std::uint64_t gameSeed;
        int turn, player;
    };
    std::vector<TurnStart> encodeTurnStarts(const std::vector<std::uint64_t> &seeds,
                                            const EncodingConfig &config,
                                            std::vector<float> &planes,
                                            std::vector<float> &globals,
                                            int threads = 1) const;
    // the network's value of each (games no longer held are skipped)
    void setValueEstimates(const std::vector<TurnStart> &starts,
                           const std::vector<float> &values);

  private:
    std::vector<std::pair<int, int>> sampleUnlocked(int count, std::uint64_t seed,
                                                    int perGame) const;
    mutable std::mutex mutex;
    std::size_t maxPositions, searched = 0, total = 0;
    std::vector<GameRecord> records;
};

