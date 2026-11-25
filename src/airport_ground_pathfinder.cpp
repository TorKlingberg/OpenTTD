/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file airport_ground_pathfinder.cpp Ground pathfinding for modular airports. */

#include "stdafx.h"
#include "debug.h"
#include "airport_ground_pathfinder.h"
#include "airport_pathfinder.h"
#include "map_func.h"
#include "modular_airport_cmd.h"
#include "station_base.h"
#include "aircraft.h"
#include "station_map.h"
#include "tile_map.h"
#include "table/airporttile_ids.h"
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>

#include "safeguards.h"

/** Maximum number of iterations for pathfinding (prevent infinite loops) */
static const int MAX_PATHFINDER_ITERATIONS = 1000;
static const size_t MAX_CROSSING_CACHE_SIZE = 4096;
static const int PASS_THROUGH_STAND_PENALTY = 5;
std::vector<uint64_t> _modular_airport_crossing_required_path_cache;

/** Bit in a crossing-cache key marking a route planned under the fixed-wing restriction. */
static constexpr uint64_t CROSSING_CACHE_FIXED_WING = 1ULL << 63;

static uint64_t BuildCrossingCacheKey(TileIndex start, TileIndex goal, GroundPathRestriction restriction)
{
	/* The two restrictions are separate routing worlds -- a pair that only a runway
	 * crossing connects for a fixed-wing aircraft may have an ordinary strict route for
	 * a helicopter, which taxis across helipads. Keying them together would teach one
	 * the other's failures. A tile index never reaches bit 31 (the largest map is
	 * 4096x4096), so the top bit of the key is free to carry the distinction. */
	uint64_t key = (static_cast<uint64_t>(start.base()) << 32) | static_cast<uint64_t>(goal.base());
	if (restriction == GroundPathRestriction::FixedWing) key |= CROSSING_CACHE_FIXED_WING;
	return key;
}

void NormalizeModularAirportCrossingPathCache()
{
	std::sort(_modular_airport_crossing_required_path_cache.begin(), _modular_airport_crossing_required_path_cache.end());
	_modular_airport_crossing_required_path_cache.erase(
			std::unique(_modular_airport_crossing_required_path_cache.begin(), _modular_airport_crossing_required_path_cache.end()),
			_modular_airport_crossing_required_path_cache.end());
	if (_modular_airport_crossing_required_path_cache.size() > MAX_CROSSING_CACHE_SIZE) {
		_modular_airport_crossing_required_path_cache.clear();
	}
}

void ClearModularAirportCrossingPathCache()
{
	_modular_airport_crossing_required_path_cache.clear();
}

static bool HasCrossingCacheKey(uint64_t key)
{
	return std::binary_search(_modular_airport_crossing_required_path_cache.begin(), _modular_airport_crossing_required_path_cache.end(), key);
}

static void EraseCrossingCacheKey(uint64_t key)
{
	auto it = std::lower_bound(_modular_airport_crossing_required_path_cache.begin(), _modular_airport_crossing_required_path_cache.end(), key);
	if (it != _modular_airport_crossing_required_path_cache.end() && *it == key) {
		_modular_airport_crossing_required_path_cache.erase(it);
	}
}

static bool InsertCrossingCacheKey(uint64_t key)
{
	auto it = std::lower_bound(_modular_airport_crossing_required_path_cache.begin(), _modular_airport_crossing_required_path_cache.end(), key);
	if (it != _modular_airport_crossing_required_path_cache.end() && *it == key) return false;
	_modular_airport_crossing_required_path_cache.insert(it, key);
	if (_modular_airport_crossing_required_path_cache.size() > MAX_CROSSING_CACHE_SIZE) _modular_airport_crossing_required_path_cache.clear();
	return true;
}

/** Node in the A* search */
struct PathNode {
	TileIndex tile;      ///< Tile position
	int g_cost;          ///< Cost from start to this node
	int f_cost;          ///< Estimated total cost (g_cost + heuristic)
	uint32_t sequence;    ///< Deterministic insertion order for equal-cost ties
	bool passed_safe_stop = false; ///< Route so far has reached a safe stop; see the avoid-set note in FindAirportGroundPath

	PathNode(TileIndex t, int g, int f, uint32_t seq, bool passed = false) : tile(t), g_cost(g), f_cost(f), sequence(seq), passed_safe_stop(passed) {}

	/** Comparison for priority queue (lower f_cost = higher priority) */
	bool operator>(const PathNode &other) const
	{
		if (this->f_cost != other.f_cost) return this->f_cost > other.f_cost;
		return this->sequence < other.sequence;
	}
};

/**
 * Check if a piece type is a non-taxiable building (aircraft cannot taxi through it).
 * @param piece_type The airport piece type.
 * @return True if it's a building that blocks taxiing.
 */
