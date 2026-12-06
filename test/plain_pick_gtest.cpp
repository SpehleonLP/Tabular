#include <gtest/gtest.h>
#include "Support/allocationtestingsupport.h"
#include "cityhash/src/city.h"
#include "record_matchers.h"
#include "tabular/pick.h"
#include "tabular/relation.h"
#include "tabular/rows_csv.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace tabular;
using namespace tabular_test;

namespace
{

relation_store StoreFrom(std::string_view source)
{
	auto s = ReadSchema(source, "plain_pick.tabular");
	EXPECT_TRUE(s.has_value()) << s.text();
	return relation_store(s ? std::move(*s) : schema{});
}

// pick_gtest.cpp's lookup table: label (key), req (ranks by mode), clip.
constexpr std::string_view kRanked = R"(
[table lookup
  (input req flags)
  (order label)]
>label: int, req: flags, clip: int
)";

// pick_gtest.cpp's guarded table: label (key), window (band over t), when (script), clip.
constexpr std::string_view kGuarded = R"(
[table guarded
  (input window double 0..1)
  (order label)]
>label: int, window: band, when, clip: int
)";

// pick_gtest.cpp's kPhase, with its input ranged 0..1 as an animation phase is.
constexpr std::string_view kRangedPhase = R"(
[table phase
  (input window double 0..1)
  (pick or bits)
  (order clip)]
>clip: int, bits: flags, window: band
)";

// pick_weighted_gtest.cpp's kind (key), weight, item.
constexpr std::string_view kLoot = R"(
[table loot
  (pick weighted w)
  (order kind)]
>kind: int, w: double, item: int
)";

// pick_bridge_gtest.cpp's bridge table.
constexpr std::string_view kBridge = R"(
[table b
  (input from hash)
  (input mode flags)
  (input phase flags)
  (pick bridge phase)
  (order to)]
from, mode: flags, phase: flags, >to, steps: command
)";

}

TEST(PlainTable, ATableWithAScriptConditionIsRefusedNamingIt)
{
	relation_store store = StoreFrom(kGuarded);
	std::vector<cell> const values = {
		cell::Integer(1), cell::Vector(0.0f, 0.5f), cell::Integer(10),
		cell::Integer(1), cell::Vector(0.5f, 1.0f), cell::Integer(11),
	};
	std::vector<closure> const conditions = {closure{}, closure{}};
	load_rows rows;
	rows.owner      = 1;
	rows.count      = 2;
	rows.values     = values;
	rows.conditions = conditions;
	ASSERT_TRUE(LoadRows(store, rows).has_value());

	load_record record;
	std::optional<plain_table> plain = PlainTable(store.Version(0), record);
	EXPECT_FALSE(plain.has_value()) << "every when cell is blank, but the next load may fill one";
	ASSERT_EQ(ErrorCount(record, "validation"), 1u) << FormatLoadRecord(record);
	ASSERT_EQ(record.validation.size(), 1u);
	load_entry const& entry = record.validation[0];
	EXPECT_EQ(entry.path, (std::vector<std::string>{"guarded", "when"}));
	EXPECT_EQ(entry.text, "is a script condition; evaluating a plain table never runs script");
}

namespace
{

// A best table of `keys` keys, the last a fall-through key: `keys - 1` int keys, then `>f?`.
std::string WideFallThrough(size_t keys)
{
	std::string order  = "";
	std::string header = "";
	for (size_t k = 0; k + 1 < keys; ++k)
	{
		order  += " k" + std::to_string(k);
		header += ">k" + std::to_string(k) + ": int, ";
	}
	return "[table wide\n  (order" + order + " f)]\n" + header + ">f?, clip: int\n";
}

}

// KeyRun retries a fall-through on the stack for up to 16 keys; past that a pick
// would allocate, which a plain pick never does.
TEST(PlainTable, AFallThroughTableWiderThanTheInlineKeysIsRefused)
{
	relation_store fits = StoreFrom(WideFallThrough(16));
	load_record    fitsRecord;
	EXPECT_TRUE(PlainTable(fits.Version(0), fitsRecord).has_value()) << FormatLoadRecord(fitsRecord);

	relation_store wide = StoreFrom(WideFallThrough(17));
	load_record    record;
	EXPECT_FALSE(PlainTable(wide.Version(0), record).has_value());
	ASSERT_EQ(ErrorCount(record, "validation"), 1u) << FormatLoadRecord(record);
	EXPECT_EQ(record.validation[0].path, (std::vector<std::string>{"wide"}));
	EXPECT_EQ(record.validation[0].text,
		"has 17 keys and a fall-through key; a plain pick retries a fall-through on the stack, which holds 16 keys");
}

