/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file airport_ground_pathfinder.h Ground pathfinding for modular airports. */

#ifndef AIRPORT_GROUND_PATHFINDER_H
#define AIRPORT_GROUND_PATHFINDER_H

#include "tile_type.h"
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

struct Station;

/** Result of ground pathfinding */
struct AirportGroundPath {
	std::vector<TileIndex> tiles{}; ///< Tiles in the path (from start to goal)
	int cost = 0;                   ///< Cost of the path
	bool found = false;             ///< Whether a path was found
};

/**
 * Classification of a taxi path tile's segment type.
 *
 * This describes routing and safe-stop behaviour. It does *not* select a per-class
 * reservation algorithm: reservation scope comes from the aircraft's operation and the
 * single forward horizon built by BuildForwardReservationPlan, not from the segment the
 * aircraft happens to be standing in.
 */
enum class TaxiSegmentType : uint8_t {
	FreeMove, ///< Bidirectional taxiways, aprons, stands, hangars - traveled tiles claimed through the forward horizon
	OneWay,   ///< One-way taxiways - safe to queue on, and a boundary of the forward horizon
	Runway,   ///< Runway tiles - whole runway claimed via TryReserveContiguousModularRunway for an explicit landing/takeoff, traveled tiles only when crossing
};

/** A contiguous segment of same-type tiles within a taxi path. */
struct TaxiSegment {
	TaxiSegmentType type;
	uint16_t start_index;  ///< Index into TaxiPath::tiles (first tile of this segment)
	uint16_t end_index;    ///< Index into TaxiPath::tiles (last tile of this segment, inclusive)
};

/** A classified taxi path: the raw A* tile list plus segment decomposition. */
struct TaxiPath {
	std::vector<TileIndex> tiles;      ///< Full A* path (start to goal)
	std::vector<TaxiSegment> segments; ///< Classified segments over the tile list
	bool valid = false;                ///< Whether this path is usable
};

/* =========================================================================
 * Static (empty-airport) layout pathfinding
 *
 * Every function in this group depends strictly on the static airport tile
 * layout -- never on live aircraft positions, occupancy, or reservations.
 * Intermediate stands and helipads are never transitable: an aircraft may
 * start on one or end at its goal on one, never taxi across another.
 * ========================================================================= */

/**
 * Find an optimal ground path on the static (empty) airport layout from @p start to @p goal.
 *
 * Uses a transparent per-Airport crossing-required cache (cleared by Airport::MarkLayoutDirty)
 * for non-runway goals so pairs that statically require a runway crossing skip the strict pass
 * without ever changing the resulting path or cost.
 * @param st The station containing the airport.
 * @param start Starting tile.
 * @param goal Goal tile.
 * @param allow_runway_goal_crossing Allow crossing-fallback paths when the goal is a runway.
 * @return The path result.
 */
AirportGroundPath FindStaticAirportGroundPath(const Station *st, TileIndex start, TileIndex goal, bool allow_runway_goal_crossing = false);

/**
 * Build a classified taxi path on the static (empty) airport layout from @p start to @p goal.
 * @param st The station containing the airport.
 * @param start Starting tile.
 * @param goal Goal tile.
 * @param allow_runway_goal_crossing Allow crossing-fallback paths when the goal is a runway.
 * @return A TaxiPath with tiles and segments filled in.
 */
TaxiPath BuildStaticTaxiPath(const Station *st, TileIndex start, TileIndex goal, bool allow_runway_goal_crossing = false);

/**
 * Collect every one-way taxiway tile that lies on any equal-cost shortest static ground path
 * from @p start to @p goal, using the exact connectivity and step costs of
 * FindStaticAirportGroundPath without consulting any cache.
 *
 * Pure function of the static airport layout, independent of tile storage order and A*
 * tie-breaking. Appends matching tiles to @p out (may contain duplicates).
 * @param st The station.
 * @param start Starting tile.
 * @param goal Goal tile.
 * @param allow_runway_crossing Whether non-goal runways may be crossed perpendicularly.
 * @param[out] out Vector to append one-way tiles lying on optimal paths.
 * @param[out] out_cost Optional output for the shortest path cost when reachable.
 * @return True if @p goal is reachable from @p start.
 */
bool CollectShortestPathOneWayTiles(const Station *st, TileIndex start, TileIndex goal, bool allow_runway_crossing, std::vector<TileIndex> &out, int *out_cost = nullptr);

/**
 * One-way queue wait-for graph collected across all equal-cost shortest static paths.
 * Each node is a visited one-way tile; each directed edge (from, to) means an aircraft
 * waiting on safe-stop one-way tile @c from must reserve @c to before reaching its next
 * safe stop on some optimal path.
 */
struct ShortestPathQueueEdges {
	std::vector<TileIndex> nodes;
	std::vector<std::pair<TileIndex, TileIndex>> edges;
};

