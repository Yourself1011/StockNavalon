#include "game.h"

using namespace ImprovementTypes;

namespace {
bool isMapFeature(ImprovementType type) {
    return type == CITY || type == VILLAGE || type == RUIN ||
           type == LIGHTHOUSE;
}
} // namespace

bool Game::bridgeSpans(int tile) const {
    // a bridge spans water between land on opposite sides, north and south or
    // east and west: it can't lead out into the water. The player sees this
    // from the shore drawn on the water tile's sides.
    int x = tile % size, y = tile / size;
    auto land = [&](int nx, int ny) {
        return inBounds(nx, ny) && !TerrainTypes::isWater(tiles[index(nx, ny)].terrain);
    };
    return (land(x, y - 1) && land(x, y + 1)) || (land(x - 1, y) && land(x + 1, y));
}

bool Game::bridgeSideStep(int player, int from, int to) const {
    // only for a player whose techs don't open shallow water anyway
    const Player &p = players[player];
    if (!isBridge(to) || !settings.follows(RuleVersions::BRIDGE_SIDES) ||
        p.hasTech(TechTypes::FISHING) || p.hasTech(TechTypes::SAILING)) {
        return false;
    }
    int x = tileX(to), y = tileY(to);
    auto land = [&](int nx, int ny) {
        return inBounds(nx, ny) && !TerrainTypes::isWater(tiles[index(nx, ny)].terrain);
    };
    // the way it spans: north-south if it can, else east-west (game:
    // GetPossibleBridgeDirection, any land an anchor)
    bool northSouth = land(x, y - 1) && land(x, y + 1);
    bool eastWest = !northSouth && land(x - 1, y) && land(x + 1, y);
    int dx = x - tileX(from), dy = y - tileY(from);
    return (eastWest && dx == 0) || (northSouth && dy == 0);
}

bool Game::canBuild(int player, int tile, ImprovementType type, bool checkStars) const {
    if (type < FARM || type >= IMPROVEMENT_TYPE_SIZE) {
        return false;
    }
    const ImprovementData &data = improvementInfo(type);
    const Tile &t = tiles[tile];
    const Player &p = players[player];

    if (!explored(player, tile) || !p.hasTech(data.tech) ||
        (checkStars && p.stars < data.cost) || !data.terrain.test(t.terrain)) {
        return false;
    }
    int owner = tileOwner(tile);
    if (data.freelance ? (owner >= 0 && owner != player) : owner != player) {
        return false;
    }
    const Unit *unit = unitAt(tile);
    if (unit && hostile(player, unit->owner) && canSee(player, *unit)) {
        return false;
    }
    if (data.resource != ResourceTypes::NONE && t.resource != data.resource) {
        return false;
    }
    // a monument needs its task done, and is built once
    if (isMonument(type)) {
        int task = TaskTypes::taskFor(type);
        if (!p.tasksDone.test(task) || p.monumentsBuilt.test(task)) {
            return false;
        }
    }

    if (type == ROAD) {
        // a road can share its tile with a building, a ruin or a lighthouse,
        // but not a city or village
        bool feature = settings.follows(RuleVersions::ROADS_ON_RUINS_AND_LIGHTHOUSES)
                           ? t.building == CITY || t.building == VILLAGE
                           : isMapFeature(t.building);
        if (t.road || feature) {
            return false;
        }
    } else if (t.building != NONE || (t.road && TerrainTypes::isWater(t.terrain))) {
        return false;
    }

    if (type == BRIDGE && !bridgeSpans(tile)) {
        return false;
    }

    if (data.adjacency.any()) {
        bool found = false;
        forEachNeighbour(tile, [&](int n) {
            found |= data.adjacency.test(tiles[n].building) &&
                     tileOwner(n) == player;
        });
        if (!found) {
            return false;
        }
    }

    if (data.limited) {
        int city = t.territory;
        bool exists = false;
        forEachInRadius(cities[city].tile, Rules::MAX_BORDER_RADIUS, [&](int n) {
            exists |= tiles[n].territory == city && tiles[n].building == type;
        });
        if (exists) {
            return false;
        }
    }
    return true;
}

bool Game::canDestroy(int player, int tile) const {
    const Tile &t = tiles[tile];
    if (!players[player].hasTech(TechTypes::CHIVALRY) ||
        tileOwner(tile) != player) {
        return false;
    }
    // nothing can be done to a tile an enemy unit stands on
    const Unit *unit = unitAt(tile);
    if (unit && hostile(player, unit->owner) && canSee(player, *unit)) {
        return false;
    }
    if (isBridge(tile)) {
        // not from under a unit (which the game does then isn't known)
        return settings.follows(RuleVersions::DESTROY_BRIDGES) && !unit;
    }
    ImprovementType last = settings.follows(RuleVersions::DESTROY_MONUMENTS)
                               ? TOWEROFWISDOM
                               : WATERTEMPLE;
    return (t.building == RUIN && !settings.follows(RuleVersions::NO_DESTROY_RUINS)) ||
           (t.building >= FARM && t.building <= last);
}