TEST(PlainTable, BestOrWeightedAndBridgeTablesQualify)
{
	struct table_case { std::string_view source; std::string_view name; };
	for (table_case const& t : {table_case{kRanked, "lookup"}, table_case{kRangedPhase, "phase"},
	                            table_case{kLoot, "loot"}, table_case{kBridge, "b"}})
	{
		relation_store store = StoreFrom(t.source);
		load_record    record;
		std::optional<plain_table> plain = PlainTable(store.Version(0), record);
		ASSERT_TRUE(plain.has_value()) << t.name << ": " << FormatLoadRecord(record);
		EXPECT_TRUE(record.validation.empty() && record.reading.empty()) << t.name;
		EXPECT_EQ(plain->version().definition().name, t.name);
	}
}

namespace
{

int64_t Hash(std::string_view text)
{
	return static_cast<int64_t>(CityHash32(text.data(), text.size()));
}

// Rows of three value cells each, by one owner.
load_outcome LoadTriples(relation_store& store, std::vector<std::array<cell, 3>> const& rows, uint64_t owner = 1)
{
	std::vector<cell> values;
	for (auto const& r : rows)
	{
		values.insert(values.end(), r.begin(), r.end());
	}
	load_rows command;
	command.owner  = owner;
	command.count  = rows.size();
	command.values = values;
	return LoadRows(store, command);
}

std::array<cell, 3> Ranked(int64_t label, int64_t req, int64_t clip)
{
	return {cell::Integer(label), cell::Integer(req), cell::Integer(clip)};
}

std::array<cell, 3> Phase(int64_t clip, int64_t bits, float lo, float hi)
{
	return {cell::Integer(clip), cell::Integer(bits), cell::Vector(lo, hi)};
}

std::array<cell, 3> Loot(int64_t kind, double weight, int64_t item)
{
	return {cell::Integer(kind), cell::Real(weight), cell::Integer(item)};
}

// pick_gtest.cpp's PhaseStore rows, ranged, plus a third clip whose bands overlap.
relation_store RangedPhaseStore()
{
	relation_store store = StoreFrom(kRangedPhase);
	EXPECT_EQ(RefusalOf(LoadTriples(store, {
		Phase(1, 1, 0.0f, 0.4f),
		Phase(2, 1, 0.0f, 0.3f), Phase(2, 2, 0.4f, 0.5f), Phase(2, 1, 0.6f, 0.9f),
		Phase(3, 1, 0.0f, 0.6f), Phase(3, 2, 0.3f, 0.9f), Phase(3, 4, 0.5f, 1.0f),
	})), "(accepted)");
	return store;
}

// Table 0 as a plain table; a refusal fails the calling test, which asserts the answer present.
std::optional<plain_table> Plain(relation_store const& store)
{
	load_record record;
	std::optional<plain_table> plain = PlainTable(store.Version(0), record);
	EXPECT_TRUE(plain.has_value()) << FormatLoadRecord(record);
	return plain;
}

// The checked pick's value, asserted present.
template<typename T>
T Checked(tl::expected<T, ErrorContext> const& answer)
{
	EXPECT_TRUE(answer.has_value()) << (answer ? std::string() : answer.error().format());
	return answer ? *answer : T{};
}

uint32_t PhaseOr(plain_table const& plain, int64_t clip, double t)
{
	cell const keys[]   = {cell::Integer(clip)};
	cell const inputs[] = {cell::Real(t)};
	return PickOr(plain, pick_query{keys, inputs});
}

uint32_t CheckedPhaseOr(relation_store const& store, int64_t clip, double t)
{
	cell const keys[]   = {cell::Integer(clip)};
	cell const inputs[] = {cell::Real(t)};
	return Checked(PickOr(store, 0, pick_query{keys, inputs}));
}

// The fall-through shape of effects_gtest.cpp's grazer brain, with no condition column.
constexpr std::string_view kFallThrough = R"(
[table fall
  (input window double 0..1)
  (order mode event)]
>mode, >event?, window: band, clip: int
)";

constexpr std::string_view kFallThroughRows = "mode,event,window,clip\n"
	"idle,,0..1,1\n"
	"idle,scared,0..1,2\n"
	"walk,,0..1,3\n";

}