static bool IsNonTaxiableBuilding(ModularAirportPieceID piece_type)
{
	switch (piece_type) {
		case APT_BUILDING_1:
		case APT_BUILDING_2:
		case APT_BUILDING_3:
		case APT_ROUND_TERMINAL:
			return true;
		default:
			return false;
	}
}


/**
 * Restriction implied by an aircraft.
 * @param v The aircraft, or nullptr.
 * @return FixedWing for a fixed-wing aircraft, None otherwise.
 */
GroundPathRestriction GetGroundPathRestriction(const Aircraft *v)
{
	if (v == nullptr || v->subtype == AIR_HELICOPTER) return GroundPathRestriction::None;
	return GroundPathRestriction::FixedWing;
}

/**
 * Check if a piece type is an aircraft parking tile that should not be used as pass-through route.
 * @param piece_type The airport piece type.
 * @return True if this tile is parking-only (stand variants).
 */
static bool IsParkingOnlyTile(ModularAirportPieceID piece_type)
{
	return IsModularHelipadPiece(piece_type) || IsModularStandPiece(piece_type);
}

/**
 * Check if two runway tiles belong to the same contiguous runway strip.
 */
static bool IsSameContiguousRunway(const Station *st, TileIndex a, TileIndex b)
{
	const ModularAirportTileData *a_data = st->airport.GetModularTileData(a);
	const ModularAirportTileData *b_data = st->airport.GetModularTileData(b);
	if (a_data == nullptr || b_data == nullptr) return false;
	if (!IsModularRunwayPiece(a_data->piece_type) || !IsModularRunwayPiece(b_data->piece_type)) return false;

	const bool horizontal_a = (a_data->rotation % 2) == 0;
	const bool horizontal_b = (b_data->rotation % 2) == 0;
	if (horizontal_a != horizontal_b) return false;

	if (horizontal_a) {
		if (TileY(a) != TileY(b)) return false;
		const int y = TileY(a);
		const int x0 = std::min(TileX(a), TileX(b));
		const int x1 = std::max(TileX(a), TileX(b));
		for (int x = x0; x <= x1; ++x) {
			if (!IsRunwayPieceOnAxis(st->airport.GetModularTileData(TileXY(x, y)), true)) return false;
		}
		return true;
	}

	if (TileX(a) != TileX(b)) return false;
	const int x = TileX(a);
	const int y0 = std::min(TileY(a), TileY(b));
	const int y1 = std::max(TileY(a), TileY(b));
	for (int y = y0; y <= y1; ++y) {
		if (!IsRunwayPieceOnAxis(st->airport.GetModularTileData(TileXY(x, y)), false)) return false;
	}
	return true;
}

/**
 * Check if two tiles can be connected based on taxi directions.
 * @param st The station.
 * @param from Source tile.
 * @param to Destination tile.
 * @param from_data Tile data for @p from.
 * @param to_data Tile data for @p to.
 * @param v The aircraft (optional, for stand avoidance).
 * @param restriction Aircraft-type restriction.
 * @param goal The pathfinder goal, if any.
 * @param allow_runway_crossing Whether the constrained runway-crossing fallback is active.
 * @return True if connection is allowed.
 */
