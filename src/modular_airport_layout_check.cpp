/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file modular_airport_layout_check.cpp Checks a modular airport layout for shapes that can deadlock. */

/*
 * The reservation code guarantees that aircraft never collide and never stop where
 * they may not wait. It cannot guarantee that a waiting aircraft ever moves again:
 * that depends on the layout. A waiting aircraft holds the safe stop it stands on, so
 * a deadlock is a ring of aircraft each standing where the next one needs to go, and
 * whether such a ring can form is a property of where the safe stops lie on the routes
 * aircraft take. See "Layouts that can deadlock" in skills/reservations-design.md.
 *
 * Queue-loop analysis walks all equal-cost shortest static paths (intermediate stands and
 * helipads are never transitable), starting arrivals from the runway rollout points aircraft
 * actually brake to, covering fast-jet crossing routes to large-safe runways, and including
 * helipad-to-hangar loops. Longer detours taken round a transiently blocked non-stand tile
 * are not considered. The check never reads or writes the crossing-required path cache. The
 * only caches the check may fill are pure functions of the layout (the departure-queue tile
 * set and the large-safe runway flags), so filling them here or in the game loop gives the
 * same answer. Nothing else is written: the result feeds the station window's airport stats
 * only.
 */

#include "stdafx.h"
#include "station_base.h"
#include "airport.h"
#include "airport_ground_pathfinder.h"
#include "modular_airport_cmd.h"
#include "table/airporttile_ids.h"
#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <vector>

#include "safeguards.h"

namespace {

using TileList = std::vector<TileIndex>;

/**
 * Whether @p to can be reached from @p from on the static layout (crossing allowed).
 */
bool CanReachTile(const Station *st, TileIndex from, TileIndex to)
{
	if (from == to) return true;

	std::set<uint32_t> seen{from.base()};
	TileList open{from};
	while (!open.empty()) {
		const TileIndex tile = open.back();
		open.pop_back();
		for (TileIndex next : GetAirportGroundNeighbours(st, tile, to, true)) {
			if (next == to) return true;
			if (seen.insert(next.base()).second) open.push_back(next);
		}
	}
	return false;
}

/** The queue tiles of the taxi graph: who follows whom. */
struct QueueUse {
	std::map<uint32_t, std::set<uint32_t>> next; ///< Queue tile -> queue tiles some route reaches next.

	/** Merge the one-way wait-for nodes and edges collected across all optimal paths. */
	void Merge(const ShortestPathQueueEdges &graph)
	{
		for (TileIndex node : graph.nodes) {
			this->next[node.base()];
		}
		for (const auto &[from, to] : graph.edges) {
			this->next[from.base()].insert(to.base());
			this->next[to.base()];
		}
	}

	/**
	 * Record all equal-cost shortest static paths from @p from to @p to (strict first,
	 * falling back to crossing when strict fails).
	 * @return True if @p to is reachable from @p from.
	 */
	bool AddGeneralRoutes(const Station *st, TileIndex from, TileIndex to, bool is_departure)
	{
		ShortestPathQueueEdges graph;
		bool found = CollectShortestPathOneWayQueueEdges(st, from, to, false, is_departure, graph);
		if (!found) {
			found = CollectShortestPathOneWayQueueEdges(st, from, to, true, is_departure, graph);
		}
		if (!found) return false;
		this->Merge(graph);
		return true;
	}

	/**
	 * Record takeoff routes from @p from to @p takeoff_ends matching runtime selection:
	 * strict routes first, crossing fallback when no takeoff end is reachable strictly,
	 * and large-safe crossing fallback when fast jets must cross a runway to reach a
	 * large-safe takeoff end.
	 * @return True if at least one takeoff end is reachable.
	 */
	bool AddTakeoffRoutes(const Station *st, TileIndex from, const TileList &takeoff_ends, bool has_large_takeoff)
	{
		bool any_strict = false;
		bool any_large_strict = false;
		bool any_crossing = false;
		for (TileIndex end : takeoff_ends) {
			ShortestPathQueueEdges graph;
			if (CollectShortestPathOneWayQueueEdges(st, from, end, false, true, graph)) {
				this->Merge(graph);
				any_strict = true;
				if (has_large_takeoff && IsRunwaySafeForLarge(st, end)) any_large_strict = true;
			}
		}
		if (!any_strict) {
			for (TileIndex end : takeoff_ends) {
				ShortestPathQueueEdges graph;
				if (CollectShortestPathOneWayQueueEdges(st, from, end, true, true, graph)) {
					this->Merge(graph);
					any_crossing = true;
				}
			}
		} else if (has_large_takeoff && !any_large_strict) {
			for (TileIndex end : takeoff_ends) {
				if (!IsRunwaySafeForLarge(st, end)) continue;
				ShortestPathQueueEdges graph;
				if (CollectShortestPathOneWayQueueEdges(st, from, end, true, true, graph)) {
					this->Merge(graph);
				}
			}
		}
		return any_strict || any_crossing;
	}

