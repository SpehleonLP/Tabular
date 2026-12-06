#include <gtest/gtest.h>
#include "record_matchers.h"
#include "tabular/pick.h"
#include "tabular/relation.h"

#include <optional>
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