static bool CanTilesConnect(const Station *st, TileIndex from, TileIndex to, const ModularAirportTileData *from_data, const ModularAirportTileData *to_data, const Aircraft *v, GroundPathRestriction restriction, TileIndex goal = INVALID_TILE, bool allow_runway_crossing = false)
{
	if (from_data == nullptr || to_data == nullptr) return false;

	const int dx = TileX(to) - TileX(from);
	const int dy = TileY(to) - TileY(from);
	if (abs(dx) + abs(dy) != 1) return false;

	/* Determine direction from 'from' to 'to' and reverse */
	uint8_t dir_bit = 0;
	uint8_t reverse_dir_bit = 0;
	if (dy == -1) { dir_bit = 0x01; reverse_dir_bit = 0x04; } // North <-> South
	else if (dx == +1) { dir_bit = 0x02; reverse_dir_bit = 0x08; } // East <-> West
	else if (dy == +1) { dir_bit = 0x04; reverse_dir_bit = 0x01; } // South <-> North
	else if (dx == -1) { dir_bit = 0x08; reverse_dir_bit = 0x02; } // West <-> East

	/* Check outbound directions from 'from' */
	uint8_t from_dirs = CalculateAutoTaxiDirectionsForGfx(from_data->piece_type, from_data->rotation);
	if (IsTaxiwayPiece(from_data->piece_type) && from_data->one_way_taxi) {
		from_dirs = GetEffectiveTaxiDirections(from_dirs, from_data->user_taxi_dir_mask);
	}
	if ((from_dirs & dir_bit) == 0) return false;

	/* Check inbound directions into 'to' */
	const uint8_t to_auto = CalculateAutoTaxiDirectionsForGfx(to_data->piece_type, to_data->rotation);
	if ((to_auto & reverse_dir_bit) == 0) return false;

	/* A one-way tile may not be entered head-on against its arrow */
	if (IsTaxiwayPiece(to_data->piece_type) && to_data->one_way_taxi) {
		const uint8_t to_dirs = GetEffectiveTaxiDirections(to_auto, to_data->user_taxi_dir_mask);
		if ((to_dirs & reverse_dir_bit) != 0) return false;
	}

	const bool from_is_runway = IsModularRunwayPiece(from_data->piece_type);
	const bool to_is_runway = IsModularRunwayPiece(to_data->piece_type);

	/* Runway tiles may only connect along the same runway axis */
	if (from_is_runway && to_is_runway) {
		const bool from_horizontal = (from_data->rotation % 2) == 0;
		const bool to_horizontal = (to_data->rotation % 2) == 0;
		if (from_horizontal != to_horizontal) return false;
		if ((from_horizontal && dy != 0) || (!from_horizontal && dx != 0)) {
			if (!allow_runway_crossing) return false;
		}
	}

	/* Prefer to avoid entering runways from apron/taxiway tiles unless the runway
	 * tile is the explicit pathfinder goal (e.g. routing to a takeoff runway end). */
	if (!from_is_runway && to_is_runway && to != goal) {
		if (goal != INVALID_TILE && IsSameContiguousRunway(st, to, goal)) {
			/* allowed */
		} else {
			if (!allow_runway_crossing) return false;

			const bool to_horizontal = (to_data->rotation % 2) == 0;
			const bool entering_along_runway_axis = (to_horizontal && dy == 0) || (!to_horizontal && dx == 0);
			if (entering_along_runway_axis) return false;
		}
	}

	/* Don't allow taxiing through buildings */
	if (IsNonTaxiableBuilding(to_data->piece_type)) return false;

	/* Helipads are not valid pavement for fixed-wing aircraft */
	if (restriction == GroundPathRestriction::FixedWing && to != goal && IsModularHelipadPiece(to_data->piece_type)) {
		return false;
	}

	/* Avoid claimed stands */
	if (v != nullptr && IsParkingOnlyTile(to_data->piece_type) && to != v->tile && to != v->ground_path_goal) {
		Tile t(to);
		if (IsAirportTile(t) && HasAirportTileReservation(t) &&
				GetModularAirportTileReservationOwner(to) != v->index &&
				!IsModularReservationOwnerGone(to)) {
			return false;
		}
	}

	/* Explicit edge fences block movement in both directions */
	if (!(from_is_runway && to_is_runway && IsSameContiguousRunway(st, from, to))) {
		if (from_data->edge_block_mask & dir_bit) return false;
		if (to_data->edge_block_mask & reverse_dir_bit) return false;
	}

	return true;
}

/**
 * Get reachable neighbor tiles from a given tile.
 * @param st The station.
 * @param tile Current tile.
 * @param v The aircraft (optional, for stand avoidance).
 * @param restriction Aircraft-type restriction.
 * @param goal The pathfinder goal, if any.
 * @param allow_runway_crossing Whether the constrained runway-crossing fallback is active.
 * @return Vector of reachable neighbor tiles.
 */
static std::vector<std::pair<TileIndex, const ModularAirportTileData *>> GetReachableNeighbors(const Station *st, TileIndex tile, const Aircraft *v, GroundPathRestriction restriction, TileIndex goal = INVALID_TILE, bool allow_runway_crossing = false)
{
	std::vector<std::pair<TileIndex, const ModularAirportTileData *>> neighbors;
	neighbors.reserve(4);

	const ModularAirportTileData *tile_data = st->airport.GetModularTileData(tile);

	static constexpr int dx[] = {0, 1, 0, -1};  // N, E, S, W
	static constexpr int dy[] = {-1, 0, 1, 0};

	for (int i = 0; i < 4; i++) {
		TileIndex neighbor = tile + TileDiffXY(dx[i], dy[i]);
		if (!IsValidTile(neighbor) || !st->TileBelongsToAirport(neighbor)) continue;

		Tile t(neighbor);
		if (!IsAirport(t)) continue;

		const ModularAirportTileData *nb_data = st->airport.GetModularTileData(neighbor);
		if (CanTilesConnect(st, tile, neighbor, tile_data, nb_data, v, restriction, goal, allow_runway_crossing)) {
			neighbors.emplace_back(neighbor, nb_data);
		}
	}

	return neighbors;
}

