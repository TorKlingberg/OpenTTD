/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file test_modular_airport.cpp Unit tests for modular airport logic. */

#include "../stdafx.h"
#include "../timer/timer_game_tick.h"
#include "../newgrf.h"
#include "../3rdparty/catch2/catch.hpp"

#include "../modular_airport_cmd.h"
#include "../modular_airport_build.h"
#include "../modular_airport_draw.h"
#include "../modular_airport_gui.h"
#include "../script/api/script_airport.hpp"
#include "../sprite.h"
#include "../spritecache.h"
#include "../table/sprites.h"
#include "../airport_template.h"
#include "../table/airporttile_ids.h"
#include "../map_func.h"
#include "../landscape.h"
#include "../station_base.h"
#include "../station_cmd.h"
#include "../station_func.h"
#include "../misc/endian_buffer.hpp"
#include "../network/core/config.h"
#include "../station_map.h"
#include "../clear_map.h"
#include "../tree_map.h"
#include "../language.h"
#include "../town.h"
#include "../airport_ground_pathfinder.h"
#include "../airport_pathfinder.h"
#include "../viewport_kdtree.h"
#include "mock_environment.h"
#include "../vehicle_base.h"
#include "../vehicle_func.h"
#include "../engine_base.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../economy_func.h"
#include "../newgrf_airport.h"
#include "../cheat_type.h"
#include "../settings_type.h"
#include "../table/strings.h"

#include "../safeguards.h"

static Station *SetupModularAirport(TileIndex base_tile, uint size_x, uint size_y)
{
	MockEnvironment::Instance();
	_station_pool.CleanPool();

	Station *st = Station::CreateAtIndex(StationID(0), base_tile);
	if (st == nullptr) return nullptr;

	st->airport.tile = base_tile;
	st->airport.w = size_x;
	st->airport.h = size_y;
	st->airport.EnsureModularDataExists();
	st->airport.blocks.Set(AirportBlock::Modular);
	st->airport.type = AT_MODULAR;
	st->facilities |= StationFacility::Airport;
	st->owner = OWNER_NONE;

	for (uint y = 0; y < size_y; y++) {
		for (uint x = 0; x < size_x; x++) {
			TileIndex t = base_tile + TileDiffXY(x, y);
			MakeStation(t, st->owner, st->index, StationType::Airport, 0);
		}
	}

	return st;
}

static void SetupAircraftPool()
{
	_vehicle_pool.CleanPool();
	/* Several command-path tests create and destroy real vehicles before these
	 * bare-shell aircraft tests. Keep the spatial lookup in sync with the pool so
	 * occupancy validation never follows a stale test vehicle pointer. */
	ResetVehicleHash();
}

/* Bare-shell aircraft for tests: only fields read by the APIs under test
 * (index, subtype, tile, x_pos/y_pos, ground_path_goal) are populated by callers.
 *
 * A test that calls AirportMoveModular needs more than that. The aircraft must have a
 * valid direction: turning it towards the next tile asserts in DirDifference otherwise.
 * If the step is taken (it turns or moves) it also needs the shadow vehicle that
 * SetAircraftPosition updates;
 * CreateAircraftWithShadow and PlaceAircraftOnTile (further down) set both up. To test
 * what a step does before it moves -- a route rebuild, the reservation and its clean-up
 * -- hold the next tile with CreateBlockerOnTile so the step is refused. A failed
 * assertion aborts the whole test binary, and each abort puts a macOS crash dialog on the
 * user's screen; skills/crash_debugging.md says how to read the stack without rerunning. */
static Aircraft *CreateAircraft(VehicleID index)
{
	Aircraft *v = Aircraft::CreateAtIndex(index);
	v->subtype = AIR_AIRCRAFT;
	/* Rollout length is derived from how far this aircraft takes to brake, so a
	 * bare shell needs a speed a real aircraft would have. Anything at or above
	 * SPEED_LIMIT_APPROACH * plane_speed saturates the braking distance, which at
	 * the ambient test plane_speed of 0 (clamped to 1) is 5 tiles -- longer than
	 * the runways these tests build, so they still roll to the far end, which is
	 * what every test written before early turn-off assumes. */
	v->vcache.cached_max_speed = 1000;
	return v;
}

/* Create an aircraft engine in the pool with the given AircraftVehicleInfo
 * subtype bits (AIR_FAST marks a large/fast jet). Returns its EngineID for
 * assigning to Aircraft::engine_type. */
static EngineID CreateAircraftEngine(EngineID index, uint8_t subtype)
{
	Engine *e = Engine::CreateAtIndex(index, VehicleType::Aircraft, 0xFFFF);
	e->VehInfo<AircraftVehicleInfo>().subtype = subtype;
	return index;
}

static void AddModularTile(Station *st, TileIndex tile, ModularAirportPieceID piece_type, uint8_t rotation = 0)
{
	ModularAirportTileData data;
	data.tile = tile;
	data.piece_type = piece_type;
	data.rotation = rotation;
	st->airport.modular_tile_data->push_back(data);
	st->airport.modular_tile_index_dirty = true;
	st->airport.MarkLayoutDirty();
}

static ModularAirportTileData *AddModularTileWithData(Station *st, TileIndex tile, ModularAirportPieceID piece_type, uint8_t rotation = 0)
{
	AddModularTile(st, tile, piece_type, rotation);
	return st->airport.GetModularTileData(tile);
}

static void AddLargeRunway(Station *st, TileIndex start, uint length, uint8_t rotation = 0, uint8_t flags = RUF_DEFAULT)
{
	for (uint i = 0; i < length; i++) {
		const TileIndex tile = start + ((rotation % 2) == 0 ? TileDiffXY(i, 0) : TileDiffXY(0, i));
		ModularAirportTileData *data = AddModularTileWithData(st, tile, (i == 0 || i + 1 == length) ? APT_RUNWAY_END : APT_RUNWAY_5, rotation);
		data->runway_flags = flags;
	}
}

static void AddSmallRunway(Station *st, TileIndex start, uint length, uint8_t rotation = 0, uint8_t flags = RUF_DEFAULT)
{
	for (uint i = 0; i < length; i++) {
		const TileIndex tile = start + ((rotation % 2) == 0 ? TileDiffXY(i, 0) : TileDiffXY(0, i));
		uint8_t piece_type = APT_RUNWAY_SMALL_MIDDLE;
		if (i == 0) piece_type = APT_RUNWAY_SMALL_FAR_END;
		if (i + 1 == length) piece_type = APT_RUNWAY_SMALL_NEAR_END;
		ModularAirportTileData *data = AddModularTileWithData(st, tile, piece_type, rotation);
		data->runway_flags = flags;
	}
}

static void CheckReservedBy(const std::vector<TileIndex> &tiles, VehicleID vid)
{
	for (TileIndex tile : tiles) {
		CHECK(IsModularAirportTileReservedBy(tile, vid));
	}
}

static void CheckUnreserved(const std::vector<TileIndex> &tiles)
{
	for (TileIndex tile : tiles) {
		CHECK_FALSE(HasModularAirportTileReservation(tile));
	}
}

TEST_CASE("ModularAirportLayoutAccountingMatchesStockCalibration")
{
	Map::Allocate(64, 64);
	AirportSpec::ResetAirports();

	struct ExpectedAccounting {
		uint8_t airport_type;
		uint maintenance;
		uint8_t noise;
	};
	static constexpr ExpectedAccounting expected[] = {
		{AT_SMALL, 7, 3},
		{AT_COMMUTER, 20, 6},
		{AT_LARGE, 24, 5},
		{AT_METROPOLITAN, 28, 8},
		{AT_INTERNATIONAL, 42, 13},
		{AT_INTERCON, 72, 25},
		{AT_HELIPORT, 4, 1},
		{AT_HELIDEPOT, 7, 1},
		{AT_HELISTATION, 14, 3},
	};

	for (const ExpectedAccounting &entry : expected) {
		CAPTURE(entry.airport_type);
		const AirportSpec *as = AirportSpec::Get(entry.airport_type);
		REQUIRE(as->layouts.size() == 1);

		std::vector<ModularAirportPieceID> pieces;
		const TileIndex base = TileXY(1, 1);
		for (AirportTileTableIterator iter(as->layouts[0].tiles, base, false); *iter != INVALID_TILE; ++iter) {
			const TileIndex tile = *iter;
			const int dx = TileX(tile) - TileX(base);
			const int dy = TileY(tile) - TileY(base);
			pieces.push_back(ApplyStockTileOverride(entry.airport_type, dx, dy,
					MapStockGfxToModularPiece(iter.GetAirportGfx())));
		}

		CHECK(GetModularAirportMaintenancePointsFromPieces(pieces) == entry.maintenance * 8);
		CHECK(GetModularAirportNoiseLevelFromPieces(pieces) == entry.noise);
	}
}

TEST_CASE("ModularAirportTypeSpecAndNewGRFReservation")
{
	AirportSpec::ResetAirports();
	_airport_mngr.ResetMapping();

	const AirportSpec *small = AirportSpec::Get(AT_SMALL);
	const AirportSpec *modular = AirportSpec::Get(AT_MODULAR);
	CHECK(modular == AirportSpec::GetWithoutOverride(AT_MODULAR));
	CHECK(modular->class_index == APC_SMALL);
	CHECK(modular->index == 0);
	CHECK_FALSE(modular->enabled);
	CHECK(modular->fsm == small->fsm);
	CHECK_FALSE(modular->layouts.empty());
	CHECK(modular->layouts.size() == small->layouts.size());
	CHECK(modular->depots.empty());
	CHECK(modular->size_x == small->size_x);
	CHECK(modular->size_y == small->size_y);
	CHECK(modular->noise_level == 0);
	CHECK(modular->catchment == 0);
	CHECK(modular->min_year == CalendarTime::MIN_YEAR);
	CHECK(modular->max_year == CalendarTime::MAX_YEAR);
	CHECK(modular->maintenance_cost == 0);
	CHECK(modular->name == STR_AIRPORT_MODULAR);
	CHECK(modular->ttd_airport_type == ATP_TTDP_SMALL);
	CHECK(modular->preview_sprite == 0);
	CHECK(modular->grf_prop.subst_id == AT_INVALID);
	CHECK(modular->grf_prop.override_id == AT_INVALID);
	CHECK(modular->badges.empty());

	/* A savegame from before modular airports existed can persist a NewGRF airport in
	 * runtime slot 127; it has to be moved aside before it overwrites the modular spec. */
	const GrfID test_grfid = UnflattenNewGRFLabel<GrfID>(0xAABBCCDD);
	_airport_mngr.mappings[AT_MODULAR] = {test_grfid, 17, AT_SMALL};
	CHECK(_airport_mngr.RelocateLegacyModularID() == NEW_AIRPORT_OFFSET);
	CHECK(_airport_mngr.mappings[NEW_AIRPORT_OFFSET].grfid == test_grfid);
	CHECK(_airport_mngr.mappings[NEW_AIRPORT_OFFSET].entity_id == 17);
	CHECK(_airport_mngr.mappings[AT_MODULAR].grfid.Empty());
	_airport_mngr.ResetMapping();

	/* AT_MODULAR's slot stays reserved for new mappings, and with every other slot taken
	 * there is nowhere to relocate a legacy one to. */
	for (uint16_t i = 0; i < 117; i++) {
		CHECK(_airport_mngr.AddEntityID(i + 1, UnflattenNewGRFLabel<GrfID>(0xA0000000U + i), AT_SMALL) == NEW_AIRPORT_OFFSET + i);
	}
	CHECK(_airport_mngr.AddEntityID(200, UnflattenNewGRFLabel<GrfID>(0xB0000000U), AT_SMALL) == AT_INVALID);
	CHECK(_airport_mngr.mappings[AT_MODULAR].grfid.Empty());
	_airport_mngr.mappings[AT_MODULAR] = {test_grfid, 17, AT_SMALL};
	CHECK(_airport_mngr.RelocateLegacyModularID() == AT_MODULAR);
	_airport_mngr.ResetMapping();
}

TEST_CASE("ModularAirportNoiseSaturatesAtStorageLimit")
{
	std::vector<ModularAirportPieceID> pieces(256, APT_HELIPORT);
	CHECK(GetModularAirportNoiseLevelFromPieces(pieces) == UINT8_MAX);

	Map::Allocate(64, 64);
	Station *st = SetupModularAirport(TileXY(2, 2), 16, 16);
	REQUIRE(st != nullptr);
	st->airport.modular_tile_data->clear();
	for (uint i = 0; i < 256; i++) {
		ModularAirportTileData data;
		data.tile = TileXY(2 + i % 16, 2 + i / 16);
		data.piece_type = APT_HELIPORT;
		st->airport.modular_tile_data->push_back(data);
	}
	st->airport.MarkLayoutDirty();
	CHECK(GetModularAirportNoiseLevel(st) == UINT8_MAX);
}

TEST_CASE("ModularAirportStockConversionMatchesManualMetadata")
{
	Map::Allocate(64, 64);
	AirportSpec::ResetAirports();
	const TileIndex base = TileXY(2, 2);

	auto expected_runway_flags = [](uint8_t airport_type, int dy) -> uint8_t {
		switch (airport_type) {
			case AT_SMALL: return dy == 2 ? RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW : RUF_DEFAULT;
			case AT_COMMUTER: return dy == 3 ? RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW : RUF_DEFAULT;
			case AT_LARGE: return dy == 5 ? RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW : RUF_DEFAULT;
			case AT_METROPOLITAN:
				if (dy == 4) return RUF_TAKEOFF | RUF_DIR_LOW;
				if (dy == 5) return RUF_LANDING | RUF_DIR_LOW;
				return RUF_DEFAULT;
			case AT_INTERNATIONAL:
				if (dy == 0) return RUF_TAKEOFF | RUF_DIR_HIGH;
				if (dy == 6) return RUF_LANDING | RUF_DIR_LOW;
				return RUF_DEFAULT;
			case AT_INTERCON:
				if (dy == 0) return RUF_LANDING | RUF_DIR_HIGH;
				if (dy == 1) return RUF_TAKEOFF | RUF_DIR_HIGH;
				if (dy == 9) return RUF_TAKEOFF | RUF_DIR_LOW;
				if (dy == 10) return RUF_LANDING | RUF_DIR_LOW;
				return RUF_DEFAULT;
			default: return RUF_DEFAULT;
		}
	};

	for (uint8_t airport_type : {AT_SMALL, AT_LARGE, AT_HELIPORT, AT_METROPOLITAN,
			AT_INTERNATIONAL, AT_COMMUTER, AT_HELIDEPOT, AT_INTERCON, AT_HELISTATION}) {
		CAPTURE(airport_type);
		const AirportSpec *as = AirportSpec::Get(airport_type);
		std::vector<ModularAirportTileData> converted = ConvertStockAirportLayoutToModular(airport_type, 0, base);
		std::vector<ModularAirportTileData> manual;

		for (AirportTileTableIterator iter(as->layouts[0].tiles, base, false); *iter != INVALID_TILE; ++iter) {
			const TileIndex tile = *iter;
			const int dx = TileX(tile) - TileX(base);
			const int dy = TileY(tile) - TileY(base);
			const StationGfx stock_gfx = iter.GetAirportGfx();
			ModularAirportTileData data;
			data.tile = tile;
			data.piece_type = ApplyStockTileOverride(airport_type, dx, dy, MapStockGfxToModularPiece(stock_gfx));
			data.rotation = 0;
			data.auto_taxi_dir_mask = CalculateAutoTaxiDirectionsForGfx(data.piece_type, 0);
			data.one_way_taxi = false;
			data.user_taxi_dir_mask = 0x0F;
			if (IsModularRunwayPiece(data.piece_type)) data.runway_flags = expected_runway_flags(airport_type, dy);
			data.edge_block_mask = GetStockFenceEdgeMask(stock_gfx);
			manual.push_back(data);
		}

		for (ModularAirportTileData &data : manual) {
			if (!IsModularRunwayPiece(data.piece_type)) continue;
			const bool large_family = IsLargeRunwayFamily(data.piece_type);
			auto find_data = [&](TileIndex tile) -> ModularAirportTileData * {
				auto it = std::find_if(manual.begin(), manual.end(),
						[=](const ModularAirportTileData &candidate) { return candidate.tile == tile; });
				return it != manual.end() ? &*it : nullptr;
			};
			const ModularAirportTileData *previous = find_data(data.tile - TileDiffXY(1, 0));
			if (previous != nullptr && IsModularRunwayPiece(previous->piece_type) &&
					IsLargeRunwayFamily(previous->piece_type) == large_family) {
				continue;
			}

			std::vector<ModularAirportTileData *> segment;
			for (TileIndex tile = data.tile;; tile += TileDiffXY(1, 0)) {
				ModularAirportTileData *candidate = find_data(tile);
				if (candidate == nullptr || !IsModularRunwayPiece(candidate->piece_type) ||
						IsLargeRunwayFamily(candidate->piece_type) != large_family) {
					break;
				}
				segment.push_back(candidate);
			}
			for (size_t i = 0; i < segment.size(); i++) {
				segment[i]->piece_type = GetCanonicalRunwaySegmentPiece(large_family, segment.size(), i);
				segment[i]->auto_taxi_dir_mask = CalculateAutoTaxiDirectionsForGfx(segment[i]->piece_type, 0);
			}
		}

		static constexpr struct { int8_t dx, dy; uint8_t bit, opposite; } edges[] = {
			{0, -1, 0x01, 0x04}, {1, 0, 0x02, 0x08}, {0, 1, 0x04, 0x01}, {-1, 0, 0x08, 0x02},
		};
		for (ModularAirportTileData &data : manual) {
			const uint8_t original_mask = data.edge_block_mask;
			for (const auto &edge : edges) {
				if ((original_mask & edge.bit) == 0) continue;
				const TileIndex neighbour = TileAddXY(data.tile, edge.dx, edge.dy);
				auto it = std::find_if(manual.begin(), manual.end(), [=](const ModularAirportTileData &candidate) { return candidate.tile == neighbour; });
				if (it != manual.end()) {
					it->edge_block_mask |= edge.opposite;
				} else {
					data.edge_block_mask &= ~edge.bit;
				}
			}
		}

		REQUIRE(converted.size() == manual.size());
		for (size_t i = 0; i < manual.size(); i++) {
			CHECK(converted[i].tile == manual[i].tile);
			CHECK(converted[i].piece_type == manual[i].piece_type);
			CHECK(converted[i].rotation == manual[i].rotation);
			CHECK(converted[i].auto_taxi_dir_mask == manual[i].auto_taxi_dir_mask);
			CHECK(converted[i].user_taxi_dir_mask == manual[i].user_taxi_dir_mask);
			CHECK(converted[i].one_way_taxi == manual[i].one_way_taxi);
			CHECK(converted[i].runway_flags == manual[i].runway_flags);
			CHECK(converted[i].edge_block_mask == manual[i].edge_block_mask);
			if (!IsModularRunwayPiece(converted[i].piece_type)) CHECK(converted[i].runway_flags == RUF_DEFAULT);
		}
	}
}

TEST_CASE("ModularAirportStockConversionRejectsNewGRFAirports")
{
	Map::Allocate(64, 64);
	CHECK(CmdBuildModularAirportFromStock({}, TileXY(2, 2), NEW_AIRPORT_OFFSET, 0, NEW_STATION, false).Failed());
}

TEST_CASE("ModularAirportLegacyUpgradeIsAtomic")
{
	Map::Allocate(64, 64);
	MockEnvironment::Instance();
	static LanguageMetadata test_language;
	const std::filesystem::path language_file = std::filesystem::exists("build/lang/english.lng") ?
			"build/lang/english.lng" : "lang/english.lng";
	test_language.file = std::filesystem::absolute(language_file);
	REQUIRE(ReadLanguagePack(&test_language));
	const CompanyID saved_company = _current_company;
	const TimerGameCalendar::Year saved_year = TimerGameCalendar::year;
	_current_company = CompanyID(0);
	TimerGameCalendar::year = TimerGameCalendar::Year{2100};

	auto reset_world = []() {
		_station_pool.CleanPool();
		_town_pool.CleanPool();
		SetupAircraftPool();
		RebuildStationKdtree();
		RebuildTownKdtree();
		RebuildViewportKdtree();
		Town *town = Town::CreateAtIndex(TownID(0), TileXY(32, 32));
		REQUIRE(town != nullptr);
		town->cache.population = 10000;
		RebuildTownKdtree();
	};

	auto setup_legacy_runway = []() {
		const TileIndex base = TileXY(10, 10);
		Station *st = SetupModularAirport(base, 8, 3);
		REQUIRE(st != nullptr);
		st->owner = _current_company;
		st->town = Town::Get(TownID(0));
		st->string_id = STR_SV_STNAME_AIRPORT;
		for (uint x = 0; x < 4; x++) {
			const TileIndex tile = base + TileDiffXY(x, 1);
			const uint8_t piece = x == 0 ? APT_RUNWAY_SMALL_FAR_END :
					x == 3 ? APT_RUNWAY_SMALL_NEAR_END : APT_RUNWAY_SMALL_MIDDLE;
			SetStationGfx(Tile(tile), piece);
			ModularAirportTileData *data = AddModularTileWithData(st, tile, piece, 0);
			data->runway_flags = RUF_DEFAULT;
		}
		return std::make_pair(st, base + TileDiffXY(0, 1));
	};

	SECTION("A whole runway upgrades in one area command") {
		reset_world();
		auto [st, start] = setup_legacy_runway();
		const TileIndex end = start + TileDiffXY(3, 0);
		REQUIRE(CmdUpgradeModularAirportTile(DoCommandFlag::Execute, end, start).Succeeded());

		for (uint x = 0; x < 4; x++) {
			const ModularAirportTileData *data = st->airport.GetModularTileData(start + TileDiffXY(x, 0));
			REQUIRE(data != nullptr);
			CHECK(IsLargeRunwayFamily(data->piece_type));
			CHECK(data->runway_flags == RUF_DEFAULT);
		}
	}

	SECTION("One occupied tile prevents every runway tile changing") {
		reset_world();
		auto [st, start] = setup_legacy_runway();
		const TileIndex occupied = start + TileDiffXY(2, 0);
		Aircraft *v = CreateAircraft(VehicleID(0));
		v->tile = occupied;
		v->x_pos = TileX(occupied) * TILE_SIZE;
		v->y_pos = TileY(occupied) * TILE_SIZE;
		v->z_pos = GetTileMaxPixelZ(occupied);
		v->UpdatePosition();

		CHECK(CmdUpgradeModularAirportTile(DoCommandFlag::Execute,
				start + TileDiffXY(3, 0), start).Failed());
		for (uint x = 0; x < 4; x++) {
			const ModularAirportTileData *data = st->airport.GetModularTileData(start + TileDiffXY(x, 0));
			REQUIRE(data != nullptr);
			CHECK(IsLegacySmallRunwayPiece(data->piece_type));
		}
	}

	SECTION("A single legacy hangar still upgrades by tile") {
		reset_world();
		const TileIndex base = TileXY(10, 10);
		Station *st = SetupModularAirport(base, 3, 3);
		REQUIRE(st != nullptr);
		st->owner = _current_company;
		st->town = Town::Get(TownID(0));
		st->string_id = STR_SV_STNAME_AIRPORT;
		SetStationGfx(Tile(base), APT_SMALL_DEPOT_SE);
		AddModularTile(st, base, APT_SMALL_DEPOT_SE, 0);

		REQUIRE(CmdUpgradeModularAirportTile(DoCommandFlag::Execute, base, base).Succeeded());
		const ModularAirportTileData *data = st->airport.GetModularTileData(base);
		REQUIRE(data != nullptr);
		CHECK(data->piece_type == APT_DEPOT_SE);
	}

	SetupAircraftPool();
	_current_company = saved_company;
	TimerGameCalendar::year = saved_year;
	_station_pool.CleanPool();
	_town_pool.CleanPool();
	RebuildStationKdtree();
	RebuildTownKdtree();
	RebuildViewportKdtree();
}

TEST_CASE("ModularAirportStockAndTileCommandsProduceEquivalentAirports")
{
	MockEnvironment::Instance();
	static LanguageMetadata test_language;
	const std::filesystem::path language_file = std::filesystem::exists("build/lang/english.lng") ?
			"build/lang/english.lng" : "lang/english.lng";
	test_language.file = std::filesystem::absolute(language_file);
	REQUIRE(ReadLanguagePack(&test_language));
	const CompanyID saved_company = _current_company;
	const bool saved_distant_join = _settings_game.station.distant_join_stations;
	const bool saved_never_expire = _settings_game.station.never_expire_airports;
	const uint8_t saved_station_spread = _settings_game.station.station_spread;
	const bool saved_noise = _settings_game.economy.station_noise_level;
	const uint8_t saved_tolerance = _settings_game.difficulty.town_council_tolerance;
	const TimerGameCalendar::Year saved_year = TimerGameCalendar::year;

	_settings_game.station.distant_join_stations = true;
	_settings_game.station.never_expire_airports = true;
	_settings_game.station.station_spread = 64;
	_settings_game.economy.station_noise_level = false;
	_settings_game.difficulty.town_council_tolerance = TOWN_COUNCIL_PERMISSIVE;
	TimerGameCalendar::year = TimerGameCalendar::Year{2100};

	for (uint8_t airport_type : {AT_SMALL, AT_LARGE, AT_HELIPORT, AT_METROPOLITAN,
			AT_INTERNATIONAL, AT_COMMUTER, AT_HELIDEPOT, AT_INTERCON, AT_HELISTATION}) {
		CAPTURE(airport_type);
		Map::Allocate(64, 64);
		_station_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildViewportKdtree();
		AirportSpec::ResetAirports();

		Company *company = Company::CreateAtIndex(CompanyID(0));
		REQUIRE(company != nullptr);
		company->money = INT64_MAX;
		company->clear_limit = UINT32_MAX;
		_current_company = company->index;

		Town *town = Town::CreateAtIndex(TownID(0), TileXY(32, 32));
		REQUIRE(town != nullptr);
		town->cache.population = 10000;
		RebuildTownKdtree();

		const TileIndex stock_base = TileXY(2, 2);
		const TileIndex manual_base = TileXY(24, 2);
		const CommandCost stock_build = CmdBuildModularAirportFromStock(DoCommandFlag::Execute,
				stock_base, airport_type, 0, NEW_STATION, false);
		CAPTURE(stock_build.GetErrorMessage(), stock_build.GetExtraErrorMessage());
		REQUIRE(stock_build.Succeeded());
		Station *stock = Station::GetByTile(stock_base);
		REQUIRE(stock != nullptr);

		const std::vector<ModularAirportTileData> desired =
				ConvertStockAirportLayoutToModular(airport_type, 0, manual_base);
		Station *manual = nullptr;
		for (const ModularAirportTileData &data : desired) {
			const StationID join = manual == nullptr ? NEW_STATION : manual->index;
			REQUIRE(CmdBuildModularAirportTile(DoCommandFlag::Execute, data.tile,
					data.piece_type, join, false, data.rotation, data.user_taxi_dir_mask,
					data.one_way_taxi, false).Succeeded());
			if (manual == nullptr) manual = Station::GetByTile(data.tile);
			REQUIRE(manual != nullptr);
		}

		for (const ModularAirportTileData &data : desired) {
			if (IsModularRunwayPiece(data.piece_type)) {
				REQUIRE(CmdSetRunwayFlags(DoCommandFlag::Execute, data.tile, data.runway_flags).Succeeded());
			}
			for (uint8_t edge_bit : {uint8_t{0x01}, uint8_t{0x02}, uint8_t{0x04}, uint8_t{0x08}}) {
				if ((data.edge_block_mask & edge_bit) == 0) continue;
				REQUIRE(CmdSetModularAirportEdgeFence(DoCommandFlag::Execute, data.tile, edge_bit, true).Succeeded());
			}
		}

		REQUIRE(manual != nullptr);
		CHECK(stock->airport.type == manual->airport.type);
		CHECK(stock->airport.layout == manual->airport.layout);
		CHECK(stock->airport.rotation == manual->airport.rotation);
		CHECK(stock->airport.w == manual->airport.w);
		CHECK(stock->airport.h == manual->airport.h);
		CHECK(stock->airport.blocks == manual->airport.blocks);
		REQUIRE(stock->airport.modular_tile_data != nullptr);
		REQUIRE(manual->airport.modular_tile_data != nullptr);
		REQUIRE(stock->airport.modular_tile_data->size() == manual->airport.modular_tile_data->size());

		for (const ModularAirportTileData &stock_data : *stock->airport.modular_tile_data) {
			const int dx = TileX(stock_data.tile) - TileX(stock_base);
			const int dy = TileY(stock_data.tile) - TileY(stock_base);
			const ModularAirportTileData *manual_data = manual->airport.GetModularTileData(
					TileAddXY(manual_base, dx, dy));
			REQUIRE(manual_data != nullptr);
			CHECK(stock_data.piece_type == manual_data->piece_type);
			CHECK(stock_data.rotation == manual_data->rotation);
			CHECK(stock_data.auto_taxi_dir_mask == manual_data->auto_taxi_dir_mask);
			CHECK(stock_data.user_taxi_dir_mask == manual_data->user_taxi_dir_mask);
			CHECK(stock_data.one_way_taxi == manual_data->one_way_taxi);
			CHECK(stock_data.runway_flags == manual_data->runway_flags);
			CHECK(stock_data.edge_block_mask == manual_data->edge_block_mask);
		}
	}

	_current_company = saved_company;
	_settings_game.station.distant_join_stations = saved_distant_join;
	_settings_game.station.never_expire_airports = saved_never_expire;
	_settings_game.station.station_spread = saved_station_spread;
	_settings_game.economy.station_noise_level = saved_noise;
	_settings_game.difficulty.town_council_tolerance = saved_tolerance;
	TimerGameCalendar::year = saved_year;

	_station_pool.CleanPool();
	_town_pool.CleanPool();
	_company_pool.CleanPool();
	RebuildStationKdtree();
	RebuildTownKdtree();
	RebuildViewportKdtree();
}

TEST_CASE("ModularAirportTemplatePlacementReplacesTileKinds")
{
	MockEnvironment::Instance();
	static LanguageMetadata test_language;
	const std::filesystem::path language_file = std::filesystem::exists("build/lang/english.lng") ?
			"build/lang/english.lng" : "lang/english.lng";
	test_language.file = std::filesystem::absolute(language_file);
	REQUIRE(ReadLanguagePack(&test_language));

	const CompanyID saved_company = _current_company;
	const bool saved_distant_join = _settings_game.station.distant_join_stations;
	const bool saved_never_expire = _settings_game.station.never_expire_airports;
	const uint8_t saved_station_spread = _settings_game.station.station_spread;
	const bool saved_noise = _settings_game.economy.station_noise_level;
	const uint8_t saved_tolerance = _settings_game.difficulty.town_council_tolerance;
	const bool saved_new_graphics = _settings_game.station.new_airport_graphics;
	const TimerGameCalendar::Year saved_year = TimerGameCalendar::year;

	_settings_game.station.distant_join_stations = true;
	_settings_game.station.never_expire_airports = true;
	_settings_game.station.station_spread = 64;
	_settings_game.economy.station_noise_level = false;
	_settings_game.difficulty.town_council_tolerance = TOWN_COUNCIL_PERMISSIVE;
	/* The decorations placed below are gated behind this. */
	_settings_game.station.new_airport_graphics = true;
	TimerGameCalendar::year = TimerGameCalendar::Year{2100};

	Map::Allocate(64, 64);
	_station_pool.CleanPool();
	_town_pool.CleanPool();
	_company_pool.CleanPool();
	RebuildStationKdtree();
	RebuildViewportKdtree();
	AirportSpec::ResetAirports();

	Company *company = Company::CreateAtIndex(CompanyID(0));
	REQUIRE(company != nullptr);
	company->money = INT64_MAX;
	company->clear_limit = UINT32_MAX;
	_current_company = company->index;

	Town *town = Town::CreateAtIndex(TownID(0), TileXY(32, 32));
	REQUIRE(town != nullptr);
	town->cache.population = 10000;
	RebuildTownKdtree();

	const TileIndex base = TileXY(4, 4);
	REQUIRE(CmdBuildModularAirportTile(DoCommandFlag::Execute, base, APT_APRON,
			NEW_STATION, false, 0, 0x0F, false, false).Succeeded());
	Station *st = Station::GetByTile(base);
	REQUIRE(st != nullptr);

	ModularTemplatePlacementData data;
	data.width = 1;
	data.height = 1;
	data.tiles.emplace_back();
	ModularTemplatePlacementTile &tile = data.tiles.back();
	tile.piece_type = APT_RUNWAY_END;
	tile.runway_flags = RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH;

	CommandCost result = CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, base, st->index, false, data);
	CAPTURE(result.GetErrorMessage(), result.GetExtraErrorMessage());
	REQUIRE(result.Succeeded());
	const ModularAirportTileData *tile_data = st->airport.GetModularTileData(base);
	REQUIRE(tile_data != nullptr);
	CHECK(IsModularRunwayPiece(tile_data->piece_type));
	CHECK(tile_data->runway_flags == tile.runway_flags);

	tile.piece_type = APT_APRON;
	tile.one_way_taxi = true;
	tile.user_taxi_dir_mask = 0x02;
	result = CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, base, st->index, false, data);
	CAPTURE(result.GetErrorMessage(), result.GetExtraErrorMessage());
	REQUIRE(result.Succeeded());
	tile_data = st->airport.GetModularTileData(base);
	REQUIRE(tile_data != nullptr);
	CHECK(tile_data->piece_type == APT_APRON);
	CHECK(tile_data->one_way_taxi);
	CHECK(tile_data->user_taxi_dir_mask == 0x02);

	/* Metadata-only decorations must survive template placement without ever
	 * writing their pseudo piece ID into the map's airport-gfx field. */
	static constexpr std::pair<ModularAirportPieceID, uint8_t> decorations[] = {
		{APT_MODULAR_FIRE_STATION, APT_APRON},
		{APT_MODULAR_CARGO_TERMINAL, APT_APRON},
		{APT_MODULAR_FUEL_FARM, APT_APRON},
		{APT_MODULAR_CAR_PARK, APT_APRON},
	};
	for (const auto &[piece, map_gfx] : decorations) {
		tile.piece_type = piece;
		tile.one_way_taxi = false;
		tile.user_taxi_dir_mask = 0x0F;
		result = CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, base, st->index, false, data);
		CAPTURE(piece, result.GetErrorMessage(), result.GetExtraErrorMessage());
		REQUIRE(result.Succeeded());
		tile_data = st->airport.GetModularTileData(base);
		REQUIRE(tile_data != nullptr);
		CHECK(tile_data->piece_type == piece);
		CHECK(GetStationGfx(base) == map_gfx);
	}

	/* A quarter-turned legacy runway uses runtime mirrors of the active base set,
	 * so the stored-bitmap graphics setting must not gate it. */
	ModularTemplatePlacementData runway;
	runway.width = 3;
	runway.height = 1;
	runway.rotation = 1;
	runway.tiles = {
		{0, 0, APT_RUNWAY_SMALL_FAR_END, 0, RUF_DEFAULT},
		{1, 0, APT_RUNWAY_SMALL_MIDDLE, 0, RUF_DEFAULT},
		{2, 0, APT_RUNWAY_SMALL_NEAR_END, 0, RUF_DEFAULT},
	};
	const TileIndex runway_base = TileXY(12, 12);
	_settings_game.station.new_airport_graphics = false;
	result = CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, runway_base, StationID::Invalid(), false, runway);
	CAPTURE(result.GetErrorMessage(), result.GetExtraErrorMessage());
	REQUIRE(result.Succeeded());
	Station *runway_station = Station::GetByTile(runway_base);
	REQUIRE(runway_station != nullptr);
	static constexpr ModularAirportPieceID expected_runway_pieces[] = {
		APT_RUNWAY_SMALL_FAR_END,
		APT_RUNWAY_SMALL_MIDDLE,
		APT_RUNWAY_SMALL_NEAR_END,
	};
	for (uint y = 0; y < lengthof(expected_runway_pieces); y++) {
		const ModularAirportTileData *runway_data = runway_station->airport.GetModularTileData(TileAddXY(runway_base, 0, y));
		REQUIRE(runway_data != nullptr);
		CHECK(runway_data->piece_type == expected_runway_pieces[y]);
		CHECK(runway_data->rotation == 1);
	}

	/* The mirrored open-front small hangar is likewise available, while a
	 * closed-back view stored in openttd.grf remains gated. */
	const TileIndex mirrored_hangar = TileXY(18, 20);
	result = CmdBuildModularAirportTile(DoCommandFlag::Execute, mirrored_hangar, APT_SMALL_DEPOT_SE,
			NEW_STATION, false, 3, 0x0F, false, false);
	CAPTURE(result.GetErrorMessage(), result.GetExtraErrorMessage());
	REQUIRE(result.Succeeded());
	Station *mirrored_hangar_station = Station::GetByTile(mirrored_hangar);
	REQUIRE(mirrored_hangar_station != nullptr);
	const ModularAirportTileData *mirrored_hangar_data = mirrored_hangar_station->airport.GetModularTileData(mirrored_hangar);
	REQUIRE(mirrored_hangar_data != nullptr);
	CHECK(mirrored_hangar_data->rotation == 3);

	const TileIndex closed_hangar = TileXY(20, 20);
	CHECK(CmdBuildModularAirportTile(DoCommandFlag::Execute, closed_hangar, APT_SMALL_DEPOT_SE,
			NEW_STATION, false, 2, 0x0F, false, false).Failed());
	CHECK(!IsTileType(closed_hangar, TileType::Station));
	/* Directional compatibility IDs override their rotation field and must reach
	 * the same bitmap gate as the equivalent canonical encoding. */
	const TileIndex directional_closed_hangar = TileXY(22, 20);
	CHECK(CmdBuildModularAirportTile(DoCommandFlag::Execute, directional_closed_hangar, APT_SMALL_DEPOT_NE,
			NEW_STATION, false, 0, 0x0F, false, false).Failed());
	CHECK(!IsTileType(directional_closed_hangar, TileType::Station));

	_settings_game.station.new_airport_graphics = true;
	ModularTemplatePlacementData hangar;
	hangar.width = 1;
	hangar.height = 1;
	hangar.rotation = 2;
	hangar.tiles = {{0, 0, APT_SMALL_DEPOT_SE, 0}};
	result = CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, closed_hangar, StationID::Invalid(), false, hangar);
	CAPTURE(result.GetErrorMessage(), result.GetExtraErrorMessage());
	REQUIRE(result.Succeeded());
	Station *hangar_station = Station::GetByTile(closed_hangar);
	REQUIRE(hangar_station != nullptr);
	const ModularAirportTileData *hangar_data = hangar_station->airport.GetModularTileData(closed_hangar);
	REQUIRE(hangar_data != nullptr);
	CHECK(hangar_data->piece_type == APT_SMALL_DEPOT_NW);
	CHECK(hangar_data->rotation == 2);
	/* The facing lives in the metadata only; the map keeps an original tile, never an
	 * ID from the NewGRF airport tile range. */
	CHECK(GetStationGfx(closed_hangar) == APT_SMALL_DEPOT_SE);
	CHECK(IsHangar(closed_hangar));

	/* A quarter-turned 3-tile small terminal draws from the same runtime mirrors as the
	 * legacy runway above, so the stored-bitmap graphics setting must not gate it either. */
	const TileIndex small_term_base = TileXY(24, 20);
	ModularTemplatePlacementData small_term_templ;
	small_term_templ.width = 5;
	small_term_templ.height = 5;
	small_term_templ.rotation = 1;
	small_term_templ.tiles = {
		{1, 1, APT_SMALL_BUILDING_1, 0, 0},
		{2, 1, APT_SMALL_BUILDING_2, 0, 0},
		{3, 1, APT_SMALL_BUILDING_3, 0, 0},
	};

	_settings_game.station.new_airport_graphics = false;
	result = CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, small_term_base, StationID::Invalid(), false, small_term_templ);
	CAPTURE(result.GetErrorMessage(), result.GetExtraErrorMessage());
	REQUIRE(result.Succeeded());
	Station *term_station = Station::GetByTile(small_term_base + TileDiffXY(3, 1));
	REQUIRE(term_station != nullptr);

	const ModularAirportTileData *td1 = term_station->airport.GetModularTileData(small_term_base + TileDiffXY(3, 1));
	const ModularAirportTileData *td2 = term_station->airport.GetModularTileData(small_term_base + TileDiffXY(3, 2));
	const ModularAirportTileData *td3 = term_station->airport.GetModularTileData(small_term_base + TileDiffXY(3, 3));
	REQUIRE(td1 != nullptr);
	REQUIRE(td2 != nullptr);
	REQUIRE(td3 != nullptr);
	CHECK(td1->piece_type == APT_SMALL_BUILDING_1);
	CHECK(td1->rotation == 1);
	CHECK(td2->piece_type == APT_SMALL_BUILDING_2);
	CHECK(td2->rotation == 1);
	CHECK(td3->piece_type == APT_SMALL_BUILDING_3);
	CHECK(td3->rotation == 1);

	/* And the setting does not gate it in the other direction either. */
	const TileIndex small_term_base_on = TileXY(30, 20);
	_settings_game.station.new_airport_graphics = true;
	result = CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, small_term_base_on, StationID::Invalid(), false, small_term_templ);
	CAPTURE(result.GetErrorMessage(), result.GetExtraErrorMessage());
	REQUIRE(result.Succeeded());
	Station *term_station_on = Station::GetByTile(small_term_base_on + TileDiffXY(3, 1));
	REQUIRE(term_station_on != nullptr);
	static constexpr ModularAirportPieceID expected_term_pieces[] = {
		APT_SMALL_BUILDING_1,
		APT_SMALL_BUILDING_2,
		APT_SMALL_BUILDING_3,
	};
	for (uint y = 0; y < lengthof(expected_term_pieces); y++) {
		const ModularAirportTileData *term_data = term_station_on->airport.GetModularTileData(small_term_base_on + TileDiffXY(3, 1 + y));
		REQUIRE(term_data != nullptr);
		CHECK(term_data->piece_type == expected_term_pieces[y]);
		CHECK(term_data->rotation == 1);
	}

	_current_company = saved_company;
	_settings_game.station.distant_join_stations = saved_distant_join;
	_settings_game.station.never_expire_airports = saved_never_expire;
	_settings_game.station.station_spread = saved_station_spread;
	_settings_game.economy.station_noise_level = saved_noise;
	_settings_game.difficulty.town_council_tolerance = saved_tolerance;
	_settings_game.station.new_airport_graphics = saved_new_graphics;
	TimerGameCalendar::year = saved_year;
	_station_pool.CleanPool();
	_town_pool.CleanPool();
	_company_pool.CleanPool();
	RebuildStationKdtree();
	RebuildTownKdtree();
	RebuildViewportKdtree();
}

TEST_CASE("ModularAirportAtomicDragPreservesInteractiveBuildSemantics")
{
	MockEnvironment::Instance();
	static LanguageMetadata test_language;
	const std::filesystem::path language_file = std::filesystem::exists("build/lang/english.lng") ?
			"build/lang/english.lng" : "lang/english.lng";
	test_language.file = std::filesystem::absolute(language_file);
	REQUIRE(ReadLanguagePack(&test_language));

	const CompanyID saved_company = _current_company;
	const bool saved_distant_join = _settings_game.station.distant_join_stations;
	const bool saved_never_expire = _settings_game.station.never_expire_airports;
	const uint8_t saved_station_spread = _settings_game.station.station_spread;
	const bool saved_noise = _settings_game.economy.station_noise_level;
	const uint8_t saved_tolerance = _settings_game.difficulty.town_council_tolerance;
	const uint16_t saved_authority_distance = _settings_game.economy.dist_local_authority;
	const Money saved_airport_build_price = _price[Price::BuildStationAirport];
	const TimerGameCalendar::Year saved_year = TimerGameCalendar::year;

	_settings_game.station.distant_join_stations = true;
	_settings_game.station.never_expire_airports = true;
	_settings_game.station.station_spread = 64;
	_settings_game.economy.station_noise_level = false;
	_settings_game.difficulty.town_council_tolerance = TOWN_COUNCIL_PERMISSIVE;
	_settings_game.economy.dist_local_authority = 20;
	_price[Price::BuildStationAirport] = 100;
	TimerGameCalendar::year = TimerGameCalendar::Year{2100};

	auto reset_world = [](TileIndex town_tile) {
		Map::Allocate(64, 64);
		_station_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildViewportKdtree();
		AirportSpec::ResetAirports();

		Company *company = Company::CreateAtIndex(CompanyID(0));
		REQUIRE(company != nullptr);
		company->money = INT64_MAX;
		company->clear_limit = UINT32_MAX;
		_current_company = company->index;

		Town *town = Town::CreateAtIndex(TownID(0), town_tile);
		REQUIRE(town != nullptr);
		town->cache.population = 10000;
		RebuildTownKdtree();
		return std::pair{company, town};
	};

	SECTION("runway extensions inherit existing usage flags")
	{
		reset_world(TileXY(32, 32));
		const TileIndex base = TileXY(4, 4);
		for (uint x = 0; x < 3; x++) {
			REQUIRE(CmdBuildModularAirportTile(DoCommandFlag::Execute, TileAddXY(base, x, 0), APT_RUNWAY_5,
					x == 0 ? NEW_STATION : StationID::Invalid(), false, 0, 0x0F, false, false).Succeeded());
		}
		Station *st = Station::GetByTile(base);
		REQUIRE(st != nullptr);
		const uint8_t configured_flags = RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH;
		REQUIRE(CmdSetRunwayFlags(DoCommandFlag::Execute, base, configured_flags).Succeeded());

		ModularTemplatePlacementData data;
		data.width = 2;
		data.height = 1;
		data.is_drag_build = true;
		data.tiles = {{0, 0, APT_RUNWAY_5, 0}, {1, 0, APT_RUNWAY_END, 0}};
		const TileIndex extension = TileAddXY(base, 3, 0);
		REQUIRE(CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, extension, st->index, false, data).Succeeded());

		for (uint x = 0; x < 5; x++) {
			const ModularAirportTileData *tile_data = st->airport.GetModularTileData(TileAddXY(base, x, 0));
			REQUIRE(tile_data != nullptr);
			CHECK(tile_data->runway_flags == configured_flags);
		}
	}

	SECTION("ground-only starter drags keep the Airport name class")
	{
		reset_world(TileXY(32, 32));
		const TileIndex base = TileXY(4, 4);
		ModularTemplatePlacementData data;
		data.width = 2;
		data.height = 1;
		data.is_drag_build = true;
		data.tiles = {{0, 0, APT_EMPTY}, {1, 0, APT_EMPTY}};
		REQUIRE(CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, base, StationID::Invalid(), false, data).Succeeded());
		const Station *st = Station::GetByTile(base);
		REQUIRE(st != nullptr);
		CHECK(st->string_id == STR_SV_STNAME_AIRPORT);
		CHECK(Station::GetByTile(TileAddXY(base, 1, 0)) == st);
	}

	SECTION("unaffordable layouts can be priced but cannot be built")
	{
		Company *company = reset_world(TileXY(32, 32)).first;
		company->money = 0;
		const TileIndex base = TileXY(4, 4);
		ModularTemplatePlacementData data;
		data.width = 2;
		data.height = 1;
		data.tiles = {{0, 0, APT_EMPTY}, {1, 0, APT_EMPTY}};
		for (bool drag_build : {false, true}) {
			data.is_drag_build = drag_build;
			/* Explicit cost queries go through the command framework; Shift estimates
			 * invoke the handler's test pass without the Execute flag. */
			const CommandCost query = Command<Commands::PlaceModularAirportTemplate>::Do(DoCommandFlag::QueryCost,
					base, StationID::Invalid(), false, data);
			REQUIRE(query.Succeeded());
			CHECK(query.GetCost() > 0);
			const CommandCost estimate = CmdPlaceModularAirportTemplate({}, base, StationID::Invalid(), false, data);
			CHECK(estimate.Succeeded());
			CHECK(estimate.GetCost() == query.GetCost());
			CHECK(CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, base, StationID::Invalid(), false, data).Failed());
		}
		CHECK(company->money == 0);
		CHECK(!IsTileType(base, TileType::Station));
		CHECK(!IsTileType(TileAddXY(base, 1, 0), TileType::Station));
	}

	SECTION("cumulative tree-clearing penalties reject the whole drag")
	{
		auto [company, town] = reset_world(TileXY(10, 10));
		_settings_game.difficulty.town_council_tolerance = TOWN_COUNCIL_TOLERANT;
		town->ratings[company->index] = 0;
		const TileIndex base = TileXY(10, 11);
		ModularTemplatePlacementData data;
		data.width = 7;
		data.height = 1;
		data.is_drag_build = true;
		for (uint8_t x = 0; x < data.width; x++) {
			const TileIndex tile = TileAddXY(base, x, 0);
			MakeTree(Tile(tile), TREE_TEMPERATE, 0, TreeGrowthStage::Grown, TreeGround::Grass, 3);
			data.tiles.push_back({x, 0, APT_EMPTY});
		}

		const CommandCost result = Command<Commands::PlaceModularAirportTemplate>::Do(DoCommandFlag::Execute,
				base, StationID::Invalid(), false, data);
		CHECK(result.Failed());
		for (uint8_t x = 0; x < data.width; x++) CHECK(IsTileType(TileAddXY(base, x, 0), TileType::Trees));
		CHECK(town->ratings[company->index] == 0);
	}

	_current_company = saved_company;
	_settings_game.station.distant_join_stations = saved_distant_join;
	_settings_game.station.never_expire_airports = saved_never_expire;
	_settings_game.station.station_spread = saved_station_spread;
	_settings_game.economy.station_noise_level = saved_noise;
	_settings_game.difficulty.town_council_tolerance = saved_tolerance;
	_settings_game.economy.dist_local_authority = saved_authority_distance;
	_price[Price::BuildStationAirport] = saved_airport_build_price;
	TimerGameCalendar::year = saved_year;
	_station_pool.CleanPool();
	_town_pool.CleanPool();
	_company_pool.CleanPool();
	RebuildStationKdtree();
	RebuildTownKdtree();
	RebuildViewportKdtree();
}

TEST_CASE("ModularAirportTileBuildNamingFollowsTheFirstPiece")
{
	MockEnvironment::Instance();
	static LanguageMetadata test_language;
	const std::filesystem::path language_file = std::filesystem::exists("build/lang/english.lng") ?
			"build/lang/english.lng" : "lang/english.lng";
	test_language.file = std::filesystem::absolute(language_file);
	REQUIRE(ReadLanguagePack(&test_language));

	const CompanyID saved_company = _current_company;
	const bool saved_noise = _settings_game.economy.station_noise_level;
	const uint8_t saved_tolerance = _settings_game.difficulty.town_council_tolerance;
	const bool saved_never_expire = _settings_game.station.never_expire_airports;
	const uint8_t saved_station_spread = _settings_game.station.station_spread;
	const TimerGameCalendar::Year saved_year = TimerGameCalendar::year;
	_settings_game.economy.station_noise_level = false;
	_settings_game.difficulty.town_council_tolerance = TOWN_COUNCIL_PERMISSIVE;
	_settings_game.station.never_expire_airports = true;
	_settings_game.station.station_spread = 64;
	TimerGameCalendar::year = TimerGameCalendar::Year{2100};

	/* A station is named once, when its first tile creates it, so a tile-by-tile build
	 * has to answer "airport or heliport?" from one piece. A helipad is the only piece
	 * that answers it: nothing else is helicopter-only. Every other piece takes the
	 * generic name -- asking whether the piece is a runway instead named an airport
	 * begun with an apron "Heliport" for the rest of the game. */
	const std::array<std::pair<uint8_t, StringID>, 7> cases = {{
		{APT_APRON, STR_SV_STNAME_AIRPORT},
		{APT_STAND, STR_SV_STNAME_AIRPORT},
		{APT_DEPOT_SE, STR_SV_STNAME_AIRPORT},
		{APT_RUNWAY_END, STR_SV_STNAME_AIRPORT},
		{APT_HELIPAD_2, STR_SV_STNAME_HELIPORT},
		{APT_HELIPAD_3_FENCE_NW, STR_SV_STNAME_HELIPORT},
		/* The stock heliport is a single tile, so this is the whole layout: a
		 * hand-built heliport must end up named like the stock one built as modular. */
		{APT_HELIPORT, STR_SV_STNAME_HELIPORT},
	}};

	for (const auto &[first_piece, expected_name] : cases) {
		CAPTURE(first_piece);
		Map::Allocate(64, 64);
		_station_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildViewportKdtree();
		AirportSpec::ResetAirports();

		Company *company = Company::CreateAtIndex(CompanyID(0));
		REQUIRE(company != nullptr);
		company->money = INT64_MAX;
		company->clear_limit = UINT32_MAX;
		_current_company = company->index;

		Town *town = Town::CreateAtIndex(TownID(0), TileXY(32, 32));
		REQUIRE(town != nullptr);
		town->cache.population = 10000;
		RebuildTownKdtree();

		const TileIndex base = TileXY(4, 4);
		REQUIRE(CmdBuildModularAirportTile(DoCommandFlag::Execute, base, first_piece,
				NEW_STATION, false, 0, 0x0F, false, false).Succeeded());
		const Station *st = Station::GetByTile(base);
		REQUIRE(st != nullptr);

		CHECK(st->string_id == expected_name);
	}

	/* The other half of the claim: the stock heliport built as modular derives its
	 * name from the finished layout. Both paths must land on the same name for the
	 * same one-tile layout, which is what makes the helipad case above worth having. */
	{
		Map::Allocate(64, 64);
		_station_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildViewportKdtree();
		AirportSpec::ResetAirports();

		Company *company = Company::CreateAtIndex(CompanyID(0));
		REQUIRE(company != nullptr);
		company->money = INT64_MAX;
		company->clear_limit = UINT32_MAX;
		_current_company = company->index;

		Town *town = Town::CreateAtIndex(TownID(0), TileXY(32, 32));
		REQUIRE(town != nullptr);
		town->cache.population = 10000;
		RebuildTownKdtree();

		const TileIndex base = TileXY(4, 4);
		const CommandCost stock_build = CmdBuildModularAirportFromStock(DoCommandFlag::Execute,
				base, AT_HELIPORT, 0, NEW_STATION, false);
		CAPTURE(stock_build.GetErrorMessage(), stock_build.GetExtraErrorMessage());
		REQUIRE(stock_build.Succeeded());
		const Station *st = Station::GetByTile(base);
		REQUIRE(st != nullptr);

		CHECK(st->string_id == STR_SV_STNAME_HELIPORT);
	}

	_current_company = saved_company;
	_settings_game.economy.station_noise_level = saved_noise;
	_settings_game.difficulty.town_council_tolerance = saved_tolerance;
	_settings_game.station.never_expire_airports = saved_never_expire;
	_settings_game.station.station_spread = saved_station_spread;
	TimerGameCalendar::year = saved_year;

	_station_pool.CleanPool();
	_town_pool.CleanPool();
	_company_pool.CleanPool();
	RebuildStationKdtree();
	RebuildTownKdtree();
	RebuildViewportKdtree();
}

TEST_CASE("ModularAirportIncrementalNoiseMatchesFullRecompute")
{
	Map::Allocate(64, 64);
	MockEnvironment::Instance();
	_town_pool.CleanPool();
	Town *town = Town::CreateAtIndex(TownID(0), TileXY(4, 4));
	REQUIRE(town != nullptr);
	town->cache.population = 10000;
	RebuildTownKdtree();

	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 8, 8);
	REQUIRE(st != nullptr);

	const std::array<std::pair<TileIndex, uint8_t>, 5> additions = {{
		{base, APT_APRON},
		{base + TileDiffXY(1, 0), APT_STAND},
		{base + TileDiffXY(2, 0), APT_DEPOT_SE},
		{base + TileDiffXY(3, 0), APT_RUNWAY_END},
		{base + TileDiffXY(4, 0), APT_RUNWAY_5},
	}};

	UpdateAirportsNoise();
	CHECK(town->noise_reached == 0);
	for (const auto &[tile, piece_type] : additions) {
		const ModularAirportNoiseSnapshot before = GetModularAirportNoiseSnapshot(st);
		AddModularTile(st, tile, piece_type);
		ApplyModularAirportNoiseChange(st, before);
		const uint16_t incremental = town->noise_reached;
		UpdateAirportsNoise();
		CHECK(town->noise_reached == incremental);
	}

	for (auto it = additions.rbegin(); it != additions.rend(); ++it) {
		const ModularAirportNoiseSnapshot before = GetModularAirportNoiseSnapshot(st);
		std::erase_if(*st->airport.modular_tile_data, [&](const ModularAirportTileData &data) { return data.tile == it->first; });
		st->airport.modular_tile_index_dirty = true;
		st->airport.MarkLayoutDirty();
		ApplyModularAirportNoiseChange(st, before);
		const uint16_t incremental = town->noise_reached;
		UpdateAirportsNoise();
		CHECK(town->noise_reached == incremental);
	}
	CHECK(town->noise_reached == 0);
}

TEST_CASE("ModularAirportIncrementalNoiseMovesBetweenNearestTowns")
{
	Map::Allocate(64, 64);
	MockEnvironment::Instance();
	_town_pool.CleanPool();
	Town *left_town = Town::CreateAtIndex(TownID(0), TileXY(4, 4));
	Town *right_town = Town::CreateAtIndex(TownID(1), TileXY(50, 4));
	REQUIRE(left_town != nullptr);
	REQUIRE(right_town != nullptr);
	left_town->cache.population = 10000;
	right_town->cache.population = 10000;
	RebuildTownKdtree();

	const TileIndex left_tile = TileXY(6, 4);
	const TileIndex right_tile = TileXY(50, 5);
	Station *st = SetupModularAirport(left_tile, 1, 1);
	REQUIRE(st != nullptr);
	AddModularTile(st, left_tile, APT_HELIPORT);
	UpdateAirportsNoise();
	CHECK(left_town->noise_reached == 1);
	CHECK(right_town->noise_reached == 0);

	const ModularAirportNoiseSnapshot before_add = GetModularAirportNoiseSnapshot(st);
	MakeStation(right_tile, st->owner, st->index, StationType::Airport, 0);
	st->airport.Add(right_tile);
	AddModularTile(st, right_tile, APT_HELIPORT);
	ApplyModularAirportNoiseChange(st, before_add);
	CHECK(left_town->noise_reached == 0);
	CHECK(right_town->noise_reached == 2);
	UpdateAirportsNoise();
	CHECK(left_town->noise_reached == 0);
	CHECK(right_town->noise_reached == 2);

	const ModularAirportNoiseSnapshot before_remove = GetModularAirportNoiseSnapshot(st);
	std::erase_if(*st->airport.modular_tile_data,
			[&](const ModularAirportTileData &data) { return data.tile == right_tile; });
	DoClearSquare(right_tile);
	st->airport.tile = left_tile;
	st->airport.w = 1;
	st->airport.h = 1;
	st->airport.modular_tile_index_dirty = true;
	st->airport.MarkLayoutDirty();
	ApplyModularAirportNoiseChange(st, before_remove);
	CHECK(left_town->noise_reached == 1);
	CHECK(right_town->noise_reached == 0);
	UpdateAirportsNoise();
	CHECK(left_town->noise_reached == 1);
	CHECK(right_town->noise_reached == 0);
}

TEST_CASE("ModularAirportSafety")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	SECTION("Safety Requirements") {
		/* Empty airport. */
		ModularAirportSafetyRequirement status = GetModularAirportSafetyStatus(st);
		CHECK((status & MASR_TOWER) != 0);
		CHECK((status & MASR_BIG_TERMINAL) != 0);
		CHECK((status & MASR_LANDING_RUNWAY) != 0);
		CHECK((status & MASR_TAKEOFF_RUNWAY) != 0);

		/* Add tower. */
		AddModularTile(st, base, APT_TOWER, 0);
		status = GetModularAirportSafetyStatus(st);
		CHECK((status & MASR_TOWER) == 0);
	}

	SECTION("Large Aircraft Requirements Are Independent") {
		AddModularTile(st, base, APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 3), 5);

		ModularAirportSafetyRequirement status = GetModularAirportSafetyStatus(st);
		CHECK((status & MASR_TOWER) == 0);
		CHECK((status & MASR_BIG_TERMINAL) == 0);
		CHECK((status & MASR_LANDING_RUNWAY) != 0);
		CHECK((status & MASR_TAKEOFF_RUNWAY) != 0);

		Station *large_st = SetupModularAirport(base, 10, 10);
		REQUIRE(large_st != nullptr);
		AddModularTile(large_st, base, APT_TOWER, 0);
		AddModularTile(large_st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddLargeRunway(large_st, base + TileDiffXY(0, 3), 6, 0, RUF_LANDING);
		status = GetModularAirportSafetyStatus(large_st);
		CHECK((status & MASR_LANDING_RUNWAY) == 0);
		CHECK((status & MASR_TAKEOFF_RUNWAY) != 0);

		Station *complete_st = SetupModularAirport(base, 10, 10);
		REQUIRE(complete_st != nullptr);
		AddModularTile(complete_st, base, APT_TOWER, 0);
		AddModularTile(complete_st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddLargeRunway(complete_st, base + TileDiffXY(0, 3), 6);
		CHECK(GetModularAirportSafetyStatus(complete_st) == MASR_NONE);
		CHECK(ModularAirportSupportsLargeAircraft(complete_st));
		CHECK(GetModularAirportNewGRFType(complete_st) == ATP_TTDP_LARGE);
	}
}

TEST_CASE("ModularAirportHoldingLoop")
{
	SECTION("Runway approach direction follows world axes") {
		Map::Allocate(64, 64);
		const TileIndex base = TileXY(10, 10);
		Station *st = SetupModularAirport(base, 10, 10);
		REQUIRE(st != nullptr);

		const TileIndex horizontal_low = base + TileDiffXY(1, 1);
		const TileIndex vertical_low = base + TileDiffXY(5, 1);
		AddLargeRunway(st, horizontal_low, 3, 0);
		AddLargeRunway(st, vertical_low, 3, 1);

		CHECK(GetRunwayApproachDirection(st, horizontal_low) == Direction::SW);
		CHECK(GetRunwayApproachDirection(st, horizontal_low + TileDiffXY(2, 0)) == Direction::NE);
		CHECK(GetRunwayApproachDirection(st, vertical_low) == Direction::SE);
		CHECK(GetRunwayApproachDirection(st, vertical_low + TileDiffXY(0, 2)) == Direction::NW);
	}

	SECTION("IsHoldingGateActive") {
		/* 8 waypoints loop. */
		CHECK(IsHoldingGateActive(0, 0, 8)); // AT gate
		CHECK(IsHoldingGateActive(7, 0, 8)); // Just before gate (wrap)
		CHECK_FALSE(IsHoldingGateActive(1, 0, 8)); // Just passed gate

		CHECK(IsHoldingGateActive(3, 4, 8)); // Just before gate
		CHECK(IsHoldingGateActive(4, 4, 8)); // AT gate
		CHECK_FALSE(IsHoldingGateActive(5, 4, 8)); // Just passed gate

		/* Edge cases. */
		CHECK_FALSE(IsHoldingGateActive(0, 0, 0)); // Empty loop is never active.
		CHECK(IsHoldingGateActive(0, 0, 1)); // Single waypoint: at-gate and "previous" alias.
	}

	SECTION("GetNearestModularHoldingWaypoint") {
		ModularHoldingLoop loop;
		loop.waypoints.push_back({100, 100});
		loop.waypoints.push_back({200, 100});
		loop.waypoints.push_back({200, 200});
		loop.waypoints.push_back({100, 200});

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(0));

		v->x_pos = 110; v->y_pos = 110;
		CHECK(GetNearestModularHoldingWaypoint(v, loop) == 0);

		v->x_pos = 190; v->y_pos = 110;
		CHECK(GetNearestModularHoldingWaypoint(v, loop) == 1);

		v->x_pos = 150; v->y_pos = 300;
		/* (150, 300) is equally close to (100, 200) and (200, 200):
		 * dist^2 = 50^2 + 100^2 = 12500. The tie goes to lower index (2). */
		CHECK(GetNearestModularHoldingWaypoint(v, loop) == 2);
	}
}

TEST_CASE("ModularAirportLargeAircraftLandingRunwayChoice")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 12, 8);
	REQUIRE(st != nullptr);

	/* Match the reported Pindborough layout: a short runway operating toward the
	 * high end and a long runway operating in the opposite direction. The holding
	 * loop reaches both gates, but a jet must wait for the long-runway gate. */
	const TileIndex short_low = base + TileDiffXY(1, 1);
	const TileIndex long_low = base + TileDiffXY(1, 3);
	const TileIndex long_high = long_low + TileDiffXY(5, 0);
	AddSmallRunway(st, short_low, 4, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH);
	AddLargeRunway(st, long_low, 6, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW);

	_engine_pool.CleanPool();
	const EngineID jet_engine = CreateAircraftEngine(EngineID(0), AIR_FAST);
	const EngineID prop_engine = CreateAircraftEngine(EngineID(1), 0);
	SetupAircraftPool();
	Aircraft *jet = CreateAircraft(VehicleID(0));
	jet->engine_type = jet_engine;
	jet->x_pos = TileX(short_low) * TILE_SIZE;
	jet->y_pos = TileY(short_low) * TILE_SIZE;

	CHECK_FALSE(CanAircraftUseModularRunwayForLanding(st, jet, short_low));
	CHECK(CanAircraftUseModularRunwayForLanding(st, jet, long_high));
	CHECK(FindModularLandingTarget(st, jet) == long_high);

	/* Small aircraft may continue using the short strip. */
	Aircraft *prop = CreateAircraft(VehicleID(1));
	prop->engine_type = prop_engine;
	CHECK(CanAircraftUseModularRunwayForLanding(st, prop, short_low));

	/* Preserve the original fallback: when no large-safe runway accepts landings,
	 * a jet may use the short strip and receives the elevated overrun risk. */
	for (uint i = 0; i < 6; ++i) {
		st->airport.GetModularTileData(long_low + TileDiffXY(i, 0))->runway_flags = RUF_TAKEOFF | RUF_DIR_LOW;
	}
	/* Writing tile data behind the command's back skips the invalidation that
	 * SetRunwayFlags_Apply does, and the large-safe runway answer is cached. */
	st->airport.MarkLayoutDirty();
	CHECK(CanAircraftUseModularRunwayForLanding(st, jet, short_low));
	CHECK(FindModularLandingTarget(st, jet) == short_low);
}

TEST_CASE("ModularAirportPathfinding")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	SECTION("Simple Taxi Path") {
		/* Hangar (10,10) -> Taxiway -> Stand (13,10). */
		/* Rotation 3 is SW, which is dx=+1 -- the direction this chain runs.
		 * This said rotation 1 when the pathfinder had NE and SW swapped; rotation 1
		 * is NE, draws _station_display_modular_hangar_ne, and opens towards dx=-1. */
		AddModularTile(st, base, APT_DEPOT_SE, 3);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(3, 0), APT_STAND, 0);

		AirportGroundPath path = FindAirportGroundPath(st, base, base + TileDiffXY(3, 0));
		CHECK(path.found);
		REQUIRE(path.tiles.size() == 4);
		CHECK(path.tiles[0] == base);
		CHECK(path.tiles[3] == base + TileDiffXY(3, 0));
	}

	SECTION("Avoid Occupied Stand") {
		AddModularTile(st, base, APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_STAND, 0); // Intermediate stand
		AddModularTile(st, base + TileDiffXY(2, 0), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 1), APT_STAND, 0); // Goal stand

		/* Alternative path around (1,0). */
		AddModularTile(st, base + TileDiffXY(0, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 1), APT_APRON, 0);

		TileIndex start = base;

		/* Path with avoidance. */
		SetupAircraftPool();
		Aircraft *self = CreateAircraft(VehicleID(1));
		self->tile = start;
		self->ground_path_goal = base + TileDiffXY(2, 1);
		SetModularAirportTileReservationOwner(base + TileDiffXY(1, 0), VehicleID(2));

		AirportGroundPath path = FindAirportGroundPath(st, start, base + TileDiffXY(2, 1), self);
		CHECK(path.found);
		for (TileIndex t : path.tiles) {
			CHECK(t != base + TileDiffXY(1, 0));
		}
	}

	SECTION("Reserved Stand Blocks When No Alternative Exists") {
		AddModularTile(st, base, APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_STAND, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_STAND, 0);

		SetupAircraftPool();
		Aircraft *self = CreateAircraft(VehicleID(3));
		self->tile = base;
		self->ground_path_goal = base + TileDiffXY(2, 0);

		/* The owner has to actually exist: a reservation held by a vehicle that does
		 * not is a dead claim, and the pathfinder deliberately routes past those. */
		Aircraft *other = CreateAircraft(VehicleID(4));
		other->tile = base + TileDiffXY(1, 0);
		SetModularAirportTileReservationOwner(base + TileDiffXY(1, 0), other->index);

		AirportGroundPath path = FindAirportGroundPath(st, base, base + TileDiffXY(2, 0), self);
		CHECK_FALSE(path.found);
	}

	SECTION("Fixed Wing Aircraft Do Not Taxi Across Helipads") {
		/* A single chain apron -> helipad -> apron, with no way around the pad. */
		AddModularTile(st, base, APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_HELIPAD_2, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_APRON, 0);

		const TileIndex pad = base + TileDiffXY(1, 0);
		const TileIndex far_apron = base + TileDiffXY(2, 0);

		SetupAircraftPool();
		Aircraft *plane = CreateAircraft(VehicleID(5));
		plane->tile = base;
		plane->ground_path_goal = far_apron;

		Aircraft *heli = CreateAircraft(VehicleID(6));
		heli->subtype = AIR_HELICOPTER;
		heli->tile = base;
		heli->ground_path_goal = far_apron;

		/* The pad is unreserved and unoccupied, so nothing but the type rule stops the
		 * plane -- this is exactly the case that used to route straight over it. */
		CHECK_FALSE(FindAirportGroundPath(st, base, far_apron, plane, false, false).found);
		CHECK(FindAirportGroundPath(st, base, far_apron, heli, false, false).found);

		/* A plane already standing on a pad must still be able to get off it. */
		CHECK(FindAirportGroundPath(st, pad, far_apron, plane, false, false).found);

		/* The restriction travels independently of the aircraft, so the reachability
		 * probes (which pass v = nullptr to ignore stand occupancy) get the same answer. */
		CHECK_FALSE(FindAirportGroundPath(st, base, far_apron, nullptr, false, false, GroundPathRestriction::FixedWing).found);
		CHECK(FindAirportGroundPath(st, base, far_apron, nullptr, false, false, GroundPathRestriction::None).found);

		CHECK(GetGroundPathRestriction(plane) == GroundPathRestriction::FixedWing);
		CHECK(GetGroundPathRestriction(heli) == GroundPathRestriction::None);
		CHECK(GetGroundPathRestriction(nullptr) == GroundPathRestriction::None);
	}

	SECTION("Fixed Wing Aircraft Detour Around A Helipad") {
		/* Same chain, but with a taxiable way around the pad. */
		AddModularTile(st, base, APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_HELIPAD_2, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(0, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);

		SetupAircraftPool();
		Aircraft *plane = CreateAircraft(VehicleID(7));
		plane->tile = base;
		plane->ground_path_goal = base + TileDiffXY(2, 0);

		AirportGroundPath path = FindAirportGroundPath(st, base, base + TileDiffXY(2, 0), plane, false, false);
		REQUIRE(path.found);
		for (TileIndex t : path.tiles) {
			CHECK(t != base + TileDiffXY(1, 0));
		}
	}

	SECTION("One Way Taxi Direction Is Enforced") {
		AddModularTile(st, base, APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_APRON, 0);
		ModularAirportTileData *one_way = st->airport.GetModularTileData(base + TileDiffXY(1, 0));
		REQUIRE(one_way != nullptr);
		one_way->one_way_taxi = true;
		one_way->user_taxi_dir_mask = 0x02; // East

		CHECK(FindAirportGroundPath(st, base, base + TileDiffXY(2, 0)).found);
		CHECK_FALSE(FindAirportGroundPath(st, base + TileDiffXY(2, 0), base).found);
	}

	SECTION("Edge Blocks Prevent Adjacent Taxi Movement") {
		AddModularTile(st, base, APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_APRON, 0);
		ModularAirportTileData *left = st->airport.GetModularTileData(base);
		REQUIRE(left != nullptr);
		left->edge_block_mask = 0x02; // East

		CHECK_FALSE(FindAirportGroundPath(st, base, base + TileDiffXY(1, 0)).found);
	}

	SECTION("Taxi Path Classification") {
		AddModularTile(st, base, APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_APRON, 0);

		/* Set one-way flag manually and allow east. */
		ModularAirportTileData *td1 = st->airport.GetModularTileData(base + TileDiffXY(1, 0));
		td1->one_way_taxi = true;
		td1->user_taxi_dir_mask = 0x02; // East

		AddModularTile(st, base + TileDiffXY(3, 0), APT_RUNWAY_1, 0); // Runway segment (horizontal)

		TaxiPath path = BuildTaxiPath(st, base, base + TileDiffXY(3, 0));
		CHECK(path.valid);
		/* Segments: apron (free move), one-way, apron (free move), runway. */
		REQUIRE(path.segments.size() >= 4);
		CHECK(path.segments[0].type == TaxiSegmentType::FreeMove);
		CHECK(path.segments[1].type == TaxiSegmentType::OneWay);
		CHECK(path.segments[2].type == TaxiSegmentType::FreeMove);
		CHECK(path.segments[3].type == TaxiSegmentType::Runway);
		CHECK(path.segments[0].start_index == 0);
		CHECK(path.segments[0].end_index == 0);
		CHECK(path.segments[3].start_index == 3);
		CHECK(path.segments[3].end_index == 3);
		CHECK(FindTaxiSegmentIndex(&path, 0) == 0);
		CHECK(FindTaxiSegmentIndex(&path, 1) == 1);
		CHECK(FindTaxiSegmentIndex(&path, 3) == 3);
		CHECK(FindTaxiSegmentIndex(&path, 4) == path.segments.size());
	}
}

TEST_CASE("ModularAirportReservations")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 5, 5);
	REQUIRE(st != nullptr);

	SECTION("Tile Reservation") {
		AddModularTile(st, base, APT_APRON, 0);
		VehicleID vid(123);
		SetModularAirportTileReservationOwner(base, vid);
		CHECK(HasModularAirportTileReservation(base));
		CHECK(GetModularAirportTileReservationOwner(base) == vid);
		CHECK(IsModularAirportTileReservedBy(base, vid));

		ClearModularAirportTileReservation(base);
		CHECK_FALSE(HasModularAirportTileReservation(base));
	}

	SECTION("Runway Reservation") {
		AddModularTile(st, base, APT_RUNWAY_END, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_RUNWAY_5, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_RUNWAY_END, 0);
		const std::vector<TileIndex> runway_tiles = {base, base + TileDiffXY(1, 0), base + TileDiffXY(2, 0)};

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		CHECK(TryReserveContiguousModularRunway(v, st, base));

		CheckReservedBy(runway_tiles, v->index);

		/* Another aircraft trying to reserve. */
		Aircraft *v2 = CreateAircraft(VehicleID(11));
		CHECK_FALSE(TryReserveContiguousModularRunway(v2, st, base));

		ClearModularRunwayReservation(v);
		CheckUnreserved(runway_tiles);
	}

	SECTION("Runway Reservation Failure Is Atomic") {
		AddModularTile(st, base, APT_RUNWAY_END, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_RUNWAY_5, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_RUNWAY_END, 0);
		const std::vector<TileIndex> runway_tiles = {base, base + TileDiffXY(1, 0), base + TileDiffXY(2, 0)};

		SetupAircraftPool();
		SetModularAirportTileReservationOwner(base + TileDiffXY(1, 0), VehicleID(12));
		Aircraft *v = CreateAircraft(VehicleID(13));

		CHECK_FALSE(TryReserveContiguousModularRunway(v, st, base));
		CHECK_FALSE(HasModularAirportTileReservation(base));
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(1, 0), VehicleID(12)));
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(2, 0)));
		CHECK(v->modular_runway_reservation.empty());

		ClearModularAirportTileReservation(base + TileDiffXY(1, 0));
		CHECK(TryReserveContiguousModularRunway(v, st, base + TileDiffXY(1, 0)));
		CheckReservedBy(runway_tiles, v->index);
		CHECK(TryReserveContiguousModularRunway(v, st, base));
		CheckReservedBy(runway_tiles, v->index);
	}
}

TEST_CASE("ModularAirportMapDependentLogic")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 5, 5);
	REQUIRE(st != nullptr);

	SECTION("Runway Discovery") {
		/* Create a 3-tile horizontal runway. */
		AddModularTile(st, base, APT_RUNWAY_END, 0); // Rotation 0/2 is horizontal for runways
		AddModularTile(st, base + TileDiffXY(1, 0), APT_RUNWAY_5, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_RUNWAY_END, 0);

		std::vector<TileIndex> tiles;
		CHECK(GetContiguousModularRunwayTiles(st, base, tiles));
		CHECK(tiles.size() == 3);
		CHECK(tiles[0] == base);
		CHECK(tiles[2] == base + TileDiffXY(2, 0));

		CHECK(GetRunwayOtherEnd(st, base) == base + TileDiffXY(2, 0));
		CHECK(GetRunwayOtherEnd(st, base + TileDiffXY(2, 0)) == base);
		CHECK(GetRunwayOtherEnd(st, base + TileDiffXY(1, 0)) == base + TileDiffXY(2, 0));
	}

	SECTION("Vertical Runway Discovery From Middle Tile") {
		AddModularTile(st, base, APT_RUNWAY_END, 1);
		AddModularTile(st, base + TileDiffXY(0, 1), APT_RUNWAY_5, 1);
		AddModularTile(st, base + TileDiffXY(0, 2), APT_RUNWAY_END, 1);

		std::vector<TileIndex> tiles;
		CHECK(GetContiguousModularRunwayTiles(st, base + TileDiffXY(0, 1), tiles));
		REQUIRE(tiles.size() == 3);
		CHECK(tiles[0] == base);
		CHECK(tiles[1] == base + TileDiffXY(0, 1));
		CHECK(tiles[2] == base + TileDiffXY(0, 2));
		CHECK(GetRunwayOtherEnd(st, base) == base + TileDiffXY(0, 2));
	}

	SECTION("Runway Discovery Stops At Gaps And Mixed Axes") {
		AddModularTile(st, base, APT_RUNWAY_END, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_RUNWAY_END, 0);

		std::vector<TileIndex> tiles;
		CHECK(GetContiguousModularRunwayTiles(st, base, tiles));
		REQUIRE(tiles.size() == 1);
		CHECK(tiles[0] == base);

		Station *mixed_st = SetupModularAirport(base, 5, 5);
		REQUIRE(mixed_st != nullptr);
		AddModularTile(mixed_st, base, APT_RUNWAY_END, 0);
		AddModularTile(mixed_st, base + TileDiffXY(1, 0), APT_RUNWAY_5, 1);
		tiles.clear();
		CHECK(GetContiguousModularRunwayTiles(mixed_st, base, tiles));
		REQUIRE(tiles.size() == 1);
		tiles.clear();
		CHECK_FALSE(GetContiguousModularRunwayTiles(mixed_st, base + TileDiffXY(2, 0), tiles));
	}

	SECTION("Runway Axis") {
		AddModularTile(st, base, APT_RUNWAY_1, 0); // Horizontal
		AddModularTile(st, base + TileDiffXY(0, 1), APT_RUNWAY_1, 1); // Vertical

		CHECK(IsRunwayPieceOnAxis(st->airport.GetModularTileData(base), true));
		CHECK_FALSE(IsRunwayPieceOnAxis(st->airport.GetModularTileData(base), false));

		CHECK(IsRunwayPieceOnAxis(st->airport.GetModularTileData(base + TileDiffXY(0, 1)), false));
		CHECK_FALSE(IsRunwayPieceOnAxis(st->airport.GetModularTileData(base + TileDiffXY(0, 1)), true));
	}
}

TEST_CASE("ModularAirportPieceClassification")
{
	SECTION("Runway Pieces") {
		CHECK(IsModularRunwayPiece(APT_RUNWAY_1));
		CHECK(IsModularRunwayPiece(APT_RUNWAY_END));
		CHECK(IsModularRunwayPiece(APT_RUNWAY_SMALL_MIDDLE));
		CHECK_FALSE(IsModularRunwayPiece(APT_STAND));
		CHECK_FALSE(IsModularRunwayPiece(APT_APRON));
	}

	SECTION("Legacy Small Runway Pieces") {
		CHECK(IsLegacySmallRunwayPiece(APT_RUNWAY_SMALL_NEAR_END));
		CHECK(IsLegacySmallRunwayPiece(APT_RUNWAY_SMALL_MIDDLE));
		CHECK(IsLegacySmallRunwayPiece(APT_RUNWAY_SMALL_FAR_END));
		CHECK_FALSE(IsLegacySmallRunwayPiece(APT_RUNWAY_1));
	}

	SECTION("Building Pieces") {
		CHECK(IsModularBuildingPiece(APT_STAND));
		CHECK(IsModularBuildingPiece(APT_DEPOT_SE));
		CHECK(IsModularBuildingPiece(APT_SMALL_DEPOT_NW));
		CHECK(IsModularBuildingPiece(APT_TOWER));
		CHECK(IsModularBuildingPiece(APT_MODULAR_FIRE_STATION));
		CHECK(IsModularBuildingPiece(APT_MODULAR_CARGO_TERMINAL));
		CHECK(IsModularBuildingPiece(APT_MODULAR_FUEL_FARM));
		CHECK(IsModularBuildingPiece(APT_MODULAR_CAR_PARK));
		CHECK_FALSE(IsModularBuildingPiece(APT_APRON));
		CHECK_FALSE(IsModularBuildingPiece(APT_RUNWAY_1));
	}

	SECTION("Decoration Map Graphics") {
		CHECK(IsModularAirportDecorationPiece(APT_MODULAR_FIRE_STATION));
		CHECK(IsModularAirportDecorationPiece(APT_MODULAR_CAR_PARK));
		CHECK_FALSE(IsModularAirportDecorationPiece(APT_APRON));
		CHECK(GetModularAirportMapGfx(APT_MODULAR_FIRE_STATION) == APT_APRON);
		CHECK(GetModularAirportMapGfx(APT_MODULAR_CARGO_TERMINAL) == APT_APRON);
		CHECK(GetModularAirportMapGfx(APT_MODULAR_FUEL_FARM) == APT_APRON);
		CHECK(GetModularAirportMapGfx(APT_MODULAR_CAR_PARK) == APT_APRON);
	}

	SECTION("Every piece maps to an original airport tile") {
		for (uint16_t piece = 0; piece < APT_END; piece++) {
			CAPTURE(piece);
			CHECK(GetModularAirportMapGfx(piece) < NEW_AIRPORTTILE_OFFSET);
		}
		for (uint8_t piece : {APT_DEPOT_SE, APT_DEPOT_SW, APT_DEPOT_NW, APT_DEPOT_NE}) {
			CHECK(GetModularAirportMapGfx(piece) == APT_DEPOT_SE);
		}
		for (uint8_t piece : {APT_SMALL_DEPOT_SE, APT_SMALL_DEPOT_SW, APT_SMALL_DEPOT_NW, APT_SMALL_DEPOT_NE}) {
			CHECK(GetModularAirportMapGfx(piece) == APT_SMALL_DEPOT_SE);
		}
		/* A NewGRF airport tile placed from a template keeps its own ID. */
		CHECK(GetModularAirportMapGfx(APT_END) == APT_END);
		CHECK(GetModularAirportMapGfx(NUM_AIRPORTTILES - 1) == NUM_AIRPORTTILES - 1);

		CHECK(IsModularAirportStandInMapGfx(APT_DEPOT_NE));
		CHECK(IsModularAirportStandInMapGfx(APT_SMALL_DEPOT_SW));
		CHECK(IsModularAirportStandInMapGfx(APT_MODULAR_FIRE_STATION));
		CHECK_FALSE(IsModularAirportStandInMapGfx(APT_DEPOT_SE));
		CHECK_FALSE(IsModularAirportStandInMapGfx(APT_APRON));
		CHECK_FALSE(IsModularAirportStandInMapGfx(APT_END));
	}

	SECTION("Taxiway Pieces") {
		CHECK(IsTaxiwayPiece(APT_APRON_HOR));
		CHECK(IsTaxiwayPiece(APT_APRON));
		CHECK_FALSE(IsTaxiwayPiece(APT_STAND));
	}

	SECTION("Apron or Taxiway Pieces") {
		CHECK(IsApronOrTaxiwayPiece(APT_APRON));
		CHECK(IsApronOrTaxiwayPiece(APT_APRON_FENCE_NW));
		CHECK_FALSE(IsApronOrTaxiwayPiece(APT_STAND));
	}

	SECTION("Hangar Pieces") {
		CHECK(IsModularHangarPiece(APT_DEPOT_SE));
		CHECK(IsModularHangarPiece(APT_SMALL_DEPOT_NW));
		CHECK_FALSE(IsModularHangarPiece(APT_STAND));
	}

	SECTION("Legacy Small Hangar Pieces") {
		CHECK(IsLegacySmallHangarPiece(APT_SMALL_DEPOT_SE));
		CHECK(IsLegacySmallHangarPiece(APT_SMALL_DEPOT_NE));
		CHECK_FALSE(IsLegacySmallHangarPiece(APT_DEPOT_SE));
		CHECK_FALSE(IsLegacySmallHangarPiece(APT_STAND));
	}
}

TEST_CASE("ModularAirportDecorationDrawing")
{
	struct DecorationCase {
		ModularAirportPieceID piece;
		SpriteID sprite;
		SpriteID ground;
	};
	static constexpr DecorationCase cases[] = {
		{APT_MODULAR_FIRE_STATION, SPR_AIRPORT_FIRE_STATION, SPR_AIRPORT_APRON},
		{APT_MODULAR_CARGO_TERMINAL, SPR_AIRPORT_CARGO_TERMINAL, SPR_AIRPORT_APRON},
		{APT_MODULAR_FUEL_FARM, SPR_AIRPORT_FUEL_FARM, SPR_AIRPORT_APRON},
		{APT_MODULAR_CAR_PARK, SPR_AIRPORT_CAR_PARK, SPR_AIRPORT_APRON},
	};

	for (const DecorationCase &c : cases) {
		CAPTURE(c.piece);
		const DrawTileSprites *layout = GetAirportTileLayoutWithModularOverrides(
				GetModularAirportMapGfx(c.piece), c.piece, 0, 0);
		REQUIRE(layout != nullptr);
		CHECK((layout->ground.sprite & SPRITE_MASK) == c.ground);
		bool found = false;
		for (const DrawTileSeqStruct &dtss : layout->GetSequence()) {
			if ((dtss.image.sprite & SPRITE_MASK) == c.sprite) found = true;
		}
		CHECK(found);
	}

	for (uint8_t rotation = 0; rotation < 4; ++rotation) {
		CAPTURE(rotation);
		const DrawTileSprites *rotated = GetAirportTileLayoutWithModularOverrides(
				APT_APRON, APT_MODULAR_CAR_PARK, rotation, 0);
		REQUIRE(rotated != nullptr);
		bool found_primary = false;
		bool found_other = false;
		for (const DrawTileSeqStruct &dtss : rotated->GetSequence()) {
			if ((dtss.image.sprite & SPRITE_MASK) == SPR_AIRPORT_CAR_PARK) found_primary = true;
			if ((dtss.image.sprite & SPRITE_MASK) == SPR_AIRPORT_CAR_PARK_OTHER) found_other = true;
		}
		CHECK(found_primary == (rotation % 2 == 0));
		CHECK(found_other == (rotation % 2 != 0));
	}

	for (uint8_t rotation = 0; rotation < 4; ++rotation) {
		CAPTURE(rotation);
		const DrawTileSprites *rotated = GetAirportTileLayoutWithModularOverrides(
				APT_APRON, APT_MODULAR_FIRE_STATION, rotation, 0);
		REQUIRE(rotated != nullptr);
		bool found_primary = false;
		bool found_other = false;
		for (const DrawTileSeqStruct &dtss : rotated->GetSequence()) {
			if ((dtss.image.sprite & SPRITE_MASK) == SPR_AIRPORT_FIRE_STATION) found_primary = true;
			if ((dtss.image.sprite & SPRITE_MASK) == SPR_AIRPORT_FIRE_STATION_OTHER) found_other = true;
		}
		CHECK(found_primary == (rotation % 2 == 0));
		CHECK(found_other == (rotation % 2 != 0));
	}
}

/*
 * One gate, asked the same way everywhere.
 *
 * GetModularPieceUnavailableReason is what the build commands, the builder's greyed-out
 * buttons and the script API all consult, so the thing worth pinning is that rotation is
 * part of the question: the small hangar is refused in the two rotations whose sprites
 * come from openttd.grf and allowed in the two the base set draws, while pieces that are
 * merely mirrored at runtime are never refused at all.
 */
TEST_CASE("ModularAirportPieceAvailabilityGate")
{
	/* The year gate reads AirportSpec::Get(AT_LARGE)->min_year, and the spec table is
	 * zero until this runs. Without it the sections below pass for the wrong reason
	 * when the case is run on its own. */
	AirportSpec::ResetAirports();

	const bool saved_new_graphics = _settings_game.station.new_airport_graphics;

	SECTION("The small hangar is gated per rotation")
	{
		_settings_game.station.new_airport_graphics = false;
		/* Open-front views: the base set has these. */
		CHECK(IsModularPieceBuildable(APT_SMALL_DEPOT_SE, 0));
		CHECK(IsModularPieceBuildable(APT_SMALL_DEPOT_SE, 3));
		/* Closed-back views: these are this fork's own bitmaps. */
		CHECK_FALSE(IsModularPieceBuildable(APT_SMALL_DEPOT_SE, 1));
		CHECK_FALSE(IsModularPieceBuildable(APT_SMALL_DEPOT_SE, 2));
		CHECK(GetModularPieceUnavailableReason(APT_SMALL_DEPOT_SE, 1) == STR_ERROR_NEW_AIRPORT_GRAPHICS_DISABLED);

		/* A directional piece ID carries its own facing and overrides the rotation field,
		 * so it must reach the same verdict as the canonical encoding above. */
		CHECK_FALSE(IsModularPieceBuildable(APT_SMALL_DEPOT_NE, 0));
		CHECK_FALSE(IsModularPieceBuildable(APT_SMALL_DEPOT_NW, 0));
		CHECK(IsModularPieceBuildable(APT_SMALL_DEPOT_SW, 0));

		_settings_game.station.new_airport_graphics = true;
		for (uint8_t rotation = 0; rotation < 4; rotation++) {
			CAPTURE(rotation);
			CHECK(IsModularPieceBuildable(APT_SMALL_DEPOT_SE, rotation));
		}
	}

	SECTION("Runtime mirrors of base-set sprites are never gated")
	{
		_settings_game.station.new_airport_graphics = false;
		static constexpr ModularAirportPieceID mirrored_pieces[] = {
			APT_RUNWAY_SMALL_NEAR_END, APT_RUNWAY_SMALL_MIDDLE, APT_RUNWAY_SMALL_FAR_END,
			APT_SMALL_BUILDING_1, APT_SMALL_BUILDING_2, APT_SMALL_BUILDING_3,
		};
		for (const ModularAirportPieceID piece : mirrored_pieces) {
			for (uint8_t rotation = 0; rotation < 4; rotation++) {
				CAPTURE(piece, rotation);
				CHECK(IsModularPieceBuildable(piece, rotation));
			}
		}
	}

	SECTION("Decorations are gated whatever their rotation")
	{
		/* A decoration is also a modern piece, so the year gate would answer first.
		 * Move past it to see the graphics setting's own refusal. */
		const TimerGameCalendar::Year saved_year = TimerGameCalendar::year;
		TimerGameCalendar::year = AirportSpec::Get(AT_LARGE)->min_year;

		_settings_game.station.new_airport_graphics = false;
		for (uint8_t rotation = 0; rotation < 4; rotation++) {
			CAPTURE(rotation);
			CHECK_FALSE(IsModularPieceBuildable(APT_MODULAR_CAR_PARK, rotation));
			CHECK(GetModularPieceUnavailableReason(APT_MODULAR_CAR_PARK, rotation) == STR_ERROR_NEW_AIRPORT_GRAPHICS_DISABLED);
		}

		_settings_game.station.new_airport_graphics = true;
		for (uint8_t rotation = 0; rotation < 4; rotation++) {
			CAPTURE(rotation);
			CHECK(IsModularPieceBuildable(APT_MODULAR_CAR_PARK, rotation));
		}

		TimerGameCalendar::year = saved_year;
	}

	SECTION("The year gate answers before the graphics setting")
	{
		/* Both gates refuse a decoration before the large airport arrives. The year is
		 * the one a player can do nothing about, so it is the more useful message. */
		const TimerGameCalendar::Year saved_year = TimerGameCalendar::year;
		TimerGameCalendar::year = CalendarTime::MIN_YEAR;

		_settings_game.station.new_airport_graphics = false;
		CHECK(GetModularPieceUnavailableReason(APT_MODULAR_CAR_PARK, 0) == STR_ERROR_MODULAR_PIECE_NOT_YET_AVAILABLE);
		_settings_game.station.new_airport_graphics = true;
		CHECK(GetModularPieceUnavailableReason(APT_MODULAR_CAR_PARK, 0) == STR_ERROR_MODULAR_PIECE_NOT_YET_AVAILABLE);

		TimerGameCalendar::year = saved_year;
	}

	_settings_game.station.new_airport_graphics = saved_new_graphics;
}

TEST_CASE("MirroredSpriteXOffset")
{
	/* Offsets are in ZoomLevel::Min units, which are ScaleByZoom(1, ZoomLevel::Normal)
	 * per screen pixel at normal zoom. */
	const int unit = ScaleByZoom(1, ZoomLevel::Normal);

	SECTION("A full-tile sprite keeps the columns it already occupies")
	{
		/* The airfield's terminal and runway tiles are all 64x31 at -31, and they have to
		 * stay put: a mirrored tile sits beside unmirrored neighbours in the same airport. */
		CHECK(MirroredSpriteXOffset(64 * unit, -31 * unit) == -31 * unit);
	}

	SECTION("A sub-tile sprite is reflected within its tile")
	{
		/* The hut on the small terminal's third piece is 50 wide at -21, so it covers
		 * columns -21..28 and its mirror must cover -27..22. */
		CHECK(MirroredSpriteXOffset(50 * unit, -21 * unit) == -27 * unit);
	}

	SECTION("Mirroring twice is the identity")
	{
		for (const auto &[width, x_offs] : {std::pair{64, -31}, std::pair{50, -21}, std::pair{1, 0}, std::pair{7, 13}}) {
			const int once = MirroredSpriteXOffset(width * unit, x_offs * unit);
			CHECK(MirroredSpriteXOffset(width * unit, once) == x_offs * unit);
		}
	}
}

TEST_CASE("ModularAirportSmallHangarDrawing")
{
	struct HangarSprite {
		SpriteID sprite;
		Coord3D<int8_t> origin;
		Coord3D<uint8_t> extent;
	};
	struct HangarCase {
		uint8_t rotation;
		std::array<HangarSprite, 2> sprites;
		size_t sprite_count;
	};
	static constexpr HangarCase cases[] = {
		{0, {{{SPR_AIRFIELD_HANGAR_FRONT, {14, 0, 0}, {2, 17, 28}},
		      {SPR_AIRFIELD_HANGAR_REAR,   { 0, 0, 0}, {2, 17, 28}}}}, 2},
		{1, {{{SPR_SMALLHANGAR_E, {14, 0, 0}, {2, 16, 28}}, {}}}, 1},
		{2, {{{SPR_SMALLHANGAR_N, {14, 0, 0}, {2, 16, 28}}, {}}}, 1},
		{3, {{{SPR_MIRROR_AIRFIELD_HANGAR_FRONT, {0, 14, 0}, {17, 2, 28}},
		      {SPR_MIRROR_AIRFIELD_HANGAR_REAR,  {0,  0, 0}, {17, 2, 28}}}}, 2},
	};

	/* The base set provides the open body and side wall used by the two down-facing
	 * views. The two up-facing views use dedicated closed-back sprites. */
	for (const HangarCase &c : cases) {
		CAPTURE(c.rotation);
		const DrawTileSprites *layout = GetModularHangarTileLayout(c.rotation, true);
		REQUIRE(layout != nullptr);
		CHECK((layout->ground.sprite & SPRITE_MASK) == SPR_AIRPORT_APRON);

		const std::span<const DrawTileSeqStruct> sequence = layout->GetSequence();
		REQUIRE(sequence.size() == c.sprite_count);
		for (size_t index = 0; index < c.sprite_count; ++index) {
			CHECK((sequence[index].image.sprite & SPRITE_MASK) == c.sprites[index].sprite);
			CHECK(sequence[index].origin == c.sprites[index].origin);
			CHECK(sequence[index].extent == c.sprites[index].extent);
		}
	}
}

TEST_CASE("ModularAirportMirroredLegacyPieces")
{
	/* The base sets draw the small airfield's runway and terminal along the X axis
	 * only, so a piece laid along the Y axis has to come from the mirrored copies
	 * that SetupMirroredSprites() makes of whatever the base set provided. */
	struct MirrorCase {
		ModularAirportPieceID piece;
		SpriteID along_x;
		SpriteID along_y;
	};
	static constexpr MirrorCase cases[] = {
		{APT_RUNWAY_SMALL_NEAR_END, SPR_AIRFIELD_RUNWAY_NEAR_END, SPR_MIRROR_AIRFIELD_RUNWAY_NEAR_END},
		{APT_RUNWAY_SMALL_MIDDLE,   SPR_AIRFIELD_RUNWAY_MIDDLE,   SPR_MIRROR_AIRFIELD_RUNWAY_MIDDLE},
		{APT_RUNWAY_SMALL_FAR_END,  SPR_AIRFIELD_RUNWAY_FAR_END,  SPR_MIRROR_AIRFIELD_RUNWAY_FAR_END},
		{APT_SMALL_BUILDING_3,      SPR_AIRFIELD_TERM_A,          SPR_MIRROR_AIRFIELD_TERM_A},
		{APT_SMALL_BUILDING_2,      SPR_AIRFIELD_TERM_B,          SPR_MIRROR_AIRFIELD_TERM_B},
		{APT_SMALL_BUILDING_1,      SPR_AIRFIELD_TERM_C_GROUND,   SPR_MIRROR_AIRFIELD_TERM_C_GROUND},
	};

	for (const MirrorCase &c : cases) {
		CAPTURE(c.piece);
		for (uint8_t rotation = 0; rotation < 4; ++rotation) {
			CAPTURE(rotation);
			const DrawTileSprites *layout = GetAirportTileLayoutWithModularOverrides(
					GetModularAirportMapGfx(c.piece), c.piece, rotation, 0);
			REQUIRE(layout != nullptr);
			const SpriteID expected = (rotation % 2) == 0 ? c.along_x : c.along_y;
			CHECK((layout->ground.sprite & SPRITE_MASK) == expected);
		}
	}

	/* The one piece with a building of its own on top of its ground sprite. */
	const DrawTileSprites *terminal_c = GetAirportTileLayoutWithModularOverrides(
			GetModularAirportMapGfx(APT_SMALL_BUILDING_1), APT_SMALL_BUILDING_1, 1, 0);
	REQUIRE(terminal_c != nullptr);
	bool found_building = false;
	for (const DrawTileSeqStruct &dtss : terminal_c->GetSequence()) {
		if ((dtss.image.sprite & SPRITE_MASK) == SPR_MIRROR_AIRFIELD_TERM_C_BUILD) found_building = true;
	}
	CHECK(found_building);
}

TEST_CASE("ModularAirportBuilderVocabulary")
{
	/* Which airport graphics a modular airport may be built from is a design
	 * decision, made once, in the builder's own piece tables. Every other way of
	 * placing a modular tile has to answer to it.
	 *
	 * The one that matters is the script API: an AI or game script that could
	 * reach graphics the toolbar does not offer would build airports no player
	 * could, out of tiles cut from stock layouts -- the stock city airport's stands
	 * carry a jetway, several tiles carry a baked-in fence, and some are one half
	 * of a two-tile building. So the two sets are held equal here rather than
	 * merely overlapping: a piece added to one and not the other fails this test,
	 * in whichever direction it was forgotten. */
	SECTION("The script API places exactly the builder's pieces") {
		const std::vector<ModularAirportPieceID> from_builder = GetModularAirportBuilderPieceGfx();

		std::vector<ModularAirportPieceID> from_script;
		static constexpr ScriptAirport::ModularPiece script_pieces[] = {
			ScriptAirport::MP_APRON, ScriptAirport::MP_STAND, ScriptAirport::MP_RUNWAY,
			ScriptAirport::MP_RUNWAY_END, ScriptAirport::MP_RUNWAY_SMALL_MIDDLE,
			ScriptAirport::MP_RUNWAY_SMALL_NEAR_END, ScriptAirport::MP_RUNWAY_SMALL_FAR_END,
			ScriptAirport::MP_HANGAR, ScriptAirport::MP_SMALL_HANGAR, ScriptAirport::MP_HELIPAD,
			ScriptAirport::MP_HELIPAD_PLAIN, ScriptAirport::MP_HELIPORT, ScriptAirport::MP_TERMINAL,
			ScriptAirport::MP_TERMINAL_ALT, ScriptAirport::MP_TERMINAL_OTHER,
			ScriptAirport::MP_TERMINAL_ROUND, ScriptAirport::MP_LOW_TERMINAL,
			ScriptAirport::MP_SMALL_TERMINAL_3, ScriptAirport::MP_TOWER,
			ScriptAirport::MP_RADIO_TOWER, ScriptAirport::MP_RADAR, ScriptAirport::MP_RADAR_GRASS,
			ScriptAirport::MP_FLAG_GRASS, ScriptAirport::MP_GRASS, ScriptAirport::MP_EMPTY,
			ScriptAirport::MP_FIRE_STATION, ScriptAirport::MP_CARGO_TERMINAL,
			ScriptAirport::MP_FUEL_FARM, ScriptAirport::MP_CAR_PARK,
		};
		for (ScriptAirport::ModularPiece piece : script_pieces) {
			CAPTURE(piece);
			const ModularAirportPieceID gfx = GetGfxForModularPiece(piece);
			REQUIRE(gfx != UINT16_MAX);
			from_script.push_back(gfx);
		}
		std::sort(from_script.begin(), from_script.end());
		from_script.erase(std::unique(from_script.begin(), from_script.end()), from_script.end());

		CHECK(from_script == from_builder);

		CHECK(ScriptAirport::MP_GRASS == 23);
		CHECK(ScriptAirport::MP_EMPTY == 24);
		CHECK(GetGfxForModularPiece(static_cast<ScriptAirport::ModularPiece>(29)) == UINT16_MAX);
	}

	SECTION("A compound piece is named by one of its own tiles") {
		/* Otherwise building it and reading it back disagree: the script asks for
		 * the naming graphic, and every tile that lands on the map reports some
		 * other piece -- or none. */
		for (ModularAirportPieceID gfx : GetModularAirportBuilderPieceGfx()) {
			CAPTURE(gfx);
			const std::span<const ModularCompoundPieceTile> compound = GetModularCompoundPieceTiles(gfx);
			if (compound.empty()) continue;

			bool names_itself = false;
			for (const ModularCompoundPieceTile &ct : compound) {
				if (ct.gfx == gfx) names_itself = true;
				/* And every tile of it reads back as the whole piece. */
				CHECK(GetModularPieceForGfx(ct.gfx) == GetModularPieceForGfx(gfx));
			}
			CHECK(names_itself);
		}
	}

	SECTION("The small terminal is three tiles in a row") {
		const std::span<const ModularCompoundPieceTile> tiles = GetModularCompoundPieceTiles(APT_SMALL_BUILDING_2);
		REQUIRE(tiles.size() == 3);
		for (int i = 0; i < 3; i++) {
			CAPTURE(i);
			CHECK(tiles[i].dx == i);
			CHECK(tiles[i].dy == 0);
		}
		CHECK(GetModularCompoundPieceSize(APT_SMALL_BUILDING_2).width == 3);
		CHECK(GetModularCompoundPieceSize(APT_SMALL_BUILDING_2).height == 1);
		CHECK(GetModularPieceForGfx(APT_SMALL_BUILDING_1) == ScriptAirport::MP_SMALL_TERMINAL_3);
		CHECK(GetModularPieceForGfx(APT_SMALL_BUILDING_3) == ScriptAirport::MP_SMALL_TERMINAL_3);
	}

	SECTION("An odd rotation lays the small terminal along the other axis") {
		/* Same three graphics in the same order, so a mirrored terminal reads back
		 * as the same piece; only the axis they are strung along changes. */
		const std::span<const ModularCompoundPieceTile> along_x = GetModularCompoundPieceTiles(APT_SMALL_BUILDING_2, 0);
		const std::span<const ModularCompoundPieceTile> along_y = GetModularCompoundPieceTiles(APT_SMALL_BUILDING_2, 1);
		REQUIRE(along_y.size() == along_x.size());
		for (size_t i = 0; i < along_y.size(); i++) {
			CAPTURE(i);
			CHECK(along_y[i].gfx == along_x[i].gfx);
			CHECK(along_y[i].dx == along_x[i].dy);
			CHECK(along_y[i].dy == along_x[i].dx);
		}
		CHECK(GetModularCompoundPieceSize(APT_SMALL_BUILDING_2, 1).width == 1);
		CHECK(GetModularCompoundPieceSize(APT_SMALL_BUILDING_2, 1).height == 3);
	}

	SECTION("Ordinary pieces have no compound footprint") {
		CHECK(GetModularCompoundPieceTiles(APT_STAND).empty());
		CHECK(GetModularCompoundPieceSize(APT_STAND).width == 1);
		CHECK(GetModularCompoundPieceSize(APT_STAND).height == 1);
	}

	SECTION("The stock city airport's jetway stands are not placeable") {
		/* The case that put this test here. They stay readable -- a converted stock
		 * airport is full of them -- but as plain stands, under a name a script
		 * cannot pass back to the build command. */
		CHECK(GetModularPieceForGfx(APT_STAND_1) == ScriptAirport::MP_STAND);
		CHECK(GetModularPieceForGfx(APT_STAND_PIER_NE) == ScriptAirport::MP_STAND);
		CHECK(GetGfxForModularPiece(ScriptAirport::MP_STAND) == APT_STAND);
	}
}

TEST_CASE("ModularAirportStandJetwayDrawing")
{
	/* Does this layout draw a jetway on the tile? */
	auto HasJetway = [](const DrawTileSprites *t) {
		if (t == nullptr) return false;
		for (const DrawTileSeqStruct &dtss : t->GetSequence()) {
			SpriteID spr = dtss.image.sprite & SPRITE_MASK;
			if (spr == SPR_AIRPORT_JETWAY_1 || spr == SPR_AIRPORT_JETWAY_2 || spr == SPR_AIRPORT_JETWAY_3) return true;
		}
		return false;
	};

	/* A jetway bridges a stand to the round terminal beside it, so it belongs to
	 * the pair of tiles rather than to the stand. APT_STAND_1 and APT_STAND_PIER_NE
	 * carry one in their stock layouts only because the stock city airport never
	 * places them anywhere else; a modular airport can, and a script that picks
	 * them for their large-terminal value must not get a jetway to nowhere.
	 *
	 * Adjacency lives in ApplyModularAirportTileLayoutOverrides, which needs a map.
	 * This covers the context-free half: the default for every stand piece is a
	 * bare stand. */
	SECTION("Stand pieces default to no jetway") {
		CHECK_FALSE(HasJetway(GetAirportTileLayoutWithModularOverrides(APT_STAND, APT_STAND, 0, 0)));
		CHECK_FALSE(HasJetway(GetAirportTileLayoutWithModularOverrides(APT_STAND_1, APT_STAND_1, 0, 0)));
		CHECK_FALSE(HasJetway(GetAirportTileLayoutWithModularOverrides(APT_STAND_PIER_NE, APT_STAND_PIER_NE, 0, 0)));
	}

	SECTION("Stock layouts are the ones that bake a jetway in") {
		/* Guards the premise: if these ever stop carrying a jetway, the override
		 * above is dead code rather than a fix. */
		CHECK(HasJetway(GetStationTileLayout(StationType::Airport, APT_STAND_1)));
		CHECK(HasJetway(GetStationTileLayout(StationType::Airport, APT_STAND_PIER_NE)));
		CHECK_FALSE(HasJetway(GetStationTileLayout(StationType::Airport, APT_STAND)));
	}

	/* The half that needs a map: what is actually next to the stand. */
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 4, 4);
	REQUIRE(st != nullptr);

	const TileIndex stand = base + TileDiffXY(1, 1);

	/* Ask the drawing code what it would put on the stand tile. */
	auto StandLayout = [&](uint8_t stand_piece) {
		AddModularTile(st, stand, stand_piece);
		TileInfo ti{};
		ti.tile = stand;
		StationGfx gfx = stand_piece;
		const DrawTileSprites *t = nullptr;
		ApplyModularAirportTileLayoutOverrides(&ti, gfx, t);
		return t;
	};

	SECTION("A round terminal to the SE gives the stand a jetway") {
		AddModularTile(st, stand + TileDiffXY(0, 1), APT_ROUND_TERMINAL);
		CHECK(HasJetway(StandLayout(APT_STAND)));
	}

	SECTION("A round terminal to the NE gives the stand a jetway") {
		AddModularTile(st, stand + TileDiffXY(-1, 0), APT_ROUND_TERMINAL);
		CHECK(HasJetway(StandLayout(APT_STAND)));
	}

	SECTION("A large-terminal stand gets a jetway from the terminal, not from itself") {
		/* The reported glitch: a script places APT_STAND_1 for its large-terminal
		 * value, next to a hangar, and the stand sprouts a jetway onto nothing. */
		AddModularTile(st, stand + TileDiffXY(0, 1), APT_DEPOT_SE);
		CHECK_FALSE(HasJetway(StandLayout(APT_STAND_1)));
	}

	SECTION("A large-terminal stand still gets its jetway beside a round terminal") {
		AddModularTile(st, stand + TileDiffXY(0, 1), APT_ROUND_TERMINAL);
		CHECK(HasJetway(StandLayout(APT_STAND_1)));
	}

	SECTION("A hangar beside a plain stand draws no jetway") {
		AddModularTile(st, stand + TileDiffXY(0, 1), APT_DEPOT_SE);
		AddModularTile(st, stand + TileDiffXY(-1, 0), APT_APRON);
		CHECK_FALSE(HasJetway(StandLayout(APT_STAND)));
	}
}

TEST_CASE("ModularAirportRotationLogic")
{
	SECTION("Directional Hangar Rotation") {
		uint8_t piece = APT_DEPOT_SE;
		SwapBuildingPieceForRotation(piece, 1); // 90 deg clockwise
		CHECK(piece == APT_DEPOT_NE);

		SwapBuildingPieceForRotation(piece, 1); // another 90 deg
		CHECK(piece == APT_DEPOT_NW);

		SwapBuildingPieceForRotation(piece, 2); // 180 deg
		CHECK(piece == APT_DEPOT_SE);
	}

	SECTION("Small Hangar Rotation") {
		uint8_t piece = APT_SMALL_DEPOT_SE;
		SwapBuildingPieceForRotation(piece, 1);
		CHECK(piece == APT_SMALL_DEPOT_NE);
	}

	SECTION("Building 1/2 Swap") {
		uint8_t piece = APT_BUILDING_1;
		SwapBuildingPieceForRotation(piece, 1);
		CHECK(piece == APT_BUILDING_2);

		piece = APT_BUILDING_1;
		SwapBuildingPieceForRotation(piece, 2); // 180 deg shouldn't swap 1/2
		CHECK(piece == APT_BUILDING_1);
	}

	SECTION("Small Runway End Swap") {
		uint8_t piece = APT_RUNWAY_SMALL_NEAR_END;
		SwapBuildingPieceForRotation(piece, 1);
		CHECK(piece == APT_RUNWAY_SMALL_FAR_END);

		piece = APT_RUNWAY_SMALL_NEAR_END;
		SwapBuildingPieceForRotation(piece, 3);
		CHECK(piece == APT_RUNWAY_SMALL_FAR_END);

		piece = APT_RUNWAY_SMALL_NEAR_END;
		SwapBuildingPieceForRotation(piece, 2);
		CHECK(piece == APT_RUNWAY_SMALL_NEAR_END);
	}
}

TEST_CASE("ModularAirportMetadata")
{
	SECTION("Large Runway Family") {
		CHECK(IsLargeRunwayFamily(APT_RUNWAY_1));
		CHECK(IsLargeRunwayFamily(APT_RUNWAY_END));
		CHECK_FALSE(IsLargeRunwayFamily(APT_RUNWAY_SMALL_MIDDLE));
	}

	SECTION("Canonical Runway Pieces") {
		/* Large family. */
		CHECK(GetCanonicalRunwaySegmentPiece(true, 5, 0) == APT_RUNWAY_END);
		CHECK(GetCanonicalRunwaySegmentPiece(true, 5, 2) == APT_RUNWAY_5);
		CHECK(GetCanonicalRunwaySegmentPiece(true, 5, 4) == APT_RUNWAY_END);
		CHECK(GetCanonicalRunwaySegmentPiece(true, 1, 0) == APT_RUNWAY_END);

		/* Small family. */
		CHECK(GetCanonicalRunwaySegmentPiece(false, 3, 0) == APT_RUNWAY_SMALL_FAR_END);
		CHECK(GetCanonicalRunwaySegmentPiece(false, 3, 1) == APT_RUNWAY_SMALL_MIDDLE);
		CHECK(GetCanonicalRunwaySegmentPiece(false, 3, 2) == APT_RUNWAY_SMALL_NEAR_END);
		CHECK(GetCanonicalRunwaySegmentPiece(false, 1, 0) == APT_RUNWAY_SMALL_NEAR_END);
	}

	SECTION("Modern Piece Availability") {
		CHECK_FALSE(IsModernModularPiece(APT_APRON));
		CHECK_FALSE(IsModernModularPiece(APT_SMALL_DEPOT_SE));
		CHECK(IsModernModularPiece(APT_RUNWAY_1));
		CHECK(GetModularPieceMinYear(APT_APRON) == CalendarTime::MIN_YEAR);
		CHECK(GetModularPieceMinYear(APT_RUNWAY_1) == AirportSpec::Get(AT_LARGE)->min_year);

		/* The decorations depict modern infrastructure, so they share the large
		 * airport's start year rather than being buildable from year one. */
		CHECK(IsModernModularPiece(APT_MODULAR_FIRE_STATION));
		CHECK(IsModernModularPiece(APT_MODULAR_CARGO_TERMINAL));
		CHECK(IsModernModularPiece(APT_MODULAR_FUEL_FARM));
		CHECK(IsModernModularPiece(APT_MODULAR_CAR_PARK));
		CHECK(GetModularPieceMinYear(APT_MODULAR_CAR_PARK) == AirportSpec::Get(AT_LARGE)->min_year);
	}

	SECTION("Stored Bitmap Graphics Pieces") {
		/* The decorations need the new graphics whichever way round they are placed. */
		CHECK(IsNewAirportGraphicsPiece(APT_MODULAR_FIRE_STATION, 0));
		CHECK(IsNewAirportGraphicsPiece(APT_MODULAR_FIRE_STATION, 1));
		CHECK(IsNewAirportGraphicsPiece(APT_MODULAR_CARGO_TERMINAL, 0));
		CHECK(IsNewAirportGraphicsPiece(APT_MODULAR_FUEL_FARM, 0));
		CHECK(IsNewAirportGraphicsPiece(APT_MODULAR_CAR_PARK, 1));

		/* Runtime mirrors of base-set sprites are independent of the bitmap setting. */
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_SMALL_BUILDING_2, 0));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_SMALL_BUILDING_1, 1));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_SMALL_BUILDING_2, 1));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_SMALL_BUILDING_3, 3));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_RUNWAY_SMALL_MIDDLE, 0));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_RUNWAY_SMALL_NEAR_END, 1));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_RUNWAY_SMALL_MIDDLE, 1));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_RUNWAY_SMALL_FAR_END, 1));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_SMALL_DEPOT_SE, 0));
		CHECK(IsNewAirportGraphicsPiece(APT_SMALL_DEPOT_SE, 1));
		CHECK(IsNewAirportGraphicsPiece(APT_SMALL_DEPOT_SE, 2));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_SMALL_DEPOT_SE, 3));
		CHECK(IsNewAirportGraphicsPiece(APT_SMALL_DEPOT_NE, 0));
		CHECK(IsNewAirportGraphicsPiece(APT_SMALL_DEPOT_NW, 0));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_SMALL_DEPOT_SW, 0));

		/* Everything the base sets draw for every rotation is untouched by the setting. */
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_APRON, 0));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_APRON, 1));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_RUNWAY_5, 1));
		CHECK_FALSE(IsNewAirportGraphicsPiece(APT_DEPOT_NE, 1));
	}
}

TEST_CASE("ModularAirportMovementHelpers")
{
	SECTION("DirectionsWithin45") {
		CHECK(DirectionsWithin45(Direction::N, Direction::N));
		CHECK(DirectionsWithin45(Direction::N, Direction::NE));
		CHECK(DirectionsWithin45(Direction::N, Direction::NW));
		CHECK_FALSE(DirectionsWithin45(Direction::N, Direction::E));
		CHECK_FALSE(DirectionsWithin45(Direction::N, Direction::S));

		/* Wrap around. */
		CHECK(DirectionsWithin45(Direction::NW, Direction::N));
		CHECK(DirectionsWithin45(Direction::NW, Direction::W));
	}
}

TEST_CASE("ModularAirportParkedDirection")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 5, 5);
	REQUIRE(st != nullptr);
	const TileIndex stand = base + TileDiffXY(2, 2);

	SECTION("One-way masks map from tile axes to viewport directions") {
		ModularAirportTileData *one_way = AddModularTileWithData(st, stand, APT_APRON);
		one_way->one_way_taxi = true;

		static constexpr std::array<std::pair<uint8_t, Direction>, 4> cases = {{
			{0x01, Direction::NW},
			{0x02, Direction::SW},
			{0x04, Direction::SE},
			{0x08, Direction::NE},
		}};
		for (const auto &[mask, direction] : cases) {
			one_way->user_taxi_dir_mask = mask;
			CHECK(GetModularAircraftParkedDirection(st, stand) == direction);
		}
	}

	SECTION("A stand faces a terminal on each edge") {
		AddModularTile(st, stand, APT_STAND);
		AddModularTile(st, stand + TileDiffXY(0, 1), APT_BUILDING_1);
		CHECK(GetModularAircraftParkedDirection(st, stand) == Direction::SE);
	}

	SECTION("A stand faces a terminal on its -X edge") {
		AddModularTile(st, stand, APT_STAND);
		AddModularTile(st, stand + TileDiffXY(-1, 0), APT_BUILDING_1);
		CHECK(GetModularAircraftParkedDirection(st, stand) == Direction::NE);
	}

	SECTION("A stand faces a terminal on its -Y edge") {
		AddModularTile(st, stand, APT_STAND);
		AddModularTile(st, stand + TileDiffXY(0, -1), APT_BUILDING_1);
		CHECK(GetModularAircraftParkedDirection(st, stand) == Direction::NW);
	}

	SECTION("A stand faces a terminal on its +X edge") {
		AddModularTile(st, stand, APT_STAND);
		AddModularTile(st, stand + TileDiffXY(1, 0), APT_BUILDING_1);
		CHECK(GetModularAircraftParkedDirection(st, stand) == Direction::SW);
	}

	SECTION("Every terminal-building family qualifies") {
		AddModularTile(st, stand, APT_STAND);
		ModularAirportTileData *terminal = AddModularTileWithData(st, stand + TileDiffXY(0, 1), APT_BUILDING_1);
		static constexpr std::array<uint8_t, 10> terminal_pieces = {{
			APT_BUILDING_1, APT_BUILDING_2, APT_BUILDING_3, APT_ROUND_TERMINAL,
			APT_LOW_BUILDING, APT_LOW_BUILDING_FENCE_N, APT_LOW_BUILDING_FENCE_NW,
			APT_SMALL_BUILDING_1, APT_SMALL_BUILDING_2, APT_SMALL_BUILDING_3,
		}};
		for (uint8_t piece_type : terminal_pieces) {
			terminal->piece_type = piece_type;
			CHECK(GetModularAircraftParkedDirection(st, stand) == Direction::SE);
		}
	}

	SECTION("Unrelated buildings do not set a stand direction") {
		AddModularTile(st, stand, APT_STAND);
		AddModularTile(st, stand + TileDiffXY(0, 1), APT_TOWER);
		CHECK(GetModularAircraftParkedDirection(st, stand) == Direction::Invalid);
	}

	SECTION("A jetway-compatible round terminal wins a deterministic tie") {
		AddModularTile(st, stand, APT_STAND);
		AddModularTile(st, stand + TileDiffXY(0, 1), APT_BUILDING_1);
		AddModularTile(st, stand + TileDiffXY(-1, 0), APT_ROUND_TERMINAL);
		CHECK(GetModularAircraftParkedDirection(st, stand) == Direction::NE);
	}

	SECTION("Parking waits for the smooth turn to finish") {
		AddModularTile(st, stand, APT_STAND);
		AddModularTile(st, stand + TileDiffXY(0, 1), APT_BUILDING_1);
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->tile = stand;
		v->x_pos = TileX(stand) * TILE_SIZE + TILE_SIZE / 2;
		v->y_pos = TileY(stand) * TILE_SIZE + TILE_SIZE / 2;
		v->z_pos = GetTileMaxPixelZ(stand);
		v->direction = Direction::NW;

		static constexpr std::array<Direction, 4> expected = {
			Direction::N, Direction::NE, Direction::E, Direction::SE,
		};
		for (Direction direction : expected) {
			const bool finished = UpdateModularAircraftParkedDirection(v, st);
			CHECK(v->direction == direction);
			CHECK(finished == (direction == Direction::SE));
		}
	}

	SECTION("Loading event ticks continue the smooth parked turn") {
		AddModularTile(st, stand, APT_STAND);
		AddModularTile(st, stand + TileDiffXY(0, 1), APT_BUILDING_1);
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->tile = stand;
		v->x_pos = TileX(stand) * TILE_SIZE + TILE_SIZE / 2;
		v->y_pos = TileY(stand) * TILE_SIZE + TILE_SIZE / 2;
		v->z_pos = GetTileMaxPixelZ(stand);
		v->targetairport = st->index;
		v->state = TERM1;
		v->direction = Direction::NW;
		v->current_order.MakeLoading(false);

		static constexpr std::array<Direction, 4> expected = {
			Direction::N, Direction::NE, Direction::E, Direction::SE,
		};
		for (Direction direction : expected) {
			REQUIRE(v->Tick());
			CHECK(v->current_order.IsType(OT_LOADING));
			CHECK(v->direction == direction);
		}
	}
}

/* The candidate cache is process-global, so an aborted REQUIRE between Begin and End
 * would leave it armed and silently switch every later test case onto the cached path. */
struct ScopedModularRunwayStateCache {
	ScopedModularRunwayStateCache() { BeginModularAirportRunwayStateCache(); }
	~ScopedModularRunwayStateCache() { EndModularAirportRunwayStateCache(); }
};

TEST_CASE("ModularAirportRunwayStateCacheTracksSameTickTransitions")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);
	AddLargeRunway(st, base, 5, 0, RUF_DEFAULT);

	SetupAircraftPool();
	Aircraft *requester = CreateAircraft(VehicleID(10));
	requester->targetairport = st->index;
	Aircraft *blocker = CreateAircraft(VehicleID(11));
	blocker->targetairport = st->index;
	blocker->modular_landing_tile = base;
	blocker->state = FLYING;

	std::vector<TileIndex> runway_tiles;
	REQUIRE(GetContiguousModularRunwayTiles(st, base, runway_tiles));

	/* The first query lazily builds an empty candidate set. An aircraft that enters
	 * landing later in the same vehicle-tick pass must become visible immediately. */
	ScopedModularRunwayStateCache scoped_cache;
	VehicleID found = VehicleID::Invalid();
	CHECK_FALSE(IsContiguousModularRunwayReservedInStateByOther(requester, st, runway_tiles, &found));

	blocker->state = LANDING;
	UpdateModularAirportRunwayStateCache(blocker);
	found = VehicleID::Invalid();
	CHECK(IsContiguousModularRunwayReservedInStateByOther(requester, st, runway_tiles, &found));
	CHECK(found == blocker->index);

	/* Leaving a state does not need an erase: cached IDs are only candidates and
	 * every query still evaluates the aircraft's current fields. */
	blocker->state = FLYING;
	CHECK_FALSE(IsContiguousModularRunwayReservedInStateByOther(requester, st, runway_tiles));

	/* The same cache also serves the takeoff-queue check. */
	blocker->modular_ground_target = MGT_RUNWAY_TAKEOFF;
	blocker->modular_takeoff_tile = base;
	UpdateModularAirportRunwayStateCache(blocker);
	CHECK(IsContiguousModularRunwayQueuedForTakeoffByOther(requester, st, base));
}

/* Mark a tile as occupied by another aircraft for landing-chain validation tests.
 * Must register the tile in the blocker's taxi_reserved_tiles so that
 * TryClearStaleModularReservation does not auto-clear it. */
static Aircraft *CreateBlockerOnTile(Station *st, VehicleID blocker_id, TileIndex tile)
{
	Aircraft *blocker = CreateAircraft(blocker_id);
	blocker->targetairport = st->index;
	blocker->tile = tile;
	SetModularAirportTileReservationOwner(tile, blocker->index);
	blocker->taxi_reserved_tiles.push_back(tile);
	return blocker;
}

TEST_CASE("ModularAirportOneWayWaitingDirection")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 8, 5);
	REQUIRE(st != nullptr);

	const TileIndex queue = base + TileDiffXY(2, 2);
	const TileIndex blocked = base + TileDiffXY(3, 2);
	const TileIndex goal = base + TileDiffXY(4, 2);
	ModularAirportTileData *one_way = AddModularTileWithData(st, queue, APT_APRON);
	one_way->one_way_taxi = true;
	one_way->user_taxi_dir_mask = 0x02; // +X, Direction::SW on screen.
	AddModularTile(st, blocked, APT_APRON);
	AddModularTile(st, goal, APT_STAND);

	SetupAircraftPool();
	Aircraft *v = CreateAircraft(VehicleID(10));
	v->targetairport = st->index;
	v->tile = queue;
	v->x_pos = TileX(queue) * TILE_SIZE + TILE_SIZE / 2;
	v->y_pos = TileY(queue) * TILE_SIZE + TILE_SIZE / 2;
	v->z_pos = GetTileMaxPixelZ(queue);
	v->direction = Direction::NE;
	v->ground_path_goal = goal;
	v->modular_ground_target = MGT_TERMINAL;
	CreateBlockerOnTile(st, VehicleID(11), blocked);

	/* Reservation failure leaves the aircraft at the queue centre, but each tick now
	 * turns it 45 degrees toward the one-way arrow instead of retaining its entry heading. */
	static constexpr std::array<Direction, 4> expected = {
		Direction::E, Direction::SE, Direction::S, Direction::SW,
	};
	for (Direction direction : expected) {
		CHECK_FALSE(AirportMoveModular(v, st));
		CHECK(v->tile == queue);
		CHECK(v->direction == direction);
	}
}

TEST_CASE("ModularAirportLandingChain")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* The landing helpers read the engine's subtype to tell a fast jet from
	 * everything else, so these aircraft need a real engine. A plain non-fast one
	 * keeps the runway-class rule out of the way of what is under test here. */
	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);

	SECTION("Rejects path through occupied stand") {
		/* Layout (rotation 0, runway extends East along X):
		 *   Row 0: RWY_END  RWY_5    RWY_END     (rollout runway, tiles only)
		 *   Row 1:                   STAND_BLK   (sole exit from runway end)
		 *   Row 2:                   STAND_GOAL  (only reachable via STAND_BLK)
		 * Touchdown at (0,0), rollout at (2,0). Goal at (2,2).
		 * Planner returns path (2,0) -> (2,1) -> (2,2); the walk's blocked_by_other
		 * on (2,1) must reject the chain. */
		AddLargeRunway(st, base, 3, 0, RUF_DEFAULT);
		AddModularTile(st, base + TileDiffXY(2, 1), APT_STAND, 0);   // blocker sits here
		AddModularTile(st, base + TileDiffXY(2, 2), APT_STAND, 0);   // goal

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		CreateBlockerOnTile(st, VehicleID(11), base + TileDiffXY(2, 1));

		TileIndex touchdown = base;
		TileIndex goal = base + TileDiffXY(2, 2);

		CHECK_FALSE(TryReserveLandingChain(v, st, touchdown, goal));
		/* Full rollback: rollout runway released. */
		for (int i = 0; i < 3; i++) {
			CHECK_FALSE(IsModularAirportTileReservedBy(base + TileDiffXY(i, 0), v->index));
		}
		CHECK(v->modular_runway_reservation.empty());
	}

	SECTION("Reserves a transit runway crossing tile end-to-end") {
		/* Layout:
		 *   Row 0 (rollout runway):  RWY_END RWY_5 RWY_END
		 *   Row 1:                   APRON   APRON APRON
		 *   Row 2 (transit runway):  RWY_END RWY_5 RWY_END
		 *   Row 3:                   APRON   APRON STAND_GOAL
		 * Touchdown at (0,0), rollout (2,0). Goal at (2,3).
		 * Path: rollout -> apron(2,1) -> transit_runway(2,2) -> STAND_GOAL(2,3). */
		AddLargeRunway(st, base, 3, 0, RUF_DEFAULT);
		AddModularTile(st, base + TileDiffXY(0, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 2), 3, 0, RUF_DEFAULT);
		AddModularTile(st, base + TileDiffXY(0, 3), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 3), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 3), APT_STAND, 0);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		TileIndex touchdown = base;
		TileIndex goal = base + TileDiffXY(2, 3);
		REQUIRE(TryReserveLandingChain(v, st, touchdown, goal));

		/* Rollout runway atomically reserved. */
		for (int i = 0; i < 3; i++) {
			CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(i, 0), v->index));
		}
		/* A crossed runway is ordinary path space: only the tile actually used. */
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(0, 2)));
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(1, 2)));
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(2, 2), v->index));
		/* Goal stand reserved (end-to-end walk reaches the goal). */
		CHECK(IsModularAirportTileReservedBy(goal, v->index));
	}

	SECTION("Allows independent crossings at different runway tiles") {
		AddLargeRunway(st, base, 3, 0, RUF_DEFAULT);
		AddModularTile(st, base + TileDiffXY(0, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 2), 3, 0, RUF_DEFAULT);
		AddModularTile(st, base + TileDiffXY(0, 3), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 3), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 3), APT_STAND, 0);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		/* Another ground movement owns a different tile on the same runway. */
		CreateBlockerOnTile(st, VehicleID(11), base + TileDiffXY(0, 2));

		TileIndex touchdown = base;
		TileIndex goal = base + TileDiffXY(2, 3);
		REQUIRE(TryReserveLandingChain(v, st, touchdown, goal));

		/* The landing operation still owns its whole rollout runway. */
		for (int i = 0; i < 3; i++) {
			CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(i, 0), v->index));
		}
		/* Only the crossing point is claimed, and the independent claim is untouched. */
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(2, 2), v->index));
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(0, 2), VehicleID(11)));
	}

	SECTION("A blocked crossing rejects the landing without a partial runway claim") {
		AddLargeRunway(st, base, 3, 0, RUF_DEFAULT);
		AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 2), 3, 0, RUF_DEFAULT);
		AddModularTile(st, base + TileDiffXY(2, 3), APT_STAND, 0);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		CreateBlockerOnTile(st, VehicleID(11), base + TileDiffXY(2, 2));

		CHECK_FALSE(TryReserveLandingChain(v, st, base, base + TileDiffXY(2, 3)));
		for (int i = 0; i < 3; i++) {
			CHECK_FALSE(IsModularAirportTileReservedBy(base + TileDiffXY(i, 0), v->index));
		}
		CHECK(v->modular_runway_reservation.empty());
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(2, 2), VehicleID(11)));
	}

	SECTION("Stops at first OneWay tile") {
		/* Layout:
		 *   Row 0: RWY_END RWY_5 RWY_END         (rollout runway)
		 *   Row 1: APRON   APRON APRON           (FreeMove)
		 *   Row 2: APRON   APRON APRON_ONEWAY    (OneWay tile at (2,2))
		 *   Row 3: APRON   APRON STAND_GOAL
		 * Path: rollout(2,0) -> (2,1) -> (2,2)[OneWay] -> (2,3)[goal].
		 * Walk reserves up to and including (2,2), then stops. (2,3) is NOT reserved. */
		AddLargeRunway(st, base, 3, 0, RUF_DEFAULT);
		AddModularTile(st, base + TileDiffXY(0, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(0, 2), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(1, 2), APT_APRON, 0);
		ModularAirportTileData *one_way = AddModularTileWithData(st, base + TileDiffXY(2, 2), APT_APRON, 0);
		one_way->one_way_taxi = true;
		one_way->user_taxi_dir_mask = 0x04; // allow entry from (2,1) i.e. South (going down +Y)
		AddModularTile(st, base + TileDiffXY(2, 3), APT_STAND, 0);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		TileIndex touchdown = base;
		TileIndex goal = base + TileDiffXY(2, 3);
		REQUIRE(TryReserveLandingChain(v, st, touchdown, goal));

		/* Rollout runway reserved. */
		for (int i = 0; i < 3; i++) {
			CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(i, 0), v->index));
		}
		/* (2,1) FreeMove reserved (segment before OneWay). */
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(2, 1), v->index));
		/* (2,2) OneWay entry reserved -- the safe stop. */
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(2, 2), v->index));
		/* (2,3) goal NOT reserved -- walk stopped at OneWay, and nothing but apron lies
		 * between the two, so the stand is left for whoever gets to it first. */
		CHECK_FALSE(HasModularAirportTileReservation(goal));
	}

	/* Layout for the two sections below: the queue tile has a runway between it and the stand.
	 *   Row 0: RWY_END RWY_5 RWY_END         (rollout runway)
	 *   Row 1:               APRON_ONEWAY    (queue tile at (2,1))
	 *   Row 2: RWY_END RWY_5 RWY_END         (second runway, crossed at (2,2))
	 *   Row 3:               STAND_GOAL */
	const TileIndex queue_tile = base + TileDiffXY(2, 1);
	const TileIndex far_stand = base + TileDiffXY(2, 3);
	const auto build_queue_before_runway = [&]() {
		AddLargeRunway(st, base, 3, 0, RUF_DEFAULT);
		ModularAirportTileData *one_way = AddModularTileWithData(st, queue_tile, APT_APRON, 0);
		one_way->one_way_taxi = true;
		one_way->user_taxi_dir_mask = 0x04;
		AddLargeRunway(st, base + TileDiffXY(0, 2), 3, 0, RUF_DEFAULT);
		AddModularTile(st, far_stand, APT_STAND, 0);
	};

	SECTION("A hold-short queue tile between parallel runways remains a safe stop and landing buffer") {
		/* Departures from far_stand enter the inner runway at (2,2) directly and never
		 * use queue_tile (2,1), so queue_tile is a hold-short tile rather than a takeoff
		 * queue. Arrivals may stop there without claiming the inner runway crossing or
		 * stand, and stand-less landings may buffer there. */
		build_queue_before_runway();
		st->airport.MarkLayoutDirty();
		CHECK_FALSE(IsModularDepartureQueueTile(st, queue_tile));

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		REQUIRE(TryReserveLandingChain(v, st, base, far_stand));
		CHECK(IsModularAirportTileReservedBy(queue_tile, v->index));
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(2, 2)));
		CHECK_FALSE(HasModularAirportTileReservation(far_stand));

		ClearModularRunwayReservation(v);
		ClearTaxiPathReservation(v, INVALID_TILE, true, false);
		v->landing_chain_path.reset();

		REQUIRE(TryReserveLandingChain(v, st, base, INVALID_TILE));
		CHECK(IsModularAirportTileReservedBy(queue_tile, v->index));
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(2, 2)));
	}

	SECTION("A departure-queue tile is not a safe stop for non-departures") {
		/* Layout with a shared takeoff queue ahead of a 4-tile takeoff runway:
		 *   Row 0: RWY(0..3,0)                  (landing runway, rolls out to (3,0))
		 *   Row 1:             Q(3,1,S) S(4,1)  (stand at (4,1) departs via Q(3,1) -> (3,2))
		 *   Row 2: RWY(0..3,2)                  (4-tile takeoff runway)
		 *   Row 3:             S_far(3,3)       (arrival stand across the takeoff runway)
		 * Departures from (4,1) pass through Q(3,1) to reach takeoff end (3,2), so Q is
		 * a departure queue tile. Non-departures must reserve straight through Q to S_far
		 * and cannot use Q as a stand-less landing buffer; departures still stop on Q. */
		AddLargeRunway(st, base, 4, 0, RUF_LANDING | RUF_DIR_HIGH);
		const TileIndex near_stand = base + TileDiffXY(4, 1);
		const TileIndex dep_queue = base + TileDiffXY(3, 1);
		const TileIndex crossing = base + TileDiffXY(3, 2);
		const TileIndex goal_stand = base + TileDiffXY(3, 3);
		AddModularTile(st, near_stand, APT_STAND, 0);
		ModularAirportTileData *ow = AddModularTileWithData(st, dep_queue, APT_APRON, 0);
		ow->one_way_taxi = true;
		ow->user_taxi_dir_mask = 0x04; // South into (3,2)
		AddLargeRunway(st, base + TileDiffXY(0, 2), 4, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		AddModularTile(st, goal_stand, APT_STAND, 0);
		st->airport.MarkLayoutDirty();

		REQUIRE(IsModularDepartureQueueTile(st, dep_queue));
		CHECK(IsModularSafeStopTile(st, dep_queue, crossing, true));
		CHECK_FALSE(IsModularSafeStopTile(st, dep_queue, goal_stand, false));

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		/* Stand-less landing cannot buffer on a departure queue tile. */
		CHECK_FALSE(TryReserveLandingChain(v, st, base, INVALID_TILE));
		CHECK(v->modular_runway_reservation.empty());
		CHECK_FALSE(HasModularAirportTileReservation(dep_queue));

		/* Landing with a busy stand beyond the departure queue is refused rather than
		 * letting the arrival park in the departure lane. */
		Aircraft *holder = CreateAircraft(VehicleID(11));
		holder->targetairport = st->index;
		SetModularAirportTileReservationOwner(goal_stand, holder->index);
		holder->taxi_reserved_tiles.push_back(goal_stand);
		holder->ground_path_goal = goal_stand;
		holder->modular_ground_target = MGT_TERMINAL;
		CHECK_FALSE(TryReserveLandingChain(v, st, base, goal_stand));
		CHECK(v->modular_runway_reservation.empty());
		CHECK_FALSE(HasModularAirportTileReservation(dep_queue));

		/* With goal_stand free, the landing reserves straight through dep_queue and the
		 * runway crossing all the way to goal_stand in one atomic hop. */
		ClearModularAirportTileReservation(goal_stand);
		holder->taxi_reserved_tiles.clear();
		REQUIRE(TryReserveLandingChain(v, st, base, goal_stand));
		CHECK(IsModularAirportTileReservedBy(dep_queue, v->index));
		CHECK(IsModularAirportTileReservedBy(crossing, v->index));
		CHECK(IsModularAirportTileReservedBy(goal_stand, v->index));

		/* Clear arrival and verify a departure from near_stand still stops on dep_queue
		 * without claiming the takeoff runway ahead of it. */
		ClearModularRunwayReservation(v);
		ClearTaxiPathReservation(v, INVALID_TILE, true, false);
		v->landing_chain_path.reset();

		Aircraft *dep = CreateAircraft(VehicleID(12));
		dep->engine_type = prop_engine;
		dep->targetairport = st->index;
		dep->tile = near_stand;
		dep->modular_takeoff_tile = crossing;
		dep->ground_path_goal = crossing;
		dep->modular_ground_target = MGT_RUNWAY_TAKEOFF;
		dep->taxi_path = std::make_unique<TaxiPath>(BuildTaxiPath(st, near_stand, crossing, dep, false, GroundPathRestriction::FixedWing, {}, true));
		REQUIRE(dep->taxi_path->valid);
		dep->taxi_path_index = 0;
		dep->taxi_current_segment = FindTaxiSegmentIndex(dep->taxi_path.get(), 0);
		REQUIRE(TryReserveTaxiSegment(dep, st, dep->taxi_current_segment));
		CHECK(IsModularAirportTileReservedBy(dep_queue, dep->index));
		CHECK_FALSE(HasModularAirportTileReservation(crossing));
	}
}

/**
 * Early rollout turn-off: a landing aircraft leaves the runway once it has braked to taxi
 * speed, instead of rolling to the far end of whatever runway it landed on.
 *
 * The distance is the aircraft's own braking distance, so these expectations are tied to
 * the deceleration model in UpdateAircraftSpeed and to the plane-speed setting. Each
 * section sets that setting explicitly: the test environment leaves it at 0, which no real
 * game ever has.
 */
TEST_CASE("ModularAirportEarlyRolloutTurnOff")
{
	const uint8_t saved_plane_speed = _settings_game.vehicle.plane_speed;

	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 20, 8);
	REQUIRE(st != nullptr);

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);

	SECTION("Braking distance follows the speed model") {
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;

		_settings_game.vehicle.plane_speed = 4; // the game default: aircraft fly at 1/4 speed
		/* Anything at or above SPEED_LIMIT_APPROACH * 4 touches down at that limit. */
		v->vcache.cached_max_speed = 1000;
		CHECK(ModularRolloutBrakingTiles(v) == 7);
		v->vcache.cached_max_speed = 920;
		CHECK(ModularRolloutBrakingTiles(v) == 7);
		/* An early prop (Sampson U52 tops out at 473) touches down slower and stops sooner:
		 * 64 pixels, an exact 4 tiles, so the slack pixel puts the turn-off at 5. */
		v->vcache.cached_max_speed = 473;
		CHECK(ModularRolloutBrakingTiles(v) == 5);
		/* Never above taxi speed: there is nothing to brake off, but the aircraft still
		 * has to clear the touchdown tile. */
		v->vcache.cached_max_speed = 200;
		CHECK(ModularRolloutBrakingTiles(v) == 1);

		/* Undivided plane speed approaches at 230 rather than 920, so everything stops
		 * shorter -- the rollout has to follow the setting, not a fixed tile count. */
		_settings_game.vehicle.plane_speed = 1;
		v->vcache.cached_max_speed = 1000;
		CHECK(ModularRolloutBrakingTiles(v) == 5);
		v->vcache.cached_max_speed = 473;
		CHECK(ModularRolloutBrakingTiles(v) == 5);

		CHECK(ModularRolloutBrakingTiles(nullptr) == 1);
	}

	SECTION("The earliest turn-off is capped at a large runway's length") {
		_settings_game.vehicle.plane_speed = 4;
		AddLargeRunway(st, base, 12, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		/* Touchdown at the low end rolls toward high. This aircraft needs 7 tiles to reach
		 * taxi speed, but the floor caps it at LARGE_RUNWAY_LENGTH_TILES of runway -- 5
		 * steps past touchdown -- so it may turn off there. */
		CHECK(ModularRolloutBrakingTiles(v) == 7);
		CHECK(FindModularRunwayRolloutPoint(st, v, base) == base + TileDiffXY(5, 0));
		/* Mirrored from the other end, so the direction follows the runway rather than
		 * the tile order. */
		CHECK(FindModularRunwayRolloutPoint(st, v, base + TileDiffXY(11, 0)) == base + TileDiffXY(6, 0));

		/* An aircraft that brakes in less than the cap still turns off where it stops:
		 * the cap is a ceiling on the floor, not a fixed distance. */
		v->vcache.cached_max_speed = 400;
		REQUIRE(ModularRolloutBrakingTiles(v) == 4);
		CHECK(FindModularRunwayRolloutPoint(st, v, base) == base + TileDiffXY(4, 0));
	}

	SECTION("A runway no longer than the braking distance still rolls to the far end") {
		_settings_game.vehicle.plane_speed = 4;
		AddLargeRunway(st, base, 6, 0, RUF_DEFAULT);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		/* 6 tiles is the shortest large-safe runway, and 5 tiles of roll is less than the
		 * 7 this aircraft needs: unchanged behaviour, the whole runway. */
		CHECK(FindModularRunwayRolloutPoint(st, v, base) == base + TileDiffXY(5, 0));
		CHECK(FindModularRunwayRolloutPoint(st, v, base + TileDiffXY(5, 0)) == base);
	}

	SECTION("Helicopters keep the far end") {
		_settings_game.vehicle.plane_speed = 4;
		AddLargeRunway(st, base, 12, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		v->subtype = AIR_HELICOPTER;

		/* Nothing about a helicopter rolls out, and the only thing that reads this for one
		 * is landing-target scoring. Moving it would re-route helicopters. */
		CHECK(FindModularRunwayRolloutPoint(st, v, base) == base + TileDiffXY(11, 0));
	}

	SECTION("The landing chain is planned from the turn-off point") {
		_settings_game.vehicle.plane_speed = 4;
		/* Runway along row 0, with its only exit beside the turn-off point. */
		AddLargeRunway(st, base, 12, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH);
		AddModularTile(st, base + TileDiffXY(7, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(7, 2), APT_STAND, 0);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		const TileIndex rollout = base + TileDiffXY(7, 0);
		const TileIndex goal = base + TileDiffXY(7, 2);
		REQUIRE(TryReserveLandingChain(v, st, base, goal));

		/* The chain starts where the roll ends, which is what HandleModularGroundArrival
		 * requires to install it as the taxi path on arrival. */
		REQUIRE(v->landing_chain_path != nullptr);
		CHECK(v->landing_chain_path->tiles.front() == rollout);
		CHECK(v->landing_chain_path->tiles.back() == goal);

		/* Turning off early does not divide the runway: it is still claimed whole, for
		 * the whole operation. */
		for (uint i = 0; i < 12; i++) {
			CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(i, 0), v->index));
		}
		CHECK(IsModularAirportTileReservedBy(goal, v->index));
	}

	SECTION("The rollout extends to an exit further along the runway") {
		_settings_game.vehicle.plane_speed = 4;
		AddLargeRunway(st, base, 12, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH);
		/* The only way off is at tile 10, past the turn-off floor at tile 5. */
		AddModularTile(st, base + TileDiffXY(10, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(10, 2), APT_STAND, 0);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		const TileIndex goal = base + TileDiffXY(10, 2);
		REQUIRE(TryReserveLandingChain(v, st, base, goal));
		REQUIRE(v->landing_chain_path != nullptr);
		/* The route's leading run along the runway is absorbed into the rollout, so the
		 * chain starts at the exit itself and leaves the runway on its first step. The
		 * aircraft rolls tiles 5..10 rather than taxiing them. */
		CHECK(v->landing_chain_path->tiles.front() == base + TileDiffXY(10, 0));
		CHECK(v->landing_chain_path->tiles[1] == base + TileDiffXY(10, 1));
		CHECK(v->landing_chain_path->tiles.back() == goal);
	}

	SECTION("A back-taxi to the only exit starts from the turn-off floor") {
		_settings_game.vehicle.plane_speed = 4;
		AddLargeRunway(st, base, 12, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH);
		/* The only way off is at tile 2, behind the floor at tile 5 -- the shape of
		 * Little Wondingbury, where every exit sits in the first half of the runway. */
		AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 2), APT_STAND, 0);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		const TileIndex goal = base + TileDiffXY(2, 2);
		REQUIRE(TryReserveLandingChain(v, st, base, goal));
		REQUIRE(v->landing_chain_path != nullptr);
		/* Nothing is absorbed: the route turns back immediately. The aircraft still rolls
		 * only as far as the floor and back-taxis from there, rather than continuing to
		 * the braking distance and taxiing back further. */
		CHECK(v->landing_chain_path->tiles.front() == base + TileDiffXY(5, 0));
		CHECK(v->landing_chain_path->tiles[1] == base + TileDiffXY(4, 0));
		CHECK(v->landing_chain_path->tiles.back() == goal);
	}

	SECTION("Landing target scoring measures taxi distance from the rollout point") {
		_settings_game.vehicle.plane_speed = 4;
		/* Runway 1: 12 tiles at row 0. Landing end is base; turn-off floor is (5,0); the
		 *           physical far end is (11,0).
		 * Runway 2: 6 tiles at row 4. Landing end is (0,4); its floor is the far end (5,4).
		 * A stand at (5,1), joined to runway 2 by aprons at (5,3) and (5,2), so both
		 * candidates can actually reach it -- FindFreeModularTerminal pathfinds and skips
		 * stands it cannot route to, and with no connecting tiles neither candidate would
		 * score a taxi term at all.
		 *
		 * The aircraft sits midway between the two landing ends, so flight distance ties
		 * and the taxi term alone decides:
		 *   from runway 1's floor (5,0)     -> 1 tile   <- chosen
		 *   from runway 2's floor (5,4)     -> 3 tiles
		 *   from runway 1's far end (11,0)  -> 7 tiles  <- would lose to runway 2 */
		AddLargeRunway(st, base, 12, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH);
		const TileIndex rwy2 = base + TileDiffXY(0, 4);
		AddLargeRunway(st, rwy2, 6, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH);
		AddModularTile(st, base + TileDiffXY(5, 1), APT_STAND, 0);
		AddModularTile(st, base + TileDiffXY(5, 2), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(5, 3), APT_APRON, 0);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		v->x_pos = TileX(base) * TILE_SIZE + TILE_SIZE / 2;
		v->y_pos = TileY(base + TileDiffXY(0, 2)) * TILE_SIZE + TILE_SIZE / 2;

		/* Guard the premise: if the stand were unreachable both candidates would score a
		 * bare flight distance and the tie would be broken by layout order, passing this
		 * test without ever consulting a rollout point. */
		REQUIRE(FindFreeModularTerminal(st, v, base + TileDiffXY(5, 0)) == base + TileDiffXY(5, 1));
		REQUIRE(FindFreeModularTerminal(st, v, base + TileDiffXY(5, 4)) == base + TileDiffXY(5, 1));

		CHECK(FindModularLandingTarget(st, v) == base);
	}

	_settings_game.vehicle.plane_speed = saved_plane_speed;
}

/**
 * Mid-runway takeoff start: a departure rolls from the first point with enough runway
 * ahead of it, rather than back-taxiing to the far end of a long runway.
 */
TEST_CASE("ModularAirportMidRunwayTakeoffStart")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 20, 8);
	REQUIRE(st != nullptr);

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);
	const EngineID jet_engine = CreateAircraftEngine(EngineID(1), AIR_FAST);

	SECTION("Required run follows the runway lengths the airport is already built around") {
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));

		v->engine_type = jet_engine;
		CHECK(ModularTakeoffRunTiles(v) == (uint)LARGE_RUNWAY_LENGTH_TILES);
		v->engine_type = prop_engine;
		CHECK(ModularTakeoffRunTiles(v) == (uint)MIN_RUNWAY_LENGTH_TILES);
	}

	SECTION("A roll may start wherever enough runway is left") {
		/* Rolling low -> high, so the run remaining at index i is 12 - i. */
		AddLargeRunway(st, base, 12, 0, RUF_TAKEOFF | RUF_DIR_HIGH);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->modular_takeoff_tile = base;

		v->engine_type = jet_engine;
		for (uint i = 0; i < 12; i++) {
			CHECK(ModularTakeoffRunFitsFrom(st, v, base + TileDiffXY(i, 0)) == (12 - i >= 6));
		}

		/* A small aircraft needs less, so it may start further along the same runway. */
		v->engine_type = prop_engine;
		for (uint i = 0; i < 12; i++) {
			CHECK(ModularTakeoffRunFitsFrom(st, v, base + TileDiffXY(i, 0)) == (12 - i >= 4));
		}
	}

	SECTION("The direction is the runway's, not the tile order's") {
		/* Rolling high -> low, so the run remaining at index i is i + 1. */
		AddLargeRunway(st, base, 12, 0, RUF_TAKEOFF | RUF_DIR_LOW);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->engine_type = jet_engine;
		v->modular_takeoff_tile = base + TileDiffXY(11, 0);

		for (uint i = 0; i < 12; i++) {
			CHECK(ModularTakeoffRunFitsFrom(st, v, base + TileDiffXY(i, 0)) == (i + 1 >= 6));
		}
	}

	SECTION("A runway with nothing to spare is used end to end") {
		/* Six tiles is the shortest large-safe runway: only its own end qualifies, so a
		 * jet taxis to the end and departs from there exactly as it always did. */
		AddLargeRunway(st, base, 6, 0, RUF_TAKEOFF | RUF_DIR_HIGH);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->engine_type = jet_engine;
		v->modular_takeoff_tile = base;

		CHECK(ModularTakeoffRunFitsFrom(st, v, base));
		for (uint i = 1; i < 6; i++) {
			CHECK_FALSE(ModularTakeoffRunFitsFrom(st, v, base + TileDiffXY(i, 0)));
		}
	}

	SECTION("A short strip never permits an early start") {
		/* A jet is only ever sent to a runway this short when the airport has nothing
		 * better. It needs all of it, so nothing here qualifies and the aircraft keeps
		 * taxiing to the end. */
		AddLargeRunway(st, base, 4, 0, RUF_TAKEOFF | RUF_DIR_HIGH);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->engine_type = jet_engine;
		v->modular_takeoff_tile = base;

		for (uint i = 0; i < 4; i++) {
			CHECK_FALSE(ModularTakeoffRunFitsFrom(st, v, base + TileDiffXY(i, 0)));
		}
		/* The same strip is long enough for a small aircraft, from its end only. */
		v->engine_type = prop_engine;
		CHECK(ModularTakeoffRunFitsFrom(st, v, base));
		CHECK_FALSE(ModularTakeoffRunFitsFrom(st, v, base + TileDiffXY(1, 0)));
	}

	SECTION("Another runway is not this aircraft's runway") {
		/* An aircraft crossing some other runway on the way to its own is transiting, and
		 * has no run ahead of it at all. */
		AddLargeRunway(st, base, 12, 0, RUF_TAKEOFF | RUF_DIR_HIGH);
		AddLargeRunway(st, base + TileDiffXY(0, 3), 12, 0, RUF_TAKEOFF | RUF_DIR_HIGH);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->engine_type = jet_engine;
		v->modular_takeoff_tile = base;

		CHECK(ModularTakeoffRunFitsFrom(st, v, base + TileDiffXY(2, 0)));
		CHECK_FALSE(ModularTakeoffRunFitsFrom(st, v, base + TileDiffXY(2, 3)));
	}
}

/**
 * Alternate-route selection: where the shortest route off a runway is held by another
 * aircraft, a second exit is used instead of refusing the movement.
 * @see plans/route-selection-plan.md
 *
 * Every tile here sits at a non-negative offset from @c base, because the airport
 * rectangle starts there -- a tile outside it is not part of the layout and the
 * pathfinder will not route through it.
 */
TEST_CASE("ModularAirportAlternateRoutes")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 16, 16);
	REQUIRE(st != nullptr);

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);

	const auto one_way = [&](TileIndex tile, uint8_t dir_mask) {
		ModularAirportTileData *data = AddModularTileWithData(st, tile, APT_APRON, 0);
		data->one_way_taxi = true;
		data->user_taxi_dir_mask = dir_mask;
	};

	/* Two exits off one runway, both reaching the same stand.
	 *
	 *          x=0    x=1    x=2        x=3     x=4
	 *   y=1                  A_oneway   apron   apron
	 *   y=2    RWY    RWY    RWY_END            STAND
	 *   y=3                  B_oneway           apron
	 *   y=4                  apron      apron   apron
	 * Touchdown (0,2) rolls out to (2,2). Exit A reaches the stand in four steps and
	 * exit B in six, so A is what the unconstrained pathfinder returns. */
	const TileIndex runway_start = base + TileDiffXY(0, 2);
	const TileIndex rollout = base + TileDiffXY(2, 2);
	const TileIndex exit_a = base + TileDiffXY(2, 1);
	const TileIndex exit_b = base + TileDiffXY(2, 3);
	const TileIndex stand = base + TileDiffXY(4, 2);

	const auto build_two_exits = [&]() {
		AddLargeRunway(st, runway_start, 3, 0, RUF_DEFAULT);
		one_way(exit_a, 0x02); // East
		AddModularTile(st, base + TileDiffXY(3, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(4, 1), APT_APRON, 0);
		AddModularTile(st, stand, APT_STAND, 0);
		one_way(exit_b, 0x04); // South, into the longer corridor
		AddModularTile(st, base + TileDiffXY(2, 4), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(3, 4), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(4, 4), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(4, 3), APT_APRON, 0);
		st->airport.MarkLayoutDirty();
	};

	SECTION("Shortest exit is used when it is free") {
		build_two_exits();
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		REQUIRE(TryReserveLandingChain(v, st, runway_start, stand));
		CHECK(IsModularAirportTileReservedBy(exit_a, v->index));
		CHECK_FALSE(IsModularAirportTileReservedBy(exit_b, v->index));
	}

	SECTION("Second exit is taken when the first is reserved") {
		/* Guarded so the suite still builds and passes if MODULAR_MAX_ROUTE_ATTEMPTS is set
		 * back to 1; the pathfinder half is covered unconditionally further down. */
		if constexpr (MODULAR_MAX_ROUTE_ATTEMPTS <= 1) return;
		build_two_exits();
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		/* A live owner: a reservation whose holder no longer exists is cleared rather
		 * than respected, so a dangling one would block nothing. */
		CreateBlockerOnTile(st, VehicleID(11), exit_a);

		REQUIRE(TryReserveLandingChain(v, st, runway_start, stand));
		CHECK(IsModularAirportTileReservedBy(exit_b, v->index));
		CHECK_FALSE(IsModularAirportTileReservedBy(exit_a, v->index));
		/* The runway is still claimed whole, as one landing operation. */
		for (int i = 0; i < 3; i++) {
			CHECK(IsModularAirportTileReservedBy(runway_start + TileDiffXY(i, 0), v->index));
		}
	}

	SECTION("An alternative that leaves a runway beyond its queue tile is refused") {
		/* As above, but the long way round runs along a second runway at y=4. Exit B is
		 * then a queue with a runway ahead of it -- the shape of a takeoff queue -- and an
		 * aircraft bound for the stand must not be diverted into it to wait there for a
		 * gap on that runway. */
		if constexpr (MODULAR_MAX_ROUTE_ATTEMPTS <= 1) return;
		AddLargeRunway(st, runway_start, 3, 0, RUF_DEFAULT);
		one_way(exit_a, 0x02);
		AddModularTile(st, base + TileDiffXY(3, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(4, 1), APT_APRON, 0);
		AddModularTile(st, stand, APT_STAND, 0);
		one_way(exit_b, 0x04);
		AddLargeRunway(st, base + TileDiffXY(2, 4), 3, 0, RUF_DEFAULT);
		AddModularTile(st, base + TileDiffXY(4, 3), APT_APRON, 0);
		st->airport.MarkLayoutDirty();

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		CreateBlockerOnTile(st, VehicleID(11), exit_a);

		/* The alternative exists; it is the diversion that is refused, not the search. */
		const std::array<TileIndex, 1> avoid{exit_a};
		const TaxiPath round = BuildTaxiPath(st, rollout, stand, nullptr, false,
				GroundPathRestriction::FixedWing, avoid);
		REQUIRE(round.valid);
		REQUIRE(std::find(round.tiles.begin(), round.tiles.end(), exit_b) != round.tiles.end());

		CHECK_FALSE(TryReserveLandingChain(v, st, runway_start, stand));
		CHECK(v->modular_runway_reservation.empty());
		CHECK_FALSE(HasModularAirportTileReservation(exit_b));
	}

	SECTION("A departing aircraft can divert into a parallel takeoff queue for its own runway") {
		/* Takeoff runway at (0..3, 0) (RUF_DIR_LOW -> takeoff end (3,0)).
		 * Direct route from stand S(3,2): (3,2) -> (3,1)[blocked] -> (3,0) (length 3).
		 * Parallel takeoff queue via (2,1)[^]: (3,2) -> (2,2) -> (2,1)[^] -> (2,0) -> (3,0)
		 * (length 5, detour +2). Both (2,0) and (3,0) belong to the departure's own takeoff
		 * runway, so stopping at (2,1)[^] must not be rejected as detour-refused. */
		if constexpr (MODULAR_MAX_ROUTE_ATTEMPTS <= 1) return;
		AddLargeRunway(st, base + TileDiffXY(0, 0), 4, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		const TileIndex takeoff_end = base + TileDiffXY(3, 0);
		const TileIndex blocked = base + TileDiffXY(3, 1);
		const TileIndex parallel_q = base + TileDiffXY(2, 1);
		const TileIndex parallel_apron = base + TileDiffXY(2, 2);
		const TileIndex dep_stand = base + TileDiffXY(3, 2);
		AddModularTile(st, blocked, APT_APRON, 0);
		one_way(parallel_q, 0x01); // North into (2,0)
		AddModularTile(st, parallel_apron, APT_APRON, 0);
		AddModularTile(st, dep_stand, APT_STAND, 0);
		st->airport.MarkLayoutDirty();

		SetupAircraftPool();
		CreateBlockerOnTile(st, VehicleID(11), blocked);

		Aircraft *v = CreateAircraft(VehicleID(10));
		Aircraft *shadow = Aircraft::CreateAtIndex(VehicleID(12));
		shadow->subtype = AIR_SHADOW;
		shadow->vehstatus.Set(VehState::Shadow);
		shadow->engine_type = prop_engine;
		v->SetNext(shadow);
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		v->tile = dep_stand;
		v->x_pos = TileX(dep_stand) * TILE_SIZE + TILE_SIZE / 2;
		v->y_pos = TileY(dep_stand) * TILE_SIZE + TILE_SIZE / 2;
		v->direction = Direction::NE;
		v->ground_path_goal = takeoff_end;
		v->modular_takeoff_tile = takeoff_end;
		v->modular_ground_target = MGT_RUNWAY_TAKEOFF;
		SetTaxiReservation(v, dep_stand);

		CHECK_FALSE(AirportMoveModular(v, st));
		REQUIRE(v->taxi_path != nullptr);
		CHECK(std::find(v->taxi_path->tiles.begin(), v->taxi_path->tiles.end(), parallel_q) != v->taxi_path->tiles.end());
		CHECK(IsModularAirportTileReservedBy(parallel_apron, v->index));
		CHECK(IsModularAirportTileReservedBy(parallel_q, v->index));
		CHECK(v->modular_runway_reservation.empty());
		CHECK(IsModularAirportTileReservedBy(blocked, VehicleID(11)));
	}

	SECTION("Detour refused into a runway-crossing queue bans that queue and finds a clean route") {
		/* Twin landing runways with stand S across the second runway:
		 *   Row 0: RWY1(0..2, 0)  .(3,0)    .(4,0)   (rollout at (2,0))
		 *   Row 1:                X(2,1)    v(3,1)   .(4,1)
		 *   Row 2: RWY2(0..4, 2)                     (landing-only, so v(3,1) is an arrival safe stop)
		 *   Row 3:                S(2,3)    .(3,3)   .(4,3)
		 * Attempt 0 (direct, len 4): (2,0) -> (2,1)[blocked] -> (2,2)[RWY2] -> S(2,3)
		 *   (safe_stop = S, 0 runway tiles past safe_stop).
		 * Attempt 1 (detour +2, len 6): (2,0) -> (3,0) -> v(3,1) -> (3,2)[RWY2] -> (3,3) -> S(2,3)
		 *   (safe_stop = v(3,1), 1 runway tile past safe_stop -> detour-refused, bans v(3,1)).
		 * Attempt 2 (detour +4, len 8): (2,0) -> (3,0) -> (4,0) -> (4,1) -> (4,2)[RWY2] -> (4,3) -> (3,3) -> S(2,3)
		 *   (safe_stop = S, 0 runway tiles past safe_stop -> succeeds). */
		if constexpr (MODULAR_MAX_ROUTE_ATTEMPTS <= 2) return;
		const TileIndex rwy1_start = base + TileDiffXY(0, 0);
		const TileIndex rwy1_rollout = base + TileDiffXY(2, 0);
		const TileIndex blocked = base + TileDiffXY(2, 1);
		const TileIndex bad_queue = base + TileDiffXY(3, 1);
		const TileIndex clean_apron = base + TileDiffXY(4, 1);
		const TileIndex cross_stand = base + TileDiffXY(2, 3);
		AddLargeRunway(st, rwy1_start, 3, 0, RUF_LANDING | RUF_DIR_HIGH);
		AddModularTile(st, base + TileDiffXY(3, 0), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(4, 0), APT_APRON, 0);
		AddModularTile(st, blocked, APT_APRON, 0);
		one_way(bad_queue, 0x04); // South into RWY2
		AddModularTile(st, clean_apron, APT_APRON, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 2), 5, 0, RUF_LANDING | RUF_DIR_HIGH);
		AddModularTile(st, cross_stand, APT_STAND, 0);
		AddModularTile(st, base + TileDiffXY(3, 3), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(4, 3), APT_APRON, 0);
		st->airport.MarkLayoutDirty();

		/* Verify attempt 1 really visits bad_queue before clean_apron. */
		const std::array<TileIndex, 1> avoid_direct{blocked};
		const TaxiPath attempt1 = BuildTaxiPath(st, rwy1_rollout, cross_stand, nullptr, false,
				GroundPathRestriction::FixedWing, avoid_direct);
		REQUIRE(attempt1.valid);
		REQUIRE(std::find(attempt1.tiles.begin(), attempt1.tiles.end(), bad_queue) != attempt1.tiles.end());

		SetupAircraftPool();
		CreateBlockerOnTile(st, VehicleID(11), blocked);
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;

		REQUIRE(TryReserveLandingChain(v, st, rwy1_start, cross_stand));
		CHECK_FALSE(HasModularAirportTileReservation(bad_queue));
		CHECK(IsModularAirportTileReservedBy(clean_apron, v->index));
		CHECK(IsModularAirportTileReservedBy(cross_stand, v->index));
	}

	SECTION("Sole exit blocked is still refused") {
		/* The B corridor omitted: with no alternative the landing must be denied rather
		 * than admitted onto a route the aircraft cannot hold. */
		AddLargeRunway(st, runway_start, 3, 0, RUF_DEFAULT);
		one_way(exit_a, 0x02);
		AddModularTile(st, base + TileDiffXY(3, 1), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(4, 1), APT_APRON, 0);
		AddModularTile(st, stand, APT_STAND, 0);
		st->airport.MarkLayoutDirty();

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		CreateBlockerOnTile(st, VehicleID(11), exit_a);

		CHECK_FALSE(TryReserveLandingChain(v, st, runway_start, stand));
		CHECK(v->modular_runway_reservation.empty());
	}

	SECTION("Ban applies only inside the reservation horizon") {
		/* The blocked tile is the *only* way to the stand, but an alternative route
		 * reaches a one-way queue tile first and meets the blocked tile beyond the
		 * horizon, where nothing is claimed. Admitting this is the point of scoping the
		 * ban to the horizon: a ban applied to the whole route finds nothing and refuses
		 * a landing that is perfectly safe.
		 *
		 *          x=0    x=1    x=2        x=3
		 *   y=0                  STAND
		 *   y=1                  blocked    apron
		 *   y=2    RWY    RWY    RWY_END    queue_oneway(N)
		 * Shortest:  (2,2) -> (2,1) -> STAND                      -- 3 tiles.
		 * Alternate: (2,2) -> queue -> (3,1) -> (2,1) -> STAND    -- 5 tiles.
		 *
		 * The detour is deliberately +2, well inside MAX_ROUTE_DETOUR_TILES, so what this
		 * section tests is the horizon-scoped ban rather than the length cap. Keep it that
		 * way: an earlier version of this layout reached the stand by a +6 loop, which the
		 * cap refused when the budget was 4 and admits now that it is 6, so the assertion
		 * below would have been measuring the budget rather than the ban. */
		if constexpr (MODULAR_MAX_ROUTE_ATTEMPTS <= 1) return;
		AddLargeRunway(st, runway_start, 3, 0, RUF_DEFAULT);
		const TileIndex loop_goal = base + TileDiffXY(2, 0);
		const TileIndex blocked = base + TileDiffXY(2, 1);
		const TileIndex queue = base + TileDiffXY(3, 2);
		AddModularTile(st, loop_goal, APT_STAND, 0);
		AddModularTile(st, blocked, APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(3, 1), APT_APRON, 0);
		one_way(queue, 0x01); // North: entered from the runway, left towards (3,1)
		st->airport.MarkLayoutDirty();

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		CreateBlockerOnTile(st, VehicleID(11), blocked);

		REQUIRE(TryReserveLandingChain(v, st, runway_start, loop_goal));
		/* Queued on the one-way tile; the blocked tile lies beyond the horizon and stays
		 * with its owner. */
		CHECK(IsModularAirportTileReservedBy(queue, v->index));
		CHECK_FALSE(IsModularAirportTileReservedBy(blocked, v->index));
	}

	SECTION("A stand that is not the goal is not somewhere to wait") {
		/* Routes may cross a stand when that is the only way through, but crossing is not
		 * stopping. If a foreign stand could end a reservation horizon, an aircraft would
		 * park on it and take it out of service for whoever it was meant for. */
		build_two_exits();
		st->airport.MarkLayoutDirty();

		/* The stand is a safe stop for the aircraft going there, and for nobody else. */
		CHECK(IsModularSafeStopTile(st, stand, stand));
		CHECK_FALSE(IsModularSafeStopTile(st, stand, exit_a));

		/* Non-departure one-way queue tiles are safe stops regardless of goal. */
		CHECK(IsModularSafeStopTile(st, exit_a, stand));

		/* No goal supplied means "anywhere will do"; route planning always has a goal
		 * and passes it, so this is only for callers with nothing to offer. */
		CHECK(IsModularSafeStopTile(st, stand));

		/* Helipads are parking too: a helicopter waiting on a pad it is not going to
		 * takes that pad out of service exactly as a stand would. */
		const TileIndex pad = base + TileDiffXY(0, 4);
		AddModularTile(st, pad, APT_HELIPAD_1, 0);
		st->airport.MarkLayoutDirty();
		CHECK(IsModularSafeStopTile(st, pad, pad));
		CHECK_FALSE(IsModularSafeStopTile(st, pad, stand));
	}

	SECTION("Avoid set diverts the raw pathfinder route") {
		build_two_exits();
		SetupAircraftPool();

		AirportGroundPath plain = FindAirportGroundPath(st, rollout, stand, nullptr, false, false);
		REQUIRE(plain.found);
		CHECK(std::find(plain.tiles.begin(), plain.tiles.end(), exit_a) != plain.tiles.end());

		const std::vector<TileIndex> avoid{exit_a};
		AirportGroundPath diverted = FindAirportGroundPath(st, rollout, stand, nullptr, false, false,
				GroundPathRestriction::None, avoid);
		REQUIRE(diverted.found);
		CHECK(std::find(diverted.tiles.begin(), diverted.tiles.end(), exit_a) == diverted.tiles.end());
		CHECK(std::find(diverted.tiles.begin(), diverted.tiles.end(), exit_b) != diverted.tiles.end());
	}

	SECTION("Avoid set stops applying past the first safe stop") {
		/* exit_b is one-way, so a route through it has reached a safe stop by its second
		 * tile. Banning a tile beyond that point must not remove the route: nothing claims
		 * that far ahead, so nothing there can deny entry. */
		build_two_exits();
		SetupAircraftPool();

		const TileIndex past_the_queue = base + TileDiffXY(3, 4);
		const std::vector<TileIndex> avoid{past_the_queue};
		AirportGroundPath via_b = FindAirportGroundPath(st, rollout, stand, nullptr, false, false,
				GroundPathRestriction::None, avoid);
		REQUIRE(via_b.found);

		/* The escape hatch this used to document is closed. Routing from (2,4), the search
		 * could step onto the adjacent one-way tile -- which counts as reaching a safe stop
		 * and lifts the ban -- then turn around and use the banned tile after all. The route
		 * it produced visited a tile twice, so the aircraft drove out, doubled back against
		 * the one-way arrow and drove out again, holding both tiles throughout. In the T7d
		 * fixture that filled small one-way rings until they deadlocked, and it accounted
		 * for 46% of permanently-stuck aircraft. Route-local ancestry now prevents the
		 * repeated tile, so the U-turn is unreachable without globally closing a merge tile.
		 * Refusing here is the intended answer: the caller waits on the direct route. */
		AirportGroundPath inside = FindAirportGroundPath(st, base + TileDiffXY(2, 4), stand, nullptr,
				false, false, GroundPathRestriction::None, avoid);
		CHECK_FALSE(inside.found);
	}

	SECTION("Routes may merge after reaching a safe stop") {
		/* The direct route reaches merge before a safe stop and is blocked at the next
		 * tile. The detour reaches a one-way queue first, then rejoins at merge and may
		 * use blocked beyond the reservation horizon. Neither route revisits a tile.
		 *
		 *   start -- junction -- merge -- blocked -- goal
		 *              |          |
		 *            queue ---- detour
		 */
		const TileIndex merge_start = base + TileDiffXY(0, 8);
		const TileIndex junction = base + TileDiffXY(1, 8);
		const TileIndex merge = base + TileDiffXY(2, 8);
		const TileIndex blocked = base + TileDiffXY(3, 8);
		const TileIndex merge_goal = base + TileDiffXY(4, 8);
		const TileIndex queue = base + TileDiffXY(1, 9);
		const TileIndex detour = base + TileDiffXY(2, 9);

		AddModularTile(st, merge_start, APT_APRON, 0);
		AddModularTile(st, junction, APT_APRON, 0);
		AddModularTile(st, merge, APT_APRON, 0);
		AddModularTile(st, blocked, APT_APRON, 0);
		AddModularTile(st, merge_goal, APT_STAND, 0);
		one_way(queue, 0x02); // East, from the queue into the detour.
		AddModularTile(st, detour, APT_APRON, 0);

		const std::vector<TileIndex> avoid{blocked};
		AirportGroundPath path = FindAirportGroundPath(st, merge_start, merge_goal, nullptr,
				false, false, GroundPathRestriction::None, avoid);
		REQUIRE(path.found);
		CHECK(std::find(path.tiles.begin(), path.tiles.end(), queue) != path.tiles.end());
		CHECK(std::find(path.tiles.begin(), path.tiles.end(), merge) != path.tiles.end());
		CHECK(std::find(path.tiles.begin(), path.tiles.end(), blocked) != path.tiles.end());
		std::vector<TileIndex> unique = path.tiles;
		std::sort(unique.begin(), unique.end());
		CHECK(std::adjacent_find(unique.begin(), unique.end()) == unique.end());
	}
}

/**
 * A large aircraft waits for a large-safe takeoff runway rather than downgrading to a
 * short strip that happens to be free. Route retry must not turn "the good runway is
 * busy" into "take the bad one" -- the preference is deliberate, and the tier that
 * returns a reachable-but-blocked end is what implements it.
 */
TEST_CASE("ModularAirportTakeoffPrefersLargeRunwayWhenBusy")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 16, 16);
	REQUIRE(st != nullptr);

	/*          x=0     x=1 .. x=6
	 *   y=0    STAND
	 *   y=1    apron
	 *   y=2    apron   large runway (1,2)..(6,2)
	 *   y=3    apron
	 *   y=4    apron   short runway (1,4)..(4,4)
	 * Both runways take off from their low end, and both are reachable from the stand. */
	const TileIndex stand = base;
	const TileIndex large_low = base + TileDiffXY(1, 2);
	const TileIndex short_low = base + TileDiffXY(1, 4);
	AddModularTile(st, stand, APT_STAND, 0);
	for (int y = 1; y <= 4; y++) AddModularTile(st, base + TileDiffXY(0, y), APT_APRON, 0);
	AddLargeRunway(st, large_low, 6, 0, RUF_TAKEOFF | RUF_DIR_HIGH);
	AddSmallRunway(st, short_low, 4, 0, RUF_TAKEOFF | RUF_DIR_HIGH);
	st->airport.MarkLayoutDirty();

	_engine_pool.CleanPool();
	const EngineID jet_engine = CreateAircraftEngine(EngineID(0), AIR_FAST);
	SetupAircraftPool();
	Aircraft *jet = CreateAircraft(VehicleID(10));
	jet->engine_type = jet_engine;
	jet->targetairport = st->index;
	jet->tile = stand;

	SECTION("Free large runway is chosen") {
		CHECK(FindModularRunwayTileForTakeoff(st, jet) == large_low);
	}

	SECTION("Busy large runway is still chosen over a free short one") {
		/* Somebody else holds the large runway. The jet must wait for it. */
		CreateBlockerOnTile(st, VehicleID(11), large_low + TileDiffXY(2, 0));

		const TileIndex chosen = FindModularRunwayTileForTakeoff(st, jet);
		CHECK(chosen != short_low);
		CHECK(chosen == large_low);
	}
}

TEST_CASE("ModularAirportAlternateTransitRunway")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 12, 12);
	REQUIRE(st != nullptr);
	if constexpr (MODULAR_MAX_ROUTE_ATTEMPTS <= 1) return;

	/* A landing rollout can reach its stand across either of two independent three-tile
	 * transit runways. The right crossing is two steps shorter. Holding it must divert
	 * the chain through the left crossing; it must not be mistaken for the busy operation
	 * runway. */
	const TileIndex touchdown = base + TileDiffXY(2, 0);
	const TileIndex rollout = base + TileDiffXY(4, 0);
	const TileIndex crossing_a = base + TileDiffXY(1, 3);
	const TileIndex crossing_b = base + TileDiffXY(5, 3);
	const TileIndex goal = base + TileDiffXY(3, 6);
	AddLargeRunway(st, touchdown, 3, 0, RUF_DEFAULT);
	AddLargeRunway(st, base + TileDiffXY(0, 3), 3, 0, RUF_DEFAULT);
	AddLargeRunway(st, base + TileDiffXY(4, 3), 3, 0, RUF_DEFAULT);
	AddModularTile(st, base + TileDiffXY(1, 0), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(5, 0), APT_APRON, 0);
	for (int y = 1; y <= 2; ++y) {
		AddModularTile(st, base + TileDiffXY(1, y), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(5, y), APT_APRON, 0);
	}
	for (int y = 4; y <= 5; ++y) {
		AddModularTile(st, base + TileDiffXY(1, y), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(5, y), APT_APRON, 0);
	}
	AddModularTile(st, base + TileDiffXY(2, 5), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(3, 5), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(4, 5), APT_APRON, 0);
	AddModularTile(st, goal, APT_STAND, 0);

	AirportGroundPath preferred = FindAirportGroundPath(st, rollout, goal, nullptr,
			false, false, GroundPathRestriction::FixedWing);
	REQUIRE(preferred.found);
	const bool uses_a = std::find(preferred.tiles.begin(), preferred.tiles.end(), crossing_a) != preferred.tiles.end();
	const TileIndex busy = uses_a ? crossing_a : crossing_b;
	const TileIndex free = uses_a ? crossing_b : crossing_a;
	CHECK(std::find(preferred.tiles.begin(), preferred.tiles.end(), free) == preferred.tiles.end());

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);
	SetupAircraftPool();
	Aircraft *requester = CreateAircraft(VehicleID(10));
	requester->engine_type = prop_engine;
	requester->targetairport = st->index;
	Aircraft *blocker = CreateAircraft(VehicleID(11));
	blocker->engine_type = prop_engine;
	blocker->targetairport = st->index;
	blocker->state = LANDING;
	blocker->modular_landing_tile = busy;

	REQUIRE(TryReserveLandingChain(requester, st, touchdown, goal));
	CHECK(IsModularAirportTileReservedBy(free, requester->index));
	CHECK_FALSE(IsModularAirportTileReservedBy(busy, requester->index));
}

TEST_CASE("ModularAirportTransitRunwayContract")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* Layout: aircraft taxis +Y across a transit runway to a stand.
	 *   Row 1: APRON(2,1)            <- start
	 *   Row 2: RWY_END RWY_5 RWY_END <- transit runway (single resource)
	 *   Row 3: APRON(2,3)            <- transit grass on the far side (NOT a safe stop)
	 *   Row 4: STAND(2,4)            <- goal (the only far-side safe stop)
	 * Path: (2,1) -> (2,2)[RWY] -> (2,3)[APRON] -> (2,4)[STAND]. */
	AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);
	AddLargeRunway(st, base + TileDiffXY(0, 2), 3, 0, RUF_DEFAULT);
	AddModularTile(st, base + TileDiffXY(2, 3), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(2, 4), APT_STAND, 0);

	const TileIndex start = base + TileDiffXY(2, 1);
	const TileIndex goal = base + TileDiffXY(2, 4);

	auto setup_aircraft_on_path = [&](VehicleID id) -> Aircraft * {
		Aircraft *v = CreateAircraft(id);
		v->targetairport = st->index;
		v->tile = start;
		v->ground_path_goal = goal;
		TaxiPath path = BuildTaxiPath(st, start, goal, v, true);
		REQUIRE(path.valid);
		REQUIRE_FALSE(path.segments.empty());
		v->taxi_path = std::make_unique<TaxiPath>(std::move(path));
		v->taxi_path_index = 0;
		v->taxi_current_segment = FindTaxiSegmentIndex(v->taxi_path.get(), 0);
		return v;
	};

	auto runway_segment = [&](Aircraft *v) -> uint8_t {
		for (uint8_t s = 0; s < v->taxi_path->segments.size(); s++) {
			if (v->taxi_path->segments[s].type == TaxiSegmentType::Runway) return s;
		}
		FAIL("no runway segment on path");
		return 0;
	};

	SECTION("Reserves the path through the crossing to the far-side safe stop") {
		SetupAircraftPool();
		Aircraft *v = setup_aircraft_on_path(VehicleID(10));
		REQUIRE(TryReserveTaxiSegment(v, st, runway_segment(v)));

		/* Only the runway tile on this path is reserved. */
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(0, 2)));
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(1, 2)));
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(2, 2), v->index));
		/* Far-side transit grass reserved (would have been a strand point before). */
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(2, 3), v->index));
		/* Goal stand reserved -- chain reached the safe stop. */
		CHECK(IsModularAirportTileReservedBy(goal, v->index));
	}

	SECTION("Denies runway entry when the far side is blocked; runway untouched") {
		SetupAircraftPool();
		Aircraft *v = setup_aircraft_on_path(VehicleID(10));
		/* Block the transit grass past the runway: there is no reserved safe stop
		 * beyond, so the aircraft must wait BEFORE the runway, not strand on grass. */
		CreateBlockerOnTile(st, VehicleID(11), base + TileDiffXY(2, 3));

		CHECK_FALSE(TryReserveTaxiSegment(v, st, runway_segment(v)));

		/* No half-commit: the crossing tile was never taken. */
		for (int i = 0; i < 3; i++) {
			CHECK_FALSE(IsModularAirportTileReservedBy(base + TileDiffXY(i, 2), v->index));
		}
		CHECK(v->modular_runway_reservation.empty());
		/* Blocker's reservation untouched. */
		CHECK(IsModularAirportTileReservedBy(base + TileDiffXY(2, 3), VehicleID(11)));
	}

	SECTION("A disjoint crossing claim denies a whole-runway operation") {
		SetupAircraftPool();
		Aircraft *crossing = setup_aircraft_on_path(VehicleID(10));
		REQUIRE(TryReserveTaxiSegment(crossing, st, runway_segment(crossing)));
		const TileIndex crossing_tile = base + TileDiffXY(2, 2);
		REQUIRE(IsModularAirportTileReservedBy(crossing_tile, crossing->index));

		/* Enter the same runway at its other end for takeoff. The crossing at x=2
		 * is disjoint from the x=0 entry tile, but a flight operation needs every
		 * tile and must therefore wait for that crossing claim. */
		const TileIndex takeoff_start = base + TileDiffXY(0, 1);
		const TileIndex takeoff_goal = base + TileDiffXY(0, 2);
		AddModularTile(st, takeoff_start, APT_APRON, 0);
		Aircraft *operation = CreateAircraft(VehicleID(11));
		operation->targetairport = st->index;
		operation->tile = takeoff_start;
		operation->ground_path_goal = takeoff_goal;
		operation->modular_ground_target = MGT_RUNWAY_TAKEOFF;
		operation->modular_takeoff_tile = takeoff_goal;
		TaxiPath operation_path = BuildTaxiPath(st, takeoff_start, takeoff_goal, operation, true);
		REQUIRE(operation_path.valid);
		operation->taxi_path = std::make_unique<TaxiPath>(std::move(operation_path));
		operation->taxi_path_index = 0;
		operation->taxi_current_segment = FindTaxiSegmentIndex(operation->taxi_path.get(), 0);

		TaxiReserveResult result;
		CHECK_FALSE(TryReserveTaxiSegment(operation, st, operation->taxi_current_segment, &result));
		CHECK(result.reason == TaxiReserveFailure::RunwayBusy);
		CHECK(result.tile == crossing_tile);
		CHECK(operation->modular_runway_reservation.empty());
		for (int i = 0; i < 3; i++) {
			CHECK_FALSE(IsModularAirportTileReservedBy(base + TileDiffXY(i, 2), operation->index));
		}
		CHECK(IsModularAirportTileReservedBy(crossing_tile, crossing->index));
	}
}

TEST_CASE("ModularAirportAdjacentRunwayLandingCrossing")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 16, 8);
	REQUIRE(st != nullptr);

	/* The landing helpers read the engine's subtype to tell a fast jet from
	 * everything else, so these aircraft need a real engine. A plain non-fast one
	 * keeps the runway-class rule out of the way of what is under test here. */
	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);

	/* Fort Bronhill-shaped overlap: the landing runway's rollout end is adjacent
	 * to the far end of a second parallel runway, which is the only route to the
	 * stand.
	 *
	 *   row 2: STAND .... U0 U1 U2 U3 U4 U5(touchdown)
	 *   row 3:      L0 L1 L2 L3 L4 L5
	 *                         path runs L5 -> L1 -> stand
	 */
	const TileIndex upper_low = base + TileDiffXY(6, 2);
	const TileIndex upper_high = base + TileDiffXY(11, 2);
	const TileIndex lower_low = base + TileDiffXY(1, 3);
	const TileIndex lower_high = base + TileDiffXY(6, 3);
	const TileIndex stand = base + TileDiffXY(2, 2);
	AddLargeRunway(st, upper_low, 6, 0, RUF_DEFAULT);
	AddLargeRunway(st, lower_low, 6, 0, RUF_DEFAULT);
	AddModularTile(st, stand, APT_STAND, 0);

	SECTION("Landing admission is one atomic runway-to-stand transaction") {
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		CreateBlockerOnTile(st, VehicleID(11), lower_high);

		CHECK_FALSE(TryReserveLandingChain(v, st, upper_high, stand));
		for (int i = 0; i < 6; i++) {
			CHECK_FALSE(IsModularAirportTileReservedBy(upper_low + TileDiffXY(i, 0), v->index));
		}
		CHECK(v->modular_runway_reservation.empty());
		CHECK(IsModularAirportTileReservedBy(lower_high, VehicleID(11)));
	}

	SECTION("The real movement step releases the runway behind and never reacquires it") {
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		v->ground_path_goal = stand;
		v->modular_ground_target = MGT_TERMINAL;
		REQUIRE(TryReserveLandingChain(v, st, upper_high, stand));

		/* Landing owns the whole operation runway, but only the tiles used to cross
		 * and traverse the lower runway. */
		for (int i = 0; i < 6; i++) {
			CHECK(IsModularAirportTileReservedBy(upper_low + TileDiffXY(i, 0), v->index));
		}
		CHECK_FALSE(HasModularAirportTileReservation(lower_low));
		for (int i = 1; i < 6; i++) {
			CHECK(IsModularAirportTileReservedBy(lower_low + TileDiffXY(i, 0), v->index));
		}

		REQUIRE(v->landing_chain_path != nullptr);
		v->tile = upper_low;
		v->taxi_path = std::move(v->landing_chain_path);
		v->taxi_path_index = 0;
		v->taxi_current_segment = FindTaxiSegmentIndex(v->taxi_path.get(), 0);
		REQUIRE(TryReserveTaxiSegment(v, st, v->taxi_current_segment));
		REQUIRE(v->taxi_path->tiles.size() >= 3);
		REQUIRE(v->taxi_path->tiles[1] == lower_high);

		/* Put the sprite at the next tile centre so AirportMoveModular executes one
		 * complete logical step without depending on speed/tick timing. The function
		 * must update tile/index and run its real post-step reconciliation. */
		v->x_pos = TileX(lower_high) * TILE_SIZE + TILE_SIZE / 2;
		v->y_pos = TileY(lower_high) * TILE_SIZE + TILE_SIZE / 2;
		v->z_pos = GetTileMaxPixelZ(lower_high);
		CHECK_FALSE(AirportMoveModular(v, st));
		CHECK(v->tile == lower_high);
		CHECK(v->taxi_path_index == 1);
		for (int i = 0; i < 6; i++) {
			CHECK_FALSE(IsModularAirportTileReservedBy(upper_low + TileDiffXY(i, 0), v->index));
		}
		CHECK(v->modular_runway_reservation.empty());

		/* A new claim behind the aircraft must not block the next real movement
		 * step; recomputing from a segment start would incorrectly demand it again. */
		CreateBlockerOnTile(st, VehicleID(11), upper_low + TileDiffXY(1, 0));
		const TileIndex next_lower_tile = v->taxi_path->tiles[2];
		v->x_pos = TileX(next_lower_tile) * TILE_SIZE + TILE_SIZE / 2;
		v->y_pos = TileY(next_lower_tile) * TILE_SIZE + TILE_SIZE / 2;
		v->z_pos = GetTileMaxPixelZ(next_lower_tile);
		CHECK_FALSE(AirportMoveModular(v, st));
		CHECK(v->tile == next_lower_tile);
		CHECK(v->taxi_path_index == 2);
		CHECK(IsModularAirportTileReservedBy(next_lower_tile, v->index));
	}
}

TEST_CASE("ModularAirportCrash")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);

	_engine_pool.CleanPool();
	/* Engine 0 = fast jet (AIR_FAST); engine 1 = small/non-fast plane. */
	const EngineID jet = CreateAircraftEngine(EngineID(0), AIR_FAST);
	const EngineID prop = CreateAircraftEngine(EngineID(1), 0);

	/* Save crash-related globals so this test cannot leak into others. */
	const bool saved_nojetcrash = _cheats.no_jetcrash.value;
	const uint8_t saved_plane_crashes = _settings_game.vehicle.plane_crashes;
	_cheats.no_jetcrash.value = false;

	/* Build a complete airport that satisfies the large-aircraft safety
	 * requirements (tower + big terminal + 6-tile landing & takeoff runway). */
	auto build_safe_airport = [&]() -> Station * {
		Station *st = SetupModularAirport(base, 10, 10);
		REQUIRE(st != nullptr);
		AddModularTile(st, base, APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 3), 6);
		REQUIRE(ModularAirportSupportsLargeAircraft(st));
		return st;
	};

	SECTION("Elevated overrun risk: fast jet only, on an unsafe airport") {
		Station *unsafe = SetupModularAirport(base, 10, 10); // empty -> unsafe
		REQUIRE(unsafe != nullptr);
		REQUIRE_FALSE(ModularAirportSupportsLargeAircraft(unsafe));

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(0));
		v->engine_type = jet;

		/* Fast jet on an unsafe airport -> elevated risk. */
		CHECK(ModularAircraftHasElevatedOverrunRisk(v, unsafe));

		/* Non-fast plane on the same airport -> never elevated. */
		v->engine_type = prop;
		CHECK_FALSE(ModularAircraftHasElevatedOverrunRisk(v, unsafe));

		/* Helicopter -> never elevated (and engine is never dereferenced). */
		v->subtype = AIR_HELICOPTER;
		v->engine_type = jet;
		CHECK_FALSE(ModularAircraftHasElevatedOverrunRisk(v, unsafe));
	}

	SECTION("No elevated risk on a safe airport, even for a fast jet") {
		Station *safe = build_safe_airport();

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(0));
		v->engine_type = jet;
		CHECK_FALSE(ModularAircraftHasElevatedOverrunRisk(v, safe));
	}

	SECTION("no_jetcrash cheat suppresses the elevated risk") {
		Station *unsafe = SetupModularAirport(base, 10, 10);
		REQUIRE(unsafe != nullptr);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(0));
		v->engine_type = jet;

		_cheats.no_jetcrash.value = true;
		CHECK_FALSE(ModularAircraftHasElevatedOverrunRisk(v, unsafe));
		_cheats.no_jetcrash.value = false;
	}

	SECTION("Helicopters never crash via the modular path") {
		Station *unsafe = SetupModularAirport(base, 10, 10);
		REQUIRE(unsafe != nullptr);

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(0));
		v->subtype = AIR_HELICOPTER;
		v->engine_type = jet;

		/* Early return before any RNG roll, regardless of settings. */
		_settings_game.vehicle.plane_crashes = 4;
		CHECK_FALSE(MaybeCrashModularAircraft(v, unsafe));
	}

	SECTION("General crashes disabled: non-elevated planes never roll a crash") {
		Station *unsafe = SetupModularAirport(base, 10, 10);
		REQUIRE(unsafe != nullptr);

		/* plane_crashes == 0 means a non-elevated plane returns false before the
		 * RNG roll, so this is deterministic and never reaches CrashAirplane. */
		_settings_game.vehicle.plane_crashes = 0;

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(0));

		/* Non-fast plane: not elevated, general crashes off -> no crash. */
		v->engine_type = prop;
		CHECK_FALSE(MaybeCrashModularAircraft(v, unsafe));

		/* Fast jet with the no_jetcrash cheat: not elevated either -> no crash. */
		v->engine_type = jet;
		_cheats.no_jetcrash.value = true;
		CHECK_FALSE(MaybeCrashModularAircraft(v, unsafe));
		_cheats.no_jetcrash.value = false;
	}

	_cheats.no_jetcrash.value = saved_nojetcrash;
	_settings_game.vehicle.plane_crashes = saved_plane_crashes;
}

TEST_CASE("ModularAirportCatchment")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(2, 2);

	SECTION("Empty / unsafe airport gets the minimum radius (4)") {
		Station *st = SetupModularAirport(base, 30, 30);
		REQUIRE(st != nullptr);
		CHECK(GetModularAirportCatchmentRadius(st) == 4);

		/* Infrastructure that is not yet large-safe stays at the minimum. */
		AddModularTile(st, base, APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		CHECK(GetModularAirportCatchmentRadius(st) == 4);
	}

	SECTION("Large-aircraft-safe airport gets radius 5") {
		Station *st = SetupModularAirport(base, 30, 30);
		REQUIRE(st != nullptr);
		AddModularTile(st, base, APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		/* A single 6-tile paved runway, landing + takeoff (RUF_DEFAULT). */
		AddLargeRunway(st, base + TileDiffXY(0, 3), 6);

		REQUIRE(ModularAirportSupportsLargeAircraft(st));
		CHECK(GetModularAirportCatchmentRadius(st) == 5);
	}

	SECTION("Two 6-tile paved runways reach radius 6") {
		Station *st = SetupModularAirport(base, 30, 30);
		REQUIRE(st != nullptr);
		AddModularTile(st, base, APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 3), 6);
		CHECK(GetModularAirportCatchmentRadius(st) == 5);

		/* Second 6-tile runway, two rows down so it is a distinct segment. */
		AddLargeRunway(st, base + TileDiffXY(0, 5), 6);
		CHECK(GetModularAirportCatchmentRadius(st) == 6);
	}

	SECTION("Hub infrastructure reaches radius 8") {
		Station *st = SetupModularAirport(base, 30, 30);
		REQUIRE(st != nullptr);
		AddModularTile(st, base, APT_TOWER, 0);
		/* Two 7-tile paved runways. */
		AddLargeRunway(st, base + TileDiffXY(0, 3), 7);
		AddLargeRunway(st, base + TileDiffXY(0, 5), 7);
		/* Three big terminals. */
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_BUILDING_1, 0);
		AddModularTile(st, base + TileDiffXY(3, 0), APT_BUILDING_2, 0);

		/* Still only 6 until the helipad + radar are present. */
		CHECK(GetModularAirportCatchmentRadius(st) == 6);

		AddModularTile(st, base + TileDiffXY(4, 0), APT_HELIPAD_1, 0);
		CHECK(GetModularAirportCatchmentRadius(st) == 6);

		AddModularTile(st, base + TileDiffXY(5, 0), APT_RADAR_FENCE_NE, 0);
		CHECK(GetModularAirportCatchmentRadius(st) == 8);
	}

	SECTION("Four 8-tile paved runways reach radius 10") {
		Station *st = SetupModularAirport(base, 30, 30);
		REQUIRE(st != nullptr);
		AddModularTile(st, base, APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddModularTile(st, base + TileDiffXY(2, 0), APT_BUILDING_1, 0);
		AddModularTile(st, base + TileDiffXY(3, 0), APT_BUILDING_2, 0);
		AddModularTile(st, base + TileDiffXY(4, 0), APT_HELIPAD_1, 0);
		AddModularTile(st, base + TileDiffXY(5, 0), APT_RADAR_FENCE_NE, 0);

		/* Four 8-tile paved runways, each on its own row (two-row spacing). */
		AddLargeRunway(st, base + TileDiffXY(0, 3), 8);
		AddLargeRunway(st, base + TileDiffXY(0, 5), 8);
		CHECK(GetModularAirportCatchmentRadius(st) == 8);

		AddLargeRunway(st, base + TileDiffXY(0, 7), 8);
		CHECK(GetModularAirportCatchmentRadius(st) == 8);

		AddLargeRunway(st, base + TileDiffXY(0, 9), 8);
		CHECK(GetModularAirportCatchmentRadius(st) == 10);
	}

	SECTION("Grass (small-family) runways are not paved and do not raise the tier") {
		Station *st = SetupModularAirport(base, 30, 30);
		REQUIRE(st != nullptr);
		AddModularTile(st, base, APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 3), 6);
		CHECK(GetModularAirportCatchmentRadius(st) == 5);

		/* A small grass runway is not large-family, so it does not count as a
		 * second paved runway: the radius stays at 5. */
		for (uint i = 0; i < 6; i++) {
			AddModularTile(st, base + TileDiffXY(i, 5), APT_RUNWAY_SMALL_MIDDLE, 0);
		}
		CHECK(GetModularAirportCatchmentRadius(st) == 5);
	}
}

TEST_CASE("ModularAirportCatchmentRequirements")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(2, 2);
	Station *st = SetupModularAirport(base, 30, 30);
	REQUIRE(st != nullptr);

	auto info = GetModularAirportCatchmentInfo(st);
	CHECK(info.radius == 4);
	CHECK(info.next_radius == 5);

	AddModularTile(st, base, APT_TOWER, 0);
	AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
	AddLargeRunway(st, base + TileDiffXY(0, 3), 6);
	info = GetModularAirportCatchmentInfo(st);
	CHECK(info.radius == 5);
	CHECK(info.next_radius == 6);
	CHECK(info.missing_runways == 1);
	CHECK(info.runway_length == 6);
	CHECK(info.missing_radars == 0); // Only the next tier is reported.

	AddLargeRunway(st, base + TileDiffXY(0, 5), 7);
	info = GetModularAirportCatchmentInfo(st);
	CHECK(info.radius == 6);
	CHECK(info.next_radius == 8);
	CHECK(info.missing_runways == 1); // The 6-tile runway needs extending.
	CHECK(info.runway_length == 7);
	CHECK(info.missing_helipads == 1);
	CHECK(info.missing_radars == 1);
	CHECK(info.missing_terminals == 2);

	/* Extending existing runways satisfies the count without building new ones. */
	st->airport.GetModularTileData(base + TileDiffXY(5, 3))->piece_type = APT_RUNWAY_5;
	AddModularTile(st, base + TileDiffXY(6, 3), APT_RUNWAY_5, 0);
	AddModularTile(st, base + TileDiffXY(7, 3), APT_RUNWAY_END, 0);
	st->airport.GetModularTileData(base + TileDiffXY(6, 5))->piece_type = APT_RUNWAY_5;
	AddModularTile(st, base + TileDiffXY(7, 5), APT_RUNWAY_END, 0);
	st->airport.MarkLayoutDirty();
	AddModularTile(st, base + TileDiffXY(2, 0), APT_BUILDING_1, 0);
	AddModularTile(st, base + TileDiffXY(3, 0), APT_BUILDING_2, 0);
	AddModularTile(st, base + TileDiffXY(4, 0), APT_HELIPAD_1, 0);
	AddModularTile(st, base + TileDiffXY(5, 0), APT_RADAR_FENCE_NE, 0);
	AddModularTile(st, base + TileDiffXY(6, 0), APT_RADAR_FENCE_SW, 0);
	info = GetModularAirportCatchmentInfo(st);
	CHECK(info.radius == 8);
	CHECK(info.next_radius == 10);
	CHECK(info.missing_runways == 2);
	CHECK(info.runway_length == 8);
	CHECK(info.missing_helipads == 0);
	CHECK(info.missing_radars == 0); // Surplus pieces must not underflow.
	CHECK(info.missing_terminals == 0);

	AddLargeRunway(st, base + TileDiffXY(0, 7), 8);
	AddLargeRunway(st, base + TileDiffXY(0, 9), 8);
	info = GetModularAirportCatchmentInfo(st);
	CHECK(info.radius == GetModularAirportCatchmentRadius(st));
	CHECK(info.radius == 10);
	CHECK(info.next_radius == 0);
	CHECK(info.missing_runways == 0);
	CHECK(info.runway_length == 0);

	/* Higher-tier infrastructure cannot bypass missing large-aircraft safety. */
	st->airport.GetModularTileData(base)->piece_type = APT_EMPTY;
	st->airport.MarkLayoutDirty();
	info = GetModularAirportCatchmentInfo(st);
	CHECK(info.radius == 4);
	CHECK(info.next_radius == 5);
	CHECK(info.missing_runways == 0);
}

/**
 * The template manager shows the catchment of a template before it is placed, so
 * a template must report exactly what the airport it was saved from reports.
 */
TEST_CASE("ModularAirportTemplateCatchment")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(2, 2);

	auto TemplateFromStation = [](const Station *st) {
		AirportTemplate templ;
		uint min_x = UINT_MAX;
		uint min_y = UINT_MAX;
		for (const ModularAirportTileData &d : *st->airport.modular_tile_data) {
			min_x = std::min<uint>(min_x, TileX(d.tile));
			min_y = std::min<uint>(min_y, TileY(d.tile));
		}
		for (const ModularAirportTileData &d : *st->airport.modular_tile_data) {
			AirportTemplateTile t{};
			t.dx = ClampTo<uint16_t>(TileX(d.tile) - min_x);
			t.dy = ClampTo<uint16_t>(TileY(d.tile) - min_y);
			t.piece_type = d.piece_type;
			t.rotation = d.rotation;
			t.runway_flags = IsModularRunwayPiece(d.piece_type) ? d.runway_flags : 0;
			templ.tiles.push_back(t);
		}
		return templ;
	};

	SECTION("An unsafe layout reports the minimum radius") {
		Station *st = SetupModularAirport(base, 30, 30);
		REQUIRE(st != nullptr);
		AddModularTile(st, base, APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);

		CHECK(TemplateFromStation(st).GetCatchmentRadius() == GetModularAirportCatchmentRadius(st));
		CHECK(TemplateFromStation(st).GetCatchmentRadius() == 4);
	}

	SECTION("Radius matches the source airport across every tier") {
		Station *st = SetupModularAirport(base, 30, 30);
		REQUIRE(st != nullptr);
		AddModularTile(st, base, APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 3), 6);
		CHECK(TemplateFromStation(st).GetCatchmentRadius() == 5);

		AddLargeRunway(st, base + TileDiffXY(0, 5), 6);
		CHECK(TemplateFromStation(st).GetCatchmentRadius() == 6);

		/* Grow both runways to 7 and add the remaining hub pieces. */
		Station *hub = SetupModularAirport(base, 30, 30);
		REQUIRE(hub != nullptr);
		AddModularTile(hub, base, APT_TOWER, 0);
		AddLargeRunway(hub, base + TileDiffXY(0, 3), 7);
		AddLargeRunway(hub, base + TileDiffXY(0, 5), 7);
		AddModularTile(hub, base + TileDiffXY(1, 0), APT_ROUND_TERMINAL, 0);
		AddModularTile(hub, base + TileDiffXY(2, 0), APT_BUILDING_1, 0);
		AddModularTile(hub, base + TileDiffXY(3, 0), APT_BUILDING_2, 0);
		AddModularTile(hub, base + TileDiffXY(4, 0), APT_HELIPAD_1, 0);
		AddModularTile(hub, base + TileDiffXY(5, 0), APT_RADAR_FENCE_NE, 0);
		CHECK(TemplateFromStation(hub).GetCatchmentRadius() == GetModularAirportCatchmentRadius(hub));
		CHECK(TemplateFromStation(hub).GetCatchmentRadius() == 8);
	}

	SECTION("Vertical runways are measured on their own axis") {
		Station *st = SetupModularAirport(base, 30, 30);
		REQUIRE(st != nullptr);
		AddModularTile(st, base + TileDiffXY(9, 0), APT_TOWER, 0);
		AddModularTile(st, base + TileDiffXY(9, 1), APT_ROUND_TERMINAL, 0);
		AddLargeRunway(st, base + TileDiffXY(0, 0), 6, 1);
		AddLargeRunway(st, base + TileDiffXY(2, 0), 6, 1);

		CHECK(TemplateFromStation(st).GetCatchmentRadius() == GetModularAirportCatchmentRadius(st));
		CHECK(TemplateFromStation(st).GetCatchmentRadius() == 6);
	}
}

TEST_CASE("ModularAirportTemplateAvailabilityValidatesWidePieceIDs")
{
	AirportTemplate templ;
	AirportTemplateTile tile{};
	tile.piece_type = APT_MODULAR_FIRE_STATION;
	templ.tiles.push_back(tile);
	templ.CheckAvailability();
	CHECK(templ.is_available);

	templ.tiles.front().piece_type = UINT16_MAX;
	templ.CheckAvailability();
	CHECK_FALSE(templ.is_available);
}

TEST_CASE("ModularAirportTemplateSmallTerminalRotationTransforms")
{
	struct ExpectedTile {
		uint16_t dx;
		uint16_t dy;
		ModularAirportPieceID piece_type;
		uint8_t rotation;
	};

	auto test_rotation_from_x = [](uint8_t r, std::array<ExpectedTile, 3> expected) {
		std::vector<AirportTemplateTile> tiles(3);
		tiles[0].dx = 1; tiles[0].dy = 1; tiles[0].piece_type = APT_SMALL_BUILDING_1; tiles[0].rotation = 0;
		tiles[1].dx = 2; tiles[1].dy = 1; tiles[1].piece_type = APT_SMALL_BUILDING_2; tiles[1].rotation = 0;
		tiles[2].dx = 3; tiles[2].dy = 1; tiles[2].piece_type = APT_SMALL_BUILDING_3; tiles[2].rotation = 0;

		for (auto &t : tiles) {
			t.Rotate(r, 5, 5);
		}
		std::sort(tiles.begin(), tiles.end(), [](const auto &a, const auto &b) {
			if (a.dy != b.dy) return a.dy < b.dy;
			return a.dx < b.dx;
		});
		for (size_t i = 0; i < 3; i++) {
			CHECK(tiles[i].dx == expected[i].dx);
			CHECK(tiles[i].dy == expected[i].dy);
			CHECK(tiles[i].piece_type == expected[i].piece_type);
			CHECK(tiles[i].rotation == expected[i].rotation);
		}
	};

	/* r=0: original */
	test_rotation_from_x(0, {{
		{1, 1, APT_SMALL_BUILDING_1, 0},
		{2, 1, APT_SMALL_BUILDING_2, 0},
		{3, 1, APT_SMALL_BUILDING_3, 0},
	}});

	/* r=1: 90 CW. dx = 5-1-1 = 3; dy = ox = 1,2,3; rot = 1; pieces remain in order */
	test_rotation_from_x(1, {{
		{3, 1, APT_SMALL_BUILDING_1, 1},
		{3, 2, APT_SMALL_BUILDING_2, 1},
		{3, 3, APT_SMALL_BUILDING_3, 1},
	}});

	/* r=2: 180. reverse=true, piece 1 and 3 swap; dy = 5-1-1 = 3; dx = 5-1-ox: 3,2,1 -> sorted: dx 1,2,3 */
	test_rotation_from_x(2, {{
		{1, 3, APT_SMALL_BUILDING_1, 2},
		{2, 3, APT_SMALL_BUILDING_2, 2},
		{3, 3, APT_SMALL_BUILDING_3, 2},
	}});

	/* r=3: 270 CW. reverse=true, piece 1 and 3 swap; dx = oy = 1; dy = 5-1-ox: 3,2,1 -> sorted: dy 1,2,3 */
	test_rotation_from_x(3, {{
		{1, 1, APT_SMALL_BUILDING_1, 3},
		{1, 2, APT_SMALL_BUILDING_2, 3},
		{1, 3, APT_SMALL_BUILDING_3, 3},
	}});

	/* 2. Rotating starting from Y-axis (dx=1, dy=1,2,3, rotation=1, w=5, h=5) */
	auto test_rotation_from_y = [](uint8_t r, std::array<ExpectedTile, 3> expected) {
		std::vector<AirportTemplateTile> tiles(3);
		tiles[0].dx = 1; tiles[0].dy = 1; tiles[0].piece_type = APT_SMALL_BUILDING_1; tiles[0].rotation = 1;
		tiles[1].dx = 1; tiles[1].dy = 2; tiles[1].piece_type = APT_SMALL_BUILDING_2; tiles[1].rotation = 1;
		tiles[2].dx = 1; tiles[2].dy = 3; tiles[2].piece_type = APT_SMALL_BUILDING_3; tiles[2].rotation = 1;

		for (auto &t : tiles) {
			t.Rotate(r, 5, 5);
		}
		std::sort(tiles.begin(), tiles.end(), [](const auto &a, const auto &b) {
			if (a.dy != b.dy) return a.dy < b.dy;
			return a.dx < b.dx;
		});
		for (size_t i = 0; i < 3; i++) {
			CHECK(tiles[i].dx == expected[i].dx);
			CHECK(tiles[i].dy == expected[i].dy);
			CHECK(tiles[i].piece_type == expected[i].piece_type);
			CHECK(tiles[i].rotation == expected[i].rotation);
		}
	};

	/* r=1: 90 CW from Y-axis. reverse=true, piece 1 and 3 swap; dx = 5-1-oy: 3,2,1 -> sorted: dx 1,2,3; dy = ox = 1 */
	test_rotation_from_y(1, {{
		{1, 1, APT_SMALL_BUILDING_1, 2},
		{2, 1, APT_SMALL_BUILDING_2, 2},
		{3, 1, APT_SMALL_BUILDING_3, 2},
	}});

	/* r=2: 180 from Y-axis. reverse=true, piece 1 and 3 swap; dx = 5-1-ox = 3; dy = 5-1-oy: 3,2,1 -> sorted: dy 1,2,3 */
	test_rotation_from_y(2, {{
		{3, 1, APT_SMALL_BUILDING_1, 3},
		{3, 2, APT_SMALL_BUILDING_2, 3},
		{3, 3, APT_SMALL_BUILDING_3, 3},
	}});

	/* r=3: 270 CW from Y-axis. reverse=false, pieces don't swap; dx = oy: 1,2,3; dy = 5-1-ox = 3 */
	test_rotation_from_y(3, {{
		{1, 3, APT_SMALL_BUILDING_1, 0},
		{2, 3, APT_SMALL_BUILDING_2, 0},
		{3, 3, APT_SMALL_BUILDING_3, 0},
	}});
}

TEST_CASE("ModularAirportRunwayGoalCrossing")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* Bardingbury-shaped layout: the aircraft's goal is itself a runway tile,
	 * reachable only by crossing a second runway.
	 *   Row 1: APRON(2,1)            <- start (a stand would be the real safe stop)
	 *   Row 2: RWY_END RWY_5 RWY_END <- runway A, crossed in transit
	 *   Row 3: APRON(2,3)            <- transit apron, not a safe stop
	 *   Row 4: RWY_END RWY_5 RWY_END <- runway B; (2,4) is the goal
	 * There is no stand, hangar, helipad or one-way tile anywhere past runway A,
	 * so the goal is the only thing that can terminate the forward horizon. */
	AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);
	AddLargeRunway(st, base + TileDiffXY(0, 2), 3, 0, RUF_DEFAULT);
	AddModularTile(st, base + TileDiffXY(2, 3), APT_APRON, 0);
	AddLargeRunway(st, base + TileDiffXY(0, 4), 3, 0, RUF_DEFAULT);

	const TileIndex start = base + TileDiffXY(2, 1);
	const TileIndex goal = base + TileDiffXY(2, 4);

	auto setup_aircraft = [&](VehicleID id, uint8_t ground_target) -> Aircraft * {
		Aircraft *v = CreateAircraft(id);
		v->targetairport = st->index;
		v->tile = start;
		v->ground_path_goal = goal;
		v->modular_ground_target = ground_target;
		TaxiPath path = BuildTaxiPath(st, start, goal, v, true);
		REQUIRE(path.valid);
		REQUIRE(path.tiles.back() == goal);
		v->taxi_path = std::make_unique<TaxiPath>(std::move(path));
		v->taxi_path_index = 0;
		v->taxi_current_segment = FindTaxiSegmentIndex(v->taxi_path.get(), 0);
		return v;
	};

	/* First runway segment on the path = runway A, the one being crossed. */
	auto transit_runway_segment = [&](Aircraft *v) -> uint8_t {
		for (uint8_t s = 0; s < v->taxi_path->segments.size(); s++) {
			if (v->taxi_path->segments[s].type == TaxiSegmentType::Runway) return s;
		}
		FAIL("no runway segment on path");
		return 0;
	};

	SECTION("A goal on a runway terminates the forward horizon") {
		SetupAircraftPool();
		Aircraft *v = setup_aircraft(VehicleID(10), MGT_HELI_TAKEOFF_TILE);

		/* Regression: this used to be denied forever on a completely empty airport,
		 * because the chain walk skipped runway tiles before testing them for being
		 * the goal, and the goal was a runway tile. */
		REQUIRE(TryReserveTaxiSegment(v, st, transit_runway_segment(v)));

		/* The helicopter only needs the two runway tiles that are on its ground path. */
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(0, 2)));
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(1, 2)));
		CheckReservedBy({base + TileDiffXY(2, 2)}, v->index);
		/* The transit apron between the runways. */
		CheckReservedBy({base + TileDiffXY(2, 3)}, v->index);
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(0, 4)));
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(1, 4)));
		CheckReservedBy({goal}, v->index);
	}

	SECTION("A blocked chain past a runway goal denies entry without half-committing") {
		SetupAircraftPool();
		Aircraft *blocker = CreateAircraft(VehicleID(11));
		blocker->targetairport = st->index;
		blocker->tile = base + TileDiffXY(2, 3);
		SetTaxiReservation(blocker, base + TileDiffXY(2, 3));

		Aircraft *v = setup_aircraft(VehicleID(10), MGT_HELI_TAKEOFF_TILE);
		CHECK_FALSE(TryReserveTaxiSegment(v, st, transit_runway_segment(v)));

		/* Nothing taken: the aircraft waits before runway A. */
		CHECK_FALSE(IsModularAirportTileReservedBy(base + TileDiffXY(0, 2), v->index));
		CHECK_FALSE(IsModularAirportTileReservedBy(base + TileDiffXY(2, 2), v->index));
		CHECK_FALSE(IsModularAirportTileReservedBy(goal, v->index));
	}

	SECTION("A runway crossed on the way to a takeoff runway is transit, not terminal") {
		SetupAircraftPool();
		Aircraft *v = setup_aircraft(VehicleID(10), MGT_RUNWAY_TAKEOFF);
		v->modular_takeoff_tile = goal;

		REQUIRE(TryReserveTaxiSegment(v, st, transit_runway_segment(v)));

		/* Runway A is a tile-level crossing, while runway B is the takeoff operation. */
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(0, 2)));
		CHECK_FALSE(HasModularAirportTileReservation(base + TileDiffXY(1, 2)));
		CheckReservedBy({base + TileDiffXY(2, 2)}, v->index);
		CheckReservedBy({base + TileDiffXY(2, 3)}, v->index);
		CheckReservedBy({base + TileDiffXY(0, 4), base + TileDiffXY(1, 4), goal}, v->index);
	}
}

TEST_CASE("ModularAirportSelfReservedStandRouting")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* Gretown-shaped layout: a helipad whose only non-runway exit is a stand.
	 *   (2,0) HANGAR  <- goal (service)
	 *   (2,1) APRON
	 *   (2,2) STAND   <- the only way off the helipad
	 *   (2,3) HELIPAD <- aircraft parks here
	 * Everything else is left out of the layout, so there is no alternative route. */
	AddModularTile(st, base + TileDiffXY(2, 0), APT_DEPOT_SE, 0);
	AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(2, 2), APT_STAND, 0);
	AddModularTile(st, base + TileDiffXY(2, 3), APT_HELIPAD_2, 0);

	const TileIndex helipad = base + TileDiffXY(2, 3);
	const TileIndex stand = base + TileDiffXY(2, 2);
	const TileIndex hangar = base + TileDiffXY(2, 0);

	SECTION("A stand reserved by the aircraft itself does not block its own route") {
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->tile = helipad;
		v->ground_path_goal = hangar;

		/* Reservations outlive the path that created them: the aircraft still holds
		 * the pass-through stand from an earlier, now-discarded path. */
		SetTaxiReservation(v, stand);
		REQUIRE(IsModularAirportTileReservedBy(stand, v->index));

		const AirportGroundPath path = FindAirportGroundPath(st, helipad, hangar, v, false, false);
		CHECK(path.found);
	}

	SECTION("A stand reserved by another aircraft still blocks the route") {
		SetupAircraftPool();
		Aircraft *other = CreateAircraft(VehicleID(11));
		other->targetairport = st->index;
		other->tile = stand;
		SetTaxiReservation(other, stand);

		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->tile = helipad;
		v->ground_path_goal = hangar;

		const AirportGroundPath path = FindAirportGroundPath(st, helipad, hangar, v, false, false);
		CHECK_FALSE(path.found);
	}

	SECTION("A stand reserved by a vehicle that no longer exists does not block") {
		SetupAircraftPool();
		Aircraft *other = CreateAircraft(VehicleID(11));
		other->targetairport = st->index;
		other->tile = stand;
		SetTaxiReservation(other, stand);
		/* Hand the reservation to a vehicle that was never allocated: the state left
		 * behind when the owner is gone and nothing remains to release the tile. */
		SetModularAirportTileReservationOwner(stand, VehicleID(99));

		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->tile = helipad;
		v->ground_path_goal = hangar;

		/* The reservation code clears this case (IsTaxiTileReservedByOther); the
		 * pathfinder may not mutate, so it must at least route past it rather than
		 * treat a dead claim as a permanent wall. */
		const AirportGroundPath path = FindAirportGroundPath(st, helipad, hangar, v, false, false);
		CHECK(path.found);
	}
}

TEST_CASE("ModularAirportHelicopterParkingPolicy")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);

	const TileIndex stand = base + TileDiffXY(2, 1);
	const TileIndex pad = base + TileDiffXY(2, 2);

	SECTION("Helicopter takes no stand at an airport that has helipads") {
		Station *st = SetupModularAirport(base, 10, 10);
		REQUIRE(st != nullptr);
		AddModularTile(st, stand, APT_STAND, 0);
		AddModularTile(st, pad, APT_HELIPAD_2, 0);
		REQUIRE(ModularAirportHasHelipad(st));

		SetupAircraftPool();
		Aircraft *heli = CreateAircraft(VehicleID(10));
		heli->targetairport = st->index;
		heli->subtype = AIR_HELICOPTER;
		heli->tile = pad;

		/* Stock parity: with helipads present the helicopter waits for one rather than
		 * occupying a stand, even while the stand sits empty. */
		CHECK(FindFreeModularTerminal(st, heli) == INVALID_TILE);

		/* ...unless the caller is a ground-safety path that must not strand it. */
		CHECK(FindFreeModularTerminal(st, heli, INVALID_TILE, true) == stand);

		/* Fixed-wing aircraft are unaffected. */
		Aircraft *plane = CreateAircraft(VehicleID(11));
		plane->targetairport = st->index;
		plane->subtype = AIR_AIRCRAFT;
		plane->tile = stand;
		CHECK(FindFreeModularTerminal(st, plane) == stand);
	}

	SECTION("Helicopter uses a stand at an airport with no helipads") {
		Station *st = SetupModularAirport(base, 10, 10);
		REQUIRE(st != nullptr);
		AddModularTile(st, stand, APT_STAND, 0);
		AddModularTile(st, pad, APT_APRON, 0);
		REQUIRE_FALSE(ModularAirportHasHelipad(st));

		SetupAircraftPool();
		Aircraft *heli = CreateAircraft(VehicleID(10));
		heli->targetairport = st->index;
		heli->subtype = AIR_HELICOPTER;
		heli->tile = pad;

		CHECK(FindFreeModularTerminal(st, heli) == stand);
	}
}

TEST_CASE("ModularAirportRunwayRestKeepsSafeStop")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* A runway with a one-way queueing tile beyond it -- the shape a no-ground-goal
	 * landing commits against: reserve the runway, reserve the buffer to queue on. */
	AddLargeRunway(st, base + TileDiffXY(0, 2), 3, 0, RUF_DEFAULT);
	ModularAirportTileData *oneway = AddModularTileWithData(st, base + TileDiffXY(2, 3), APT_APRON, 0);
	oneway->one_way_taxi = true;
	oneway->user_taxi_dir_mask = 0x04;
	AddModularTile(st, base + TileDiffXY(2, 4), APT_STAND, 0);

	const TileIndex rollout = base + TileDiffXY(2, 2);
	const TileIndex buffer = base + TileDiffXY(2, 3);
	REQUIRE(IsModularSafeStopTile(st, buffer));

	SECTION("A safe stop reserved from a runway survives reconciliation") {
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->tile = rollout;

		/* No taxi_path and no landing_chain_path -- exactly what the no-ground-goal
		 * landing branch leaves behind. Nothing else justifies keeping the buffer. */
		SetTaxiReservation(v, buffer);
		REQUIRE(v->taxi_path == nullptr);
		REQUIRE(v->landing_chain_path == nullptr);

		std::vector<TileIndex> keep_set;
		BuildReservationKeepSet(v, st, keep_set);

		/* Regression: the buffer used to fall out of the keep set, so the reconciler
		 * released the very reservation the landing was permitted against, stranding
		 * the aircraft on the runway owning nothing. */
		CHECK(std::find(keep_set.begin(), keep_set.end(), buffer) != keep_set.end());
	}

	SECTION("The rule does not apply once the aircraft is on a safe stop") {
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->tile = buffer;

		TileIndex other = base + TileDiffXY(2, 4);
		SetTaxiReservation(v, other);

		std::vector<TileIndex> keep_set;
		BuildReservationKeepSet(v, st, keep_set);

		/* Standing somewhere it may wait indefinitely, normal reconciliation applies
		 * and an unjustified claim is released rather than pinned. */
		CHECK(std::find(keep_set.begin(), keep_set.end(), other) == keep_set.end());
	}
}

TEST_CASE("ModularAirportPathSegmentsFollowLayoutEdits")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	/* One tile wide, so the only route between the two stands is through the middle. */
	Station *st = SetupModularAirport(base, 1, 5);
	REQUIRE(st != nullptr);

	const TileIndex stand_a = base + TileDiffXY(0, 1);
	const TileIndex middle = base + TileDiffXY(0, 2);
	const TileIndex stand_b = base + TileDiffXY(0, 3);
	AddModularTile(st, stand_a, APT_STAND, 0);
	AddModularTile(st, middle, APT_APRON, 0);
	AddModularTile(st, stand_b, APT_STAND, 0);

	SetupAircraftPool();
	Aircraft *v = CreateAircraft(VehicleID(10));
	v->targetairport = st->index;
	v->tile = stand_a;
	v->taxi_path = std::make_unique<TaxiPath>(BuildTaxiPath(st, stand_a, stand_b, nullptr, false, GroundPathRestriction::None));
	REQUIRE(v->taxi_path->valid);

	const auto type_of_middle = [&]() {
		const TaxiPath &path = *v->taxi_path;
		const auto it = std::find(path.tiles.begin(), path.tiles.end(), middle);
		REQUIRE(it != path.tiles.end());
		const size_t index = static_cast<size_t>(it - path.tiles.begin());
		for (const TaxiSegment &segment : path.segments) {
			if (index >= segment.start_index && index <= segment.end_index) return segment.type;
		}
		FAIL("no segment covers the tile");
		return TaxiSegmentType::FreeMove;
	};

	REQUIRE(type_of_middle() == TaxiSegmentType::FreeMove);

	/* Segment types are a layout-derived cache that happens to live on the aircraft, so a
	 * tile turned one-way underneath an existing path has to update it too. Without the
	 * refresh the aircraft keeps taxiing on the classification the tile used to have. */
	ModularAirportTileData *middle_data = st->airport.GetModularTileData(middle);
	REQUIRE(middle_data != nullptr);
	middle_data->one_way_taxi = true;
	middle_data->user_taxi_dir_mask = 0x04;
	st->airport.MarkLayoutDirty();
	RefreshModularAircraftPathSegments(st);

	CHECK(type_of_middle() == TaxiSegmentType::OneWay);
	/* The route itself is untouched: refreshing is a reclassification, not a reroute. */
	CHECK(v->taxi_path->tiles.front() == stand_a);
	CHECK(v->taxi_path->tiles.back() == stand_b);
}

TEST_CASE("ModularAirportRestoresPathSegmentsAfterLoad")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 1, 5);
	REQUIRE(st != nullptr);

	const TileIndex stand_a = base + TileDiffXY(0, 1);
	const TileIndex middle = base + TileDiffXY(0, 2);
	const TileIndex stand_b = base + TileDiffXY(0, 3);
	AddModularTile(st, stand_a, APT_STAND, 0);
	AddModularTile(st, middle, APT_APRON, 0);
	AddModularTile(st, stand_b, APT_STAND, 0);

	ModularAirportTileData *middle_data = st->airport.GetModularTileData(middle);
	REQUIRE(middle_data != nullptr);
	middle_data->one_way_taxi = true;
	middle_data->user_taxi_dir_mask = 0x04;
	st->airport.MarkLayoutDirty();

	SetupAircraftPool();
	Aircraft *v = CreateAircraft(VehicleID(10));
	v->targetairport = st->index;
	v->tile = stand_a;

	SECTION("A route loaded without segments is classified against the current layout") {
		/* What the save/load handler leaves behind: tiles and validity, no segments. */
		v->taxi_path = std::make_unique<TaxiPath>();
		v->taxi_path->valid = true;
		v->taxi_path->tiles = {stand_a, middle, stand_b};

		RestoreModularAircraftPathSegments();

		REQUIRE(v->taxi_path != nullptr);
		REQUIRE(v->taxi_path->segments.size() == 3);
		CHECK(v->taxi_path->segments[0].type == TaxiSegmentType::FreeMove);
		CHECK(v->taxi_path->segments[1].type == TaxiSegmentType::OneWay);
		CHECK(v->taxi_path->segments[2].type == TaxiSegmentType::FreeMove);
	}

	SECTION("A route whose traversed prefix was demolished is kept") {
		/* Demolition only refuses tiles an aircraft is standing on, so a player can remove
		 * the start of a route the aircraft has already taxied past. Rejecting the whole
		 * route for that would drop it on a joining client while the server taxis on --
		 * an immediate desync. */
		v->tile = middle;
		v->taxi_path = std::make_unique<TaxiPath>();
		v->taxi_path->valid = true;
		v->taxi_path->tiles = {stand_a, middle, stand_b};
		v->taxi_path_index = 1;

		auto &tile_data = *st->airport.modular_tile_data;
		tile_data.erase(std::remove_if(tile_data.begin(), tile_data.end(),
				[&](const ModularAirportTileData &d) { return d.tile == stand_a; }), tile_data.end());
		st->airport.modular_tile_index_dirty = true;
		st->airport.MarkLayoutDirty();
		MakeClear(stand_a, ClearGround::Grass, 0); // What DoClearSquare leaves behind.
		REQUIRE_FALSE(IsTileType(stand_a, TileType::Station));

		RestoreModularAircraftPathSegments();

		REQUIRE(v->taxi_path != nullptr);
		REQUIRE(v->taxi_path->tiles.size() == 3);
		/* The demolished tile classifies as FreeMove, exactly as it does on the server. */
		REQUIRE(v->taxi_path->segments.size() == 3);
		CHECK(v->taxi_path->segments[0].type == TaxiSegmentType::FreeMove);
		CHECK(v->taxi_path->segments[1].type == TaxiSegmentType::OneWay);

		/* ...and the live refresh still reaches it. */
		v->taxi_path->segments.clear();
		RefreshModularAircraftPathSegments(st);
		CHECK(v->taxi_path->segments.size() == 3);
	}

	SECTION("A route with no airport under it is discarded") {
		/* Tiles far outside any station -- there is nothing to classify against. */
		v->taxi_path = std::make_unique<TaxiPath>();
		v->taxi_path->valid = true;
		v->taxi_path->tiles = {TileXY(40, 40), TileXY(40, 41)};

		RestoreModularAircraftPathSegments();

		CHECK(v->taxi_path == nullptr);
	}

	SECTION("The owning airport is read from the route, not from targetairport") {
		/* An aborted landing leaves a chain behind while order processing moves
		 * targetairport on, so the two disagree. The route is still this airport's. */
		v->targetairport = StationID::Invalid();
		v->landing_chain_path = std::make_unique<TaxiPath>();
		v->landing_chain_path->valid = true;
		v->landing_chain_path->tiles = {stand_a, middle, stand_b};

		RestoreModularAircraftPathSegments();

		REQUIRE(v->landing_chain_path != nullptr);
		REQUIRE(v->landing_chain_path->segments.size() == 3);
		CHECK(v->landing_chain_path->segments[1].type == TaxiSegmentType::OneWay);
	}
}

TEST_CASE("ModularAirportKeepSetHoldsHelicopterLandingChain")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* A helicopter descends straight onto its pad, so its landing chain starts at the
	 * touchdown tile instead of at a runway rollout point. That makes it the one landing
	 * route which never reaches MGT_ROLLOUT while still airborne, and therefore the case
	 * the keep-set's landing-chain condition has to be right about on its own. */
	const TileIndex pad = base + TileDiffXY(2, 2);
	const TileIndex apron = base + TileDiffXY(2, 3);
	const TileIndex stand = base + TileDiffXY(2, 4);
	AddModularTile(st, pad, APT_HELIPAD_2, 0);
	AddModularTile(st, apron, APT_APRON, 0);
	AddModularTile(st, stand, APT_STAND, 0);

	SetupAircraftPool();
	Aircraft *v = CreateAircraft(VehicleID(10));
	v->subtype = AIR_HELICOPTER;
	v->targetairport = st->index;

	TaxiPath chain = BuildTaxiPath(st, pad, stand, nullptr, false, GetGroundPathRestriction(v));
	REQUIRE(chain.valid);
	REQUIRE(chain.tiles.front() == pad);

	const auto keep_set_for = [&]() {
		std::vector<TileIndex> keep_set;
		BuildReservationKeepSet(v, st, keep_set);
		return keep_set;
	};

	SECTION("Kept while the helicopter is still descending onto the pad") {
		v->tile = TileIndex{}; // In air, as the modular movement code leaves it.
		v->modular_landing_tile = pad;
		v->landing_chain_path = std::make_unique<TaxiPath>(chain);

		const std::vector<TileIndex> keep_set = keep_set_for();
		for (TileIndex tile : chain.tiles) {
			CHECK(std::find(keep_set.begin(), keep_set.end(), tile) != keep_set.end());
		}
	}

	SECTION("Kept from touchdown until ground movement takes the chain over") {
		/* Touchdown clears modular_landing_tile and sets MGT_ROLLOUT in the same call,
		 * so this is the whole of the rest of the chain's life. */
		v->tile = pad;
		v->modular_landing_tile = INVALID_TILE;
		v->modular_ground_target = MGT_ROLLOUT;
		v->landing_chain_path = std::make_unique<TaxiPath>(chain);

		const std::vector<TileIndex> keep_set = keep_set_for();
		for (TileIndex tile : chain.tiles) {
			CHECK(std::find(keep_set.begin(), keep_set.end(), tile) != keep_set.end());
		}
	}

	SECTION("Not kept once the landing is over and the chain is only a leftover") {
		/* Parked, landing long finished. Retaining the route here pinned tiles the
		 * aircraft has no claim on, which is what the condition was added to stop. */
		v->tile = stand;
		v->modular_landing_tile = INVALID_TILE;
		v->modular_ground_target = MGT_TERMINAL;
		v->landing_chain_path = std::make_unique<TaxiPath>(chain);

		const std::vector<TileIndex> keep_set = keep_set_for();
		CHECK(std::find(keep_set.begin(), keep_set.end(), pad) == keep_set.end());
		CHECK(std::find(keep_set.begin(), keep_set.end(), apron) == keep_set.end());
	}
}

TEST_CASE("ModularAirportRolloutHoldingUsesReservedBuffer")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* Two ways off one rollout end, with the nearest stand *not* on the same route
	 * as the far queue tile:
	 *
	 *   runway (0,2)-(2,2), rolling out at (2,2)
	 *   near exit: (2,3) one-way queue -> (2,4) stand          <- cheapest service tile
	 *   far exit:  (3,2) one-way queue -> (4,2) apron -> (5,2) stand
	 *
	 * A landing admitted with no free stand reserves the runway plus one one-way
	 * queue tile, and which one it gets depends on where the admission horizon
	 * ended -- not on which stand is nearest. So the reserved buffer routinely sits
	 * off the route to the cheapest stand, as it does here. */
	AddLargeRunway(st, base + TileDiffXY(0, 2), 3, 0, RUF_DEFAULT);

	ModularAirportTileData *near_queue = AddModularTileWithData(st, base + TileDiffXY(2, 3), APT_APRON, 0);
	near_queue->one_way_taxi = true;
	near_queue->user_taxi_dir_mask = 0x04; // +Y, entered from the rollout end
	AddModularTile(st, base + TileDiffXY(2, 4), APT_STAND, 0);

	ModularAirportTileData *far_queue = AddModularTileWithData(st, base + TileDiffXY(3, 2), APT_APRON, 0);
	far_queue->one_way_taxi = true;
	far_queue->user_taxi_dir_mask = 0x02; // +X, entered from the rollout end
	AddModularTile(st, base + TileDiffXY(4, 2), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(5, 2), APT_STAND, 0);

	const TileIndex rollout = base + TileDiffXY(2, 2);
	const TileIndex near_stop = base + TileDiffXY(2, 3);
	const TileIndex near_stand = base + TileDiffXY(2, 4);
	const TileIndex far_buffer = base + TileDiffXY(3, 2);
	REQUIRE(IsModularSafeStopTile(st, far_buffer));

	SetupAircraftPool();
	Aircraft *v = CreateAircraft(VehicleID(10));
	v->targetairport = st->index;
	v->tile = rollout;

	/* The buffer this aircraft's landing was admitted against. */
	SetTaxiReservation(v, far_buffer);

	SECTION("Falls back to the reserved buffer when the nearest route is held") {
		Aircraft *blocker = CreateAircraft(VehicleID(11));
		blocker->targetairport = st->index;
		blocker->tile = near_stand;
		SetTaxiReservation(blocker, near_stop);
		SetTaxiReservation(blocker, near_stand);

		/* Regression: the search picks the single cheapest service tile and walks
		 * only that one route. With both of its safe stops held it used to give up
		 * outright, leaving the aircraft parked on the runway at landing speed with
		 * no goal -- while it owned a perfectly good one-way queue tile the other
		 * way. That produced `rollout fallback failed` immediately followed by
		 * `invalid ground state ... at speed`. */
		CHECK(FindModularRolloutHoldingTile(st, v, rollout) == far_buffer);
	}

	SECTION("Still prefers a clear stop on the route towards a stand") {
		/* Nothing is held, so the ordinary search wins and the aircraft keeps making
		 * progress towards parking instead of retreating onto its own buffer. */
		CHECK(FindModularRolloutHoldingTile(st, v, rollout) == near_stop);
	}

	SECTION("Falls back to the reserved buffer when no service tile is reachable") {
		/* An isolated runway + buffer with no reachable stand or hangar. */
		TileIndex iso_base = TileXY(25, 25);
		Station *iso_st = SetupModularAirport(iso_base, 10, 10);
		REQUIRE(iso_st != nullptr);
		AddLargeRunway(iso_st, iso_base + TileDiffXY(0, 2), 3, 0, RUF_DEFAULT);
		ModularAirportTileData *iso_queue = AddModularTileWithData(iso_st, iso_base + TileDiffXY(3, 2), APT_APRON, 0);
		iso_queue->one_way_taxi = true;
		iso_queue->user_taxi_dir_mask = 0x02; // +X

		Aircraft *iso_v = CreateAircraft(VehicleID(12));
		iso_v->targetairport = iso_st->index;
		iso_v->tile = iso_base + TileDiffXY(2, 2);
		SetTaxiReservation(iso_v, iso_base + TileDiffXY(3, 2));

		CHECK(FindModularRolloutHoldingTile(iso_st, iso_v, iso_base + TileDiffXY(2, 2)) == iso_base + TileDiffXY(3, 2));
	}
}

TEST_CASE("ModularAirportUnstackParking")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* An airport that has a helipad, so the stock parking rule refuses stands to
	 * helicopters everywhere except this unstacking path. `occupied` is where the
	 * arriving aircraft finds itself stacked; `free_stand` is the way out. */
	const TileIndex occupied = base + TileDiffXY(2, 1);
	const TileIndex free_stand = base + TileDiffXY(2, 2);
	const TileIndex pad = base + TileDiffXY(2, 3);
	AddModularTile(st, occupied, APT_STAND, 0);
	AddModularTile(st, free_stand, APT_STAND, 0);
	AddModularTile(st, pad, APT_HELIPAD_2, 0);
	REQUIRE(ModularAirportHasHelipad(st));

	/* Park a squatter on `occupied` so the arriving aircraft cannot simply stay. */
	auto squat = [&](VehicleID id, TileIndex tile, uint8_t subtype) {
		Aircraft *other = CreateAircraft(id);
		other->targetairport = st->index;
		other->subtype = subtype;
		other->tile = tile;
		SetTaxiReservation(other, tile);
	};

	auto arriving = [&](uint8_t subtype) -> Aircraft * {
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->subtype = subtype;
		v->tile = occupied;
		v->modular_ground_target = MGT_TERMINAL;
		return v;
	};

	SECTION("A helicopter on MGT_TERMINAL is unstacked onto a stand") {
		SetupAircraftPool();
		squat(VehicleID(11), occupied, AIR_AIRCRAFT);
		squat(VehicleID(12), pad, AIR_HELICOPTER);

		/* Regression: MGT_TERMINAL took the plain lookup, which refuses a stand to a
		 * helicopter wherever helipads exist. Nothing was then free, so the caller fell
		 * through and stacked two aircraft on one tile -- while HandleModularEndLanding
		 * and the helipad fallback both legitimately produce this exact state. */
		uint8_t target = MGT_NONE;
		CHECK(FindModularUnstackParkingTile(st, arriving(AIR_HELICOPTER), &target) == free_stand);
		CHECK(target == MGT_TERMINAL);
	}

	SECTION("A free helipad is preferred over a stand") {
		SetupAircraftPool();
		squat(VehicleID(11), occupied, AIR_AIRCRAFT);

		uint8_t target = MGT_NONE;
		CHECK(FindModularUnstackParkingTile(st, arriving(AIR_HELICOPTER), &target) == pad);
		CHECK(target == MGT_HELIPAD);
	}

	SECTION("A fixed-wing aircraft never gets a helipad") {
		SetupAircraftPool();
		squat(VehicleID(11), occupied, AIR_HELICOPTER);

		uint8_t target = MGT_NONE;
		CHECK(FindModularUnstackParkingTile(st, arriving(AIR_AIRCRAFT), &target) == free_stand);
		CHECK(target == MGT_TERMINAL);
	}

	SECTION("Nothing free yields INVALID_TILE and leaves the target alone") {
		SetupAircraftPool();
		squat(VehicleID(11), occupied, AIR_AIRCRAFT);
		squat(VehicleID(12), pad, AIR_HELICOPTER);
		squat(VehicleID(13), free_stand, AIR_AIRCRAFT);

		uint8_t target = MGT_NONE;
		CHECK(FindModularUnstackParkingTile(st, arriving(AIR_HELICOPTER), &target) == INVALID_TILE);
		CHECK(target == MGT_NONE);
	}
}

TEST_CASE("ModularAirportHeliServiceTile")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);

	/* A rooftop heliport in the corner with no taxiable neighbour, and a hangar
	 * reached over two apron tiles. `near_apron` touches the hangar and so is never
	 * a parking candidate (hangars count as buildings); `far_apron` is the one a
	 * helicopter may land on. The hangar faces +y, so its entrance is `near_apron`. */
	const TileIndex heliport = base + TileDiffXY(0, 0);
	const TileIndex hangar = base + TileDiffXY(5, 2);
	const TileIndex near_apron = base + TileDiffXY(5, 3);
	const TileIndex far_apron = base + TileDiffXY(5, 4);
	const TileIndex pad = base + TileDiffXY(5, 5);

	auto build = [&](bool with_heliport, bool with_hangar, bool with_connected_pad) {
		Station *st = SetupModularAirport(base, 10, 10);
		REQUIRE(st != nullptr);
		if (with_heliport) AddModularTile(st, heliport, APT_HELIPORT, 0);
		if (with_hangar) AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		AddModularTile(st, near_apron, APT_APRON, 0);
		AddModularTile(st, far_apron, APT_APRON, 0);
		if (with_connected_pad) AddModularTile(st, pad, APT_HELIPAD_2, 0);
		return st;
	};

	SECTION("A cut-off heliport yields a service tile that reaches the hangar") {
		Station *st = build(true, true, false);
		EnsureModularHeliTilesValid(st);

		/* Landing on the heliport for service is a trap: no ground path off it at
		 * all, so the helicopter lifts off and re-lands forever. */
		REQUIRE_FALSE(FindAirportGroundPath(st, heliport, hangar, nullptr).found);
		CHECK(st->airport.modular_heli_service_tile == far_apron);
		CHECK(FindAirportGroundPath(st, far_apron, hangar, nullptr).found);
	}

	SECTION("The choice is layout-pure: nearest apron wins, crossing cache untouched") {
		Station *st = build(true, true, false);
		/* Two more parkable aprons, further from the hangar, so the ranking has
		 * something to decide. Distances to the hangar at (5,2): far_apron 2, (5,5) 3,
		 * distant_apron 4. */
		const TileIndex distant_apron = base + TileDiffXY(5, 6);
		AddModularTile(st, base + TileDiffXY(5, 5), APT_APRON, 0);
		AddModularTile(st, distant_apron, APT_APRON, 0);

		ClearModularAirportCrossingPathCache();
		EnsureModularHeliTilesValid(st);
		REQUIRE(FindAirportGroundPath(st, distant_apron, hangar, nullptr).found);
		CHECK(st->airport.modular_heli_service_tile == far_apron);

		/* The probe must not write to the crossing cache. That cache is saved, synced
		 * state, and this computation runs lazily at a moment each client picks for
		 * itself -- so a probe that inserted keys would mutate shared state off a
		 * client-local schedule. FindAirportGroundPath writes by default; the fix is
		 * that this caller opts out. */
		ClearModularAirportCrossingPathCache();
		st->airport.MarkLayoutDirty();
		EnsureModularHeliTilesValid(st);
		CHECK(_modular_airport_crossing_required_path_cache.empty());

		/* And the answer must not depend on what the cache already learned. A key here
		 * sends that pair down the crossing pass, which reports a different cost for an
		 * unchanged layout -- ranking on cost would let the winner move. */
		const auto crossing_key = [](TileIndex start, TileIndex goal) {
			return (static_cast<uint64_t>(start.base()) << 32) | static_cast<uint64_t>(goal.base());
		};
		_modular_airport_crossing_required_path_cache.push_back(crossing_key(far_apron, hangar));
		NormalizeModularAirportCrossingPathCache();

		st->airport.MarkLayoutDirty();
		EnsureModularHeliTilesValid(st);
		CHECK(st->airport.modular_heli_service_tile == far_apron);

		ClearModularAirportCrossingPathCache();
	}

	SECTION("A helipad that reaches the hangar leaves the normal flow alone") {
		Station *st = build(true, true, true);
		REQUIRE(FindAirportGroundPath(st, pad, hangar, nullptr).found);
		EnsureModularHeliTilesValid(st);

		CHECK(st->airport.modular_heli_service_tile == INVALID_TILE);
	}

	SECTION("No hangar means there is nothing to route to") {
		Station *st = build(true, false, false);
		EnsureModularHeliTilesValid(st);

		CHECK(st->airport.modular_heli_service_tile == INVALID_TILE);
	}

	SECTION("Without helipads the ordinary computed heli tile already applies") {
		Station *st = build(false, true, false);
		EnsureModularHeliTilesValid(st);

		CHECK(st->airport.modular_heli_service_tile == INVALID_TILE);
		CHECK(st->airport.modular_heli_landing_tile != INVALID_TILE);
	}

	SECTION("A mixed layout keeps depot-bound helicopters off the cut-off pad") {
		/* One connected pad and one rooftop heliport. The heliport is the trap: a
		 * depot-bound helicopter that lands there can reach neither the hangar nor a
		 * runway, so it lifts off and picks it again -- forever. */
		Station *st = build(true, true, false);
		const TileIndex good_pad = base + TileDiffXY(5, 5);
		AddModularTile(st, good_pad, APT_HELIPAD_2, 0);

		EnsureModularHeliTilesValid(st);
		REQUIRE(FindAirportGroundPath(st, good_pad, hangar, nullptr).found);
		REQUIRE_FALSE(FindAirportGroundPath(st, heliport, hangar, nullptr).found);

		/* Some pad works, so no service tile is needed -- the filter carries this case. */
		CHECK(st->airport.modular_heli_service_tile == INVALID_TILE);
		CHECK(IsModularPadWithHangarAccess(st, good_pad));
		CHECK_FALSE(IsModularPadWithHangarAccess(st, heliport));

		SetupAircraftPool();
		Aircraft *heli = CreateAircraft(VehicleID(10));
		heli->targetairport = st->index;
		heli->subtype = AIR_HELICOPTER;
		heli->vehstatus.Set(VehState::Stopped); // keeps NeedsAutomaticServicing off the Company lookup
		/* Parked right over the heliport, so distance scoring prefers it outright. */
		heli->x_pos = TileX(heliport) * TILE_SIZE;
		heli->y_pos = TileY(heliport) * TILE_SIZE;

		/* An ordinary flight still uses the nearest pad, cut off or not -- it only has to
		 * park there, and the heliport is a legal parking spot. */
		CHECK(FindModularLandingTarget(st, heli) == heliport);

		/* Heading for the hangar, it must give up the near pad for the reachable one. */
		heli->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::Service);
		CHECK(FindModularLandingTarget(st, heli) == good_pad);
	}

	SECTION("Nothing reaches the hangar at all: still land, do not circle for good") {
		/* An isolated hangar, so neither a pad nor any parkable apron or stand can reach
		 * it -- both the reachable-pad set and the service tile come up empty. There is
		 * then nothing to filter down to, and filtering anyway would reject every pad and
		 * strand the helicopter in the air permanently. Landing is strictly better:
		 * arriving on a pad services it, which clears the condition that sent it looking
		 * for a hangar. Reachable because IsModularHeliParkableApron excludes anything
		 * next to a building and hangars are buildings, so a compact airport with no
		 * stands has no candidate at all. */
		Station *st = SetupModularAirport(base, 10, 10);
		REQUIRE(st != nullptr);
		const TileIndex lone_pad = base + TileDiffXY(2, 2);
		const TileIndex lone_hangar = base + TileDiffXY(8, 8);
		AddModularTile(st, lone_pad, APT_HELIPAD_2, 0);
		AddModularTile(st, lone_hangar, APT_DEPOT_SE, 0);

		EnsureModularHeliTilesValid(st);
		REQUIRE(st->airport.modular_hangar_reachable_pads.empty());
		REQUIRE(st->airport.modular_heli_service_tile == INVALID_TILE);

		SetupAircraftPool();
		Aircraft *heli = CreateAircraft(VehicleID(10));
		heli->targetairport = st->index;
		heli->subtype = AIR_HELICOPTER;
		heli->vehstatus.Set(VehState::Stopped);
		heli->x_pos = TileX(lone_pad) * TILE_SIZE;
		heli->y_pos = TileY(lone_pad) * TILE_SIZE;
		heli->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::Service);

		CHECK(FindModularLandingTarget(st, heli) == lone_pad);
	}

	SECTION("Every pad cut off falls back to the service tile") {
		/* Same as above but the connected pad is gone, so no pad qualifies and the
		 * apron fallback takes over. */
		Station *st = build(true, true, false);
		EnsureModularHeliTilesValid(st);

		CHECK(st->airport.modular_hangar_reachable_pads.empty());
		CHECK(st->airport.modular_heli_service_tile == far_apron);
	}

	SECTION("A depot-bound helicopter is sent to the service tile, not the heliport") {
		Station *st = build(true, true, false);
		SetupAircraftPool();

		Aircraft *heli = CreateAircraft(VehicleID(10));
		heli->targetairport = st->index;
		heli->subtype = AIR_HELICOPTER;
		heli->x_pos = TileX(heliport) * TILE_SIZE;
		heli->y_pos = TileY(heliport) * TILE_SIZE;
		/* Keeps NeedsAutomaticServicing() off the Company lookup this bare-shell
		 * aircraft has no owner for; the depot order below is what drives the test. */
		heli->vehstatus.Set(VehState::Stopped);

		/* Without a depot order the heliport is the only landing target, as before. */
		CHECK(FindModularLandingTarget(st, heli) == heliport);

		heli->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::Service);
		CHECK(FindModularLandingTarget(st, heli) == far_apron);
	}
}

TEST_CASE("ModularAirportHangarPresence")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);
	AirportSpec::ResetAirports();
	st->airport.type = AT_MODULAR;

	const TileIndex pad = base + TileDiffXY(2, 2);
	const TileIndex hangar = base + TileDiffXY(2, 3);
	AddModularTile(st, pad, APT_HELIPAD_2, 0);

	SECTION("A pad-only airport has no hangar") {
		CHECK_FALSE(st->airport.HasHangar());
	}

	SECTION("A hangar piece is what makes it true") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);

		CHECK(st->airport.HasHangar());
	}

	SECTION("Losing the last hangar takes effect at once") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		REQUIRE(st->airport.HasHangar());

		/* What the tile removal path does: drop the tile, then invalidate. The cache is
		 * layout-derived, so it must ride MarkLayoutDirty like the rest. */
		st->airport.modular_tile_data->pop_back();
		st->airport.MarkLayoutDirty();

		CHECK_FALSE(st->airport.HasHangar());
	}

	SECTION("An airport with no modular data at all has no hangar") {
		st->airport.modular_tile_data->clear();
		st->airport.MarkLayoutDirty();

		CHECK_FALSE(st->airport.HasHangar());
	}
}

TEST_CASE("ModularAirportWantsHangarNeedsOneToExist")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);
	AirportSpec::ResetAirports();
	st->airport.type = AT_MODULAR;

	const TileIndex pad = base + TileDiffXY(2, 2);
	const TileIndex hangar = base + TileDiffXY(2, 3);
	AddModularTile(st, pad, APT_HELIPAD_2, 0);

	SetupAircraftPool();
	Aircraft *heli = CreateAircraft(VehicleID(10));
	heli->subtype = AIR_HELICOPTER;
	heli->targetairport = st->index;
	heli->tile = pad;
	/* No type flag: what "Send aircraft to hangar" issues. */
	heli->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlags{});

	SECTION("A depot order does not aim at a hangar the airport has not got") {
		/* Wanting a hangar suppresses helipad and stand selection, so answering yes here
		 * is what strands the helicopter: it lands, refuses every parking spot, lifts off
		 * and picks the same airport again. */
		CHECK_FALSE(ModularAircraftWantsHangar(heli, st));
	}

	SECTION("The same order does aim at one that exists") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);

		CHECK(ModularAircraftWantsHangar(heli, st));
	}

	SECTION("With neither an order nor service due, a hangar is not wanted") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		heli->current_order.MakeDummy();
		/* NeedsServicing bails on a stopped vehicle before it looks up the company,
		 * which a bare-shell test aircraft does not have. */
		heli->vehstatus.Set(VehState::Stopped);

		CHECK_FALSE(ModularAircraftWantsHangar(heli, st));
	}
}

TEST_CASE("ModularAirportHelipadServicing")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	const TileIndex pad = base + TileDiffXY(2, 2);
	const TileIndex stand = base + TileDiffXY(2, 3);
	AddModularTile(st, pad, APT_HELIPAD_2, 0);
	AddModularTile(st, stand, APT_STAND, 0);

	_engine_pool.CleanPool();
	const EngineID eid = CreateAircraftEngine(EngineID(0), 0);
	Engine::Get(eid)->reliability = 0x7000;

	const bool saved_setting = _settings_game.order.serviceathelipad;

	/* An aircraft due for service: stale service date, a breakdown on the clock and
	 * reliability below the engine's. Servicing resets all three. */
	auto due_for_service = [&](TileIndex tile, uint8_t subtype) -> Aircraft * {
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->subtype = subtype;
		v->engine_type = eid;
		v->tile = tile;
		v->date_of_last_service = TimerGameEconomy::Date(0);
		v->breakdowns_since_last_service = 3;
		v->reliability = 0x1000;
		return v;
	};

	/* What the modular arrival path passes for `at_helipad`: the piece actually
	 * parked on, not the stock airport type's helipad count. */
	auto parked_on_helipad = [&](const Aircraft *v) {
		const ModularAirportTileData *d = st->airport.GetModularTileData(v->tile);
		return d != nullptr && IsModularHelipadPiece(d->piece_type);
	};

	SECTION("A helicopter parked on a modular helipad is serviced") {
		_settings_game.order.serviceathelipad = true;
		Aircraft *heli = due_for_service(pad, AIR_HELICOPTER);
		REQUIRE(parked_on_helipad(heli));

		MaybeServiceAircraftAtHelipad(heli, parked_on_helipad(heli));

		CHECK(heli->breakdowns_since_last_service == 0);
		CHECK(heli->reliability == 0x7000);
	}

	SECTION("A helicopter parked on a stand is not") {
		_settings_game.order.serviceathelipad = true;
		Aircraft *heli = due_for_service(stand, AIR_HELICOPTER);
		REQUIRE_FALSE(parked_on_helipad(heli));

		MaybeServiceAircraftAtHelipad(heli, parked_on_helipad(heli));

		CHECK(heli->breakdowns_since_last_service == 3);
		CHECK(heli->reliability == 0x1000);
	}

	SECTION("A fixed-wing aircraft is never serviced this way") {
		_settings_game.order.serviceathelipad = true;
		Aircraft *plane = due_for_service(pad, AIR_AIRCRAFT);

		MaybeServiceAircraftAtHelipad(plane, parked_on_helipad(plane));

		CHECK(plane->breakdowns_since_last_service == 3);
		CHECK(plane->reliability == 0x1000);
	}

	SECTION("The setting still switches it off") {
		_settings_game.order.serviceathelipad = false;
		Aircraft *heli = due_for_service(pad, AIR_HELICOPTER);

		MaybeServiceAircraftAtHelipad(heli, parked_on_helipad(heli));

		CHECK(heli->breakdowns_since_last_service == 3);
		CHECK(heli->reliability == 0x1000);
	}

	_settings_game.order.serviceathelipad = saved_setting;
}

TEST_CASE("ModularAirportHangarAccessors")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);
	AirportSpec::ResetAirports();
	st->airport.type = AT_MODULAR;

	SECTION("No hangar tiles means no hangars") {
		AddModularTile(st, base + TileDiffXY(2, 2), APT_APRON, 0);
		CHECK(st->airport.GetNumHangars() == 0);
	}

	SECTION("One hangar tile is one hangar, found at its own tile") {
		const TileIndex hangar = base + TileDiffXY(4, 3);
		AddModularTile(st, base + TileDiffXY(2, 2), APT_APRON, 0);
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);

		CHECK(st->airport.GetNumHangars() == 1);
		CHECK(st->airport.GetHangarTile(0) == hangar);
		CHECK(st->airport.GetHangarNum(hangar) == 0);
	}

	SECTION("Several hangars are numbered by ascending TileIndex, not build order") {
		/* Added deliberately out of order: modular_tile_data keeps build order, and
		 * hangar numbers reach saved orders and the script API, so they must not. */
		const TileIndex high = base + TileDiffXY(5, 5);
		const TileIndex low = base + TileDiffXY(1, 1);
		const TileIndex mid = base + TileDiffXY(3, 3);
		AddModularTile(st, high, APT_DEPOT_SE, 0);
		AddModularTile(st, low, APT_DEPOT_NE, 0);
		AddModularTile(st, mid, APT_SMALL_DEPOT_SE, 0);
		REQUIRE(low < mid);
		REQUIRE(mid < high);

		CHECK(st->airport.GetNumHangars() == 3);
		CHECK(st->airport.GetHangarTile(0) == low);
		CHECK(st->airport.GetHangarTile(1) == mid);
		CHECK(st->airport.GetHangarTile(2) == high);
		CHECK(st->airport.GetHangarNum(low) == 0);
		CHECK(st->airport.GetHangarNum(mid) == 1);
		CHECK(st->airport.GetHangarNum(high) == 2);

		/* Rebuilding the middle hangar moves it to the back of modular_tile_data.
		 * Its number must not move with it. */
		const size_t before = st->airport.modular_tile_data->size();
		std::erase_if(*st->airport.modular_tile_data,
			[mid](const ModularAirportTileData &d) { return d.tile == mid; });
		st->airport.modular_tile_index_dirty = true;
		st->airport.MarkLayoutDirty();
		AddModularTile(st, mid, APT_DEPOT_SE, 0);
		REQUIRE(st->airport.modular_tile_data->size() == before);
		REQUIRE(st->airport.modular_tile_data->back().tile == mid);

		CHECK(st->airport.GetHangarTile(1) == mid);
		CHECK(st->airport.GetHangarNum(mid) == 1);
		CHECK(st->airport.GetHangarNum(high) == 2);
	}

	SECTION("Exit direction comes from the piece, not the preset's layout rotation") {
		const TileIndex hangar = base + TileDiffXY(4, 3);

		/* Airport::GetHangarExitDirection used to run the preset's depot table through
		 * the preset's layout rotation. Pin it to the piece-derived answer the modular
		 * movement code has always used, so the two can no longer disagree. Each
		 * directional variant fixes its own hangar rotation regardless of the rotation
		 * stored on the tile; the suffixes are graphic-orientation labels, unrelated to
		 * the Direction enum the answer is expressed in (see coords.md). */
		for (uint8_t piece : {APT_DEPOT_SE, APT_DEPOT_SW, APT_DEPOT_NW, APT_DEPOT_NE,
				APT_SMALL_DEPOT_SE, APT_SMALL_DEPOT_SW, APT_SMALL_DEPOT_NW, APT_SMALL_DEPOT_NE}) {
			st->airport.modular_tile_data->clear();
			st->airport.modular_tile_index_dirty = true;
			st->airport.MarkLayoutDirty();
			AddModularTile(st, hangar, piece, 0);

			CHECK(st->airport.GetHangarExitDirection(hangar) == GetModularHangarExitDirection(st, hangar));
		}

		/* APT_DEPOT_SE is the generic piece the stored rotation still speaks for. At
		 * rotation 0 its door faces dy=+1, which is Direction::SE for the leaving aircraft. */
		st->airport.modular_tile_data->clear();
		st->airport.modular_tile_index_dirty = true;
		st->airport.MarkLayoutDirty();
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		CHECK(st->airport.GetHangarExitDirection(hangar) == Direction::SE);
	}

	SECTION("Rotating a hangar piece rotates its exit direction by the same amount") {
		const TileIndex hangar = base + TileDiffXY(4, 3);

		/* Deliberately not asserting that APT_DEPOT_SW exits Direction::SW: the suffixes are
		 * graphic-orientation labels and arguing from them is what got this wrong in
		 * the first place. This asserts only self-consistency, which holds whatever
		 * the labels mean -- turning the piece a quarter-turn must turn the door a
		 * quarter-turn, in the same direction, every time.
		 *
		 * A template placed with rotation != 0 runs its pieces through
		 * SwapBuildingPieceForRotation, so any disagreement here lands an aircraft in
		 * a hangar whose door the movement code believes faces somewhere it does not.
		 * The aircraft then never leaves: no error, and nothing in the airport log. */
		for (uint8_t start : {APT_DEPOT_SE, APT_SMALL_DEPOT_SE}) {
			st->airport.modular_tile_data->clear();
			st->airport.modular_tile_index_dirty = true;
			st->airport.MarkLayoutDirty();
			AddModularTile(st, hangar, start, 0);
			const Direction base_dir = GetModularHangarExitDirection(st, hangar);

			for (uint8_t r = 1; r < 4; r++) {
				uint8_t piece = start;
				SwapBuildingPieceForRotation(piece, r);

				st->airport.modular_tile_data->clear();
				st->airport.modular_tile_index_dirty = true;
				st->airport.MarkLayoutDirty();
				AddModularTile(st, hangar, piece, 0);

				/* One quarter-turn is two steps of the eight-way Direction enum. The
				 * sign follows from rotation 0's own mapping, so it is derived rather
				 * than assumed. */
				const Direction want = static_cast<Direction>((to_underlying(base_dir) + 8 - 2 * r) % 8);
				CHECK(GetModularHangarExitDirection(st, hangar) == want);
			}
		}
	}

	SECTION("A hangar's taxi opening is the tile its door faces") {
		/* Two answers about the same door: GetModularHangarExitDirection tells the
		 * aircraft which way to drive out, and CalculateAutoTaxiDirectionsForGfx
		 * tells the ground pathfinder which neighbour the hangar connects to. If
		 * they disagree the pathfinder cannot find a route from the hangar to any
		 * stand, FindFreeModularTerminal returns nothing, and the aircraft waits in
		 * the hangar forever -- silently, since waiting for a free stand is normal.
		 *
		 * Direction bit order is the pathfinder's own (see coords.md):
		 * 0 = (0,-1), 1 = (+1,0), 2 = (0,+1), 3 = (-1,0). */
		const TileIndex hangar = base + TileDiffXY(4, 3);
		for (uint8_t piece : {APT_DEPOT_SE, APT_DEPOT_NE, APT_DEPOT_NW, APT_DEPOT_SW,
				APT_SMALL_DEPOT_SE, APT_SMALL_DEPOT_NE, APT_SMALL_DEPOT_NW, APT_SMALL_DEPOT_SW}) {
			st->airport.modular_tile_data->clear();
			st->airport.modular_tile_index_dirty = true;
			st->airport.MarkLayoutDirty();
			AddModularTile(st, hangar, piece, 0);

			const Direction exit = GetModularHangarExitDirection(st, hangar);
			const uint8_t opening = CalculateAutoTaxiDirectionsForGfx(piece, 0);

			int want_bit = -1;
			switch (exit) {
				case Direction::SE: want_bit = 2; break; // (0, +1)
				case Direction::SW: want_bit = 1; break; // (+1, 0)
				case Direction::NW: want_bit = 0; break; // (0, -1)
				case Direction::NE: want_bit = 3; break; // (-1, 0)
				default: break;
			}
			REQUIRE(want_bit >= 0);
			CHECK(opening == (1 << want_bit));
		}
	}
}

TEST_CASE("ModularAirportAircraftCapability")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 20, 20);
	REQUIRE(st != nullptr);
	AirportSpec::ResetAirports();
	/* The modular spec deliberately clones the country FSM, whose broad flags are
	 * still unsuitable for capability decisions; those remain layout-derived. */
	st->airport.type = AT_MODULAR;
	REQUIRE(AirportSpec::Get(AT_MODULAR)->fsm->flags.Test(AirportFTAClass::Flag::Airplanes));

	SECTION("A pad-only layout takes helicopters and refuses planes") {
		AddModularTile(st, base + TileDiffXY(2, 2), APT_HELIPAD_2, 0);
		AddModularTile(st, base + TileDiffXY(2, 3), APT_APRON, 0);

		CHECK_FALSE(ModularAirportAcceptsPlanes(st));
		CHECK(ModularAirportAcceptsHelicopters(st));
		CHECK(GetModularAirportNewGRFType(st) == ATP_TTDP_HELIPORT);
	}

	SECTION("A runway layout takes both") {
		AddLargeRunway(st, base + TileDiffXY(1, 1), 6, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW);
		AddModularTile(st, base + TileDiffXY(1, 3), APT_APRON, 0);

		CHECK(ModularAirportAcceptsPlanes(st));
		/* No helipad, but the heli-tile machinery finds somewhere to put one down. */
		CHECK(ModularAirportAcceptsHelicopters(st));
		CHECK(GetModularAirportNewGRFType(st) == ATP_TTDP_SMALL);
	}

	SECTION("A mixed layout takes both") {
		AddLargeRunway(st, base + TileDiffXY(1, 1), 6, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW);
		AddModularTile(st, base + TileDiffXY(1, 3), APT_APRON, 0);
		AddModularTile(st, base + TileDiffXY(2, 3), APT_HELIPAD_2, 0);

		CHECK(ModularAirportAcceptsPlanes(st));
		CHECK(ModularAirportAcceptsHelicopters(st));
	}

	SECTION("A runway a plane cannot leave from is not enough") {
		/* Landing but no takeoff: stranding the plane is worse than refusing it. */
		AddLargeRunway(st, base + TileDiffXY(1, 1), 6, 0, RUF_LANDING | RUF_DIR_LOW);
		AddModularTile(st, base + TileDiffXY(1, 3), APT_APRON, 0);

		CHECK_FALSE(ModularAirportAcceptsPlanes(st));
	}

	SECTION("Landing and takeoff may live on different runways") {
		AddLargeRunway(st, base + TileDiffXY(1, 1), 6, 0, RUF_LANDING | RUF_DIR_LOW);
		AddLargeRunway(st, base + TileDiffXY(1, 5), 6, 0, RUF_TAKEOFF | RUF_DIR_LOW);

		CHECK(ModularAirportAcceptsPlanes(st));
	}

	SECTION("A short runway still counts -- length is a separate question") {
		AddLargeRunway(st, base + TileDiffXY(1, 1), 3, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW);

		CHECK(ModularAirportAcceptsPlanes(st));
		CHECK_FALSE(ModularAirportSupportsLargeAircraft(st));
	}

	SECTION("The answer follows the runway flags") {
		AddLargeRunway(st, base + TileDiffXY(1, 1), 6, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW);
		REQUIRE(ModularAirportAcceptsPlanes(st));

		for (ModularAirportTileData &d : *st->airport.modular_tile_data) d.runway_flags = 0;
		st->airport.MarkLayoutDirty();

		CHECK_FALSE(ModularAirportAcceptsPlanes(st));
	}
}

TEST_CASE("ModularAirportNearestHangarRespectsHelicopterCapability")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 12, 12);
	REQUIRE(st != nullptr);
	AddModularTile(st, base + TileDiffXY(1, 1), APT_DEPOT_SE, 0);
	REQUIRE(st->airport.HasHangar());
	REQUIRE_FALSE(ModularAirportAcceptsHelicopters(st));

	_engine_pool.CleanPool();
	const EngineID helicopter_engine = CreateAircraftEngine(EngineID(0), 0);
	SetupAircraftPool();
	Aircraft *heli = CreateAircraft(VehicleID(0));
	heli->subtype = AIR_HELICOPTER;
	heli->engine_type = helicopter_engine;
	heli->owner = OWNER_NONE;
	heli->targetairport = StationID::Invalid();
	heli->x_pos = TileX(base) * TILE_SIZE;
	heli->y_pos = TileY(base) * TILE_SIZE;

	CHECK_FALSE(heli->FindClosestDepot().found);

	const TileIndex landing_tile = base + TileDiffXY(8, 8);
	AddModularTile(st, landing_tile, APT_APRON, 0);
	REQUIRE(ModularAirportAcceptsHelicopters(st));
	const ClosestDepot depot = heli->FindClosestDepot();
	CHECK(depot.found);
	CHECK(depot.location == st->xy);
}

TEST_CASE("ModularAirportTakeoffRetargetsUnreachableRunway")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* Prunfingbridge Woods shape: two parallel runways whose only connection is a
	 * pair of stands, with a hangar opening onto one of them.
	 *   y=0  runway A (x 0..4)
	 *   y=1  .  HANGAR APRON
	 *   y=2  .  STAND  STAND   <- the only link between the halves
	 *   y=3  .  APRON  APRON  APRON
	 *   y=4  runway B (x 0..4) */
	AddLargeRunway(st, base + TileDiffXY(0, 0), 5, 0, RUF_DEFAULT);
	AddModularTile(st, base + TileDiffXY(1, 1), APT_DEPOT_SE, 0);
	AddModularTile(st, base + TileDiffXY(2, 1), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(1, 2), APT_STAND, 0);
	AddModularTile(st, base + TileDiffXY(2, 2), APT_STAND, 0);
	AddModularTile(st, base + TileDiffXY(1, 3), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(2, 3), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(3, 3), APT_APRON, 0);
	AddLargeRunway(st, base + TileDiffXY(0, 4), 5, 0, RUF_DEFAULT);

	const TileIndex own_stand = base + TileDiffXY(1, 2);
	const TileIndex link_stand = base + TileDiffXY(2, 2);
	const TileIndex runway_a_end = base + TileDiffXY(4, 0);

	auto on_runway_b = [&](TileIndex tile) {
		return IsValidTile(tile) && TileY(tile) == TileY(base) + 4;
	};

	/* A prop keeps the runway-class rule out of the way of what is under test here. */
	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);

	SECTION("A takeoff end cut off after selection is replaced by a reachable one") {
		SetupAircraftPool();
		Aircraft *blocker = CreateAircraft(VehicleID(11));
		blocker->targetairport = st->index;
		blocker->engine_type = prop_engine;
		blocker->tile = link_stand;
		SetTaxiReservation(blocker, link_stand);

		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->engine_type = prop_engine;
		v->tile = own_stand;
		v->modular_ground_target = MGT_RUNWAY_TAKEOFF;
		v->modular_takeoff_tile = runway_a_end;
		v->ground_path_goal = runway_a_end;

		/* Runway A was a valid pick when it was made; the blocker has since taken the
		 * only tile connecting the two halves. */
		REQUIRE_FALSE(FindAirportGroundPath(st, own_stand, runway_a_end, v, true, false).found);

		CHECK(TryRetargetModularGroundGoal(v, st));
		CHECK(on_runway_b(v->ground_path_goal));
		CHECK(v->modular_takeoff_tile == v->ground_path_goal);
	}

	SECTION("A still-reachable takeoff end is left alone") {
		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(10));
		v->targetairport = st->index;
		v->engine_type = prop_engine;
		v->tile = own_stand;
		v->modular_ground_target = MGT_RUNWAY_TAKEOFF;

		const TileIndex chosen = FindModularRunwayTileForTakeoff(st, v);
		REQUIRE(chosen != INVALID_TILE);
		v->modular_takeoff_tile = chosen;
		v->ground_path_goal = chosen;

		/* Nothing about the layout changed, so re-deciding must not churn the goal. */
		CHECK_FALSE(TryRetargetModularGroundGoal(v, st));
		CHECK(v->ground_path_goal == chosen);
		CHECK(v->modular_takeoff_tile == chosen);
	}
}

TEST_CASE("ModularAirportDepotOrderOverridesLatchedDeparture")
{
	Map::Allocate(64, 64);
	TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 10, 10);
	REQUIRE(st != nullptr);

	/* Bindhattan shape: a single-file stand row whose east end is the only way into the
	 * hangar and whose west end is the only way to the runway. Two aircraft heading
	 * opposite ways along it cannot pass, so a depot order from the player is the only
	 * thing that can resolve the jam -- and it only can if it is allowed to override a
	 * departure the aircraft has already settled on.
	 *   y=0  runway (x 0..4)
	 *   y=1  APRON                             HANGAR
	 *   y=2  APRON  STAND  STAND  STAND  APRON        */
	AddLargeRunway(st, base + TileDiffXY(0, 0), 5, 0, RUF_DEFAULT);
	AddModularTile(st, base + TileDiffXY(0, 1), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(0, 2), APT_APRON, 0);
	AddModularTile(st, base + TileDiffXY(1, 2), APT_STAND, 0);
	AddModularTile(st, base + TileDiffXY(2, 2), APT_STAND, 0);
	AddModularTile(st, base + TileDiffXY(3, 2), APT_STAND, 0);
	AddModularTile(st, base + TileDiffXY(4, 2), APT_APRON, 0);

	const TileIndex own_stand = base + TileDiffXY(2, 2);
	const TileIndex hangar = base + TileDiffXY(4, 1);
	const TileIndex runway_end = base + TileDiffXY(4, 0);

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);

	/* Parked at a stand with a takeoff already latched, exactly as HandleModularTerminal
	 * leaves an aircraft that decided to depart before the order arrived. */
	auto departing_aircraft = [&]() {
		SetupAircraftPool();
		/* The probe is staggered by vehicle index over a 64-tick cycle; index 0 at counter
		 * 0 is on-cycle, so the refusals below fail for their own reason, not the cadence. */
		TimerGameTick::counter = 0;
		Aircraft *v = CreateAircraft(VehicleID(0));
		v->targetairport = st->index;
		v->engine_type = prop_engine;
		v->tile = own_stand;
		v->x_pos = TileX(own_stand) * TILE_SIZE + TILE_SIZE / 2;
		v->y_pos = TileY(own_stand) * TILE_SIZE + TILE_SIZE / 2;
		v->modular_ground_target = MGT_RUNWAY_TAKEOFF;
		v->modular_takeoff_tile = runway_end;
		v->ground_path_goal = runway_end;
		return v;
	};

	SECTION("A depot order for this airport overrides the latched takeoff") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::PartOfOrders);

		CHECK(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_HANGAR);
		CHECK(v->ground_path_goal == hangar);
		CHECK(v->modular_takeoff_tile == INVALID_TILE);
	}

	SECTION("A depot order naming another airport still departs") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToDepot(StationID(1), OrderDepotTypeFlag::PartOfOrders);

		CHECK_FALSE(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_RUNWAY_TAKEOFF);
		CHECK(v->ground_path_goal == runway_end);
	}

	SECTION("Without a depot order the departure stands") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToStation(st->index);

		CHECK_FALSE(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_RUNWAY_TAKEOFF);
	}

	SECTION("A jammed aircraft still carrying taxi speed is retargeted") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::PartOfOrders);
		/* Modular ground movement never zeroes cur_speed when an aircraft stops: a blocked
		 * one returns before UpdateAircraftSpeed is reached, so it keeps taxi speed for as
		 * long as it waits. Aircraft jammed for thousands of ticks were observed at 200.
		 * Reading that as "in motion" would refuse exactly the aircraft this exists for. */
		v->cur_speed = 200;

		CHECK(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_HANGAR);
		CHECK(v->ground_path_goal == hangar);
	}

	SECTION("An aircraft taxiing out of a hangar is retargeted") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::PartOfOrders);
		/* HandleModularHangar latches the departure without changing state, and nothing
		 * changes it again before the runway, so state stays HANGAR across the whole taxi
		 * out. Only being hidden means still parked inside. */
		v->state = HANGAR;

		CHECK(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_HANGAR);
	}

	SECTION("An aircraft still inside the hangar is left alone") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::PartOfOrders);
		v->state = HANGAR;
		v->vehstatus.Set(VehState::Hidden);

		CHECK_FALSE(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_RUNWAY_TAKEOFF);
	}

	SECTION("The pathfinder probe is paced") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::PartOfOrders);
		/* Off-cycle: an aircraft whose hangar never becomes reachable stays eligible
		 * forever, so the A* behind this must not run on every tick. */
		TimerGameTick::counter = 1;

		CHECK_FALSE(MaybeSwitchModularDepartureToHangar(v, st));
		TimerGameTick::counter = 64;
		CHECK(MaybeSwitchModularDepartureToHangar(v, st));
	}

	SECTION("An aircraft stopped between two tiles is never retargeted") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::PartOfOrders);
		/* Aircraft::tile still reports the stand it left, but the aircraft is half a tile
		 * past it, so the stand's safe-stop status says nothing about where it is. */
		v->x_pos += TILE_SIZE / 2;

		CHECK_FALSE(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_RUNWAY_TAKEOFF);
	}

	SECTION("A terminal target is left to the arrival handler") {
		AddModularTile(st, hangar, APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->modular_ground_target = MGT_TERMINAL;
		v->ground_path_goal = base + TileDiffXY(3, 2);
		v->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::PartOfOrders);

		/* Terminal targets are cleared on arrival, so they re-read the order by
		 * themselves and must not be churned part-way there. */
		CHECK_FALSE(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_TERMINAL);
	}

	SECTION("An airport with no hangar keeps departing") {
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::PartOfOrders);

		/* Nothing to switch to. Clearing the target here would let the departure ladder
		 * re-latch takeoff on the next tick, churning the taxi path forever. */
		REQUIRE_FALSE(st->airport.HasHangar());
		CHECK_FALSE(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_RUNWAY_TAKEOFF);
		CHECK(v->ground_path_goal == runway_end);
	}

	SECTION("A hangar with no ground route to it keeps departing") {
		/* Hangar walled off from the stand row: the aircraft cannot taxi to it, so the
		 * departure is still the only way it can leave. */
		AddModularTile(st, base + TileDiffXY(8, 8), APT_DEPOT_SE, 0);
		Aircraft *v = departing_aircraft();
		v->current_order.MakeGoToDepot(st->index, OrderDepotTypeFlag::PartOfOrders);

		REQUIRE(st->airport.HasHangar());
		CHECK_FALSE(MaybeSwitchModularDepartureToHangar(v, st));
		CHECK(v->modular_ground_target == MGT_RUNWAY_TAKEOFF);
	}
}

TEST_CASE("ModularAirportTemplatePlacementWireRoundTrip")
{
	/* Placement tile fields are bit-packed to keep a full-size layout inside one
	 * command payload. A field that did not survive the round trip would make a
	 * network client build a different airport than the server. */
	SECTION("every field survives the round trip")
	{
		ModularTemplatePlacementTile src{};
		src.dx = 63;
		src.dy = 42;
		src.piece_type = APT_MODULAR_CAR_PARK;
		src.rotation = 3;
		src.runway_flags = RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH;
		src.one_way_taxi = true;
		src.user_taxi_dir_mask = 0x0A;
		src.edge_block_mask = 0x05;

		std::vector<uint8_t> buffer;
		EndianBufferWriter writer(buffer);
		writer << src;

		ModularTemplatePlacementTile dst{};
		EndianBufferReader reader(buffer);
		reader >> dst;

		CHECK(buffer.size() == 6);
		CHECK(dst.dx == src.dx);
		CHECK(dst.dy == src.dy);
		CHECK(dst.piece_type == src.piece_type);
		CHECK(dst.rotation == src.rotation);
		CHECK(dst.runway_flags == src.runway_flags);
		CHECK(dst.one_way_taxi == src.one_way_taxi);
		CHECK(dst.user_taxi_dir_mask == src.user_taxi_dir_mask);
		CHECK(dst.edge_block_mask == src.edge_block_mask);
	}

	SECTION("packed fields do not bleed into each other")
	{
		/* Set each packed field to its maximum in turn and check the others stay clear. */
		for (int field = 0; field < 5; field++) {
			ModularTemplatePlacementTile src{};
			src.rotation = (field == 0) ? 3 : 0;
			src.runway_flags = (field == 1) ? 0x0F : 0;
			src.one_way_taxi = (field == 2);
			src.user_taxi_dir_mask = (field == 3) ? 0x0F : 0;
			src.edge_block_mask = (field == 4) ? 0x0F : 0;

			std::vector<uint8_t> buffer;
			EndianBufferWriter writer(buffer);
			writer << src;

			ModularTemplatePlacementTile dst{};
			EndianBufferReader reader(buffer);
			reader >> dst;

			CHECK(dst.rotation == src.rotation);
			CHECK(dst.runway_flags == src.runway_flags);
			CHECK(dst.one_way_taxi == src.one_way_taxi);
			CHECK(dst.user_taxi_dir_mask == src.user_taxi_dir_mask);
			CHECK(dst.edge_block_mask == src.edge_block_mask);
		}
	}

	SECTION("a full-size layout fits in one command payload")
	{
		ModularTemplatePlacementData data;
		data.width = 64;
		data.height = 64;
		data.rotation = 0;
		data.is_drag_build = true;
		for (uint16_t i = 0; i < MAX_TEMPLATE_TILES; i++) {
			ModularTemplatePlacementTile t{};
			t.dx = static_cast<uint8_t>(i % 64);
			t.dy = static_cast<uint8_t>(i / 64);
			t.piece_type = APT_APRON;
			data.tiles.push_back(t);
		}
		REQUIRE(data.tiles.size() == 64 * 64);

		std::vector<uint8_t> buffer;
		EndianBufferWriter writer(buffer);
		writer << data;

		CHECK(buffer.size() <= MAX_COMMAND_PAYLOAD_SIZE);

		ModularTemplatePlacementData back;
		EndianBufferReader reader(buffer);
		reader >> back;
		REQUIRE(back.tiles.size() == data.tiles.size());
		CHECK(back.width == data.width);
		CHECK(back.height == data.height);
		CHECK(back.is_drag_build == data.is_drag_build);
		CHECK(back.tiles.back().dx == data.tiles.back().dx);
		CHECK(back.tiles.back().dy == data.tiles.back().dy);
	}
}

TEST_CASE("ModularAirportRebuiltInPlaceKeepsItsStation")
{
	MockEnvironment::Instance();
	static LanguageMetadata test_language;
	const std::filesystem::path language_file = std::filesystem::exists("build/lang/english.lng") ?
			"build/lang/english.lng" : "lang/english.lng";
	test_language.file = std::filesystem::absolute(language_file);
	REQUIRE(ReadLanguagePack(&test_language));

	const CompanyID saved_company = _current_company;
	const bool saved_distant_join = _settings_game.station.distant_join_stations;
	const bool saved_never_expire = _settings_game.station.never_expire_airports;
	const uint8_t saved_station_spread = _settings_game.station.station_spread;
	const bool saved_noise = _settings_game.economy.station_noise_level;
	const uint8_t saved_tolerance = _settings_game.difficulty.town_council_tolerance;
	const TimerGameCalendar::Year saved_year = TimerGameCalendar::year;

	_settings_game.station.distant_join_stations = true;
	_settings_game.station.never_expire_airports = true;
	_settings_game.station.station_spread = 64;
	_settings_game.economy.station_noise_level = false;
	_settings_game.difficulty.town_council_tolerance = TOWN_COUNCIL_PERMISSIVE;
	TimerGameCalendar::year = TimerGameCalendar::Year{2100};

	/* Demolishing an airport leaves its station behind with a grey sign, and rebuilding on
	 * the same ground is meant to pick it back up -- keeping the name, the index and every
	 * order that names it. */
	auto run = [](uint16_t w, uint16_t h, bool distant_join) {
		CAPTURE(w, h, distant_join);
		_settings_game.station.distant_join_stations = distant_join;
		Map::Allocate(64, 64);
		_station_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildViewportKdtree();
		AirportSpec::ResetAirports();

		Company *company = Company::CreateAtIndex(CompanyID(0));
		REQUIRE(company != nullptr);
		company->money = INT64_MAX;
		company->clear_limit = UINT32_MAX;
		_current_company = company->index;

		Town *town = Town::CreateAtIndex(TownID(0), TileXY(32, 32));
		REQUIRE(town != nullptr);
		town->cache.population = 10000;
		RebuildTownKdtree();

		ModularTemplatePlacementData data;
		data.width = w;
		data.height = h;
		data.rotation = 0;
		for (uint16_t dy = 0; dy < h; dy++) {
			for (uint16_t dx = 0; dx < w; dx++) {
				ModularTemplatePlacementTile t{};
				t.dx = static_cast<uint8_t>(dx);
				t.dy = static_cast<uint8_t>(dy);
				t.piece_type = APT_APRON;
				t.user_taxi_dir_mask = 0x0F;
				data.tiles.push_back(t);
			}
		}

		const TileIndex base = TileXY(4, 4);
		/* StationID::Invalid() is what a plain (non-ctrl) click passes: join whatever is
		 * adjacent, and reuse a nearby deleted station. NEW_STATION would mean the
		 * opposite -- the player explicitly asked for a separate station. */
		CommandCost built = CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, base, StationID::Invalid(), false, data);
		CAPTURE(built.GetErrorMessage(), built.GetExtraErrorMessage());
		REQUIRE(built.Succeeded());

		Station *st = Station::GetByTile(base);
		REQUIRE(st != nullptr);
		const StationID old_id = st->index;
		st->name = "Testport";

		/* Demolish the whole thing, tile by tile in map order -- what a dragged clear does. */
		for (uint16_t dy = 0; dy < h; dy++) {
			for (uint16_t dx = 0; dx < w; dx++) {
				REQUIRE(RemoveModularAirportTile(TileAddXY(base, dx, dy), DoCommandFlag::Execute).Succeeded());
			}
		}
		REQUIRE(Station::IsValidID(old_id));
		REQUIRE(!Station::Get(old_id)->IsInUse());

		CommandCost rebuilt = CmdPlaceModularAirportTemplate(DoCommandFlag::Execute, base, StationID::Invalid(), false, data);
		CAPTURE(rebuilt.GetErrorMessage(), rebuilt.GetExtraErrorMessage());
		REQUIRE(rebuilt.Succeeded());

		Station *st2 = Station::GetByTile(base);
		REQUIRE(st2 != nullptr);
		CHECK(st2->index == old_id);
		CHECK(st2->name == "Testport");
	};

	SECTION("small airport") { run(3, 3, true); }
	SECTION("airport wider than the reuse radius") { run(8, 6, true); }
	/* Without distant join the placement has to grow outwards from a seed tile, and a
	 * station being taken back over has no tiles to grow from. */
	SECTION("small airport, no distant join") { run(3, 3, false); }
	SECTION("wide airport, no distant join") { run(8, 6, false); }

	_current_company = saved_company;
	_settings_game.station.distant_join_stations = saved_distant_join;
	_settings_game.station.never_expire_airports = saved_never_expire;
	_settings_game.station.station_spread = saved_station_spread;
	_settings_game.economy.station_noise_level = saved_noise;
	_settings_game.difficulty.town_council_tolerance = saved_tolerance;
	TimerGameCalendar::year = saved_year;

	_station_pool.CleanPool();
	_town_pool.CleanPool();
	_company_pool.CleanPool();
	RebuildStationKdtree();
	RebuildTownKdtree();
	RebuildViewportKdtree();
}

/* Aircraft with the shadow SetAircraftPosition expects, for tests that move one. */
static Aircraft *CreateAircraftWithShadow(VehicleID index, VehicleID shadow_index)
{
	Aircraft *v = CreateAircraft(index);
	Aircraft *u = Aircraft::CreateAtIndex(shadow_index);
	u->subtype = AIR_SHADOW;
	u->vehstatus.Set(VehState::Shadow);
	v->SetNext(u);
	return v;
}

/* Put a bare-shell aircraft on the centre of a tile at taxi speed. */
static void PlaceAircraftOnTile(Aircraft *v, TileIndex tile, Direction direction)
{
	v->tile = tile;
	v->x_pos = TileX(tile) * TILE_SIZE + TILE_SIZE / 2;
	v->y_pos = TileY(tile) * TILE_SIZE + TILE_SIZE / 2;
	v->z_pos = GetTileMaxPixelZ(tile);
	v->direction = direction;
	v->cur_speed = 50 * _settings_game.vehicle.plane_speed;
}

/* What RemoveModularAirportTile leaves behind for one tile, without the command's
 * ownership and cost machinery. */
static void DemolishModularTile(Station *st, TileIndex tile)
{
	std::erase_if(*st->airport.modular_tile_data, [&](const ModularAirportTileData &d) { return d.tile == tile; });
	st->airport.modular_tile_index_dirty = true;
	st->airport.MarkLayoutDirty();
	MakeClear(tile, ClearGround::Grass, 0);
	RefreshModularAircraftPathSegments(st);
}

/*
 * A stored route is a layout-derived cache the reservation contract cannot police: a
 * tile demolished ahead of an aircraft is neither reserved nor occupied, so without
 * these guards the aircraft drove onto the grass and could never move again.
 */
TEST_CASE("ModularAirportLayoutEditDropsBrokenRoutes")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 8, 5);
	REQUIRE(st != nullptr);

	const uint8_t saved_plane_speed = _settings_game.vehicle.plane_speed;
	_settings_game.vehicle.plane_speed = 1;

	/* Row 1: APRON(0,1) APRON(1,1) APRON(2,1) STAND(3,1) -- the direct route.
	 * Row 2:            APRON(1,2) APRON(2,2) APRON(3,2) -- the detour. */
	for (uint x = 0; x < 3; x++) AddModularTile(st, base + TileDiffXY(x, 1), APT_APRON);
	for (uint x = 1; x < 4; x++) AddModularTile(st, base + TileDiffXY(x, 2), APT_APRON);
	const TileIndex start = base + TileDiffXY(0, 1);
	const TileIndex second = base + TileDiffXY(1, 1);
	const TileIndex removed = base + TileDiffXY(2, 1);
	const TileIndex goal = base + TileDiffXY(3, 1);
	AddModularTile(st, goal, APT_STAND);

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);

	SetupAircraftPool();
	Aircraft *v = CreateAircraftWithShadow(VehicleID(10), VehicleID(11));
	v->engine_type = prop_engine;
	v->Next()->engine_type = prop_engine;
	v->targetairport = st->index;
	v->state = TERM1;
	PlaceAircraftOnTile(v, start, Direction::SW);
	v->ground_path_goal = goal;
	v->modular_ground_target = MGT_TERMINAL;

	auto step_until = [&](auto &&done) {
		for (int i = 0; i < 5000 && !done(); i++) {
			AirportMoveModular(v, st);
			REQUIRE(st->TileBelongsToAirport(v->tile));
		}
		return done();
	};

	SECTION("Demolishing a tile ahead drops the route and the aircraft takes the detour") {
		REQUIRE(step_until([&]() { return v->tile == second; }));
		REQUIRE(v->taxi_path != nullptr);
		CHECK(std::find(v->taxi_path->tiles.begin(), v->taxi_path->tiles.end(), removed) != v->taxi_path->tiles.end());

		DemolishModularTile(st, removed);
		CHECK(v->taxi_path == nullptr);

		REQUIRE(step_until([&]() { return v->tile == goal; }));
		CHECK(v->modular_ground_target == MGT_NONE);
	}

	SECTION("A route the layout still supports keeps its reservations and its segments") {
		REQUIRE(step_until([&]() { return v->tile == second; }));
		REQUIRE(v->taxi_path != nullptr);
		const size_t reserved_before = v->taxi_reserved_tiles.size();

		/* An edit elsewhere on the airport touches nothing this route uses. */
		DemolishModularTile(st, base + TileDiffXY(1, 2));
		REQUIRE(v->taxi_path != nullptr);
		CHECK_FALSE(v->taxi_path->segments.empty());
		CHECK(v->taxi_reserved_tiles.size() == reserved_before);
	}

	SECTION("A fence across the route drops it too") {
		REQUIRE(step_until([&]() { return v->tile == second; }));
		REQUIRE(v->taxi_path != nullptr);

		st->airport.GetModularTileData(second)->edge_block_mask |= 0x02;  // +X edge
		st->airport.GetModularTileData(removed)->edge_block_mask |= 0x08; // its -X edge
		st->airport.MarkLayoutDirty();
		RefreshModularAircraftPathSegments(st);
		CHECK(v->taxi_path == nullptr);

		REQUIRE(step_until([&]() { return v->tile == goal; }));
	}

	SECTION("A landing chain through a demolished tile is dropped, one beside it is kept") {
		v->landing_chain_path = std::make_unique<TaxiPath>(BuildTaxiPath(st, start, goal, nullptr, false, GroundPathRestriction::FixedWing));
		REQUIRE(v->landing_chain_path->valid);
		DemolishModularTile(st, base + TileDiffXY(1, 2));
		REQUIRE(v->landing_chain_path != nullptr);
		DemolishModularTile(st, removed);
		CHECK(v->landing_chain_path == nullptr);
	}

	SECTION("The movement loop refuses to step onto a tile the layout lost even without the edit hook") {
		REQUIRE(step_until([&]() { return v->tile == second; }));
		REQUIRE(v->taxi_path != nullptr);

		/* No RefreshModularAircraftPathSegments: the path is left pointing through the gap. */
		std::erase_if(*st->airport.modular_tile_data, [&](const ModularAirportTileData &d) { return d.tile == removed; });
		st->airport.modular_tile_index_dirty = true;
		st->airport.MarkLayoutDirty();
		MakeClear(removed, ClearGround::Grass, 0);

		REQUIRE(step_until([&]() { return v->tile == goal; }));
	}

	SECTION("An aircraft already off the airport goes to a hangar, or leaves") {
		const TileIndex outside = TileXY(30, 30);
		PlaceAircraftOnTile(v, outside, Direction::SW);
		REQUIRE_FALSE(st->TileBelongsToAirport(outside));

		SECTION("no hangar: it lifts off") {
			CHECK(AirportMoveModular(v, st));
			CHECK(v->state == FLYING);
			CHECK(v->ground_path_goal == INVALID_TILE);
			CHECK(v->modular_ground_target == MGT_NONE);
			CHECK(v->taxi_path == nullptr);
		}

		SECTION("a hangar exists: it is put there") {
			const TileIndex hangar = base + TileDiffXY(5, 3);
			AddModularTile(st, hangar, APT_DEPOT_SE);
			CHECK(AirportMoveModular(v, st));
			CHECK(v->state == HANGAR);
			CHECK(v->tile == hangar);
			CHECK(v->ground_path_goal == INVALID_TILE);
		}
	}

	_settings_game.vehicle.plane_speed = saved_plane_speed;
}

/*
 * The takeoff roll follows whatever heading the aircraft has when it starts, and nothing
 * steers it afterwards, so the heading has to be the runway's before the first pixel.
 * An aircraft reaches its takeoff point across the runway from a perpendicular taxiway,
 * or against it after back-taxiing to a mid-runway start.
 */
TEST_CASE("ModularAirportTakeoffAlignsWithRunway")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 20, 20);
	REQUIRE(st != nullptr);

	const uint8_t saved_plane_speed = _settings_game.vehicle.plane_speed;
	_settings_game.vehicle.plane_speed = 4; // the game default

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);

	SetupAircraftPool();
	Aircraft *v = CreateAircraftWithShadow(VehicleID(10), VehicleID(11));
	v->engine_type = prop_engine;
	v->targetairport = st->index;
	v->state = TAKEOFF;
	v->modular_takeoff_progress = 0;

	auto start_takeoff = [&](TileIndex from, Direction arrival) {
		PlaceAircraftOnTile(v, from, arrival);
		/* Subpixel progress carried over from taxiing: with this much, the first tick
		 * already moves a pixel, which used to freeze whatever heading it had. */
		v->progress = 200;
		v->modular_takeoff_tile = from;
		REQUIRE(GetContiguousModularRunwayTiles(st, from, v->modular_runway_reservation));
		for (TileIndex t : v->modular_runway_reservation) SetModularAirportTileReservationOwner(t, v->index);
	};

	auto roll = [&]() {
		for (int i = 0; i < 400 && v->state == TAKEOFF; i++) AirportMoveModularTakeoff(v, st);
	};

	SECTION("X-axis runway, rolling toward +X") {
		const TileIndex low_end = base + TileDiffXY(0, 2);
		AddLargeRunway(st, low_end, 8, 0, RUF_TAKEOFF | RUF_DIR_HIGH);
		/* Across (from either side), along, and straight against the runway. */
		const Direction arrival = GENERATE(Direction::NW, Direction::SE, Direction::SW, Direction::NE);
		start_takeoff(low_end, arrival);
		const int start_x = v->x_pos;
		const int start_y = v->y_pos;

		roll();

		INFO("arrival heading " << static_cast<int>(arrival));
		CHECK(v->direction == Direction::SW);
		CHECK(v->y_pos == start_y);
		CHECK(v->x_pos > start_x);
		CHECK(v->modular_takeoff_progress > 0);
	}

	SECTION("A mid-runway start after back-taxiing rolls the runway's way, not the way it came") {
		/* Selected end is the low end, so the roll is +X; the aircraft reached a tile
		 * three in from it by taxiing along the runway from the far end, heading -X. */
		const TileIndex low_end = base + TileDiffXY(0, 2);
		AddLargeRunway(st, low_end, 8, 0, RUF_TAKEOFF | RUF_DIR_HIGH);
		start_takeoff(low_end, Direction::NE);
		PlaceAircraftOnTile(v, low_end + TileDiffXY(3, 0), Direction::NE);
		v->progress = 200;
		const int start_x = v->x_pos;
		const int start_y = v->y_pos;

		roll();

		CHECK(v->direction == Direction::SW);
		CHECK(v->y_pos == start_y);
		CHECK(v->x_pos > start_x);
	}

	SECTION("Y-axis runway, rolling toward -Y from the high end") {
		const TileIndex low_end = base + TileDiffXY(2, 0);
		AddLargeRunway(st, low_end, 8, 1, RUF_TAKEOFF | RUF_DIR_LOW);
		const TileIndex high_end = low_end + TileDiffXY(0, 7);
		start_takeoff(high_end, Direction::SW);
		const int start_x = v->x_pos;
		const int start_y = v->y_pos;

		roll();

		CHECK(v->direction == Direction::NW);
		CHECK(v->x_pos == start_x);
		CHECK(v->y_pos < start_y);
	}

	SECTION("An aligned aircraft rolls at once") {
		const TileIndex low_end = base + TileDiffXY(0, 2);
		AddLargeRunway(st, low_end, 8, 0, RUF_TAKEOFF | RUF_DIR_HIGH);
		start_takeoff(low_end, Direction::SW);
		const int start_x = v->x_pos;
		const uint16_t speed_before = v->cur_speed;

		/* No turn, so no halving of the speed, and the roll begins within a few ticks. */
		for (int i = 0; i < 10; i++) AirportMoveModularTakeoff(v, st);

		CHECK(v->cur_speed >= speed_before);
		CHECK(v->x_pos > start_x);
	}

	_settings_game.vehicle.plane_speed = saved_plane_speed;
}

/*
 * Grass and empty tiles are taxiable, so an aircraft can hold one inside its forward
 * horizon at the moment the player lays a piece over it. The rebuild used to clear the
 * reservation bit, so the tile read as free to everyone else until the owner re-asserted
 * its claim on its next step.
 */
TEST_CASE("ModularAirportReplacingATileKeepsItsReservation")
{
	MockEnvironment::Instance();
	static LanguageMetadata test_language;
	const std::filesystem::path language_file = std::filesystem::exists("build/lang/english.lng") ?
			"build/lang/english.lng" : "lang/english.lng";
	test_language.file = std::filesystem::absolute(language_file);
	REQUIRE(ReadLanguagePack(&test_language));

	const CompanyID saved_company = _current_company;
	const bool saved_distant_join = _settings_game.station.distant_join_stations;
	const bool saved_never_expire = _settings_game.station.never_expire_airports;
	const uint8_t saved_station_spread = _settings_game.station.station_spread;
	const bool saved_noise = _settings_game.economy.station_noise_level;
	const uint8_t saved_tolerance = _settings_game.difficulty.town_council_tolerance;
	const TimerGameCalendar::Year saved_year = TimerGameCalendar::year;

	_settings_game.station.distant_join_stations = true;
	_settings_game.station.never_expire_airports = true;
	_settings_game.station.station_spread = 64;
	_settings_game.economy.station_noise_level = false;
	_settings_game.difficulty.town_council_tolerance = TOWN_COUNCIL_PERMISSIVE;
	TimerGameCalendar::year = TimerGameCalendar::Year{2100};

	Map::Allocate(64, 64);
	_station_pool.CleanPool();
	_town_pool.CleanPool();
	_company_pool.CleanPool();
	SetupAircraftPool();
	RebuildStationKdtree();
	RebuildViewportKdtree();
	AirportSpec::ResetAirports();

	Company *company = Company::CreateAtIndex(CompanyID(0));
	REQUIRE(company != nullptr);
	company->money = INT64_MAX;
	company->clear_limit = UINT32_MAX;
	_current_company = company->index;

	Town *town = Town::CreateAtIndex(TownID(0), TileXY(32, 32));
	REQUIRE(town != nullptr);
	town->cache.population = 10000;
	RebuildTownKdtree();

	const TileIndex base = TileXY(4, 4);
	const TileIndex grass = base + TileDiffXY(1, 0);
	REQUIRE(CmdBuildModularAirportTile(DoCommandFlag::Execute, base, APT_APRON, NEW_STATION, false, 0, 0x0F, false, false).Succeeded());
	Station *st = Station::GetByTile(base);
	REQUIRE(st != nullptr);
	REQUIRE(CmdBuildModularAirportTile(DoCommandFlag::Execute, grass, APT_GRASS_1, st->index, false, 0, 0x0F, false, false).Succeeded());

	/* An aircraft elsewhere on the airport holds the grass tile in its horizon. */
	Aircraft *v = CreateAircraft(VehicleID(10));
	v->targetairport = st->index;
	v->tile = base;
	SetTaxiReservation(v, grass);
	REQUIRE(IsModularAirportTileReservedBy(grass, v->index));

	SECTION("laying a piece over it carries the reservation across") {
		REQUIRE(CmdBuildModularAirportTile(DoCommandFlag::Execute, grass, APT_APRON, st->index, false, 0, 0x0F, false, false).Succeeded());
		const ModularAirportTileData *data = st->airport.GetModularTileData(grass);
		REQUIRE(data != nullptr);
		CHECK(data->piece_type == APT_APRON);
		CHECK(HasModularAirportTileReservation(grass));
		CHECK(IsModularAirportTileReservedBy(grass, v->index));
		CHECK(data->reservation_owner == v->index.base());
	}

	SECTION("an unreserved tile stays unreserved") {
		ClearModularAirportTileReservation(grass);
		REQUIRE(CmdBuildModularAirportTile(DoCommandFlag::Execute, grass, APT_APRON, st->index, false, 0, 0x0F, false, false).Succeeded());
		const ModularAirportTileData *data = st->airport.GetModularTileData(grass);
		REQUIRE(data != nullptr);
		CHECK_FALSE(HasModularAirportTileReservation(grass));
		CHECK(data->reservation_owner == VehicleID::Invalid().base());
	}

	_current_company = saved_company;
	_settings_game.station.distant_join_stations = saved_distant_join;
	_settings_game.station.never_expire_airports = saved_never_expire;
	_settings_game.station.station_spread = saved_station_spread;
	_settings_game.economy.station_noise_level = saved_noise;
	_settings_game.difficulty.town_council_tolerance = saved_tolerance;
	TimerGameCalendar::year = saved_year;
	_station_pool.CleanPool();
	_town_pool.CleanPool();
	_company_pool.CleanPool();
	RebuildStationKdtree();
	RebuildTownKdtree();
	RebuildViewportKdtree();
}

/*
 * A landing admitted with no stand to aim at reserves the runway plus a one-way queue
 * tile, and the route there may be a diversion because the usual exit is held (not
 * modelled here: the chain below is the direct route to exit B). At the rollout end a
 * stand may have come free that the reserved route does not lead to. The
 * aircraft must then either claim a route to that stand outright, as one transaction, or
 * follow the route it already holds -- never set off on a route it cannot claim while
 * keeping the queue tile, which deadlocked against an aircraft queued for that same tile.
 *
 *          x=0    x=1    x=2         x=3     x=4
 *   y=1                  A_oneway -> apron   STAND_A
 *   y=2    RWY    RWY    RWY_END
 *   y=3                  B_oneway
 *   y=4                  STAND_B
 */
TEST_CASE("ModularAirportRolloutSwitchesFromLandingChainAtomically")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	Station *st = SetupModularAirport(base, 16, 16);
	REQUIRE(st != nullptr);

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);

	const auto one_way = [&](TileIndex tile, uint8_t dir_mask) {
		ModularAirportTileData *data = AddModularTileWithData(st, tile, APT_APRON, 0);
		data->one_way_taxi = true;
		data->user_taxi_dir_mask = dir_mask;
	};

	const TileIndex runway_start = base + TileDiffXY(0, 2);
	const TileIndex exit_a = base + TileDiffXY(2, 1);
	const TileIndex exit_b = base + TileDiffXY(2, 3);
	const TileIndex stand_a = base + TileDiffXY(4, 1);
	const TileIndex stand_b = base + TileDiffXY(2, 4);

	AddLargeRunway(st, runway_start, 3, 0, RUF_DEFAULT);
	/* Stand B first: a goal-less landing plans towards the first stand in the layout. */
	one_way(exit_b, 0x04); // South
	AddModularTile(st, stand_b, APT_STAND, 0);
	one_way(exit_a, 0x02); // East
	AddModularTile(st, base + TileDiffXY(3, 1), APT_APRON, 0);
	AddModularTile(st, stand_a, APT_STAND, 0);
	st->airport.MarkLayoutDirty();

	SetupAircraftPool();
	Aircraft *v = CreateAircraft(VehicleID(10));
	v->engine_type = prop_engine;
	v->targetairport = st->index;

	REQUIRE(TryReserveLandingChain(v, st, runway_start, INVALID_TILE));
	REQUIRE(IsModularAirportTileReservedBy(exit_b, v->index));
	/* Landing against a queue tile claims no stand: none has been chosen. */
	CHECK_FALSE(HasModularAirportTileReservation(stand_a));
	CHECK_FALSE(HasModularAirportTileReservation(stand_b));

	/* Regression: the goal-less chain used to be dropped here, which released every tile
	 * of its route but the queue tile. It is kept, as far as the queue tile. */
	REQUIRE(v->landing_chain_path != nullptr);
	CHECK(v->landing_chain_path->tiles.back() == exit_b);
	const TileIndex rollout_end = v->landing_chain_path->tiles.front();

	/* Touchdown and rollout done: stand B has been taken meanwhile, stand A is free. */
	CreateBlockerOnTile(st, VehicleID(12), stand_b);
	v->tile = rollout_end;
	v->modular_landing_tile = INVALID_TILE;
	v->modular_landing_goal = INVALID_TILE;
	v->modular_ground_target = MGT_ROLLOUT;
	v->ground_path_goal = INVALID_TILE;

	SECTION("A claimable route to the new stand is switched to") {
		HandleModularGroundArrival(v);

		CHECK(v->ground_path_goal == stand_a);
		REQUIRE(v->taxi_path != nullptr);
		CHECK(v->taxi_path->tiles.back() == stand_a);
		CHECK(v->landing_chain_path == nullptr);
		/* The new horizon was claimed before the route was installed. */
		CHECK(IsModularAirportTileReservedBy(exit_a, v->index));
		/* The old claims are left to the reconcile after the first step, not dropped here. */
		CHECK(IsModularAirportTileReservedBy(exit_b, v->index));

		const auto reconcile = [&]() {
			std::vector<TileIndex> keep_set;
			BuildReservationKeepSet(v, st, keep_set);
			ReconcileAircraftReservations(v, st, keep_set, "test");
		};

		/* Still on the runway: the runway stays claimed whole alongside the new horizon,
		 * and the old queue tile is still kept, as every safe stop is while on a runway. */
		reconcile();
		for (int i = 0; i < 3; i++) {
			CHECK(IsModularAirportTileReservedBy(runway_start + TileDiffXY(i, 0), v->index));
		}
		CHECK(IsModularAirportTileReservedBy(exit_a, v->index));
		CHECK(IsModularAirportTileReservedBy(exit_b, v->index));

		/* One step on, off the runway: the old route is released, the new one is kept. */
		REQUIRE(v->taxi_path->tiles[1] == exit_a);
		v->tile = exit_a;
		v->taxi_path_index = 1;
		reconcile();
		CHECK(IsModularAirportTileReservedBy(exit_a, v->index));
		CHECK_FALSE(IsModularAirportTileReservedBy(exit_b, v->index));
	}

	SECTION("An unclaimable route leaves the aircraft on the route it holds") {
		CreateBlockerOnTile(st, VehicleID(11), exit_a);
		/* Stand A is still the stand chosen, so this goes through the refused switch and
		 * not through the no-stand-free branch. */
		REQUIRE(FindFreeModularTerminal(st, v) == stand_a);

		HandleModularGroundArrival(v);

		/* Regression: it used to take the route through exit A anyway and wait for it on
		 * the runway, still holding exit B. */
		CHECK(v->ground_path_goal == exit_b);
		CHECK(v->modular_ground_target == MGT_ROLLOUT);
		REQUIRE(v->taxi_path != nullptr);
		CHECK(v->taxi_path->tiles.front() == rollout_end);
		CHECK(v->taxi_path->tiles.back() == exit_b);
		CHECK(IsModularAirportTileReservedBy(exit_b, v->index));
		CHECK_FALSE(IsModularAirportTileReservedBy(exit_a, v->index));
		/* The refused switch claimed nothing, the stand included. */
		CHECK_FALSE(HasModularAirportTileReservation(stand_a));
	}
}

/**
 * Lay out an airport from a picture. One character per tile:
 *   R runway (a horizontal run of them is one runway)   . apron   S stand
 *   ^ > v < one-way apron   N W hangar with its door up / to the left   space: nothing
 */
static Station *BuildAirportFromPicture(TileIndex base, std::initializer_list<std::string_view> rows)
{
	uint width = 0;
	for (std::string_view row : rows) width = std::max<uint>(width, static_cast<uint>(row.size()));
	Station *st = SetupModularAirport(base, width, static_cast<uint>(rows.size()));
	if (st == nullptr) return nullptr;

	uint y = 0;
	for (std::string_view row : rows) {
		for (uint x = 0; x < row.size(); x++) {
			const TileIndex tile = base + TileDiffXY(x, y);
			const auto one_way = [&](uint8_t dir_mask) {
				ModularAirportTileData *data = AddModularTileWithData(st, tile, APT_APRON, 0);
				data->one_way_taxi = true;
				data->user_taxi_dir_mask = dir_mask;
			};
			switch (row[x]) {
				case 'R': {
					uint end = x;
					while (end < row.size() && row[end] == 'R') end++;
					AddLargeRunway(st, tile, end - x, 0, RUF_DEFAULT);
					x = end - 1;
					break;
				}
				case '.': AddModularTile(st, tile, APT_APRON, 0); break;
				case 'S': AddModularTile(st, tile, APT_STAND, 0); break;
				case '^': one_way(0x01); break;
				case '>': one_way(0x02); break;
				case 'v': one_way(0x04); break;
				case '<': one_way(0x08); break;
				case 'N': AddModularTile(st, tile, APT_DEPOT_NW, 0); break;
				case 'W': AddModularTile(st, tile, APT_DEPOT_NE, 0); break;
				default: break;
			}
		}
		y++;
	}
	st->airport.MarkLayoutDirty();
	return st;
}

TEST_CASE("ModularAirportLayoutCheck")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	const auto at = [&](uint x, uint y) { return base + TileDiffXY(x, y); };
	using Issues = std::vector<ModularLayoutIssue>;

	const auto check = [&](std::initializer_list<std::string_view> rows) {
		Station *st = BuildAirportFromPicture(base, rows);
		REQUIRE(st != nullptr);
		return CheckModularAirportLayout(st);
	};

	SECTION("Stands off an open apron are sound") {
		CHECK(check({
			"RRRRRR",
			"......",
			".S.S..",
		}).empty());
	}

	SECTION("Half an airport reports nothing") {
		/* No runway, and a runway with nowhere to park. */
		CHECK(check({"......", ".S.S.."}).empty());
		CHECK(check({"RRRRRR", "......"}).empty());
	}

	SECTION("A stand nothing connects to") {
		CHECK(check({
			"RRRRRR",
			"..    ",
			".S   S",
		}) == Issues{
			{ModularLayoutProblem::Unreachable, at(5, 2)},
			{ModularLayoutProblem::NoWayOut, at(5, 2)},
		});
	}

	SECTION("A row of stands as the only way to the hangar") {
		/* The aircraft on the first stand wants the hangar and must cross the second;
		 * the one on the second wants the runway and must cross the first. Both are
		 * reported. The hangar is not: an aircraft leaving it waits inside until its
		 * way out is clear, and an arrival for it waits before it lands. */
		CHECK(check({
			"RRRRRR",
			".",
			"S",
			"S",
			"N",
		}) == Issues{
			{ModularLayoutProblem::BehindStand, at(0, 2)},
			{ModularLayoutProblem::BehindStand, at(0, 3)},
		});
	}

	SECTION("A hangar behind a row of stands along the runway") {
		/* The hangar's aircraft can only reach the runway across a stand, but they
		 * take whichever is free and wait in the hangar until one is. The stands'
		 * aircraft go straight onto the runway, and to the hangar over the apron. */
		CHECK(check({
			"RRRRRR",
			"vSSS",
			"......",
			"  N",
		}).empty());
	}

	SECTION("A shared one-way queue is not flagged because non-departures do not wait on it") {
		/* In at the left, along the bottom, out at the right. The second one-way tile
		 * of the bottom row is on the way to the far stand and on the way out of the
		 * near one. Because non-departures treat departure-queue tiles as transit rather
		 * than safe stops, arrivals never wait on (3,2) for a stand, so the layout cannot
		 * deadlock. */
		Station *st = BuildAirportFromPicture(base, {
			"RRRRRR",
			"v    ^",
			".>.>..",
			"  S S",
		});
		REQUIRE(st != nullptr);
		CHECK(CheckModularAirportLayout(st).empty());
		CHECK(IsModularDepartureQueueTile(st, at(3, 2)));
		CHECK(IsModularDepartureQueueTile(st, at(5, 1)));
		CHECK_FALSE(IsModularDepartureQueueTile(st, at(0, 1)));
		CHECK_FALSE(IsModularDepartureQueueTile(st, at(1, 2)));
	}

	SECTION("A one-way ring with an exit is not a loop") {
		/* Everything that enters the ring leaves it again for the runway before coming
		 * back round: the left side's aircraft are all on their way out. */
		const Issues issues = check({
			"RRRRRR",
			"     .>.",
			"     ^ v",
			"    S.<.S",
		});
		CHECK(std::none_of(issues.begin(), issues.end(), [](const ModularLayoutIssue &i) {
			return i.problem == ModularLayoutProblem::QueueLoop;
		}));
	}

	SECTION("A mixed ring whose closing edge is crossed by non-departures is not a loop") {
		/* The same ring with a hangar on its far corner. Stand-to-hangar trips from the
		 * left stand cross (5,2)[^] and (6,1)[>], so both are stand-exit queue tiles where
		 * non-departures never stop. No aircraft can wait on (5,2) or (6,1) needing the
		 * rest of the ring, so the ring cannot fill and must not be flagged as QueueLoop. */
		const Issues issues = check({
			"RRRRRR",
			"     .>.W",
			"     ^ v",
			"    S.<.S",
		});
		CHECK(std::none_of(issues.begin(), issues.end(), [](const ModularLayoutIssue &i) {
			return i.problem == ModularLayoutProblem::QueueLoop;
		}));
	}

	SECTION("A one-way departure ring that traffic goes all the way round") {
		/* Two takeoff runways on opposite corners of a 4-tile clockwise one-way ring:
		 *   Row 0: RRRR           (0..3, 0: RUF_DIR_LOW, takeoff end (3,0) above (3,1))
		 *   Row 1:    .>..S       (S_top at (7,1) reaches (3,0) via v -> < -> ^)
		 *   Row 2:    ^  v
		 *   Row 3:   S..<.        (S_bot at (2,3) reaches (6,4) via ^ -> > -> v)
		 *   Row 4:       RRRR     (6..9, 4: RUF_DIR_HIGH, takeoff end (6,4) below (6,3))
		 * Offsetting the runways ensures each touches the ring only at its own corner.
		 * Every one-way tile of the ring is a safe stop for departures, so four departing
		 * aircraft can fill the ring and deadlock. */
		Station *st = SetupModularAirport(base, 11, 6);
		REQUIRE(st != nullptr);
		const auto one_way = [&](uint x, uint y, uint8_t dir) {
			ModularAirportTileData *d = AddModularTileWithData(st, at(x, y), APT_APRON, 0);
			d->one_way_taxi = true;
			d->user_taxi_dir_mask = dir;
		};
		AddLargeRunway(st, at(0, 0), 4, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW);
		AddLargeRunway(st, at(6, 4), 4, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH);
		/* Top edge: (3,1) apron, (4,1)[>], (5,1) apron, (6,1) apron, (7,1) stand. */
		AddModularTile(st, at(3, 1), APT_APRON, 0);
		one_way(4, 1, 0x02);
		AddModularTile(st, at(5, 1), APT_APRON, 0);
		AddModularTile(st, at(6, 1), APT_APRON, 0);
		AddModularTile(st, at(7, 1), APT_STAND, 0);
		/* Sides: (3,2)[^], (6,2)[v]. */
		one_way(3, 2, 0x01);
		one_way(6, 2, 0x04);
		/* Bottom edge: (2,3) stand, (3,3) apron, (4,3) apron, (5,3)[<], (6,3) apron. */
		AddModularTile(st, at(2, 3), APT_STAND, 0);
		AddModularTile(st, at(3, 3), APT_APRON, 0);
		AddModularTile(st, at(4, 3), APT_APRON, 0);
		one_way(5, 3, 0x08);
		AddModularTile(st, at(6, 3), APT_APRON, 0);
		st->airport.MarkLayoutDirty();

		Issues loop;
		for (const ModularLayoutIssue &i : CheckModularAirportLayout(st)) {
			if (i.problem == ModularLayoutProblem::QueueLoop) loop.push_back(i);
		}
		CHECK(loop == Issues{
			{ModularLayoutProblem::QueueLoop, at(4, 1)},
			{ModularLayoutProblem::QueueLoop, at(3, 2)},
			{ModularLayoutProblem::QueueLoop, at(6, 2)},
			{ModularLayoutProblem::QueueLoop, at(5, 3)},
		});
	}

	SECTION("A stand behind another stand with a crossing-reachable clear takeoff end is sound") {
		/* Layout:
		 *   Row 0: RRRR         (0..3, 0: RUF_TAKEOFF | RUF_DIR_LOW -> takeoff end (3,0))
		 *   Row 1:  ...         ((1,1), (2,1), (3,1) apron)
		 *   Row 2: RRRR         (0..3, 2: RUF_LANDING | RUF_DIR_HIGH -> landing-only)
		 *   Row 3:  SS.         (S_back(1,3), S_front(2,3), apron(3,3))
		 *   Row 4:    .         (apron(3,4))
		 *   Row 5: RRRR         (0..3, 5: RUF_TAKEOFF | RUF_DIR_LOW -> takeoff end (3,5))
		 * S_back(1,3) reaches strict end (3,5) only through S_front(2,3), but reaches
		 * crossing end (3,0) cleanly via (1,2)[rwy] -> (1,1)..(3,1) -> (3,0). Because
		 * FindModularRunwayTileForTakeoff falls back to pass 1 when S_front is occupied,
		 * S_back is not BehindStand. */
		Station *st = SetupModularAirport(base, 6, 7);
		REQUIRE(st != nullptr);
		AddLargeRunway(st, at(0, 0), 4, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		AddModularTile(st, at(1, 1), APT_APRON, 0);
		AddModularTile(st, at(2, 1), APT_APRON, 0);
		AddModularTile(st, at(3, 1), APT_APRON, 0);
		AddLargeRunway(st, at(0, 2), 4, 0, RUF_LANDING | RUF_DIR_HIGH);
		AddModularTile(st, at(1, 3), APT_STAND, 0);
		AddModularTile(st, at(2, 3), APT_STAND, 0);
		AddModularTile(st, at(3, 3), APT_APRON, 0);
		AddModularTile(st, at(3, 4), APT_APRON, 0);
		AddLargeRunway(st, at(0, 5), 4, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		st->airport.MarkLayoutDirty();

		const Issues issues = CheckModularAirportLayout(st);
		CHECK(issues.empty());
	}

	SECTION("A clear way out to a short runway is no way out for a jet") {
		/* Layout:
		 *   Row 0: RRRRRR       (0..5, 0: large-safe, landing and takeoff end (5,0))
		 *   Row 1:      .       (apron (5,1))
		 *   Row 2:    SS.       (S_back (3,2), S_front (4,2), apron (5,2))
		 *   Row 3:    .         (apron (3,3))
		 *   Row 4: RRRR         (0..3, 4: short, takeoff end (3,4))
		 * S_back reaches the short runway clear of stands, but the large-safe one only
		 * through S_front. A jet on S_back skips the short runway, so it is behind S_front. */
		Station *st = SetupModularAirport(base, 7, 6);
		REQUIRE(st != nullptr);
		AddLargeRunway(st, at(0, 0), 6, 0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW);
		AddModularTile(st, at(5, 1), APT_APRON, 0);
		AddModularTile(st, at(3, 2), APT_STAND, 0);
		AddModularTile(st, at(4, 2), APT_STAND, 0);
		AddModularTile(st, at(5, 2), APT_APRON, 0);
		AddModularTile(st, at(3, 3), APT_APRON, 0);
		AddLargeRunway(st, at(0, 4), 4, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		st->airport.MarkLayoutDirty();
		REQUIRE(IsRunwaySafeForLarge(st, at(5, 0)));
		REQUIRE_FALSE(IsRunwaySafeForLarge(st, at(3, 4)));

		Issues behind;
		for (const ModularLayoutIssue &i : CheckModularAirportLayout(st)) {
			if (i.problem == ModularLayoutProblem::BehindStand) behind.push_back(i);
		}
		CHECK(behind == Issues{{ModularLayoutProblem::BehindStand, at(3, 2)}});

		/* With takeoffs off the large-safe runway, jets use the short one and S_back is clear.
		 * (S_front is now the one behind a stand: its only way to the short runway is
		 * through S_back.) */
		for (ModularAirportTileData &d : *st->airport.modular_tile_data) {
			if (TileY(d.tile) == TileY(at(0, 0)) && IsModularRunwayPiece(d.piece_type)) d.runway_flags = RUF_LANDING | RUF_DIR_LOW;
		}
		st->airport.MarkLayoutDirty();
		behind.clear();
		for (const ModularLayoutIssue &i : CheckModularAirportLayout(st)) {
			if (i.problem == ModularLayoutProblem::BehindStand) behind.push_back(i);
		}
		CHECK(behind == Issues{{ModularLayoutProblem::BehindStand, at(4, 2)}});
	}

	SECTION("A stand beyond a takeoff queue reached through another stand") {
		/* The hangar is across the runway from the stands, so its aircraft queue on the
		 * one-way tiles below the runway, and the far stand at the top left is only
		 * reached through the near one. An aircraft waiting in the queue holds only the
		 * queue tile, so the near stand is held only by an aircraft parked on it, which
		 * leaves by its own way. Nothing is wrong. */
		CHECK(check({
			"vS",
			".S......",
			"RRRRRRRRRR",
			"     ^ v",
			"     ^ v",
			"     ...",
			"     N",
		}).empty());
	}

	SECTION("A hangar counts as somewhere to park") {
		CHECK(check({
			"RRRRRR",
			".     ",
			"N     ",
		}).empty());
		/* Its door is on the far side from the apron: nothing gets in or out. */
		CHECK(check({
			"RRRRRR",
			".     ",
			"W     ",
		}) == Issues{
			{ModularLayoutProblem::Unreachable, at(0, 2)},
			{ModularLayoutProblem::NoWayOut, at(0, 2)},
		});
	}

	SECTION("The cached answer follows the layout") {
		Station *st = BuildAirportFromPicture(base, {
			"RRRRRR",
			"..    ",
			".S   S",
		});
		REQUIRE(st != nullptr);
		CHECK(GetModularAirportLayoutIssues(st).size() == 2);
		AddModularTile(st, at(5, 1), APT_APRON, 0);
		CHECK(GetModularAirportLayoutIssues(st).empty());

		/* A direct edit of the tile data shows up once the layout is marked dirty. */
		ModularAirportTileData *link = st->airport.GetModularTileData(at(5, 1));
		REQUIRE(link != nullptr);
		link->piece_type = APT_STAND;
		CHECK(GetModularAirportLayoutIssues(st).empty());
		st->airport.MarkLayoutDirty();
		CHECK_FALSE(GetModularAirportLayoutIssues(st).empty());
	}
}

TEST_CASE("ModularAirportDepartureQueueSafeStops")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	const auto at = [&](uint x, uint y) { return base + TileDiffXY(x, y); };

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);
	const EngineID heli_engine = CreateAircraftEngine(EngineID(1), AIR_HELI);

	SECTION("Shared queue without a runway ahead: arrivals reserve straight through, departures still stop") {
		Station *st = BuildAirportFromPicture(base, {
			"RRRRRR",
			"v    ^",
			".>.>..",
			"  S S",
		});
		REQUIRE(st != nullptr);

		const TileIndex arrival_q = at(1, 2);
		const TileIndex shared_q = at(3, 2);
		const TileIndex near_stand = at(2, 3);
		const TileIndex far_stand = at(4, 3);
		const TileIndex takeoff_end = at(5, 0);

		REQUIRE(IsModularDepartureQueueTile(st, shared_q));
		REQUIRE_FALSE(IsModularDepartureQueueTile(st, arrival_q));

		SetupAircraftPool();
		Aircraft *arr = CreateAircraft(VehicleID(10));
		arr->engine_type = prop_engine;
		arr->targetairport = st->index;
		arr->tile = arrival_q;
		arr->ground_path_goal = far_stand;
		arr->modular_ground_target = MGT_TERMINAL;
		arr->taxi_path = std::make_unique<TaxiPath>(BuildTaxiPath(st, arrival_q, far_stand));
		REQUIRE(arr->taxi_path->valid);
		arr->taxi_path_index = 0;
		arr->taxi_current_segment = FindTaxiSegmentIndex(arr->taxi_path.get(), 0);

		/* While far_stand is occupied, arrival waits on arrival_q and does NOT claim shared_q. */
		Aircraft *parked = CreateAircraft(VehicleID(11));
		parked->targetairport = st->index;
		SetModularAirportTileReservationOwner(far_stand, parked->index);
		parked->taxi_reserved_tiles.push_back(far_stand);
		CHECK_FALSE(TryReserveTaxiSegment(arr, st, arr->taxi_current_segment));
		CHECK_FALSE(HasModularAirportTileReservation(shared_q));

		/* Meanwhile a departure from near_stand CAN stop on shared_q. */
		Aircraft *dep = CreateAircraft(VehicleID(12));
		dep->engine_type = prop_engine;
		dep->targetairport = st->index;
		dep->tile = near_stand;
		dep->modular_takeoff_tile = takeoff_end;
		dep->ground_path_goal = takeoff_end;
		dep->modular_ground_target = MGT_RUNWAY_TAKEOFF;
		dep->taxi_path = std::make_unique<TaxiPath>(BuildTaxiPath(st, near_stand, takeoff_end, dep, false, GroundPathRestriction::FixedWing, {}, true));
		REQUIRE(dep->taxi_path->valid);
		dep->taxi_path_index = 0;
		dep->taxi_current_segment = FindTaxiSegmentIndex(dep->taxi_path.get(), 0);
		REQUIRE(TryReserveTaxiSegment(dep, st, dep->taxi_current_segment));
		CHECK(IsModularAirportTileReservedBy(shared_q, dep->index));
		CHECK_FALSE(HasModularAirportTileReservation(at(5, 1)));

		/* Once shared_q and far_stand are free, arrival reserves straight through shared_q to far_stand. */
		ClearTaxiPathReservation(dep, INVALID_TILE, true, false);
		ClearModularAirportTileReservation(far_stand);
		parked->taxi_reserved_tiles.clear();
		REQUIRE(TryReserveTaxiSegment(arr, st, arr->taxi_current_segment));
		CHECK(IsModularAirportTileReservedBy(shared_q, arr->index));
		CHECK(IsModularAirportTileReservedBy(far_stand, arr->index));
	}

	SECTION("Equal-cost parallel takeoff lanes are both marked regardless of tie-breaking") {
		/* Stand at (3,3) has two equal-cost 5-step paths to takeoff end (5,0), each using
		 * a distinct one-way tile:
		 *   Route 1: (3,3) -> (3,2)[^] -> (3,1) -> (4,1) -> (5,1) -> (5,0)
		 *   Route 2: (3,3) -> (4,3) -> (5,3) -> (5,2)[^] -> (5,1) -> (5,0) */
		Station *st = BuildAirportFromPicture(base, {
			"RRRRRR",
			"   ...",
			"   ^ ^",
			"   S..",
		});
		REQUIRE(st != nullptr);
		CHECK(IsModularDepartureQueueTile(st, at(3, 2)));
		CHECK(IsModularDepartureQueueTile(st, at(5, 2)));
	}

	SECTION("Mixed small and large runways mark crossing queue tiles needed by fast jets") {
		/* Row 0: 6-tile large takeoff runway (0..5, 0), takeoff end at (5,0).
		 * Row 1: one-way ^ at (5,1) feeding (5,0).
		 * Row 2: 4-tile small takeoff runway (2..5, 2), takeoff end at (5,2) (strictly reachable).
		 * Row 3: stand S at (5,3).
		 * From S(5,3), small runway end (5,2) is reachable strictly (crossing=false),
		 * while large runway end (5,0) requires crossing row 2 at (5,2) and passing (5,1).
		 * Because the airport has a large-safe takeoff runway, fast jets must cross to (5,0),
		 * so (5,1) must be marked as a departure queue tile. */
		Station *st = SetupModularAirport(base, 8, 5);
		REQUIRE(st != nullptr);
		AddLargeRunway(st, at(0, 0), 6, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		ModularAirportTileData *ow = AddModularTileWithData(st, at(5, 1), APT_APRON, 0);
		ow->one_way_taxi = true;
		ow->user_taxi_dir_mask = 0x01; // North
		AddLargeRunway(st, at(2, 2), 4, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		AddModularTile(st, at(5, 3), APT_STAND, 0);
		st->airport.MarkLayoutDirty();

		CHECK(IsModularDepartureQueueTile(st, at(5, 1)));
	}

	SECTION("Cache invalidates when layout changes") {
		Station *st = BuildAirportFromPicture(base, {
			"RRRRRR",
			"v    ^",
			".>.>..",
			"  S S",
		});
		REQUIRE(st != nullptr);
		REQUIRE(IsModularDepartureQueueTile(st, at(3, 2)));

		/* Disabling takeoff on the runway clears departure queue tiles once marked dirty. */
		for (uint x = 0; x < 6; x++) {
			ModularAirportTileData *rw = st->airport.GetModularTileData(at(x, 0));
			REQUIRE(rw != nullptr);
			rw->runway_flags = RUF_LANDING | RUF_DIR_LOW;
		}
		CHECK(IsModularDepartureQueueTile(st, at(3, 2))); // Still cached before MarkLayoutDirty
		st->airport.MarkLayoutDirty();
		CHECK_FALSE(IsModularDepartureQueueTile(st, at(3, 2)));
	}

	SECTION("Pathfinder avoid_tiles horizon agrees with departure-queue safe stops") {
		/* Shared-queue layout:
		 *   RRRRRR
		 *   v    ^
		 *   .>.>..
		 *     S S
		 * Query from (2,2) to far stand (4,3) banning (4,2) (which lies past shared queue (3,2)):
		 * - With is_departure=false: (3,2) is NOT a safe stop, so avoid{(4,2)} stays active
		 *   past (3,2) and no path is found.
		 * - With is_departure=true: (3,2) IS a safe stop, so avoid{(4,2)} lifts at (3,2)
		 *   and the path through (3,2) -> (4,2) -> (4,3) is found. */
		Station *st = BuildAirportFromPicture(base, {
			"RRRRRR",
			"v    ^",
			".>.>..",
			"  S S",
		});
		REQUIRE(st != nullptr);
		REQUIRE(IsModularDepartureQueueTile(st, at(3, 2)));

		const std::array<TileIndex, 1> avoid{at(4, 2)};
		const AirportGroundPath arr_path = FindAirportGroundPath(st, at(2, 2), at(4, 3), nullptr,
				false, false, GroundPathRestriction::FixedWing, avoid, false);
		CHECK_FALSE(arr_path.found);

		const AirportGroundPath dep_path = FindAirportGroundPath(st, at(2, 2), at(4, 3), nullptr,
				false, false, GroundPathRestriction::FixedWing, avoid, true);
		CHECK(dep_path.found);
	}

	SECTION("Helicopter leaving hangar for helipad does not wait in fixed-wing takeoff queue") {
		/* Fixed-wing stand (2,2) departs via one-way queue (3,2) -> (3,1)[rw] -> takeoff end (0,1).
		 * Hangar at (3,3) sends a helicopter via (3,2) across the runway to helipad (3,0).
		 * Because MGT_HELIPAD is not a departure, the helicopter must not stop on (3,2). */
		Station *st = SetupModularAirport(base, 6, 5);
		REQUIRE(st != nullptr);
		const TileIndex helipad = at(3, 0);
		const TileIndex rwy_cross = at(3, 1);
		const TileIndex dep_queue = at(3, 2);
		const TileIndex stand = at(2, 2);
		const TileIndex hangar = at(3, 3);
		AddModularTile(st, helipad, APT_HELIPAD_1, 0);
		AddLargeRunway(st, at(0, 1), 4, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		AddModularTile(st, stand, APT_STAND, 0);
		ModularAirportTileData *ow = AddModularTileWithData(st, dep_queue, APT_APRON, 0);
		ow->one_way_taxi = true;
		ow->user_taxi_dir_mask = 0x01; // North into (3,1)
		AddModularTile(st, hangar, APT_DEPOT_NW, 0);
		st->airport.MarkLayoutDirty();

		REQUIRE(IsModularDepartureQueueTile(st, dep_queue));

		SetupAircraftPool();
		Aircraft *heli = CreateAircraft(VehicleID(20));
		heli->subtype = AIR_HELICOPTER;
		heli->engine_type = heli_engine;
		heli->targetairport = st->index;
		heli->tile = hangar;
		heli->ground_path_goal = helipad;
		heli->modular_ground_target = MGT_HELIPAD;
		heli->taxi_path = std::make_unique<TaxiPath>(BuildTaxiPath(st, hangar, helipad, heli, false, GroundPathRestriction::None));
		REQUIRE(heli->taxi_path->valid);
		heli->taxi_path_index = 0;
		heli->taxi_current_segment = FindTaxiSegmentIndex(heli->taxi_path.get(), 0);

		/* While helipad is occupied, helicopter stays in hangar and does NOT claim dep_queue. */
		Aircraft *pad_holder = CreateAircraft(VehicleID(21));
		pad_holder->subtype = AIR_HELICOPTER;
		pad_holder->targetairport = st->index;
		SetModularAirportTileReservationOwner(helipad, pad_holder->index);
		pad_holder->taxi_reserved_tiles.push_back(helipad);
		CHECK_FALSE(TryReserveTaxiSegment(heli, st, heli->taxi_current_segment));
		CHECK_FALSE(HasModularAirportTileReservation(dep_queue));

		/* Once helipad is free, helicopter reserves straight across dep_queue and runway to helipad. */
		ClearModularAirportTileReservation(helipad);
		pad_holder->taxi_reserved_tiles.clear();
		REQUIRE(TryReserveTaxiSegment(heli, st, heli->taxi_current_segment));
		CHECK(IsModularAirportTileReservedBy(dep_queue, heli->index));
		CHECK(IsModularAirportTileReservedBy(rwy_cross, heli->index));
		CHECK(IsModularAirportTileReservedBy(helipad, heli->index));
	}

	SECTION("Crossing-only stand marks departure queue tiles across a landing runway") {
		/* Row 0: 4-tile takeoff runway (0..3, 0), takeoff end at (3,0).
		 * Row 1: one-way ^ at (3,1) feeding (3,0).
		 * Row 2: 4-tile landing-only runway (0..3, 2).
		 * Row 3: stand S at (3,3).
		 * S has NO strict (non-crossing) route to any takeoff end, so the !any_strict
		 * crossing fallback must run and mark (3,1). */
		Station *st = SetupModularAirport(base, 6, 5);
		REQUIRE(st != nullptr);
		AddLargeRunway(st, at(0, 0), 4, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		ModularAirportTileData *ow = AddModularTileWithData(st, at(3, 1), APT_APRON, 0);
		ow->one_way_taxi = true;
		ow->user_taxi_dir_mask = 0x01; // North
		AddLargeRunway(st, at(0, 2), 4, 0, RUF_LANDING | RUF_DIR_HIGH);
		AddModularTile(st, at(3, 3), APT_STAND, 0);
		st->airport.MarkLayoutDirty();

		CHECK(IsModularDepartureQueueTile(st, at(3, 1)));
	}

	SECTION("Hangar-only departure queue is not marked as a stand departure queue") {
		/* Near parking spot is a hangar (N), far parking spot is a stand (S).
		 * Only hangar departures pass (3,2); stand departures go straight up (5,1).
		 * Hangars hold unlimited aircraft, so (3,2) must NOT be marked as a departure
		 * queue tile while (5,1) IS marked. */
		Station *st = BuildAirportFromPicture(base, {
			"RRRRRR",
			"v    ^",
			".>.>..",
			"  N S",
		});
		REQUIRE(st != nullptr);
		CHECK_FALSE(IsModularDepartureQueueTile(st, at(3, 2)));
		CHECK(IsModularDepartureQueueTile(st, at(5, 1)));
	}

	SECTION("Rollout holding tile skips departure-queue tiles") {
		/* Layout:
		 *   Row 0: RWY(0..3,0)              (landing runway, rollout at (3,0))
		 *   Row 1:         Q(3,1,S) S(4,1)  (Q is departure queue for S(4,1) -> (3,2))
		 *   Row 2: RWY(0..3,2)              (4-tile takeoff runway)
		 *   Row 3:         S_far(3,3)       (goal stand)
		 * FindModularRolloutHoldingTile must not pick Q(3,1) as a holding tile -- even
		 * if the aircraft currently owns a reservation on Q(3,1). */
		Station *st = SetupModularAirport(base, 6, 5);
		REQUIRE(st != nullptr);
		AddLargeRunway(st, at(0, 0), 4, 0, RUF_LANDING | RUF_DIR_HIGH);
		const TileIndex rollout = at(3, 0);
		const TileIndex dep_queue = at(3, 1);
		const TileIndex near_stand = at(4, 1);
		const TileIndex far_stand = at(3, 3);
		ModularAirportTileData *ow = AddModularTileWithData(st, dep_queue, APT_APRON, 0);
		ow->one_way_taxi = true;
		ow->user_taxi_dir_mask = 0x04; // South into (3,2)
		AddModularTile(st, near_stand, APT_STAND, 0);
		AddLargeRunway(st, at(0, 2), 4, 0, RUF_TAKEOFF | RUF_DIR_LOW);
		AddModularTile(st, far_stand, APT_STAND, 0);
		st->airport.MarkLayoutDirty();
		REQUIRE(IsModularDepartureQueueTile(st, dep_queue));

		SetupAircraftPool();
		Aircraft *v = CreateAircraft(VehicleID(30));
		v->engine_type = prop_engine;
		v->targetairport = st->index;
		v->tile = rollout;
		/* Pre-reserve dep_queue and occupy both stands so neither best_route nor
		 * reserved_queue_tile() may return dep_queue. */
		SetTaxiReservation(v, dep_queue);
		CreateBlockerOnTile(st, VehicleID(31), near_stand);
		CreateBlockerOnTile(st, VehicleID(32), far_stand);

		CHECK(FindModularRolloutHoldingTile(st, v, rollout) == INVALID_TILE);
	}

	SECTION("Stand-to-hangar one-way tile is protected from waiting arrivals") {
		/* Layout:
		 *   Row 0: RRRRRR          (takeoff end (5,0), landing rollout (0,0))
		 *   Row 1: v    ^          ((0,1) arrival-only, (5,1) takeoff queue)
		 *   Row 2: .>.>S.          ((1,2)[>] shared by arrivals & S->N; (3,2)[>] blocks S from going West)
		 *   Row 3: . N  .          (hangar N at (2,3) with door North into (2,2))
		 *   Row 4: ......          (apron loop from S(4,2) around to (0,2) -> (1,2)[>] -> (2,2) -> N(2,3))
		 * S(4,2) departs via (5,1)[^] -> (5,0) without touching (1,2)[>], while S -> N must
		 * pass (1,2)[>]. Arrivals must therefore not stop on (1,2)[>]. */
		Station *st = BuildAirportFromPicture(base, {
			"RRRRRR",
			"v    ^",
			".>.>S.",
			". N  .",
			"......",
		});
		REQUIRE(st != nullptr);

		const TileIndex arrival_q = at(0, 1);
		const TileIndex hangar_exit_q = at(1, 2);
		const TileIndex arrival_only_q = at(3, 2);
		const TileIndex stand = at(4, 2);
		const TileIndex hangar = at(2, 3);
		const TileIndex takeoff_q = at(5, 1);

		/* (1,2) is NOT on any takeoff route, ONLY on S -> N, and must be marked! */
		CHECK(IsModularDepartureQueueTile(st, hangar_exit_q));
		CHECK(IsModularDepartureQueueTile(st, takeoff_q));
		CHECK_FALSE(IsModularDepartureQueueTile(st, arrival_q));
		CHECK_FALSE(IsModularDepartureQueueTile(st, arrival_only_q));

		/* An arrival waiting on arrival_q(0,1) heading for stand(4,2) must NOT stop on
		 * hangar_exit_q(1,2); its horizon carries across (1,2) to arrival_only_q(3,2)
		 * (leaving (1,2) clear for S -> N when (3,2) is blocked or once it advances). */
		SetupAircraftPool();
		Aircraft *arr = CreateAircraft(VehicleID(40));
		arr->engine_type = prop_engine;
		arr->targetairport = st->index;
		arr->tile = arrival_q;
		arr->ground_path_goal = stand;
		arr->modular_ground_target = MGT_TERMINAL;
		arr->taxi_path = std::make_unique<TaxiPath>(BuildTaxiPath(st, arrival_q, stand));
		REQUIRE(arr->taxi_path->valid);
		arr->taxi_path_index = 0;
		arr->taxi_current_segment = FindTaxiSegmentIndex(arr->taxi_path.get(), 0);

		/* Block arrival_only_q(3,2): arrival must wait on arrival_q(0,1) rather than
		 * stepping onto hangar_exit_q(1,2) and blocking stand -> hangar traffic. */
		CreateBlockerOnTile(st, VehicleID(41), arrival_only_q);
		CHECK_FALSE(TryReserveTaxiSegment(arr, st, arr->taxi_current_segment));
		CHECK_FALSE(HasModularAirportTileReservation(hangar_exit_q));

		/* Meanwhile, the aircraft on stand(4,2) heading to hangar(2,3) reserves straight
		 * through hangar_exit_q(1,2) all the way into the hangar without deadlocking. */
		Aircraft *to_hangar = CreateAircraft(VehicleID(42));
		to_hangar->engine_type = prop_engine;
		to_hangar->targetairport = st->index;
		to_hangar->tile = stand;
		to_hangar->ground_path_goal = hangar;
		to_hangar->modular_ground_target = MGT_HANGAR;
		to_hangar->taxi_path = std::make_unique<TaxiPath>(BuildTaxiPath(st, stand, hangar));
		REQUIRE(to_hangar->taxi_path->valid);
		to_hangar->taxi_path_index = 0;
		to_hangar->taxi_current_segment = FindTaxiSegmentIndex(to_hangar->taxi_path.get(), 0);
		REQUIRE(TryReserveTaxiSegment(to_hangar, st, to_hangar->taxi_current_segment));
		CHECK(IsModularAirportTileReservedBy(hangar_exit_q, to_hangar->index));
		/* MGT_HANGAR is not a departure, so the horizon carries past hangar_exit_q through
		 * (2,2) all the way to the hangar rather than stopping on (1,2). */
		CHECK(IsModularAirportTileReservedBy(at(2, 2), to_hangar->index));
		CHECK(std::find(to_hangar->taxi_reserved_tiles.begin(), to_hangar->taxi_reserved_tiles.end(), hangar) !=
				to_hangar->taxi_reserved_tiles.end());
	}

	SECTION("Stand-to-hangar marks only cheapest hangar(s), merging equal-cost ties") {
		/* Stand S at (3,2) departs straight North via (3,1) to runway (3,0)->(5,0) without
		 * using (2,2)[<] or (4,2)[>].
		 *   West hangar route: (3,2) -> (2,2)[<] -> (1,2) -> (1,3)[N]           (cost 3)
		 *   East hangar route: (3,2) -> (4,2)[>] -> (5,2) -> (6,2) -> (6,3)[N]  (cost 4)
		 * Only the nearer West hangar's queue tile (2,2) is marked. */
		Station *st = BuildAirportFromPicture(base, {
			"RRRRRR",
			"   .  ",
			" .<S>..",
			" N    N",
		});
		REQUIRE(st != nullptr);
		CHECK(IsModularDepartureQueueTile(st, at(2, 2)));
		CHECK_FALSE(IsModularDepartureQueueTile(st, at(4, 2)));

		/* Symmetric equal-cost hangars (cost 3 each): BOTH (2,2) and (4,2) are marked. */
		Station *st_tied = BuildAirportFromPicture(base, {
			"RRRRRR",
			"   .  ",
			" .<S>. ",
			" N   N ",
		});
		REQUIRE(st_tied != nullptr);
		CHECK(IsModularDepartureQueueTile(st_tied, at(2, 2)));
		CHECK(IsModularDepartureQueueTile(st_tied, at(4, 2)));
	}

	SECTION("Stand-to-hangar crossing fallback marks queue tiles across a runway") {
		/* Layout:
		 *   Row 0: 4-tile landing-only runway (0..3, 0) -- no takeoff runway at all
		 *   Row 1: S at (3,1)
		 *   Row 2: 4-tile landing-only runway (0..3, 2) -- must be crossed to reach hangar
		 *   Row 3: one-way v at (3,3) pointing South into hangar N(3,4)
		 *   Row 4: hangar N at (3,4) (door North into (3,3))
		 * Even with no takeoff runway, stand S(3,1) -> hangar N(3,4) falls back to runway
		 * crossing and marks (3,3). */
		Station *st = SetupModularAirport(base, 6, 6);
		REQUIRE(st != nullptr);
		AddLargeRunway(st, at(0, 0), 4, 0, RUF_LANDING | RUF_DIR_HIGH);
		AddModularTile(st, at(3, 1), APT_STAND, 0);
		AddLargeRunway(st, at(0, 2), 4, 0, RUF_LANDING | RUF_DIR_HIGH);
		ModularAirportTileData *ow = AddModularTileWithData(st, at(3, 3), APT_APRON, 0);
		ow->one_way_taxi = true;
		ow->user_taxi_dir_mask = 0x04; // South into hangar
		AddModularTile(st, at(3, 4), APT_DEPOT_NW, 0);
		st->airport.MarkLayoutDirty();

		CHECK(IsModularDepartureQueueTile(st, at(3, 3)));
	}
}

TEST_CASE("ModularAirportDeadlockPreventionAndDetection")
{
	Map::Allocate(64, 64);
	const TileIndex base = TileXY(10, 10);
	const auto at = [&](uint x, uint y) { return base + TileDiffXY(x, y); };
	using Issues = std::vector<ModularLayoutIssue>;

	const uint8_t saved_plane_speed = _settings_game.vehicle.plane_speed;
	_settings_game.vehicle.plane_speed = 1;
	ClearModularAirportCrossingPathCache();

	_engine_pool.CleanPool();
	const EngineID prop_engine = CreateAircraftEngine(EngineID(0), 0);
	const EngineID heli_engine = CreateAircraftEngine(EngineID(2), AIR_HELI);

	_company_pool.CleanPool();
	Company *comp = Company::CreateAtIndex(CompanyID(0));
	REQUIRE(comp != nullptr);
	const bool saved_no_serv = _settings_game.order.no_servicing_if_no_breakdowns;
	const auto saved_breakdowns = _settings_game.difficulty.vehicle_breakdowns;
	_settings_game.difficulty.vehicle_breakdowns = VehicleBreakdowns::None;
	_settings_game.order.no_servicing_if_no_breakdowns = true;

	struct RunwayRowConfig {
		uint row;
		uint8_t flags;
		bool large;
	};

	auto build_pic = [&](std::initializer_list<std::string_view> rows,
			std::initializer_list<RunwayRowConfig> rwy_cfg) -> Station * {
		uint w = 0;
		for (std::string_view r : rows) w = std::max<uint>(w, static_cast<uint>(r.size()));
		Station *st = SetupModularAirport(base, w, static_cast<uint>(rows.size()));
		REQUIRE(st != nullptr);
		st->owner = comp->index;
		uint y = 0;
		for (std::string_view r : rows) {
			for (uint x = 0; x < r.size(); x++) {
				const TileIndex t = at(x, y);
				const auto ow = [&](uint8_t mask) {
					ModularAirportTileData *d = AddModularTileWithData(st, t, APT_APRON, 0);
					d->one_way_taxi = true;
					d->user_taxi_dir_mask = mask;
				};
				char c = r[x];
				if (c == 'R' || c == 'r') {
					uint end = x;
					while (end < r.size() && r[end] == c) end++;
					uint8_t flags = RUF_DEFAULT;
					bool large = (c == 'R');
					for (const RunwayRowConfig &cfg : rwy_cfg) {
						if (cfg.row == y) {
							flags = cfg.flags;
							if (c == 'R') large = cfg.large;
							break;
						}
					}
					if (large) {
						AddLargeRunway(st, t, end - x, 0, flags);
					} else {
						AddSmallRunway(st, t, end - x, 0, flags);
					}
					x = end - 1;
				} else {
					switch (c) {
						case '.': AddModularTile(st, t, APT_APRON, 0); break;
						case ',': AddModularTile(st, t, APT_GRASS_1, 0); break;
						case 'S': AddModularTile(st, t, APT_STAND, 0); break;
						case '^': ow(0x01); break;
						case '>': ow(0x02); break;
						case 'v': ow(0x04); break;
						case '<': ow(0x08); break;
						case 'N': AddModularTile(st, t, APT_DEPOT_NW, 0); break;
						case 'W': AddModularTile(st, t, APT_DEPOT_NE, 0); break;
						case 'D': AddModularTile(st, t, APT_DEPOT_SE, 0); break;
						case 'E': AddModularTile(st, t, APT_DEPOT_SW, 0); break;
						case 'P': AddModularTile(st, t, APT_HELIPAD_1, 0); break;
						default: break;
					}
				}
			}
			y++;
		}
		st->airport.MarkLayoutDirty();
		return st;
	};

	auto make_ac = [&](VehicleID id, VehicleID shadow_id, EngineID eng, uint8_t subtype, Station *st, TileIndex tile) {
		Aircraft *v = CreateAircraftWithShadow(id, shadow_id);
		v->owner = comp->index;
		v->Next()->owner = comp->index;
		v->subtype = subtype;
		v->engine_type = eng;
		v->Next()->engine_type = eng;
		if (subtype == AIR_HELICOPTER) {
			Aircraft *rotor = Aircraft::CreateAtIndex(VehicleID(shadow_id.base() + 100));
			rotor->owner = comp->index;
			rotor->subtype = AIR_ROTOR;
			rotor->engine_type = eng;
			v->Next()->SetNext(rotor);
		}
		v->targetairport = st->index;
		v->state = TERM1;
		PlaceAircraftOnTile(v, tile, Direction::SW);
		SetTaxiReservation(v, tile);
		return v;
	};

	auto filter_problem = [](const Issues &issues, ModularLayoutProblem problem) {
		Issues out;
		for (const ModularLayoutIssue &i : issues) {
			if (i.problem == problem) out.push_back(i);
		}
		return out;
	};

	SECTION("1A: Stand-bypass one-way tile is marked as departure queue and refused as landing buffer") {
		Station *st = build_pic({
			"............. ",
			".      ..^  . ",
			". RRRRRR .  . ",
			".        .. v ",
			".........SS..W",
			".             ",
			"RRRRRR        ",
		}, {
			{2, RUF_LANDING | RUF_DIR_HIGH, true},
			{6, RUF_TAKEOFF | RUF_DIR_HIGH, true},
		});
		CHECK(CheckModularAirportLayout(st).empty());
		const TileIndex s1 = at(9, 4), s2 = at(10, 4), q = at(9, 1);
		CHECK(IsModularDepartureQueueTile(st, q));

		SetupAircraftPool();
		CreateBlockerOnTile(st, VehicleID(10), s1);
		CreateBlockerOnTile(st, VehicleID(12), s2);
		Aircraft *arr = CreateAircraftWithShadow(VehicleID(14), VehicleID(15));
		arr->owner = comp->index;
		arr->Next()->owner = comp->index;
		arr->subtype = AIR_AIRCRAFT;
		arr->engine_type = prop_engine;
		arr->Next()->engine_type = prop_engine;
		arr->targetairport = st->index;
		arr->state = LANDING;
		/* Goal-less landing must not park on q now that q is on S1's stand-avoiding exit to H. */
		CHECK_FALSE(TryReserveLandingChain(arr, st, at(2, 2), INVALID_TILE));
	}

	SECTION("1B: Crossing-fallback stand-bypass one-way tile is marked as departure queue") {
		Station *st = build_pic({
			"...........",
			".     RRRR.",
			". RRRR   ..",
			"v  .....>..",
			".  RRRR    ",
			".    SS.   ",
			"...... .   ",
			" N     .   ",
			"    RRRR   ",
		}, {
			{1, RUF_TAKEOFF | RUF_DIR_LOW, true},
			{2, RUF_LANDING | RUF_DIR_HIGH, true},
			{4, RUF_LANDING | RUF_DIR_LOW, true},
			{8, RUF_TAKEOFF | RUF_DIR_LOW, true},
		});
		CHECK(CheckModularAirportLayout(st).empty());
		const TileIndex s_back = at(5, 5), s_front = at(6, 5), q = at(8, 3);
		CHECK(IsModularDepartureQueueTile(st, q));

		SetupAircraftPool();
		CreateBlockerOnTile(st, VehicleID(10), s_back);
		CreateBlockerOnTile(st, VehicleID(12), s_front);
		Aircraft *arr = CreateAircraftWithShadow(VehicleID(14), VehicleID(15));
		arr->owner = comp->index;
		arr->Next()->owner = comp->index;
		arr->subtype = AIR_AIRCRAFT;
		arr->engine_type = prop_engine;
		arr->Next()->engine_type = prop_engine;
		arr->targetairport = st->index;
		arr->state = LANDING;
		/* Goal-less landing must not pick q as a buffer; if it buffers at all, it must be elsewhere. */
		if (TryReserveLandingChain(arr, st, at(2, 2), INVALID_TILE)) {
			REQUIRE(arr->landing_chain_path != nullptr);
			CHECK(arr->landing_chain_path->tiles.back() != q);
			ClearModularRunwayReservation(arr);
			ClearTaxiPathReservation(arr, INVALID_TILE, true, false);
		}
	}

	SECTION("2: Rollout-end QueueLoop is caught by layout check") {
		Station *st = build_pic({
			"  .RRRRRR     ",
			"  ,     v     ",
			"  ..S<.>.     ",
			"    . ^ vD    ",
			"    . .<..... ",
			"    . .     . ",
			"    . RRRRRR. ",
			"    .       . ",
			"    ......... ",
		}, {
			{0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH, true},
			{6, RUF_LANDING | RUF_DIR_LOW, true},
		});
		const Issues loops = filter_problem(CheckModularAirportLayout(st), ModularLayoutProblem::QueueLoop);
		CHECK(loops == Issues{
			{ModularLayoutProblem::QueueLoop, at(7, 2)},
			{ModularLayoutProblem::QueueLoop, at(6, 3)},
			{ModularLayoutProblem::QueueLoop, at(8, 3)},
			{ModularLayoutProblem::QueueLoop, at(7, 4)},
		});
	}

	SECTION("3B: Equal-cost tie-break QueueLoop is caught by layout check") {
		Station *st = build_pic({
			"   ......     ",
			"   .    RRRR  ",
			"   .    .     ",
			"   .S<.>.     ",
			"    v ^ vD    ",
			"    . .<....  ",
			"    . .    .  ",
			"    . RRRR .  ",
			"    ........  ",
		}, {
			{1, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW, false},
			{7, RUF_LANDING | RUF_DIR_LOW, false},
		});
		const Issues loops = filter_problem(CheckModularAirportLayout(st), ModularLayoutProblem::QueueLoop);
		CHECK(loops == Issues{
			{ModularLayoutProblem::QueueLoop, at(7, 3)},
			{ModularLayoutProblem::QueueLoop, at(6, 4)},
			{ModularLayoutProblem::QueueLoop, at(8, 4)},
			{ModularLayoutProblem::QueueLoop, at(7, 5)},
		});
	}

	SECTION("3C: Occupied-stand shortcut QueueLoop is caught by layout check") {
		Station *st = build_pic({
			"    ..S...... ",
			"    .   RRRR. ",
			"    .   .   . ",
			"    S<.>.   . ",
			"    v ^ vD  . ",
			"    . . ..... ",
			"    . . .   . ",
			"    . .<.   . ",
			"    . .     . ",
			"    . RRRR  . ",
			"    ......... ",
		}, {
			{1, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW, false},
			{9, RUF_LANDING | RUF_DIR_LOW, false},
		});
		const Issues loops = filter_problem(CheckModularAirportLayout(st), ModularLayoutProblem::QueueLoop);
		CHECK(loops == Issues{
			{ModularLayoutProblem::QueueLoop, at(7, 3)},
			{ModularLayoutProblem::QueueLoop, at(6, 4)},
			{ModularLayoutProblem::QueueLoop, at(8, 4)},
			{ModularLayoutProblem::QueueLoop, at(7, 7)},
		});
	}

	SECTION("4A & 4B: Jet-reachable stand with only a short takeoff runway is flagged NoWayOut") {
		Station *st_4a = build_pic({
			"RRRRRR",
			".     ",
			"S     ",
			".     ",
			"rrrr  ",
			"      ",
			"RRRRRR",
		}, {
			{0, RUF_LANDING | RUF_DIR_HIGH, true},
			{4, RUF_TAKEOFF | RUF_DIR_HIGH, false},
			{6, RUF_TAKEOFF | RUF_DIR_HIGH, true},
		});
		CHECK(filter_problem(CheckModularAirportLayout(st_4a), ModularLayoutProblem::NoWayOut) == Issues{
			{ModularLayoutProblem::NoWayOut, at(0, 2)},
		});

		Station *st_4b = build_pic({
			"RRRRRR",
			"v     ",
			"S     ",
			".     ",
			"rrrr  ",
		}, {
			{0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH, true},
			{4, RUF_TAKEOFF | RUF_DIR_HIGH, false},
		});
		CHECK(filter_problem(CheckModularAirportLayout(st_4b), ModularLayoutProblem::NoWayOut) == Issues{
			{ModularLayoutProblem::NoWayOut, at(0, 2)},
		});

		/* An isolated small-plane concourse unreachable from the large landing runway is sound. */
		Station *st_isolated_small = build_pic({
			"RRRRRR",
			".     ",
			"S     ",
			"      ",
			"rrrr  ",
			".     ",
			"S     ",
		}, {
			{0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH, true},
			{4, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH, false},
		});
		CHECK(CheckModularAirportLayout(st_isolated_small).empty());
	}

	SECTION("4C: Jet-only crossing QueueLoop is caught by layout check") {
		Station *st = build_pic({
			"       E.rrrr ",
			"       RRRR   ",
			"RRRRRR  .     ",
			"     ..>.     ",
			"     ^  v     ",
			"     ..<.     ",
			"     .  v     ",
			"RRRRRR  Srrrr ",
		}, {
			{0, RUF_TAKEOFF | RUF_DIR_HIGH, false},
			{1, RUF_LANDING | RUF_DIR_HIGH, false},
			{2, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_LOW, true},
			{7, RUF_LANDING | RUF_DIR_HIGH, true},
		});
		for (uint x = 9; x <= 12; x++) {
			ModularAirportTileData *d = st->airport.GetModularTileData(at(x, 7));
			REQUIRE(d != nullptr);
			d->runway_flags = RUF_TAKEOFF | RUF_DIR_HIGH;
		}
		st->airport.MarkLayoutDirty();
		const Issues loops = filter_problem(CheckModularAirportLayout(st), ModularLayoutProblem::QueueLoop);
		CHECK(loops == Issues{
			{ModularLayoutProblem::QueueLoop, at(7, 3)},
			{ModularLayoutProblem::QueueLoop, at(5, 4)},
			{ModularLayoutProblem::QueueLoop, at(8, 4)},
			{ModularLayoutProblem::QueueLoop, at(7, 5)},
		});
	}

	SECTION("5A: Computed heli takeoff tile avoids unreachable aprons and retarget escapes unreachable goals") {
		Station *st = build_pic({
			"RRRRRR",
			"v     ",
			"....  ",
			"v     ",
			"......",
			"  SS .",
			"     .",
			"RRRRRR",
		}, {
			{0, RUF_LANDING | RUF_DIR_LOW, true},
			{7, RUF_TAKEOFF | RUF_DIR_LOW, true},
		});
		CHECK(CheckModularAirportLayout(st).empty());
		EnsureModularHeliTilesValid(st);
		const TileIndex ht = st->airport.modular_heli_takeoff_tile;
		REQUIRE(ht != INVALID_TILE);
		/* Chosen tile must be reachable from both stands (not the upper apron (2,2) behind v). */
		CHECK(FindAirportGroundPath(st, at(2, 5), ht, nullptr, false, false, GroundPathRestriction::None).found);
		CHECK(FindAirportGroundPath(st, at(3, 5), ht, nullptr, false, false, GroundPathRestriction::None).found);

		/* Even if a helicopter already holds an unreachable computed tile goal, retarget escapes. */
		SetupAircraftPool();
		Aircraft *heli = make_ac(VehicleID(10), VehicleID(11), heli_engine, AIR_HELICOPTER, st, at(2, 5));
		heli->ground_path_goal = at(2, 2);
		heli->modular_ground_target = MGT_HELI_TAKEOFF_TILE;
		heli->taxi_wait_counter = 128;
		CHECK(TryRetargetModularGroundGoal(heli, st));
		CHECK(FindAirportGroundPath(st, heli->tile, heli->ground_path_goal, nullptr, true, false, GroundPathRestriction::None).found);

		/* A hidden helicopter inside a hangar falling back to vertical liftoff must leave the hangar. */
		Station *st_hangar_only = build_pic({
			"N",
		}, {});
		SetupAircraftPool();
		Aircraft *hidden_heli = make_ac(VehicleID(20), VehicleID(21), heli_engine, AIR_HELICOPTER, st_hangar_only, at(0, 0));
		hidden_heli->state = HANGAR;
		hidden_heli->vehstatus.Set(VehState::Hidden);
		hidden_heli->Next()->vehstatus.Set(VehState::Hidden);
		hidden_heli->ground_path_goal = at(0, 0);
		hidden_heli->modular_ground_target = MGT_HELI_TAKEOFF_TILE;
		hidden_heli->taxi_wait_counter = 128;
		CHECK(TryRetargetModularGroundGoal(hidden_heli, st_hangar_only));
		CHECK(hidden_heli->state == HELITAKEOFF);
		CHECK_FALSE(hidden_heli->vehstatus.Test(VehState::Hidden));
	}

	SECTION("5B: Computed heli takeoff tile avoids arrival-only one-way queues and falls back to runway") {
		Station *st = build_pic({
			"RRRRRR",
			"v    .",
			".... .",
			"v    .",
			"......",
			"  S   ",
		}, {
			{0, RUF_DEFAULT, true},
		});
		CHECK(CheckModularAirportLayout(st).empty());
		EnsureModularHeliTilesValid(st);
		const TileIndex ht = st->airport.modular_heli_takeoff_tile;
		/* Picks (5,2) on the open right apron instead of (2,2) behind arrival-only v at (0,1). */
		CHECK(ht == at(5, 2));
		AirportGroundPath to_ht = FindAirportGroundPath(st, at(2, 5), ht, nullptr, false, false, GroundPathRestriction::None);
		REQUIRE(to_ht.found);
		CHECK(std::find(to_ht.tiles.begin(), to_ht.tiles.end(), at(0, 1)) == to_ht.tiles.end());

		/* Even when EVERY parkable apron lies behind an arrival-only one-way queue (every
		 * stand-adjacent apron is next to S, leaving only (2,2) upstream of v), takeoff must
		 * fall back to the runway end (whose departure queues are protected) rather than
		 * picking an apron behind a non-departure one-way tile. */
		Station *st_no_clean_apron = build_pic({
			"RRRRRR",
			"v  ^  ",
			"...^  ",
			"v  ^  ",
			".S.^  ",
		}, {
			{0, RUF_DEFAULT, true},
		});
		CHECK(CheckModularAirportLayout(st_no_clean_apron).empty());
		EnsureModularHeliTilesValid(st_no_clean_apron);
		const TileIndex ht2 = st_no_clean_apron->airport.modular_heli_takeoff_tile;
		REQUIRE(ht2 != INVALID_TILE);
		const ModularAirportTileData *ht2_data = st_no_clean_apron->airport.GetModularTileData(ht2);
		REQUIRE(ht2_data != nullptr);
		CHECK(IsModularRunwayEndPiece(ht2_data->piece_type));
	}

	SECTION("5C: Helipad-to-hangar QueueLoop is caught by layout check") {
		/* Two hangars (E facing +X at (0,0), W facing -X at (4,2)) and two helipads on the
		 * opposite corners of a 4-tile clockwise one-way ring:
		 *   E -> P(0,2) traverses Q1(2,0) -> Q2(3,1) -> Q3(2,2)
		 *   W -> P(4,0) traverses Q3(2,2) -> Q4(1,1) -> Q1(2,0)
		 * All four ring tiles lie on a real helipad-to-hangar QueueLoop. */
		Station *st_loop = build_pic({
			"E.>.P",
			" ^ v ",
			"P.<.W",
		}, {});
		const Issues loops = filter_problem(CheckModularAirportLayout(st_loop), ModularLayoutProblem::QueueLoop);
		CHECK(loops == Issues{
			{ModularLayoutProblem::QueueLoop, at(2, 0)},
			{ModularLayoutProblem::QueueLoop, at(1, 1)},
			{ModularLayoutProblem::QueueLoop, at(3, 1)},
			{ModularLayoutProblem::QueueLoop, at(2, 2)},
		});

		/* A sound helipad + hangar airport produces no warnings. */
		Station *st_clean = build_pic({
			" P..P ",
			"  ..  ",
			"  N   ",
		}, {});
		CHECK(CheckModularAirportLayout(st_clean).empty());
	}

	SECTION("6: Transient stand occupancy does not poison crossing-required path cache") {
		ClearModularAirportCrossingPathCache();
		Station *st = build_pic({
			"    D     ",
			"    ..... ",
			"    ^   . ",
			" RRRRRR . ",
			" ...SS... ",
			" .        ",
			" RRRRRR   ",
		}, {
			{3, RUF_LANDING | RUF_DIR_HIGH, true},
			{6, RUF_TAKEOFF | RUF_DIR_HIGH, true},
		});
		CHECK(CheckModularAirportLayout(st).empty());
		const TileIndex s1 = at(4, 4), s2 = at(5, 4), h = at(4, 0), q = at(4, 2);

		SetupAircraftPool();
		Aircraft *blocker_s2 = CreateBlockerOnTile(st, VehicleID(50), s2);
		Aircraft *p1 = make_ac(VehicleID(10), VehicleID(11), prop_engine, AIR_AIRCRAFT, st, s1);
		AirportGroundPath crossing_path = FindAirportGroundPath(st, s1, h, p1, false, true, GroundPathRestriction::FixedWing);
		REQUIRE(crossing_path.found);
		CHECK(crossing_path.tiles.size() == 5);
		/* Strict failed only because S2 was occupied; the saved crossing cache must stay clean. */
		CHECK(_modular_airport_crossing_required_path_cache.empty());

		/* Once S2 empties and q is occupied, p1 immediately routes strictly through S2 to H. */
		ClearTaxiPathReservation(blocker_s2, INVALID_TILE, true, false);
		blocker_s2->tile = TileIndex{};
		CreateBlockerOnTile(st, VehicleID(51), q);
		p1->ground_path_goal = h;
		p1->modular_ground_target = MGT_HANGAR;
		for (int t = 0; t < 120; t++) {
			TimerGameTick::counter++;
			if (p1->tile != s1) break;
			AirportMoveModular(p1, st);
		}
		CHECK(p1->tile != s1);
		CHECK(p1->taxi_wait_counter == 0);
		ClearModularAirportCrossingPathCache();
	}

	SECTION("7: Waiting aircraft on a safe stop reroutes round a blocked stale taxi_path") {
		Station *st = build_pic({
			".RRRRRR    ",
			",     v    ",
			".....>.    ",
			"  ^ S vD   ",
			"  . .>.....",
			"  ..<..   .",
			"  .       .",
			"  RRRRRR...",
		}, {
			{0, RUF_LANDING | RUF_TAKEOFF | RUF_DIR_HIGH, true},
			{7, RUF_LANDING | RUF_DIR_LOW, true},
		});
		const TileIndex s = at(4, 3), h = at(7, 3);
		const TileIndex q1 = at(5, 2), q2 = at(6, 3), q3 = at(4, 5), q4 = at(2, 3);

		SetupAircraftPool();
		TaxiPath p4_normal = BuildTaxiPath(st, at(2, 7), h, nullptr, false, GroundPathRestriction::FixedWing);
		REQUIRE(p4_normal.valid);
		auto it_q4 = std::find(p4_normal.tiles.begin(), p4_normal.tiles.end(), q4);
		REQUIRE(it_q4 != p4_normal.tiles.end());
		REQUIRE(std::find(p4_normal.tiles.begin(), p4_normal.tiles.end(), q1) != p4_normal.tiles.end());

		Aircraft *p1 = make_ac(VehicleID(10), VehicleID(11), prop_engine, AIR_AIRCRAFT, st, q1);
		Aircraft *p2 = make_ac(VehicleID(12), VehicleID(13), prop_engine, AIR_AIRCRAFT, st, q2);
		Aircraft *p3 = make_ac(VehicleID(14), VehicleID(15), prop_engine, AIR_AIRCRAFT, st, q3);
		Aircraft *p4 = make_ac(VehicleID(16), VehicleID(17), prop_engine, AIR_AIRCRAFT, st, q4);
		PlaceAircraftOnTile(p1, q1, Direction::SW);
		PlaceAircraftOnTile(p2, q2, Direction::SE);
		PlaceAircraftOnTile(p3, q3, Direction::NE);
		PlaceAircraftOnTile(p4, q4, Direction::NW);
		p1->ground_path_goal = h;
		p1->modular_ground_target = MGT_HANGAR;
		p2->ground_path_goal = s;
		p2->modular_ground_target = MGT_TERMINAL;
		p3->ground_path_goal = s;
		p3->modular_ground_target = MGT_TERMINAL;
		p4->ground_path_goal = h;
		p4->modular_ground_target = MGT_HANGAR;
		p4->taxi_path = std::make_unique<TaxiPath>(std::move(p4_normal));
		p4->taxi_path_index = static_cast<uint16_t>(std::distance(p4->taxi_path->tiles.begin(), it_q4));
		p4->taxi_current_segment = FindTaxiSegmentIndex(p4->taxi_path.get(), p4->taxi_path_index);

		std::vector<Aircraft *> planes{p1, p2, p3, p4};
		for (int t = 0; t < 220; t++) {
			TimerGameTick::counter++;
			for (Aircraft *v : planes) {
				if (v->ground_path_goal != INVALID_TILE || v->taxi_path != nullptr) {
					AirportMoveModular(v, st);
				}
			}
		}
		/* p4 must have swapped off its stale path through q1 onto the open bypass. */
		CHECK(p4->tile != q4);

		/* Also verify the stand case: an aircraft waiting on its parked stand with a stale
		 * route through a blocked lane must reroute onto an open parallel lane to the same goal. */
		Station *st_stand = build_pic({
			"RRRRRR",
			"...   ",
			"S..W  ",
		}, {
			{0, RUF_DEFAULT, true},
		});
		const TileIndex stand = at(0, 2);
		const TileIndex hangar = at(3, 2);
		const TileIndex blocked_lane = at(1, 2);
		SetupAircraftPool();
		Aircraft *on_stand = make_ac(VehicleID(30), VehicleID(31), prop_engine, AIR_AIRCRAFT, st_stand, stand);
		TaxiPath stale = BuildTaxiPath(st_stand, stand, hangar, nullptr, false, GroundPathRestriction::FixedWing);
		REQUIRE(stale.valid);
		REQUIRE(std::find(stale.tiles.begin(), stale.tiles.end(), blocked_lane) != stale.tiles.end());
		on_stand->ground_path_goal = hangar;
		on_stand->modular_ground_target = MGT_HANGAR;
		on_stand->taxi_path = std::make_unique<TaxiPath>(std::move(stale));
		on_stand->taxi_path_index = 0;
		on_stand->taxi_current_segment = FindTaxiSegmentIndex(on_stand->taxi_path.get(), 0);
		CreateBlockerOnTile(st_stand, VehicleID(32), blocked_lane);

		for (int t = 0; t < 260; t++) {
			TimerGameTick::counter++;
			if (on_stand->tile != stand) break;
			AirportMoveModular(on_stand, st_stand);
		}
		CHECK(on_stand->tile != stand);
	}

	_settings_game.vehicle.plane_speed = saved_plane_speed;
	_settings_game.order.no_servicing_if_no_breakdowns = saved_no_serv;
	_settings_game.difficulty.vehicle_breakdowns = saved_breakdowns;
	_company_pool.CleanPool();
}
