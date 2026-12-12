#include "record.h"
#include "parallel.h"
#include "search.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <random>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

Game GameRecord::start() const {
    return Game(fixedMap ? *fixedMap : generateMap(map), map.tribes,
                {.seed = gameSeed, .peaceTreaties = peaceTreaties,
                 .rulesVersion = rulesVersion,
                 .headStart = headStart, .capitalIncome = capitalIncome,
                 .incomeBonuses = incomeBonuses, .bannedTechs = bannedTechs, .styles = styles});
}

namespace {
// What the strategy styles' value term measures, over a game as it's
// replayed: per player, the villages it claimed itself, and the peak of the
// income it built (its income less what each city it captured earned when it
// took it, while it holds it; a claimed village, levels and buildings count,
// a conquest doesn't)
struct StrategyTally {
    int villages = 0;
    std::vector<int> claims;
    std::vector<int> peak;
    // each city captured from someone: its capturer, and its income then
    std::map<int, std::pair<int, int>> captured;
    int taking = -1;

    explicit StrategyTally(const Game &game)
        : claims(game.players.size(), 0), peak(game.players.size(), 0) {
        for (const Tile &tile : game.tiles) {
            villages += tile.building == ImprovementTypes::VILLAGE;
        }
    }
    int built(const Game &game, int player) const {
        int income = game.income(player);
        for (const auto &[city, taken] : captured) {
            if (taken.first == player && game.cities[city].owner == player) {
                income -= taken.second;
            }
        }
        return income;
    }
    void sample(const Game &game) {
        for (int p = 0; p < static_cast<int>(peak.size()); p++) {
            peak[p] = std::max(peak[p], built(game, p));
        }
    }
    void before(const Game &game, const Command &command) {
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
    void after(const Game &game, int player) {
        if (taking >= 0 && game.cities[taking].owner == player) {
            captured[taking] = {player, game.cityIncome(taking)};
        }
    }
    // a player's progress in a strategy over the game, in [0, 1]
    double progress(int player, StyleKinds::StyleKind kind) const {
        if (kind == StyleKinds::EXPANSION) {
            return villages ? static_cast<double>(claims[player]) / villages : 0.0;
        }
        int total = 0;
        for (int p : peak) {
            total += std::max(0, p);
        }
        return total ? static_cast<double>(std::max(0, peak[player])) / total : 0.0;
    }
};
} // namespace

void completeRecord(GameRecord &r) {
    Game game = r.start();
    StrategyTally tally(game);
    const int players = static_cast<int>(game.players.size());
    auto slot = [&](int turn, int player) {
        return static_cast<std::size_t>(turn) * players + player;
    };
    std::vector<float> lastValues(players, std::nanf(""));
    std::vector<double> valueSums;
    std::vector<int> valueCounts;
    r.turnStars.clear();
    r.turnIncome.clear();
    int turn = -1, mover = -1;
    for (std::size_t i = 0; i < r.moves.size(); i++) {
        if (game.turn != turn || game.currentPlayer != mover) {
            // the mover's stars and income as their turn starts
            turn = game.turn;
            mover = game.currentPlayer;
            r.turnStars.resize(slot(turn + 1, 0), -1);
            r.turnIncome.resize(r.turnStars.size(), -1);
            r.turnStars[slot(turn, mover)] = game.players[mover].stars;
            r.turnIncome[slot(turn, mover)] = game.income(mover);
            tally.sample(game);
        }
        float value = r.moves[i].rootValue;
        if (!std::isnan(value)) {
            lastValues[mover] = value;
            valueSums.resize(std::max(valueSums.size(), slot(turn + 1, 0)), 0);
            valueCounts.resize(valueSums.size(), 0);
            valueSums[slot(turn, mover)] += value;
            valueCounts[slot(turn, mover)]++;
        }
        tally.before(game, r.moves[i].command);
        const int player = game.currentPlayer;
        r.apply(game, i);
        tally.after(game, player);
    }
    tally.sample(game);
    r.winner = game.winner;
    r.turns = game.turn;
    // a cut-off game's values: each seat's last estimate, if any
    r.finalValues.clear();
    if (game.winner < 0 && std::any_of(lastValues.begin(), lastValues.end(),
                                       [](float v) { return !std::isnan(v); })) {
        r.finalValues = lastValues;
    }
    r.finalScores.clear();
    for (int p = 0; p < players; p++) {
        r.finalScores.push_back(game.score(p));
    }
    // the city counts, for the value target's early city term
    r.finalCities.assign(players, 0);
    for (const City &city : game.cities) {
        if (city.owner >= 0) {
            r.finalCities[city.owner]++;
        }
    }
    // each strategy-styled seat's progress in its strategy over the game,
    // for the value target's style term (StrategyTally)
    r.finalStyleProgress.clear();
    if (std::any_of(r.styles.begin(), r.styles.end(),
                    [](const PlayerStyle &s) { return s.kind != StyleKinds::UNIT; })) {
        for (int p = 0; p < players; p++) {
            const PlayerStyle style = game.style(p);
            r.finalStyleProgress.push_back(
                style.kind != StyleKinds::UNIT ? static_cast<float>(tally.progress(p, style.kind))
                                               : std::nanf(""));
        }
    }
    // for the side targets: who owns each tile now, and each player's latest
    // published score at each turn
    r.finalTerritory.resize(game.size * game.size);
    for (int t = 0; t < game.size * game.size; t++) {
        r.finalTerritory[t] = game.tileOwner(t);
    }
    // a player who's gone has nothing from then on
    r.turnStars.resize(slot(game.turn + 1, 0), -1);
    r.turnIncome.resize(r.turnStars.size(), -1);
    for (int p = 0; p < players; p++) {
        if (!game.players[p].alive) {
            r.turnStars[slot(game.turn, p)] = r.turnIncome[slot(game.turn, p)] = 0;
        }
    }
    r.turnValues.assign(slot(game.turn + 1, 0), std::nanf(""));
    for (std::size_t i = 0; i < valueSums.size() && i < r.turnValues.size(); i++) {
        if (valueCounts[i] > 0) {
            r.turnValues[i] = static_cast<float>(valueSums[i] / valueCounts[i]);
        }
    }
    r.turnScores.assign(slot(game.turn + 1, 0), 0);
    std::vector<int> latest(players, 0);
    std::size_t next = 0;
    for (int t = 0; t <= game.turn; t++) {
        for (; next < game.scoreHistory.size() && game.scoreHistory[next].turn <= t; next++) {
            latest[game.scoreHistory[next].player] = game.scoreHistory[next].score;
        }
        std::copy(latest.begin(), latest.end(), r.turnScores.begin() + slot(t, 0));
    }
}

bool GameRecord::replaysLegally() const {
    Game game = start();
    for (std::size_t i = 0; i < moves.size(); i++) {
        const RecordedMove &m = moves[i];
        // a mirrored game's Stay is the real game's, which allows it where
        // ours may not (the mirror plays it unchecked)
        bool mirroredStay = fixedMap && m.command.type == CommandTypes::STAY;
        if (game.gameOver() || game.currentPlayer != m.player ||
            !(mirroredStay || game.isLegal(m.command))) {
            return false;
        }
        apply(game, i);
        for (const Player &p : game.players) {
            if (p.stars < 0) {
                return false;
            }
        }
    }
    return true;
}

float GameRecord::styleValue(int player) const {
    if (player < 0 || player >= static_cast<int>(finalStyleProgress.size()) ||
        std::isnan(finalStyleProgress[player])) {
        return std::nanf("");
    }
    return 2 * finalStyleProgress[player] - 1;
}

float GameRecord::cityValue(int player) const {
    if (player >= static_cast<int>(finalCities.size())) {
        return 0;
    }
    int best = 0;
    for (std::size_t p = 0; p < finalCities.size(); p++) {
        if (static_cast<int>(p) != player) {
            best = std::max(best, finalCities[p]);
        }
    }
    int sum = finalCities[player] + best;
    return sum > 0 ? static_cast<float>(finalCities[player] - best) / sum : 0.0f;
}

float GameRecord::result(int player) const {
    return winner < 0 ? 0.0f : winner == player ? 1.0f : -1.0f;
}

float GameRecord::value(int player) const {
    if (winner >= 0 || player >= static_cast<int>(finalValues.size()) ||
        std::isnan(finalValues[player])) {
        return result(player);
    }
    return finalValues[player];
}

float GameRecord::scoreValue(int player, double scale) const {
    int best = 0;
    for (std::size_t p = 0; p < finalScores.size(); p++) {
        if (static_cast<int>(p) != player) {
            best = std::max(best, finalScores[p]);
        }
    }
    return static_cast<float>(std::tanh((finalScores.at(player) - best) / scale));
}

namespace {
void writeCommand(std::ostream &out, const Command &c) {
    out << ' ' << c.type << ' ' << c.from << ' ' << c.to << ' ' << c.arg;
}
Command readCommand(std::istream &in) {
    int type;
    Command c{CommandTypes::ENDTURN};
    in >> type >> c.from >> c.to >> c.arg;
    c.type = static_cast<CommandTypes::CommandType>(type);
    return c;
}
} // namespace

// Format, per game:
//   game <size> <map type> <map seed> <candidates> <tribes> <tribe>...
//        <game seed> <winner> <turns> <scores> <score>...
//        [<values> <value>... <tiles> <owner>... <scores> <score>... <fog>
//         <peace treaties> <cities> <city count>... <root values>
//         <diplomacy meets> <n> <turn stars>... <n> <turn income>...
//         <n> <turn values>... <adjacent pushes> <n> <head start>...
//         <n> <capital income>... <n> (<player> <from turn> <extra>)...
//         <catch-up> <pool opponent seat> rules <rules version>]
//        (final values, final territory, the score table, whether it was
//        played with fog and peace treaties, the final city counts, whether
//        move lines end with a root value, and whether diplomacy introduced
//        the sender; absent in older files, which replay without it)
//   <moves>
//   <player> <command> <visits> (<command> <count>)...   one line per move
// where a command is <type> <from> <to> <arg>. The map is regenerated from
// its settings, with the generator's defaults for everything else.
namespace {
// a move's forced outcome (with "forced" in the header, then its revealed
// tiles): 0 for none, else 1, the ruin's reward and tech,
// the converted unit's home, then the Explorer's tiles and the Daggers'
// (tile, facing) pairs, each a count (-1: not forced) and its entries
void writeForced(std::ostream &out, const std::optional<Game::Forced> &forced) {
    if (!forced) {
        out << " 0";
        return;
    }
    out << " 1 " << forced->ruinReward << ' ' << forced->ruinTech << ' ' << forced->convertedHome;
    out << ' ' << (forced->explored ? static_cast<int>(forced->explored->size()) : -1);
    for (int t : forced->explored.value_or(std::vector<int>{})) {
        out << ' ' << t;
    }
    out << ' ' << (forced->daggers ? static_cast<int>(forced->daggers->size()) : -1);
    for (auto [tile, facing] : forced->daggers.value_or(std::vector<std::pair<int, int>>{})) {
        out << ' ' << tile << ' ' << facing;
    }
}

std::optional<Game::Forced> readForced(std::istream &in) {
    int any = 0;
    in >> any;
    if (!any) {
        return std::nullopt;
    }
    Game::Forced f;
    int count;
    in >> f.ruinReward >> f.ruinTech >> f.convertedHome >> count;
    if (count >= 0) {
        f.explored.emplace(count);
        for (int &t : *f.explored) {
            in >> t;
        }
    }
    in >> count;
    if (count >= 0) {
        f.daggers.emplace(count);
        for (auto &[tile, facing] : *f.daggers) {
            in >> tile >> facing;
        }
    }
    return f;
}
} // namespace

namespace {
void writeRecords(std::ostream &out, const std::vector<GameRecord> &records) {
    for (const GameRecord &r : records) {
        out << "game " << r.map.size << ' ' << r.map.type << ' ' << r.map.seed
            << ' ' << r.map.candidates << ' ' << r.map.tribes.size();
        for (TribeTypes::Tribe t : r.map.tribes) {
            out << ' ' << t;
        }
        out << ' ' << r.gameSeed << ' ' << r.winner << ' ' << r.turns << ' '
            << r.finalScores.size();
        for (int s : r.finalScores) {
            out << ' ' << s;
        }
        out << ' ' << r.finalValues.size();
        for (float v : r.finalValues) {
            out << ' ' << v;
        }
        out << ' ' << r.finalTerritory.size();
        for (int owner : r.finalTerritory) {
            out << ' ' << owner;
        }
        out << ' ' << r.turnScores.size();
        for (int score : r.turnScores) {
            out << ' ' << score;
        }
        out << ' ' << r.fog << ' ' << r.peaceTreaties << ' ' << r.finalCities.size();
        for (int cities : r.finalCities) {
            out << ' ' << cities;
        }
        // each move line ends with its root value
        // the first two rule fixes, where older records kept them as flags
        // (rulesVersion, saved at the end, supersedes them)
        out << " 1 " << (r.rulesVersion >= RuleVersions::DIPLOMACY_MEETS);
        for (const std::vector<int> *table : {&r.turnStars, &r.turnIncome}) {
            out << ' ' << table->size();
            for (int v : *table) {
                out << ' ' << v;
            }
        }
        out << ' ' << r.turnValues.size();
        for (float v : r.turnValues) {
            out << ' ' << v;
        }
        out << ' ' << (r.rulesVersion >= RuleVersions::ADJACENT_PUSHES) << ' '
            << r.headStart.size();
        for (int stars : r.headStart) {
            out << ' ' << stars;
        }
        out << ' ' << r.capitalIncome.size();
        for (int stars : r.capitalIncome) {
            out << ' ' << stars;
        }
        out << ' ' << r.incomeBonuses.size();
        for (const IncomeBonus &b : r.incomeBonuses) {
            out << ' ' << b.player << ' ' << b.fromTurn << ' ' << b.extra;
        }
        out << ' ' << r.catchUp << ' ' << r.poolOpponentSeat << " rules " << r.rulesVersion
            << " seat " << r.seatZeroSide;
        // a mirrored game's forced outcomes (then every move line carries
        // one) and its own map, last as it runs to the end of the line
        const bool forced = std::any_of(r.moves.begin(), r.moves.end(), [](const RecordedMove &m) {
            return m.forced.has_value() || m.revealed.has_value();
        });
        if (forced) {
            out << " forced";
        }
        // each seat's banned techs, as a number whose bit t is tech t
        if (!r.bannedTechs.empty()) {
            out << " bans " << r.bannedTechs.size();
            for (const TechSet &banned : r.bannedTechs) {
                out << ' ' << banned.to_ullong();
            }
        }
        // each seat's style: its unit and strength, then its kind if any
        // seat's is a strategy
        if (!r.styles.empty()) {
            out << " styles " << r.styles.size();
            for (const PlayerStyle &style : r.styles) {
                out << ' ' << style.unit << ' ' << style.strength;
            }
            if (std::any_of(r.styles.begin(), r.styles.end(),
                            [](const PlayerStyle &s) { return s.kind != StyleKinds::UNIT; })) {
                out << " kinds";
                for (const PlayerStyle &style : r.styles) {
                    out << ' ' << style.kind;
                }
            }
            // their final progress in their strategies (nan for none)
            if (!r.finalStyleProgress.empty()) {
                out << " progress " << r.finalStyleProgress.size();
                for (float p : r.finalStyleProgress) {
                    out << ' ' << (std::isnan(p) ? -1.0f : p);
                }
            }
        }
        if (r.fixedMap) {
            out << " map ";
            writeMap(out, *r.fixedMap);
        }
        out << '\n' << r.moves.size() << '\n';
        for (const RecordedMove &m : r.moves) {
            out << m.player;
            writeCommand(out, m.command);
            out << ' ' << m.visits.size();
            for (const auto &[command, count] : m.visits) {
                writeCommand(out, command);
                out << ' ' << count;
            }
            out << ' ' << m.rootValue;
            if (forced) {
                writeForced(out, m.forced);
                // the tiles revealed after it: -1 for none, else the player
                // and the tiles
                if (m.revealed) {
                    out << ' ' << m.revealed->first << ' ' << m.revealed->second.size();
                    for (int t : m.revealed->second) {
                        out << ' ' << t;
                    }
                } else {
                    out << " -1";
                }
            }
            out << '\n';
        }
    }
}
} // namespace

namespace {
// `path` names the source in error messages
std::vector<GameRecord> readRecords(std::istream &in, const std::string &path) {
    std::vector<GameRecord> records;
    std::string word;
    while (in >> word) {
        if (word != "game") {
            throw std::runtime_error("Bad record file " + path);
        }
        GameRecord r;
        int type;
        std::size_t tribes, scores, values, moves;
        // the header is one line, its final values optional
        std::string line;
        std::getline(in, line);
        std::istringstream header(line);
        header >> r.map.size >> type >> r.map.seed >> r.map.candidates >> tribes;
        r.map.type = static_cast<MapTypes::MapType>(type);
        for (std::size_t i = 0; i < tribes; i++) {
            int t;
            header >> t;
            r.map.tribes.push_back(static_cast<TribeTypes::Tribe>(t));
        }
        header >> r.gameSeed >> r.winner >> r.turns >> scores;
        r.finalScores.resize(scores);
        for (int &s : r.finalScores) {
            header >> s;
        }
        if (!header) {
            throw std::runtime_error("Bad record header in " + path);
        }
        if (header >> values) {
            r.finalValues.resize(values);
            for (float &v : r.finalValues) {
                // "nan" doesn't parse as a float, so read words
                std::string word;
                header >> word;
                v = word == "nan" ? std::nanf("") : std::stof(word);
            }
        }
        std::size_t count;
        if (header >> count) {
            r.finalTerritory.resize(count);
            for (int &owner : r.finalTerritory) {
                header >> owner;
            }
        }
        if (header >> count) {
            r.turnScores.resize(count);
            for (int &score : r.turnScores) {
                header >> score;
            }
        }
        if (int fog; header >> fog) {
            r.fog = fog != 0;
        }
        if (int peace; header >> peace) {
            r.peaceTreaties = peace != 0;
        }
        if (header >> count) {
            r.finalCities.resize(count);
            for (int &cities : r.finalCities) {
                header >> cities;
            }
        }
        bool rootValues = false, forcedMoves = false, dropped = false;
        if (int flag; header >> flag) {
            rootValues = flag != 0;
        }
        // the rules version, where older records only had flags for the
        // first fixes: recorded before one, replayed without it
        r.rulesVersion = 0;
        if (int meets; header >> meets && meets) {
            r.rulesVersion = RuleVersions::DIPLOMACY_MEETS;
        }
        for (std::vector<int> *table : {&r.turnStars, &r.turnIncome}) {
            if (header >> count) {
                table->resize(count);
                for (int &v : *table) {
                    header >> v;
                }
            }
        }
        if (header >> count) {
            r.turnValues.resize(count);
            for (float &v : r.turnValues) {
                std::string word;
                header >> word;
                v = word == "nan" ? std::nanf("") : std::stof(word);
            }
        }
        if (int adjacent; header >> adjacent && adjacent) {
            r.rulesVersion = RuleVersions::ADJACENT_PUSHES;
        }
        if (header >> count) {
            r.headStart.resize(count);
            for (int &stars : r.headStart) {
                header >> stars;
            }
        }
        if (header >> count) {
            r.capitalIncome.resize(count);
            for (int &stars : r.capitalIncome) {
                header >> stars;
            }
        }
        if (header >> count) {
            r.incomeBonuses.resize(count);
            for (IncomeBonus &b : r.incomeBonuses) {
                header >> b.player >> b.fromTurn >> b.extra;
            }
        }
        if (int catchUp; header >> catchUp) {
            r.catchUp = catchUp != 0;
        }
        if (int seat; header >> seat) {
            r.poolOpponentSeat = seat;
        }
        // "rules <version>" since versions were saved; records written just
        // before have the third and fourth fixes as flags instead
        if (std::string word; header >> word) {
            if (word == "rules") {
                header >> r.rulesVersion;
                // which side sat in seat 0, since it was saved (older: 0)
                if (std::string next; header >> next && next == "seat") {
                    header >> r.seatZeroSide;
                    // a mirrored game's forced outcomes, and its own map
                    while (header >> next) {
                        if (next == "forced") {
                            forcedMoves = true;
                        } else if (next == "bans" || next == "gifts") {
                            // gifted techs (2026-12-08, encoding 19): a gift
                            // game no longer replays as played, so it's dropped
                            std::vector<TechSet> sets;
                            std::size_t seats;
                            header >> seats;
                            sets.resize(seats);
                            for (TechSet &set : sets) {
                                unsigned long long bits;
                                header >> bits;
                                set = TechSet(bits);
                            }
                            if (next == "bans") {
                                r.bannedTechs = sets;
                            } else {
                                dropped = std::any_of(sets.begin(), sets.end(),
                                                      [](const TechSet &s) { return s.any(); });
                            }
                        } else if (next == "styles") {
                            std::size_t seats;
                            header >> seats;
                            r.styles.resize(seats);
                            for (PlayerStyle &style : r.styles) {
                                int unit;
                                header >> unit >> style.strength;
                                style.unit = static_cast<UnitTypes::UnitType>(unit);
                            }
                        } else if (next == "progress") {
                            std::size_t seats;
                            header >> seats;
                            r.finalStyleProgress.resize(seats);
                            for (float &p : r.finalStyleProgress) {
                                header >> p;
                                if (p < 0) {
                                    p = std::nanf("");
                                }
                            }
                        } else if (next == "kinds") {
                            for (PlayerStyle &style : r.styles) {
                                int kind;
                                header >> kind;
                                style.kind = static_cast<StyleKinds::StyleKind>(kind);
                            }
                        } else if (next == "map") {
                            r.fixedMap = parseMap(header);
                        } else {
                            throw std::runtime_error("Bad record header in " + path);
                        }
                    }
                }
            } else {
                if (word == "1") {
                    r.rulesVersion = RuleVersions::UNSEEN_ZONE_OF_CONTROL;
                }
                if (int stomps; header >> stomps && stomps) {
                    r.rulesVersion = RuleVersions::EMBARK_STOMP;
                }
            }
        }
        if (!header && !header.eof()) {
            throw std::runtime_error("Bad record header in " + path);
        }
        in >> moves;
        r.moves.resize(moves);
        for (RecordedMove &m : r.moves) {
            std::size_t visits;
            in >> m.player;
            m.command = readCommand(in);
            in >> visits;
            m.visits.resize(visits);
            for (auto &[command, count] : m.visits) {
                command = readCommand(in);
                in >> count;
            }
            if (rootValues) {
                std::string word;
                in >> word;
                m.rootValue = word == "nan" ? std::nanf("") : std::stof(word);
            }
            if (forcedMoves) {
                m.forced = readForced(in);
                if (int player; in >> player && player >= 0) {
                    std::size_t count;
                    in >> count;
                    m.revealed.emplace(player, std::vector<int>(count));
                    for (int &t : m.revealed->second) {
                        in >> t;
                    }
                }
            }
        }
        if (!in) {
            throw std::runtime_error("Truncated record file " + path);
        }
        if (!dropped) {
            records.push_back(std::move(r));
        }
    }
    return records;
}
} // namespace

void saveRecords(const std::vector<GameRecord> &records, const std::string &path,
                 bool append) {
    std::ofstream out(path, append ? std::ios::app : std::ios::trunc);
    if (!out) {
        throw std::runtime_error("Can't write " + path);
    }
    writeRecords(out, records);
}

std::vector<GameRecord> loadRecords(const std::string &path) {
    std::ifstream in(path);
    if (!in) {
        throw std::runtime_error("Can't read " + path);
    }
    return readRecords(in, path);
}

std::string recordsToText(const std::vector<GameRecord> &records) {
    std::ostringstream out;
    writeRecords(out, records);
    return out.str();
}

std::vector<GameRecord> recordsFromText(const std::string &text) {
    std::istringstream in(text);
    return readRecords(in, "(text)");
}

void encodeExamples(const std::vector<GameRecord> &records,
                    const std::vector<std::pair<int, int>> &positions,
                    const EncodingConfig &config, const ExampleArrays &out,
                    int threads, const std::vector<int> &symmetries,
                    const ValueTarget &value) {
    if (!symmetries.empty() && symmetries.size() != positions.size()) {
        throw std::invalid_argument("Need one symmetry per position");
    }
    const std::size_t n = config.mapSize,
                      planes = planeCount(config) * n * n,
                      globals = globalCount(config),
                      actions = actionCount(config),
                      targets = targetCount(config),
                      side = sideTargetCount(config);
    // each record replayed once, in order, stopping at the positions asked for
    std::map<int, std::vector<std::pair<int, std::size_t>>> byRecord;
    for (std::size_t i = 0; i < positions.size(); i++) {
        auto [record, move] = positions[i];
        if (record < 0 || record >= static_cast<int>(records.size()) ||
            move < 0 ||
            move >= static_cast<int>(records[record].moves.size())) {
            throw std::out_of_range("No such recorded position");
        }
        byRecord[record].push_back({move, i});
    }
    std::vector<std::pair<int, std::vector<std::pair<int, std::size_t>>>> work(
        byRecord.begin(), byRecord.end());
    // each game replayed on its own thread; they write disjoint rows
    parallelFor(static_cast<int>(work.size()), threads, [&](int w) {
        auto &[index, wanted] = work[w];
        const GameRecord &record = records[index];
        std::sort(wanted.begin(), wanted.end());
        Game game = record.start();
        int at = 0;
        for (auto [move, i] : wanted) {
            // recorded commands were legal when played (the replay test
            // checks), so skip checking them again
            for (; at < move; at++) {
                record.apply(game, at);
            }
            const RecordedMove &m = record.moves[move];
            int player = game.currentPlayer;
            if (player != m.player) {
                throw std::runtime_error("Record doesn't replay: wrong player");
            }
            // a game played without fog is seen the way it was played
            encodeState(game, player, config, out.planes + i * planes,
                        out.globals + i * globals, !record.fog);
            legalMask(game, config, out.legal + i * actions);
            float *policy = out.policy + i * actions;
            std::fill(policy, policy + actions, 0.0f);
            double total = 0;
            const std::uint8_t *legal = out.legal + i * actions;
            for (const auto &[command, count] : m.visits) {
                int slot = encodeCommand(game, command, config);
                // A move the search found legal in a determinized game can
                // be illegal in the real one (a hidden unit in the way).
                // Gumbel search's target weighs every root move, so such
                // moves would put weight where the policy can't go.
                if (slot >= 0 && legal[slot]) {
                    policy[slot] += static_cast<float>(count);
                    total += count;
                }
            }
            if (total > 0) {
                for (std::size_t a = 0; a < actions; a++) {
                    policy[a] = static_cast<float>(policy[a] / total);
                }
            }
            // the result, or a lambda-return of the player's later turns'
            // search values ending in it; partly the position's own search
            // value
            double result = lambdaReturn(record, player, game.turn + 1, value.lambda,
                                         record.valueEstimates);
            if (value.searchWeight > 0 && !std::isnan(m.rootValue)) {
                result = (1 - value.searchWeight) * result + value.searchWeight * m.rootValue;
            }
            double target =
                (1 - value.cityWeight) * result + value.cityWeight * record.cityValue(player);
            // a strategy-styled seat's: partly how far it got in its strategy
            if (const float style = record.styleValue(player);
                value.styleWeight > 0 && !std::isnan(style)) {
                target = (1 - value.styleWeight) * target + value.styleWeight * style;
            }
            out.value[i] = static_cast<float>(target);
            out.valueWeight[i] = !record.valueCounts(game.turn) ? 0.0f
                                 : record.winner >= 0           ? 1.0f
                                                    : static_cast<float>(value.cutOffWeight);
            if (out.turnPositions) {
                // a player's turn is a run of their moves (two players
                // alternate; with more, a run is still one turn)
                int count = 0;
                for (int k = move; k >= 0 && record.moves[k].player == player; k--) {
                    count += !record.moves[k].visits.empty();
                }
                for (int k = move + 1; k < static_cast<int>(record.moves.size()) &&
                                       record.moves[k].player == player;
                     k++) {
                    count += !record.moves[k].visits.empty();
                }
                out.turnPositions[i] = static_cast<float>(count);
            }
            encodeTargets(game, player, config, out.targets + i * targets,
                          out.targetMasks + i * targets, !record.fog);
            if (out.sideTargets) {
                encodeSideTargets(record, game.turn, player, config,
                                  out.sideTargets + i * side, out.sideMasks + i * side);
                // they're about how the game went too
                if (!record.valueCounts(game.turn)) {
                    std::fill(out.sideMasks + i * side, out.sideMasks + (i + 1) * side,
                              std::uint8_t{0});
                }
            }
            if (!symmetries.empty()) {
                applySymmetry(symmetries[i], game.size, config,
                              out.planes + i * planes, out.legal + i * actions,
                              policy, out.targets + i * targets,
                              out.targetMasks + i * targets);
                if (out.sideTargets) {
                    using namespace SideTargets;
                    applySymmetry(symmetries[i], game.size, config, TERRITORY_CLASSES,
                                  out.sideTargets + i * side + TERRITORY);
                    applySymmetry(symmetries[i], game.size, config, TERRITORY_CLASSES,
                                  out.sideMasks + i * side + TERRITORY);
                }
            }
        }
    });
}

double lambdaReturn(const GameRecord &record, int player, int from, double lambda,
                    const std::vector<float> &values) {
    double ret = record.value(player);
    const int players = static_cast<int>(record.finalScores.size());
    if (lambda >= 1 || values.empty() || players == 0) {
        return ret;
    }
    int rows = static_cast<int>(values.size()) / players;
    for (int t = rows - 1; t >= std::max(from, 0); t--) {
        float v = values[static_cast<std::size_t>(t) * players + player];
        if (!std::isnan(v)) {
            ret = (1 - lambda) * v + lambda * ret;
        }
    }
    return ret;
}

void thinPolicyTargets(std::vector<GameRecord> &records, double share,
                       std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::bernoulli_distribution keep(share);
    for (GameRecord &r : records) {
        for (RecordedMove &m : r.moves) {
            if (!m.visits.empty() && !keep(rng)) {
                m.visits.clear();
            }
        }
    }
}

void keepSidePolicyTargets(std::vector<GameRecord> &records, int side) {
    for (GameRecord &r : records) {
        // seatZeroSide is the side in seat 0
        int seat = side == r.seatZeroSide ? 0 : 1;
        r.poolOpponentSeat = 1 - seat;
        for (RecordedMove &m : r.moves) {
            if (m.player != seat) {
                m.visits.clear();
            }
        }
    }
}

void encodeSideTargets(const GameRecord &record, int turn, int player,
                       const EncodingConfig &config, float *targets,
                       std::uint8_t *masks) {
    using namespace SideTargets;
    const int n = config.mapSize, count = sideTargetCount(config),
              players = static_cast<int>(record.finalScores.size());
    std::fill(targets, targets + count, 0.0f);
    std::fill(masks, masks + count, std::uint8_t{0});
    // the player's lead over the best opponent, squashed
    auto lead = [&](const int *scores) {
        int best = std::numeric_limits<int>::min();
        for (int q = 0; q < players; q++) {
            if (q != player) {
                best = std::max(best, scores[q]);
            }
        }
        return static_cast<float>(std::tanh((scores[player] - best) / SCORE_SCALE));
    };
    targets[SCORE_END] = lead(record.finalScores.data());
    masks[SCORE_END] = 1;
    if (!record.turnScores.empty()) {
        int rows = static_cast<int>(record.turnScores.size()) / players;
        int soon = turn + SOON_TURNS;
        targets[SCORE_SOON] = soon < rows ? lead(&record.turnScores[soon * players])
                                          : targets[SCORE_END];
        masks[SCORE_SOON] = 1;
    }
    // the player's own stars and income ECONOMY_TURNS later: their latest
    // turn by then, or their last one if the game ended first
    if (!record.turnStars.empty() && record.turnStars.size() == record.turnIncome.size()) {
        int rows = static_cast<int>(record.turnStars.size()) / players;
        for (int t = std::min(turn + ECONOMY_TURNS, rows - 1); t >= 0; t--) {
            std::size_t at = static_cast<std::size_t>(t) * players + player;
            if (record.turnStars[at] >= 0) {
                targets[STARS_AHEAD] = static_cast<float>(record.turnStars[at] / STARS_SCALE);
                targets[INCOME_AHEAD] = static_cast<float>(record.turnIncome[at] / INCOME_SCALE);
                masks[STARS_AHEAD] = masks[INCOME_AHEAD] = 1;
                break;
            }
        }
    }
    // short-term values: lambda-returns of the player's own search values,
    // from the game's value at the end back to this turn; a turn without one
    // passes the return on
    if (!record.turnValues.empty()) {
        for (std::size_t h = 0; h < SHORT_TERM_HORIZONS.size(); h++) {
            targets[SHORT_TERM_VALUE + h] = static_cast<float>(lambdaReturn(
                record, player, turn, 1 - 1 / SHORT_TERM_HORIZONS[h], record.turnValues));
            masks[SHORT_TERM_VALUE + h] = 1;
        }
    }
    // turns left, only where the game really ended: a cut-off game says
    // nothing about when its end would have come
    if (record.winner >= 0) {
        double left = std::min<double>(std::max(0, record.turns - turn), TURNS_LEFT_CAP);
        targets[TURNS_LEFT] = static_cast<float>(left / TURNS_LEFT_SCALE);
        masks[TURNS_LEFT] = 1;
    }
    const int size = record.map.size;
    if (static_cast<int>(record.finalTerritory.size()) == size * size && size <= n) {
        for (int y = 0; y < size; y++) {
            for (int x = 0; x < size; x++) {
                int owner = record.finalTerritory[y * size + x];
                int cls = owner == player ? 0 : owner < 0 ? 2 : 1;
                targets[TERRITORY + cls * n * n + y * n + x] = 1;
                for (int c = 0; c < TERRITORY_CLASSES; c++) {
                    masks[TERRITORY + c * n * n + y * n + x] = 1;
                }
            }
        }
    }
}

namespace {
std::size_t searchedMoves(const GameRecord &r) {
    return std::count_if(r.moves.begin(), r.moves.end(),
                         [](const RecordedMove &m) { return !m.visits.empty(); });
}
} // namespace

void ReplayBuffer::add(std::vector<GameRecord> games) {
    std::lock_guard<std::mutex> lock(mutex);
    for (GameRecord &g : games) {
        std::size_t moves = searchedMoves(g);
        searched += moves;
        total += moves;
        records.push_back(std::move(g));
    }
    // the oldest games out, keeping at least one
    std::size_t drop = 0;
    while (drop + 1 < records.size() && searched > maxPositions) {
        searched -= searchedMoves(records[drop]);
        drop++;
    }
    records.erase(records.begin(), records.begin() + drop);
}

void ReplayBuffer::save(const std::string &path) const {
    std::lock_guard<std::mutex> lock(mutex);
    saveRecords(records, path, false);
}

std::size_t ReplayBuffer::gameCount() const {
    std::lock_guard<std::mutex> lock(mutex);
    return records.size();
}

std::size_t ReplayBuffer::positions() const {
    std::lock_guard<std::mutex> lock(mutex);
    return searched;
}

std::size_t ReplayBuffer::added() const {
    std::lock_guard<std::mutex> lock(mutex);
    return total;
}

double ReplayBuffer::decidedShare() const {
    std::lock_guard<std::mutex> lock(mutex);
    if (records.empty()) {
        return 0;
    }
    auto decided = std::count_if(records.begin(), records.end(),
                                 [](const GameRecord &r) { return r.winner >= 0; });
    return static_cast<double>(decided) / static_cast<double>(records.size());
}

std::vector<std::pair<int, int>> ReplayBuffer::sample(int count,
                                                      std::uint64_t seed,
                                                      int perGame) const {
    std::lock_guard<std::mutex> lock(mutex);
    return sampleUnlocked(count, seed, perGame);
}

void ReplayBuffer::encode(const std::vector<std::pair<int, int>> &positions,
                          const EncodingConfig &config, const ExampleArrays &out,
                          int threads, const ValueTarget &value) const {
    std::lock_guard<std::mutex> lock(mutex);
    encodeExamples(records, positions, config, out, threads, {}, value);
}

void ReplayBuffer::encodeSample(int count, std::uint64_t seed, int perGame,
                                const EncodingConfig &config,
                                const ExampleArrays &out, int threads,
                                bool augment, const ValueTarget &value,
                                std::vector<std::pair<std::uint64_t, int>> *drawn) const {
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<std::pair<int, int>> positions = sampleUnlocked(count, seed, perGame);
    if (drawn) {
        drawn->clear();
        for (auto [record, move] : positions) {
            drawn->push_back({records[record].gameSeed, move});
        }
    }
    std::vector<int> symmetries;
    if (augment) {
        // a different stream from the sample's own
        std::mt19937_64 rng(seed ^ 0x9e3779b97f4a7c15ULL);
        std::uniform_int_distribution<int> pick(0, SYMMETRIES - 1);
        for (std::size_t i = 0; i < positions.size(); i++) {
            symmetries.push_back(pick(rng));
        }
    }
    encodeExamples(records, positions, config, out, threads, symmetries, value);
}

std::vector<std::uint64_t> ReplayBuffer::gameSeeds(bool withoutEstimates) const {
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<std::uint64_t> out;
    for (const GameRecord &r : records) {
        if (!withoutEstimates || r.valueEstimates.empty()) {
            out.push_back(r.gameSeed);
        }
    }
    return out;
}

std::vector<ReplayBuffer::TurnStart> ReplayBuffer::encodeTurnStarts(
    const std::vector<std::uint64_t> &seeds, const EncodingConfig &config,
    std::vector<float> &planes, std::vector<float> &globals, int threads) const {
    std::lock_guard<std::mutex> lock(mutex);
    std::unordered_map<std::uint64_t, std::size_t> index;
    for (std::size_t i = 0; i < records.size(); i++) {
        index[records[i].gameSeed] = i;
    }
    // each game's turn starts: its first move, and every move by a player
    // other than the last move's
    std::vector<std::size_t> games, first;
    std::vector<TurnStart> starts;
    for (std::uint64_t seed : seeds) {
        auto it = index.find(seed);
        if (it == index.end()) {
            continue;
        }
        const GameRecord &r = records[it->second];
        games.push_back(it->second);
        first.push_back(starts.size());
        for (std::size_t m = 0; m < r.moves.size(); m++) {
            if (m == 0 || r.moves[m].player != r.moves[m - 1].player) {
                starts.push_back({seed, 0, r.moves[m].player});
            }
        }
    }
    const std::size_t n = config.mapSize, p = planeCount(config) * n * n,
                      g = globalCount(config);
    planes.assign(starts.size() * p, 0.0f);
    globals.assign(starts.size() * g, 0.0f);
    parallelFor(static_cast<int>(games.size()), threads, [&](int k) {
        const GameRecord &r = records[games[k]];
        Game game = r.start();
        std::size_t at = first[k];
        for (std::size_t m = 0; m < r.moves.size(); m++) {
            if (m == 0 || r.moves[m].player != r.moves[m - 1].player) {
                starts[at].turn = game.turn;
                encodeState(game, game.currentPlayer, config, planes.data() + at * p,
                            globals.data() + at * g, !r.fog);
                at++;
            }
            r.apply(game, m);
        }
    });
    return starts;
}

void ReplayBuffer::setValueEstimates(const std::vector<TurnStart> &starts,
                                     const std::vector<float> &values) {
    if (values.size() != starts.size()) {
        throw std::invalid_argument("Need one value per turn start");
    }
    std::lock_guard<std::mutex> lock(mutex);
    std::unordered_map<std::uint64_t, std::size_t> index;
    for (std::size_t i = 0; i < records.size(); i++) {
        index[records[i].gameSeed] = i;
    }
    for (std::size_t i = 0; i < starts.size(); i++) {
        auto it = index.find(starts[i].gameSeed);
        if (it == index.end()) {
            continue;
        }
        GameRecord &r = records[it->second];
        const std::size_t players = r.finalScores.size();
        const std::size_t rows = static_cast<std::size_t>(r.turns) + 1;
        if (r.valueEstimates.size() != rows * players) {
            r.valueEstimates.assign(rows * players, std::nanf(""));
        }
        std::size_t at = static_cast<std::size_t>(starts[i].turn) * players + starts[i].player;
        if (at < r.valueEstimates.size()) {
            r.valueEstimates[at] = values[i];
        }
    }
}

std::vector<std::pair<int, int>> ReplayBuffer::sampleUnlocked(int count,
                                                              std::uint64_t seed,
                                                              int perGame) const {
    std::vector<std::pair<int, int>> out;
    if (searched == 0) {
        return out;
    }
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<std::size_t> pick(0, searched - 1);
    // the k-th searched move overall, found by game
    std::vector<std::size_t> starts;
    std::size_t total = 0;
    for (const GameRecord &r : records) {
        starts.push_back(total);
        total += searchedMoves(r);
    }
    perGame = std::max(1, perGame);
    while (static_cast<int>(out.size()) < count) {
        // a game, in proportion to its positions, then its positions
        std::size_t k = pick(rng);
        int game = static_cast<int>(
            std::upper_bound(starts.begin(), starts.end(), k) - starts.begin() - 1);
        const GameRecord &r = records[game];
        std::vector<int> searchedHere;
        for (std::size_t m = 0; m < r.moves.size(); m++) {
            if (!r.moves[m].visits.empty()) {
                searchedHere.push_back(static_cast<int>(m));
            }
        }
        std::uniform_int_distribution<std::size_t> within(0, searchedHere.size() - 1);
        for (int j = 0; j < perGame && static_cast<int>(out.size()) < count; j++) {
            out.push_back({game, searchedHere[within(rng)]});
        }
    }
    return out;
}