std::vector<TileIndex> GetAirportGroundNeighbours(const Station *st, TileIndex tile, GroundPathRestriction restriction, TileIndex goal, bool allow_runway_crossing)
{
	std::vector<TileIndex> tiles;
	if (st->airport.GetModularTileData(tile) == nullptr) return tiles;
	for (const auto &[neighbour, data] : GetReachableNeighbors(st, tile, nullptr, restriction, goal, allow_runway_crossing)) {
		tiles.push_back(neighbour);
	}
	return tiles;
}

/**
 * Reconstruct path from goal to start using parent pointers.
 * @param parents Map of tile -> parent tile.
 * @param start Starting tile.
 * @param goal Goal tile.
 * @return Path from start to goal.
 */
static std::vector<TileIndex> ReconstructPath(const std::unordered_map<uint64_t, uint64_t> &parents, uint64_t start_state, uint64_t goal_state)
{
	std::vector<TileIndex> path;
	uint64_t current = goal_state;

	while (current != start_state) {
		path.push_back(TileIndex(static_cast<uint32_t>(current)));
		auto it = parents.find(current);
		if (it == parents.end()) break;
		current = it->second;
	}
	path.push_back(TileIndex(static_cast<uint32_t>(start_state)));

	/* Reverse to get path from start to goal */
	std::reverse(path.begin(), path.end());
	return path;
}

/** Step cost for entering @p neighbor on a ground path toward @p goal. */
static int GetGroundStepCost(const ModularAirportTileData *nb_data, TileIndex neighbor, TileIndex goal, bool allow_runway_crossing)
{
	int move_cost = 1;
	if (nb_data != nullptr) {
		switch (nb_data->piece_type) {
			case APT_GRASS_1: case APT_GRASS_2: case APT_GRASS_FENCE_SW:
			case APT_GRASS_FENCE_NE_FLAG: case APT_GRASS_FENCE_NE_FLAG_2:
				move_cost = 4;
				break;
			default: break;
		}

		/* Stands are valid transit nodes, but prefer not routing through
		 * unrelated stands when alternatives exist. */
		if (neighbor != goal && IsParkingOnlyTile(nb_data->piece_type)) {
			move_cost += PASS_THROUGH_STAND_PENALTY;
		}

		/* In crossing fallback mode, strongly prefer non-runway alternatives. */
		if (allow_runway_crossing && neighbor != goal && IsModularRunwayPiece(nb_data->piece_type)) {
			move_cost += 8;
		}
	}
	return move_cost;
}

/**
 * Find a ground path from start to goal within an airport using A* algorithm.
 * @param st The station containing the airport.
 * @param start Starting tile.
 * @param goal Goal tile.
 * @param v The aircraft (optional, for reservation checking).
 * @param allow_runway_goal_crossing Allow crossing-fallback paths when the goal is a runway.
 * @param update_cache Whether the crossing-required cache may be written.
 * @param restriction Aircraft-type restriction; pass one explicitly when @p v is nullptr.
 * @param avoid_tiles Tiles to avoid within the reservation horizon.
 * @param is_departure Whether the route is for a departing aircraft (scopes safe stops for @p avoid_tiles).
 * @return The path result.
 */