void Game::refreshProducer(int tile) {
    Tile &t = tiles[tile];
    const ImprovementData &data = improvementInfo(t.building);
    int owner = tileOwner(tile);
    int count = 0;
    forEachNeighbour(tile, [&](int n) {
        count += data.adjacency.test(tiles[n].building) && tileOwner(n) == owner;
    });
    int level = std::min(count, MAX_BUILDING_LEVEL);
    int change = level - t.level;
    t.level = level;
    if (change != 0 && t.territory >= 0) {
        addPopulation(t.territory, change * data.population);
    }
}

void Game::refreshProducersAround(int tile) {
    if (!settings.follows(RuleVersions::PRODUCERS_BY_COLUMN)) {
        forEachNeighbour(tile, [&](int n) {
            if (isProducer(tiles[n].building)) {
                refreshProducer(n);
            }
        });
        return;
    }
    // the game's order: column by column from the west
    int x = tileX(tile), y = tileY(tile);
    for (int dx = -1; dx <= 1; dx++) {
        for (int dy = -1; dy <= 1; dy++) {
            if ((dx || dy) && inBounds(x + dx, y + dy) &&
                isProducer(tiles[index(x + dx, y + dy)].building)) {
                refreshProducer(index(x + dx, y + dy));
            }
        }
    }
}

void Game::placeBuilding(int player, int tile, ImprovementType type) {
    int current = currentPlayer;
    currentPlayer = player;
    players[player].stars += improvementInfo(type).cost;
    build(tile, type);
    currentPlayer = current;
    if (connectionsDue) {
        std::uint32_t due = connectionsDue;
        connectionsDue = 0;
        updateAllConnections(due);
    }
}

void Game::build(int tile, ImprovementType type) {
    const ImprovementData &data = improvementInfo(type);
    Tile &t = tiles[tile];
    Player &player = players[currentPlayer];
    player.stars -= data.cost;

    switch (type) {
    case HARVESTFRUIT:
    case HUNTING:
    case FISHING:
        t.resource = ResourceTypes::NONE;
        addPopulation(t.territory, data.population);
        return;
    case CLEARFOREST:
        t.terrain = TerrainTypes::FIELD;
        t.resource = ResourceTypes::NONE;
        player.stars += Rules::CLEAR_FOREST_REFUND;
        return;
    case BURNFOREST:
        t.terrain = TerrainTypes::FIELD;
        t.resource = ResourceTypes::CROP;
        return;
    case GROWFOREST:
        t.terrain = TerrainTypes::FOREST;
        t.resource = ResourceTypes::NONE;
        return;
    case ROAD:
    case BRIDGE:
        t.road = true;
        t.roadBuilder = currentPlayer;
        connectionsChanged();
        return;
    default:
        break;
    }

    // a building
    if (isMonument(type)) {
        player.monumentsBuilt.set(TaskTypes::taskFor(type));
    }
    t.building = type;
    if (!settings.follows(RuleVersions::BUILDINGS_KEEP_RESOURCES)) {
        t.resource = ResourceTypes::NONE;
    }
    // a temple starts at level 1 (TEMPLE_LEVEL_KEPT)
    t.level = isTemple(type) ? 1 : 0;
    t.builtTurn = turn;
    // the game connects a port before adding its population, and levels
    // the producers around last
    bool connectFirst = type == PORT && settings.follows(RuleVersions::POPULATION_STACK);
    if (connectFirst) {
        connectNow();
    }
    if (isProducer(type)) {
        refreshProducer(tile);
    } else {
        addPopulation(t.territory, data.population);
    }
    refreshProducersAround(tile);
    if (type == PORT && !connectFirst) {
        connectionsChanged();
    }
}

void Game::destroy(int tile) {
    Tile &t = tiles[tile];
    if (isBridge(tile)) {
        t.road = false;
        t.roadBuilder = -1;
        connectionsChanged();
        return;
    }
    ImprovementType type = t.building;
    const ImprovementData &data = improvementInfo(type);
    if (type != RUIN && t.territory >= 0) {
        // you lose what it gave
        int population = isProducer(type) ? t.level * data.population
                                          : data.population;
        addPopulation(t.territory, -population);
    }
    t.building = NONE;
    t.level = 0;
    refreshProducersAround(tile);
    // the game recomputes connections after any destroy
    if (type == PORT || settings.follows(RuleVersions::GAME_CONNECTIONS)) {
        connectionsChanged();
    }
}
