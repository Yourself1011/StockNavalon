#include "view.h"

PlayerView makeView(const Game &game, int player, bool everything) {
    PlayerView view;
    view.player = player;
    view.size = game.size;
    view.mapType = game.mapType;
    view.turn = game.turn;
    view.headStart.assign(game.players.size(), 0);
    view.bannedTechs.assign(game.players.size(), TechSet{});
    for (std::size_t i = 0; i < game.settings.bannedTechs.size() && i < game.players.size(); i++) {
        view.bannedTechs[i] = game.settings.bannedTechs[i];
    }
    for (std::size_t i = 0; i < game.players.size(); i++) {
        view.styles.push_back(game.style(static_cast<int>(i)));
    }
    for (std::size_t i = 0; i < game.players.size(); i++) {
        view.capitalIncome.push_back(game.capitalIncome(static_cast<int>(i)));
    }
    for (std::size_t i = 0; i < game.settings.headStart.size() && i < game.players.size(); i++) {
        view.headStart[i] = game.settings.headStart[i];
    }
    view.currentPlayer = game.currentPlayer;
    view.winner = game.winner;
    view.stars = game.players[player].stars;
    view.income = game.income(player);
    view.techs = game.players[player].techs;
    for (std::size_t i = 0; i < game.players.size(); i++) {
        const Player &p = game.players[i];
        int other = static_cast<int>(i);
        bool known = everything || other == player ||
                     game.players[player].hasMet(other);
        view.tribes.push_back(known ? std::optional(p.tribe) : std::nullopt);
        view.alive.push_back(p.alive);
        view.met.push_back(game.players[player].hasMet(other));
        view.effectsSincePublished.push_back(
            game.effectsSincePublished(player, other));
        view.effectsInLastChange.push_back(
            game.effectsInLastChange(player, other));
        // others' scores only update when they end their turn
        view.scores.push_back(everything || other == player
                                  ? game.score(other)
                                  : game.publishedScore(other));

        // only what this player is part of
        PlayerView::Relation relation;
        if (other != player) {
            const Player &me = game.players[player];
            std::uint32_t bit = std::uint32_t{1} << other;
            relation.peace = game.atPeace(player, other);
            relation.theyAsked = me.peaceRequests & bit;
            relation.weAsked = p.peaceRequests >> player & 1;
            relation.ourEmbassy = me.hasEmbassyWith(other);
            relation.theirEmbassy = p.hasEmbassyWith(player);
        }
        view.relations.push_back(relation);
    }
    view.scoreHistory = game.scoreHistory;
    for (std::size_t r = 0; r < game.scoreHistory.size(); r++) {
        view.effectsInChanges.push_back(
            game.scoreEffectHistory[r * game.players.size() + player]);
    }
    const Player &me = game.players[player];
    view.tasksDone = me.tasksDone;
    view.monumentsBuilt = me.monumentsBuilt;
    view.kills = me.kills;
    view.peacefulTurns = me.peacefulTurns;
    view.lighthousesFound = me.lighthousesFound;
    view.attackedOnTurns = me.attackedOnTurns;
    view.convertedAway = me.convertedAway;
    int count = game.size * game.size;
    view.firstOccupied.assign(game.firstOccupied.begin() + player * count,
                              game.firstOccupied.begin() + (player + 1) * count);

    view.tiles.resize(game.tiles.size());
    // the shore drawn on explored shallow water's four sides tells land from
    // water on the unexplored tiles beside it
    if (!everything) {
        for (int y = 0; y < game.size; y++) {
            for (int x = 0; x < game.size; x++) {
                int tile = game.index(x, y);
                if (game.explored(player, tile)) {
                    continue;
                }
                const int dx[] = {0, 0, -1, 1}, dy[] = {-1, 1, 0, 0};
                for (int d = 0; d < 4; d++) {
                    int nx = x + dx[d], ny = y + dy[d];
                    if (game.inBounds(nx, ny) && game.explored(player, game.index(nx, ny)) &&
                        game.tiles[game.index(nx, ny)].terrain == TerrainTypes::WATER) {
                        view.tiles[tile].knownLand =
                            !TerrainTypes::isWater(game.tiles[tile].terrain);
                        break;
                    }
                }
            }
        }
    }
    for (std::size_t i = 0; i < game.tiles.size(); i++) {
        int tile = static_cast<int>(i);
        const Tile &t = game.tiles[i];
        PlayerView::TileView &tv = view.tiles[i];
        if (!everything && !game.explored(player, tile)) {
            continue;
        }
        tv.explored = true;
        tv.terrain = t.terrain;
        if (everything || game.resourceVisible(player, t.resource)) {
            tv.resource = t.resource;
        }
        tv.building = t.building;
        tv.level = t.level;
        if (t.climate >= 0) {
            tv.climate = static_cast<TribeTypes::Tribe>(t.climate);
        }
        if (t.building == ImprovementTypes::LIGHTHOUSE) {
            for (std::size_t p = 0; p < game.players.size(); p++) {
                if (game.explored(static_cast<int>(p), tile)) {
                    tv.lighthouseFinders[game.players[p].tribe]++;
                }
            }
        }
        if (isTemple(t.building)) {
            tv.level = game.templeLevel(tile);
            tv.turnsToLevelUp = game.templeTurnsToLevelUp(tile);
        }
        tv.road = t.road;
        tv.ownRoad = t.road && t.roadBuilder == player;
        tv.owner = game.tileOwner(tile);

        int city = game.cityAt(tile);
        if (city >= 0) {
            const City &c = game.cities[city];
            tv.city = static_cast<int>(view.cities.size());
            view.cities.push_back({c.tile, c.owner, c.level, c.population,
                                   c.capitalOf, c.wall, c.parks});
        }

        const Unit *unit = game.unitAt(tile);
        if (unit && (everything || game.canSee(player, *unit))) {
            PlayerView::UnitView uv{.type = unit->type,
                                    .passenger = unit->passenger,
                                    .owner = unit->owner,
                                    .tile = tile,
                                    .hp = unit->hp,
                                    .maxHp = unit->maxHp,
                                    .kills = unit->kills,
                                    .veteran = unit->veteran,
                                    .hidden = unit->hidden};
            if (unit->owner == player) {
                uv.canMove = unit->canMove;
                uv.canAttack = unit->canAttack;
                uv.canAct = unit->canAct;
                uv.hiddenEnemyNear = game.hiddenEnemyNear(player, tile);
            }
            tv.unit = static_cast<int>(view.units.size());
            view.units.push_back(uv);
        }
    }
    return view;
}