AirportGroundPath FindAirportGroundPath(const Station *st, TileIndex start, TileIndex goal, const Aircraft *v, bool allow_runway_goal_crossing, bool update_cache, GroundPathRestriction restriction, std::span<const TileIndex> avoid_tiles, bool is_departure)
{
	if (restriction == GroundPathRestriction::FromAircraft) restriction = GetGroundPathRestriction(v);

	/* A restricted run answers a different question than the cache stores. The cache is
	 * keyed on (start, goal, restriction) only and is *saved*, so letting an avoid-set
	 * failure write it would teach "this pair needs a runway crossing" permanently, on
	 * the strength of a ban that applied for one tick. Neither read nor write here. */
	const bool cacheable = avoid_tiles.empty();
	update_cache = update_cache && cacheable;

	const auto is_avoided = [&avoid_tiles](TileIndex tile) {
		return std::find(avoid_tiles.begin(), avoid_tiles.end(), tile) != avoid_tiles.end();
	};

	/* The avoid-set is scoped to the reservation horizon, not the whole route.
	 * BuildForwardReservationPlan stops claiming at the first safe stop after the start,
	 * so a tile the route only touches beyond that point is never claimed and is not an
	 * obstacle. Banning it for the whole route would discard exactly the alternative the
	 * ban exists to find: where the shortest route is blocked at A, a route that queues
	 * on a one-way tile first and only reaches A later is reservable right now.
	 *
	 * Search state is therefore (tile, has the route reached a safe stop yet). With an
	 * empty avoid-set the flag is never set, so the state space, tie-break order and
	 * results are bit-identical to a plain tile-keyed search. */
	const bool track_horizon = !avoid_tiles.empty();
	const auto state_key = [](TileIndex tile, bool passed) -> uint64_t {
		return static_cast<uint64_t>(tile.base()) | (passed ? (1ULL << 32) : 0ULL);
	};

	/* Validate inputs */
	if (st == nullptr || !IsValidTile(start) || !IsValidTile(goal)) {
		return AirportGroundPath{};
	}

	if (!st->TileBelongsToAirport(start) || !st->TileBelongsToAirport(goal)) {
		return AirportGroundPath{};
	}

	/* Check if modular airport */
	if (!st->airport.blocks.Test(AirportBlock::Modular)) {
		return AirportGroundPath{};
	}

	/* If start == goal, return immediate success */
	if (start == goal) {
		AirportGroundPath result;
		result.tiles.push_back(start);
		result.cost = 0;
		result.found = true;
		return result;
	}

	auto run_pathfind = [&](bool allow_runway_crossing, bool use_vehicle_stand_avoidance = true) {
		const Aircraft *path_v = use_vehicle_stand_avoidance ? v : nullptr;
		AirportGroundPath result;

		std::priority_queue<PathNode, std::vector<PathNode>, std::greater<PathNode>> open_set;
		std::unordered_map<uint64_t, int> g_costs;
		std::unordered_map<uint64_t, uint64_t> parents;
		uint32_t sequence = 0;
		const uint64_t start_state = state_key(start, false);

		/* Prevent revisits on the candidate route itself. The horizon flag makes two
		 * states for one physical tile, so the ordinary g-cost check cannot detect a
		 * route that reaches a tile before a safe stop and returns to it afterwards.
		 * Do not close the opposite state globally: a distinct, non-revisiting route
		 * may legitimately merge there after reaching a safe stop. */
		const auto current_path_contains = [&](uint64_t current_state, TileIndex tile) {
			while (true) {
				if (TileIndex(static_cast<uint32_t>(current_state & 0xFFFFFFFFULL)) == tile) return true;
				if (current_state == start_state) return false;
				auto it = parents.find(current_state);
				if (it == parents.end()) return false;
				current_state = it->second;
			}
		};

		int h_start = DistanceManhattan(start, goal);
		open_set.emplace(start, 0, h_start, sequence++, false);
		g_costs[start_state] = 0;

		int iterations = 0;
		while (!open_set.empty() && iterations < MAX_PATHFINDER_ITERATIONS) {
			iterations++;

			PathNode current = open_set.top();
			open_set.pop();
			const uint64_t current_state = state_key(current.tile, current.passed_safe_stop);
			if (track_horizon) {
				auto best = g_costs.find(current_state);
				if (best == g_costs.end() || current.g_cost != best->second) continue;
			}

			if (current.tile == goal) {
				result.tiles = ReconstructPath(parents, start_state,
						state_key(goal, current.passed_safe_stop));
				/* Guard the invariant rather than trust it: a revisiting route is never
				 * correct, and callers treat "not found" as "wait on the direct route",
				 * which is the safe answer. */
				if (track_horizon) {
					std::vector<TileIndex> sorted = result.tiles;
					std::sort(sorted.begin(), sorted.end());
					if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end()) {
						return AirportGroundPath{};
					}
				}
				result.cost = current.g_cost;
				result.found = true;
				return result;
			}

			auto neighbors = GetReachableNeighbors(st, current.tile, path_v, restriction, goal, allow_runway_crossing);
			for (const auto &[neighbor, nb_data] : neighbors) {
				/* Inside the horizon the ban applies; past the first safe stop it lifts. */
				if (track_horizon && !current.passed_safe_stop && is_avoided(neighbor)) continue;
				if (track_horizon && current_path_contains(current_state, neighbor)) continue;
				const bool neighbor_passed = track_horizon &&
						(current.passed_safe_stop || IsModularSafeStopTile(st, neighbor, goal, is_departure));
				const int move_cost = GetGroundStepCost(nb_data, neighbor, goal, allow_runway_crossing);

				int tentative_g = current.g_cost + move_cost;
				const uint64_t neighbor_state = state_key(neighbor, neighbor_passed);
				auto it = g_costs.find(neighbor_state);
				if (it == g_costs.end() || tentative_g < it->second) {
					g_costs[neighbor_state] = tentative_g;
					parents[neighbor_state] = state_key(current.tile, current.passed_safe_stop);

					int h = DistanceManhattan(neighbor, goal);
					open_set.emplace(neighbor, tentative_g, tentative_g + h, sequence++, neighbor_passed);
				}
			}
		}

		return result;
	};

	const ModularAirportTileData *goal_data = st->airport.GetModularTileData(goal);
	const bool goal_is_runway = (goal_data != nullptr && IsModularRunwayPiece(goal_data->piece_type));
	const uint64_t crossing_key = BuildCrossingCacheKey(start, goal, restriction);
	const bool prefer_crossing = cacheable && !goal_is_runway && HasCrossingCacheKey(crossing_key);

	/* Learned crossing-required pair: go straight to crossing-capable pass.
	 * This cache is saved because it changes live path choices. Diagnostic
	 * probes (update_cache=false) read the learned preference but never write,
	 * so unsaved rate-limit gating cannot diverge cache state across MP clients. */
	if (prefer_crossing) {
		AirportGroundPath cached_crossing = run_pathfind(true);
		if (cached_crossing.found) return cached_crossing;
		if (update_cache) EraseCrossingCacheKey(crossing_key);
	}

	/* First pass: strict mode blocks non-goal runway entry from taxi/apron tiles. */
	AirportGroundPath strict = run_pathfind(false);
	if (strict.found) {
		if (update_cache) EraseCrossingCacheKey(crossing_key);
		return strict;
	}

	/* For runway goals, only allow crossing fallback when explicitly requested.
	 * Without this gate, crossing paths to runways get selected over temporarily-blocked
	 * non-crossing paths, adding unnecessary runway contention. */
	if (goal_is_runway && !allow_runway_goal_crossing) return strict;

	/* Fallback: allow constrained perpendicular runway crossing. */
	AirportGroundPath crossing = run_pathfind(true);
	if (crossing.found && update_cache) {
		/* Only teach the saved crossing cache when strict routing fails by static layout
		 * topology alone -- never when strict failed only because an intermediate stand
		 * was transiently occupied by another aircraft. */
		const bool layout_requires_crossing = (v == nullptr) || !run_pathfind(false, false).found;
		if (layout_requires_crossing) {
			const bool is_new_pair = InsertCrossingCacheKey(crossing_key);
			if (is_new_pair) {
				Debug(Facility::Misc, Severity::Warning, "[ModAp] pathfind-crossing-required: from={} to={} cost={} strict_failed",
					start.base(), goal.base(), crossing.cost);
			}
		}
	}
	return crossing;
}