/**
 * Collect one-way queue wait-for nodes and edges across all equal-cost shortest static paths
 * from @p start to @p goal, using the exact connectivity and step costs of
 * FindStaticAirportGroundPath without consulting any cache.
 *
 * Pure function of the static airport layout, independent of tile storage order and A*
 * tie-breaking. Appends matching nodes and edges to @p out (may contain duplicates).
 * @param st The station.
 * @param start Starting tile.
 * @param goal Goal tile.
 * @param allow_runway_crossing Whether non-goal runways may be crossed perpendicularly.
 * @param is_departure Whether the routes belong to a departing aircraft (determines which
 *                     one-way tiles act as safe stops).
 * @param[out] out Graph container to append nodes and edges to.
 * @param[out] out_cost Optional output for the shortest path cost when reachable.
 * @return True if @p goal is reachable from @p start.
 */
bool CollectShortestPathOneWayQueueEdges(const Station *st, TileIndex start, TileIndex goal, bool allow_runway_crossing, bool is_departure, ShortestPathQueueEdges &out, int *out_cost = nullptr);

/**
 * Whether a stored route can still be driven on the static layout as it is now: every tile
 * from @p from onward is still part of the airport and every step is still a connection the
 * pathfinder would make. Layout only; occupancy and reservations are not consulted.
 * @param st The station the route runs through.
 * @param tiles The route.
 * @param from Index of the first tile not yet traversed.
 * @return True if the route from @p from onward is still walkable.
 */
bool IsAirportGroundRouteTraversable(const Station *st, std::span<const TileIndex> tiles, size_t from);

/**
 * The tiles an aircraft may taxi to from @p tile in one step, by static layout alone:
 * occupancy and reservations are not consulted. This is the pathfinder's own connection
 * rule, for callers that need to walk the taxi graph themselves.
 * @param st The station.
 * @param tile The tile to step from.
 * @param goal Where the walk is headed. A runway may only be joined along its length when
 *             it is the goal's runway, and a parking tile (stand/helipad) may only be
 *             entered when it is @p goal (or when @p allow_parking_endpoints is set).
 * @param allow_runway_crossing Whether other runways may be crossed.
 * @param allow_parking_endpoints When true, allow stepping into parking tiles as terminal
 *                                destinations (caller must not expand past them).
 * @return The connected neighbours.
 */
std::vector<TileIndex> GetAirportGroundNeighbours(const Station *st, TileIndex tile, TileIndex goal, bool allow_runway_crossing, bool allow_parking_endpoints = false);

/**
 * Check if a tile is a one-way taxiway tile.
 * @param st The station.
 * @param tile The tile to check.
 * @return True if the tile is a taxiway piece with one_way_taxi set.
 */
bool IsOneWayTaxiTile(const Station *st, TileIndex tile);

/**
 * Walk a path and group consecutive same-type tiles into segments.
 *
 * A segment type is a pure function of the tile's current layout metadata, so this is also
 * how a path that outlived the layout it was classified against -- one restored from a
 * savegame, or one whose tiles were retyped underneath it -- gets brought back in step
 * without rerouting it.
 * @param st The station.
 * @param tiles The path tiles.
 * @return Vector of classified segments.
 */
std::vector<TaxiSegment> ClassifyTaxiSegments(const Station *st, const std::vector<TileIndex> &tiles);

/* =========================================================================
 * Dynamic (runtime obstacle-avoiding) pathfinding
 *
 * Accounts for live aircraft obstacles via horizon-scoped @p avoid_tiles.
 * Never reads or writes the static per-Airport crossing-required cache.
 * ========================================================================= */

/**
 * Find a dynamic detour ground path from @p start to @p goal avoiding @p avoid_tiles
 * within the reservation horizon (up to the first safe stop after @p start).
 *
 * Never reads or writes Airport::modular_crossing_required_cache.
 * @param st The station containing the airport.
 * @param start Starting tile.
 * @param goal Goal tile (not exempt from @p avoid_tiles).
 * @param avoid_tiles Tiles the route may not pass through before reaching its first safe stop.
 * @param is_departure Whether the route is for a departing aircraft (scopes safe stops for @p avoid_tiles).
 * @param allow_runway_goal_crossing Allow crossing-fallback paths when the goal is a runway.
 * @return The path result.
 */
AirportGroundPath FindDynamicAirportGroundPath(const Station *st, TileIndex start, TileIndex goal, std::span<const TileIndex> avoid_tiles, bool is_departure, bool allow_runway_goal_crossing = false);

/**
 * Build a classified dynamic detour taxi path avoiding @p avoid_tiles within the reservation
 * horizon. Never reads or writes Airport::modular_crossing_required_cache.
 * @param st The station containing the airport.
 * @param start Starting tile.
 * @param goal Goal tile.
 * @param avoid_tiles Tiles the route may not pass through before reaching its first safe stop.
 * @param is_departure Whether the route is for a departing aircraft.
 * @param allow_runway_goal_crossing Allow crossing-fallback paths when the goal is a runway.
 * @return A TaxiPath with tiles and segments filled in.
 */
TaxiPath BuildDynamicTaxiPath(const Station *st, TileIndex start, TileIndex goal, std::span<const TileIndex> avoid_tiles, bool is_departure, bool allow_runway_goal_crossing = false);

#endif /* AIRPORT_GROUND_PATHFINDER_H */