	/** The queue tiles that lie on a cycle of the follows-relation. */
	TileList TilesOnCycles() const
	{
		/* A tile is on a cycle exactly when it can get back to itself. The graph has a
		 * node per one-way tile of one airport, so the plain search is plenty. */
		TileList on_cycle;
		for (const auto &[start, first] : this->next) {
			std::set<uint32_t> seen;
			std::vector<uint32_t> open(first.begin(), first.end());
			bool found = false;
			while (!open.empty() && !found) {
				const uint32_t tile = open.back();
				open.pop_back();
				if (tile == start) {
					found = true;
				} else if (seen.insert(tile).second) {
					const auto &follow = this->next.at(tile);
					open.insert(open.end(), follow.begin(), follow.end());
				}
			}
			if (found) on_cycle.push_back(TileIndex{start});
		}
		return on_cycle;
	}
};

/**
 * Runway tiles where aircraft landing at @p landing_end can finish braking and begin
 * taxiing off the runway (from 1 tile down for slow aircraft up to the braking cap or
 * far end for fast jets).
 */
TileList GetLandingRolloutStarts(const Station *st, TileIndex landing_end)
{
	TileList starts;
	std::vector<TileIndex> rwy;
	if (!GetContiguousModularRunwayTiles(st, landing_end, rwy) || rwy.empty()) {
		starts.push_back(landing_end);
		return starts;
	}
	const auto it = std::find(rwy.begin(), rwy.end(), landing_end);
	if (it == rwy.end()) {
		starts.push_back(landing_end);
		return starts;
	}
	const size_t td = static_cast<size_t>(std::distance(rwy.begin(), it));
	const bool toward_high = (td == 0);
	const size_t available = toward_high ? (rwy.size() - 1 - td) : td;
	const size_t max_rolled = std::min<size_t>(LARGE_RUNWAY_LENGTH_TILES - 1, available);
	for (size_t step = 1; step <= max_rolled; ++step) {
		starts.push_back(toward_high ? rwy[td + step] : rwy[td - step]);
	}
	if (starts.empty()) starts.push_back(landing_end);
	return starts;
}

} // namespace