namespace {

struct ShortestPathDag {
	std::unordered_map<uint32_t, int> g_costs;
	std::unordered_map<uint32_t, std::vector<TileIndex>> preds;
	int goal_cost = INT_MAX;
	bool found = false;
};

ShortestPathDag BuildShortestPathDag(const Station *st, TileIndex start, TileIndex goal, bool allow_runway_crossing, GroundPathRestriction restriction, bool avoid_other_stands)
{
	assert(restriction != GroundPathRestriction::FromAircraft);
	ShortestPathDag dag;
	if (st == nullptr || !IsValidTile(start) || !IsValidTile(goal)) return dag;
	if (!st->TileBelongsToAirport(start) || !st->TileBelongsToAirport(goal)) return dag;
	if (!st->airport.blocks.Test(AirportBlock::Modular)) return dag;

	if (start == goal) {
		dag.g_costs[start.base()] = 0;
		dag.goal_cost = 0;
		dag.found = true;
		return dag;
	}

	std::priority_queue<PathNode, std::vector<PathNode>, std::greater<PathNode>> open_set;
	uint32_t sequence = 0;

	const int h_start = DistanceManhattan(start, goal);
	open_set.emplace(start, 0, h_start, sequence++, false);
	dag.g_costs[start.base()] = 0;

	/* DistanceManhattan is consistent with minimum step cost 1, so every node is first
	 * popped at its optimal g-cost and any node on an optimal path has f_cost <= goal_cost.
	 * Keep expanding until f_cost exceeds goal_cost so every equal-cost predecessor is
	 * recorded, regardless of tie-breaking order. */
	while (!open_set.empty()) {
		const PathNode current = open_set.top();
		open_set.pop();

		if (current.f_cost > dag.goal_cost) break;

		auto best = dag.g_costs.find(current.tile.base());
		if (best == dag.g_costs.end() || current.g_cost != best->second) continue;

		if (current.tile == goal) {
			if (current.g_cost < dag.goal_cost) dag.goal_cost = current.g_cost;
			continue;
		}

		for (const auto &[neighbor, nb_data] : GetReachableNeighbors(st, current.tile, nullptr, restriction, goal, allow_runway_crossing)) {
			if (avoid_other_stands && neighbor != goal && IsParkingOnlyTile(nb_data->piece_type)) continue;

			const int tentative_g = current.g_cost + GetGroundStepCost(nb_data, neighbor, goal, allow_runway_crossing);
			if (tentative_g > dag.goal_cost) continue;

			const uint32_t nb_key = neighbor.base();
			auto it = dag.g_costs.find(nb_key);
			if (it == dag.g_costs.end() || tentative_g < it->second) {
				dag.g_costs[nb_key] = tentative_g;
				dag.preds[nb_key] = {current.tile};
				const int f = tentative_g + DistanceManhattan(neighbor, goal);
				if (f <= dag.goal_cost) open_set.emplace(neighbor, tentative_g, f, sequence++, false);
			} else if (tentative_g == it->second) {
				dag.preds[nb_key].push_back(current.tile);
			}
		}
	}

	dag.found = (dag.goal_cost != INT_MAX);
	return dag;
}

} // namespace