TEST(PlainPick, AnswersAsTheCheckedPicks)
{
	std::mt19937 rng(20261206);

	relation_store ranked = StoreFrom(kRanked);
	std::vector<std::array<cell, 3>> rankedRows;
	for (int64_t label = 1; label <= 4; ++label)
	{
		for (int64_t req : {0, 1, 2, 3, 4})
		{
			rankedRows.push_back(Ranked(label, req, label * 10 + req));
		}
	}
	ASSERT_EQ(RefusalOf(LoadTriples(ranked, rankedRows)), "(accepted)");
	auto const rankedPlain = Plain(ranked);
	ASSERT_TRUE(rankedPlain.has_value());
	std::uniform_int_distribution<int64_t> label(0, 5);
	std::uniform_int_distribution<int64_t> flags(0, 15);
	for (int i = 0; i < 2000; ++i)
	{
		cell const keys[]   = {cell::Integer(label(rng))};
		cell const inputs[] = {cell::Integer(flags(rng))};
		pick_query const query{keys, inputs};
		ASSERT_EQ(PickBest(*rankedPlain, query), Checked(PickBest(ranked, 0, query)))
			<< "label " << keys[0].i << " flags " << inputs[0].i;
	}

	relation_store phase = RangedPhaseStore();
	auto const phasePlain = Plain(phase);
	ASSERT_TRUE(phasePlain.has_value());
	std::uniform_int_distribution<int64_t> clip(0, 4);
	std::uniform_real_distribution<double> t(0.0, 1.0);
	for (int i = 0; i < 2000; ++i)
	{
		int64_t const c = clip(rng);
		double const  x = t(rng);
		ASSERT_EQ(PhaseOr(*phasePlain, c, x), CheckedPhaseOr(phase, c, x)) << "clip " << c << " t " << x;
	}

	relation_store loot = StoreFrom(kLoot);
	ASSERT_EQ(RefusalOf(LoadTriples(loot, {Loot(1, 1, 10), Loot(1, 2, 11), Loot(1, 5, 12),
	                                       Loot(2, 3, 20), Loot(2, 0.5, 21), Loot(2, 1, 22)})), "(accepted)");
	auto const lootPlain = Plain(loot);
	ASSERT_TRUE(lootPlain.has_value());
	std::uniform_int_distribution<int64_t>  kind(0, 3);
	std::uniform_int_distribution<uint64_t> draw;
	for (int i = 0; i < 2000; ++i)
	{
		cell const     keys[] = {cell::Integer(kind(rng))};
		uint64_t const seed   = draw(rng);
		uint64_t const site   = draw(rng);
		pick_query const query{keys, {}};
		ASSERT_EQ(PickWeighted(*lootPlain, query, seed, site), Checked(PickWeighted(loot, 0, query, seed, site)))
			<< "kind " << keys[0].i << " seed " << seed << " site " << site;
	}
}

TEST(PlainPick, AllocatesNothing)
{
	if (!kCountsAllocations)
	{
		GTEST_SKIP() << "a sanitizer owns operator new in this build, so nothing counts allocations";
	}
	relation_store ranked = StoreFrom(kRanked);
	ASSERT_EQ(RefusalOf(LoadTriples(ranked, {Ranked(1, 0, 10), Ranked(1, 1, 11), Ranked(1, 2, 12)})), "(accepted)");
	relation_store phase = RangedPhaseStore();
	relation_store loot  = StoreFrom(kLoot);
	ASSERT_EQ(RefusalOf(LoadTriples(loot, {Loot(1, 1, 10), Loot(1, 2, 11)})), "(accepted)");
	auto const rankedPlain = Plain(ranked);
	ASSERT_TRUE(rankedPlain.has_value());
	auto const phasePlain = Plain(phase);
	ASSERT_TRUE(phasePlain.has_value());
	auto const lootPlain = Plain(loot);
	ASSERT_TRUE(lootPlain.has_value());

	cell const label[] = {cell::Integer(1)};
	cell const mode[]  = {cell::Integer(3)};
	cell const clip[]  = {cell::Integer(3)};
	cell const t[]     = {cell::Real(0.55)};
	AllocationCount count;
	std::optional<size_t> const best     = PickBest(*rankedPlain, pick_query{label, mode});
	uint32_t const              bits     = PickOr(*phasePlain, pick_query{clip, t});
	std::optional<size_t> const weighted = PickWeighted(*lootPlain, pick_query{label, {}}, 7, 9);
	size_t const allocations = count.Count();
	EXPECT_EQ(allocations, 0u);
	EXPECT_TRUE(best.has_value());
	EXPECT_EQ(bits, 7u);
	EXPECT_TRUE(weighted.has_value());
}

TEST(PlainPick, ACursorPastTheRangeIsClampedAsTheCheckedPickClampsIt)
{
	relation_store store = StoreFrom(kRangedPhase);
	ASSERT_EQ(RefusalOf(LoadTriples(store, {Phase(1, 2, 0.0f, 0.5f), Phase(1, 1, 0.9f, 1.0f)})), "(accepted)");
	auto const plain = Plain(store);
	ASSERT_TRUE(plain.has_value());
	for (double t : {1.0, std::nextafter(1.0, 0.0)})
	{
		EXPECT_EQ(PhaseOr(*plain, 1, t), 1u) << "t " << t;
		EXPECT_EQ(PhaseOr(*plain, 1, t), CheckedPhaseOr(store, 1, t)) << "t " << t;
	}
	EXPECT_EQ(PhaseOr(*plain, 1, -0.1), PhaseOr(*plain, 1, 0.0));
	EXPECT_EQ(PhaseOr(*plain, 1, -0.1), 2u);
	EXPECT_EQ(PhaseOr(*plain, 1, -0.1), CheckedPhaseOr(store, 1, -0.1));
}