std::vector<ModularLayoutIssue> CheckModularAirportLayout(const Station *st)
{
	std::vector<ModularLayoutIssue> issues;
	if (st == nullptr || st->airport.modular_tile_data == nullptr) return issues;

	TileList landing_ends, takeoff_ends, stands, hangars, helipads;
	for (const ModularAirportTileData &data : *st->airport.modular_tile_data) {
		if (data.piece_type == APT_STAND || data.piece_type == APT_STAND_1) {
			stands.push_back(data.tile);
		} else if (IsModularHangarPiece(data.piece_type)) {
			hangars.push_back(data.tile);
		} else if (IsModularHelipadPiece(data.piece_type)) {
			helipads.push_back(data.tile);
		} else if (IsModularRunwayEndPiece(data.piece_type)) {
			if (IsModularLandingEnd(st, data.tile)) landing_ends.push_back(data.tile);
			if (IsModularTakeoffEnd(st, data.tile)) takeoff_ends.push_back(data.tile);
		}
	}

	/* Half an airport is not a broken one. Without somewhere to land, somewhere to take
	 * off from and somewhere to park there is no fixed-wing traffic to get stuck; check
	 * helipad-to-hangar taxi loops whenever both helipads and hangars are present. */
	const bool check_fixed_wing = !landing_ends.empty() && !takeoff_ends.empty() && (!stands.empty() || !hangars.empty());
	const bool check_helipads = !helipads.empty() && !hangars.empty();
	if (!check_fixed_wing && !check_helipads) return issues;

	QueueUse queues;

	if (check_fixed_wing) {
		TileList parking = stands;
		parking.insert(parking.end(), hangars.begin(), hangars.end());

		const bool has_large_landing = ModularAirportHasSafeRunwayFor(st, true);
		const bool has_large_takeoff = ModularAirportHasSafeRunwayFor(st, false);
		TileList large_takeoff_ends;
		if (has_large_takeoff) {
			std::ranges::copy_if(takeoff_ends, std::back_inserter(large_takeoff_ends), [&](TileIndex end) {
				return IsRunwaySafeForLarge(st, end);
			});
		}

		struct LandingRunwayStarts {
			TileList rollout_tiles;
			bool jet_usable;
		};
		std::vector<LandingRunwayStarts> landing_starts;
		landing_starts.reserve(landing_ends.size());
		for (TileIndex end : landing_ends) {
			landing_starts.push_back({
				GetLandingRolloutStarts(st, end),
				!has_large_landing || IsRunwaySafeForLarge(st, end),
			});
		}

		for (TileIndex tile : parking) {
			bool reached = false;
			bool jet_arrives = false;
			for (const LandingRunwayStarts &rwy : landing_starts) {
				bool rwy_reached = false;
				for (TileIndex start : rwy.rollout_tiles) {
					if (queues.AddGeneralRoutes(st, start, tile, false)) {
						rwy_reached = true;
					} else if (!rwy_reached) {
						/* All tiles on a contiguous runway are mutually connected along its axis,
						 * so if the first rollout tile cannot reach @p tile, none of the others can. */
						break;
					}
				}
				if (rwy_reached) {
					reached = true;
					if (rwy.jet_usable) jet_arrives = true;
				}
			}

			const bool leaves = queues.AddTakeoffRoutes(st, tile, takeoff_ends, has_large_takeoff);
			bool jet_no_way_out = false;
			/* A fast jet skips every short runway while a large-safe one serves takeoffs, so a
			 * stand or hangar reachable by arriving jets must reach a large-safe takeoff end
			 * (else NoWayOut). */
			if (has_large_takeoff && jet_arrives) {
				const bool jet_reaches = std::ranges::any_of(large_takeoff_ends, [&](TileIndex end) {
					return CanReachTile(st, tile, end);
				});
				if (!jet_reaches) jet_no_way_out = true;
			}

			if (!reached) issues.push_back({ModularLayoutProblem::Unreachable, tile});
			if (!leaves || jet_no_way_out) issues.push_back({ModularLayoutProblem::NoWayOut, tile});
		}

		/* Aircraft also taxi between stands and hangars, and those routes can close a loop
		 * the runway routes leave open. */
		for (TileIndex stand : stands) {
			for (TileIndex hangar : hangars) {
				queues.AddGeneralRoutes(st, stand, hangar, false);
				queues.AddGeneralRoutes(st, hangar, stand, false);
			}
		}
	}

	if (check_helipads) {
		/* Helicopters fly to and from helipads vertically, so pads cannot strand aircraft
		 * on runway routes, but taxiing between helipads and hangars can still close a
		 * one-way queue loop. */
		for (TileIndex pad : helipads) {
			for (TileIndex hangar : hangars) {
				queues.AddGeneralRoutes(st, pad, hangar, false);
				queues.AddGeneralRoutes(st, hangar, pad, false);
			}
		}
	}

	for (TileIndex tile : queues.TilesOnCycles()) issues.push_back({ModularLayoutProblem::QueueLoop, tile});

	std::sort(issues.begin(), issues.end(), [](const ModularLayoutIssue &a, const ModularLayoutIssue &b) {
		if (a.tile != b.tile) return a.tile.base() < b.tile.base();
		return a.problem < b.problem;
	});
	issues.erase(std::unique(issues.begin(), issues.end()), issues.end());
	return issues;
}

const std::vector<ModularLayoutIssue> &GetModularAirportLayoutIssues(const Station *st)
{
	const Airport &airport = st->airport;
	if (airport.modular_layout_issues_dirty) {
		airport.modular_layout_issues = CheckModularAirportLayout(st);
		airport.modular_layout_issues_dirty = false;
	}
	return airport.modular_layout_issues;
}