bool CollectShortestPathOneWayTiles(const Station *st, TileIndex start, TileIndex goal, bool allow_runway_crossing, GroundPathRestriction restriction, std::vector<TileIndex> &out, int *out_cost, bool avoid_other_stands)
{
	const ShortestPathDag dag = BuildShortestPathDag(st, start, goal, allow_runway_crossing, restriction, avoid_other_stands);
	if (!dag.found) return false;
	if (out_cost != nullptr) *out_cost = dag.goal_cost;

	std::vector<TileIndex> stack{goal};
	std::unordered_set<uint32_t> visited{goal.base()};
	while (!stack.empty()) {
		const TileIndex tile = stack.back();
		stack.pop_back();
		if (IsOneWayTaxiTile(st, tile)) out.push_back(tile);
		auto it = dag.preds.find(tile.base());
		if (it == dag.preds.end()) continue;
		for (TileIndex prev : it->second) {
			if (visited.insert(prev.base()).second) stack.push_back(prev);
		}
	}
	return true;
}

bool CollectShortestPathOneWayQueueEdges(const Station *st, TileIndex start, TileIndex goal, bool allow_runway_crossing, GroundPathRestriction restriction, bool is_departure, bool avoid_other_stands, ShortestPathQueueEdges &out, int *out_cost)
{
	const ShortestPathDag dag = BuildShortestPathDag(st, start, goal, allow_runway_crossing, restriction, avoid_other_stands);
	if (!dag.found) return false;
	if (out_cost != nullptr) *out_cost = dag.goal_cost;

	/* Walk backward from goal to isolate the optimal-path subgraph. */
	std::vector<TileIndex> stack{goal};
	std::unordered_set<uint32_t> on_opt{goal.base()};
	std::vector<TileIndex> topo;
	while (!stack.empty()) {
		const TileIndex tile = stack.back();
		stack.pop_back();
		topo.push_back(tile);
		auto it = dag.preds.find(tile.base());
		if (it == dag.preds.end()) continue;
		for (TileIndex prev : it->second) {
			if (on_opt.insert(prev.base()).second) stack.push_back(prev);
		}
	}

	/* Every step cost is at least 1, so ascending g_cost is a topological order. */
	std::sort(topo.begin(), topo.end(), [&](TileIndex a, TileIndex b) {
		const int ga = dag.g_costs.at(a.base());
		const int gb = dag.g_costs.at(b.base());
		if (ga != gb) return ga < gb;
		return a.base() < b.base();
	});

	/* Propagate the set of last-visited safe-stop queue tiles forward across the DAG:
	 * identical to running QueueUse::AddRoute on every equal-cost shortest path. */
	std::unordered_map<uint32_t, std::vector<TileIndex>> outgoing_prev;
	outgoing_prev.reserve(topo.size());
	for (TileIndex tile : topo) {
		std::vector<TileIndex> incoming;
		auto pred_it = dag.preds.find(tile.base());
		if (pred_it != dag.preds.end()) {
			for (TileIndex prev : pred_it->second) {
				auto out_it = outgoing_prev.find(prev.base());
				if (out_it != outgoing_prev.end()) {
					incoming.insert(incoming.end(), out_it->second.begin(), out_it->second.end());
				}
			}
			std::sort(incoming.begin(), incoming.end(), [](TileIndex a, TileIndex b) { return a.base() < b.base(); });
			incoming.erase(std::unique(incoming.begin(), incoming.end()), incoming.end());
		}

		if (IsOneWayTaxiTile(st, tile)) {
			out.nodes.push_back(tile);
			for (TileIndex prev : incoming) {
				out.edges.emplace_back(prev, tile);
			}
			if (is_departure || !IsModularDepartureQueueTile(st, tile)) {
				outgoing_prev[tile.base()] = {tile};
			} else {
				outgoing_prev[tile.base()] = std::move(incoming);
			}
		} else {
			outgoing_prev[tile.base()] = std::move(incoming);
		}
	}
	return true;
}