TEST(PlainPick, AModeFlagWithTheHighBitAnswersAsTheCheckedPick)
{
	relation_store store = StoreFrom(kRanked);
	ASSERT_EQ(RefusalOf(LoadTriples(store, {Ranked(1, 0, 10), Ranked(1, int64_t(uint32_t(0x80000000u)), 11)})),
		"(accepted)");
	auto const plain = Plain(store);
	ASSERT_TRUE(plain.has_value());
	cell const keys[]   = {cell::Integer(1)};
	cell const inputs[] = {cell::Integer(int64_t(uint32_t(0x80000000u)))};
	pick_query const query{keys, inputs};
	std::optional<size_t> const checked = Checked(PickBest(store, 0, query));
	ASSERT_TRUE(checked.has_value());
	EXPECT_EQ(store.Value(0, *checked, 2).i, 11);
	EXPECT_EQ(PickBest(*plain, query), checked);
}

TEST(PlainPick, AKeyWithNoRunAnswersNothing)
{
	relation_store phase = RangedPhaseStore();
	auto const phasePlain = Plain(phase);
	ASSERT_TRUE(phasePlain.has_value());
	EXPECT_EQ(PhaseOr(*phasePlain, Hash("absent"), 0.25), 0u);

	relation_store ranked = StoreFrom(kRanked);
	ASSERT_EQ(RefusalOf(LoadTriples(ranked, {Ranked(1, 0, 10)})), "(accepted)");
	cell const absent[] = {cell::Integer(9)};
	cell const mode[]   = {cell::Integer(1)};
	auto const rankedPlain = Plain(ranked);
	ASSERT_TRUE(rankedPlain.has_value());
	EXPECT_EQ(PickBest(*rankedPlain, pick_query{absent, mode}), std::nullopt);

	relation_store loot = StoreFrom(kLoot);
	ASSERT_EQ(RefusalOf(LoadTriples(loot, {Loot(1, 1, 10)})), "(accepted)");
	auto const lootPlain = Plain(loot);
	ASSERT_TRUE(lootPlain.has_value());
	EXPECT_EQ(PickWeighted(*lootPlain, pick_query{absent, {}}, 1, 2), std::nullopt);
}

TEST(PlainPick, AHeldPlainTableKeepsItsVersionAcrossAReload)
{
	relation_store store = StoreFrom(kRangedPhase);
	ASSERT_EQ(RefusalOf(LoadTriples(store, {Phase(1, 1, 0.0f, 0.5f)})), "(accepted)");
	auto const held = Plain(store);
	ASSERT_TRUE(held.has_value());
	ASSERT_EQ(RefusalOf(LoadTriples(store, {Phase(2, 4, 0.0f, 0.5f)})), "(accepted)") << "the same owner's rows, replaced";

	EXPECT_EQ(PhaseOr(*held, 1, 0.25), 1u) << "the held version keeps the old clip";
	EXPECT_EQ(PhaseOr(*held, 2, 0.25), 0u);
	auto const fresh = Plain(store);
	ASSERT_TRUE(fresh.has_value());
	EXPECT_EQ(PhaseOr(*fresh, 1, 0.25), 0u);
	EXPECT_EQ(PhaseOr(*fresh, 2, 0.25), 4u) << "a fresh mint answers the new rows";
}

TEST(PlainPick, AFallThroughKeyFallsThroughAsTheCheckedPick)
{
	relation_store store = StoreFrom(kFallThrough);
	csv_rows load;
	load.owner = 1;
	load.text  = kFallThroughRows;
	ASSERT_EQ(RefusalOf(LoadCsv(store, load)), "(accepted)");
	auto const plain = Plain(store);
	ASSERT_TRUE(plain.has_value());

	cell const keys[]   = {cell::Integer(Hash("idle")), cell::Integer(Hash("sneeze"))};
	cell const inputs[] = {cell::Real(0.5)};
	pick_query const query{keys, inputs};
	std::optional<size_t> const checked = Checked(PickBest(store, 0, query));
	ASSERT_TRUE(checked.has_value());
	EXPECT_EQ(store.Value(0, *checked, 3).i, 1) << "sneeze has no run: idle's blank run answers";

	std::optional<size_t> picked;
	size_t                allocations = 0;
	if (kCountsAllocations)
	{
		AllocationCount count;
		picked      = PickBest(*plain, query);
		allocations = count.Count();
	}
	else
	{
		picked = PickBest(*plain, query);
	}
	EXPECT_EQ(picked, checked);
	EXPECT_EQ(allocations, 0u);
}