/**
 * Whether a stored route can still be driven on the layout as it is now.
 *
 * A route is computed once and then walked for many ticks, and the player may edit the
 * airport in between: demolish a tile ahead, retype it into a building, or fence an
 * edge it crosses. Nothing in the reservation contract catches that -- a tile that has
 * left the layout is neither reserved nor occupied, so a forward plan through it
 * validates -- which is why the movement code asks this before trusting a route.
 *
 * Deliberately a layout question only: every tile from @p from onward must still be a
 * tile of @p st's layout, and every step must still be a connection the pathfinder would
 * make in its most permissive (crossing-allowed) mode. Occupancy and reservations are
 * left to the reservation code, so @p v contributes only its type restriction.
 *
 * @param st The station the route runs through.
 * @param tiles The route.
 * @param from Index of the first tile not yet traversed; tiles before it are not checked.
 * @param v The aircraft walking the route, or nullptr for no type restriction.
 * @return True if the route from @p from onward is still walkable.
 */
bool IsAirportGroundRouteTraversable(const Station *st, std::span<const TileIndex> tiles, size_t from, const Aircraft *v)
{
	if (st == nullptr || from >= tiles.size()) return false;

	const GroundPathRestriction restriction = GetGroundPathRestriction(v);
	const TileIndex goal = tiles.back();

	const ModularAirportTileData *prev_data = nullptr;
	for (size_t i = from; i < tiles.size(); ++i) {
		const TileIndex tile = tiles[i];
		if (!IsValidTile(tile) || !st->TileBelongsToAirport(tile)) return false;
		const ModularAirportTileData *data = st->airport.GetModularTileData(tile);
		if (data == nullptr) return false;
		if (i > from && !CanTilesConnect(st, tiles[i - 1], tile, prev_data, data, nullptr, restriction, goal, true)) return false;
		prev_data = data;
	}
	return true;
}

/**
 * Check if a tile is a one-way taxiway tile.
 * @param st The station.
 * @param tile The tile to check.
 * @return True if the tile is a taxiway piece with one_way_taxi set.
 */
bool IsOneWayTaxiTile(const Station *st, TileIndex tile)
{
	const ModularAirportTileData *data = st->airport.GetModularTileData(tile);
	if (data == nullptr) return false;
	return IsTaxiwayPiece(data->piece_type) && data->one_way_taxi;
}

/**
 * Classify a tile within an airport path into a segment type.
 * @param st The station.
 * @param tile The tile to classify.
 * @return The segment type for this tile.
 */
static TaxiSegmentType ClassifyTile(const Station *st, TileIndex tile)
{
	const ModularAirportTileData *data = st->airport.GetModularTileData(tile);
	if (data == nullptr) return TaxiSegmentType::FreeMove;

	if (IsModularRunwayPiece(data->piece_type)) return TaxiSegmentType::Runway;
	if (IsTaxiwayPiece(data->piece_type) && data->one_way_taxi) return TaxiSegmentType::OneWay;
	return TaxiSegmentType::FreeMove;
}

/**
 * Walk a path and group consecutive same-type tiles into segments.
 * @param st The station.
 * @param tiles The path tiles.
 * @return Vector of classified segments.
 */
std::vector<TaxiSegment> ClassifyTaxiSegments(const Station *st, const std::vector<TileIndex> &tiles)
{
	std::vector<TaxiSegment> segments;
	if (tiles.empty()) return segments;

	TaxiSegmentType current_type = ClassifyTile(st, tiles[0]);
	size_t seg_start = 0;

	for (size_t i = 1; i < tiles.size(); ++i) {
		TaxiSegmentType tile_type = ClassifyTile(st, tiles[i]);
		if (tile_type != current_type) {
			segments.push_back({current_type, static_cast<uint16_t>(seg_start), static_cast<uint16_t>(i - 1)});
			current_type = tile_type;
			seg_start = i;
		}
	}
	/* Close the last segment */
	segments.push_back({current_type, static_cast<uint16_t>(seg_start), static_cast<uint16_t>(tiles.size() - 1)});

	return segments;
}

/**
 * Build a classified taxi path from start to goal.
 * Calls A* pathfinder (topology only) then classifies tiles into segments.
 * @param st The station containing the airport.
 * @param start Starting tile.
 * @param goal Goal tile.
 * @param v The aircraft (optional, for stand avoidance).
 * @param allow_runway_goal_crossing Allow crossing-fallback paths when the goal is a runway.
 * @param restriction Aircraft-type restriction; pass one explicitly when @p v is nullptr.
 * @return A TaxiPath with tiles and segments filled in.
 */
TaxiPath BuildTaxiPath(const Station *st, TileIndex start, TileIndex goal, const Aircraft *v, bool allow_runway_goal_crossing, GroundPathRestriction restriction, std::span<const TileIndex> avoid_tiles, bool is_departure)
{
	TaxiPath result;

	AirportGroundPath path = FindAirportGroundPath(st, start, goal, v, allow_runway_goal_crossing, true, restriction, avoid_tiles, is_departure);
	if (!path.found) return result;

	result.tiles = std::move(path.tiles);
	result.segments = ClassifyTaxiSegments(st, result.tiles);
	result.valid = true;
	return result;
}
