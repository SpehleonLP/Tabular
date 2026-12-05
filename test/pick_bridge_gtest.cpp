#include <gtest/gtest.h>
#include "record_matchers.h"
#include "tabular/pick.h"
#include "tabular/relation.h"
#include "tabular/rows_csv.h"
#include "cityhash/src/city.h"

#include <string>
#include <string_view>

using namespace tabular;
using namespace tabular_test;

namespace
{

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

TEST(PickBridgeSchema, ABridgeTableDeclaresGatesFromAndWait)
{
	auto s = ReadSchema(kBridge, "bridge.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	table_def const& def = s->tables()[0];
	EXPECT_EQ(def.pick, pick_policy::Bridge);
	EXPECT_EQ(def.ranking, UINT32_MAX);
	EXPECT_EQ(def.key_count, 1u);
	EXPECT_EQ(def.from_column, 0u);
	EXPECT_EQ(def.gates[0], 1u);
	EXPECT_EQ(def.gates[1], 2u);
	EXPECT_EQ(def.wait, 2u);
}

TEST(PickBridgeSchema, WaitIsOptional)
{
	auto s = ReadSchema(R"(
[table b
  (input mode flags)
  (pick bridge)
  (order to)]
mode: flags, >to, steps: command
)", "bridge.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	table_def const& def = s->tables()[0];
	EXPECT_EQ(def.wait, UINT32_MAX);
	EXPECT_EQ(def.from_column, UINT32_MAX);
	EXPECT_EQ(def.gates[0], 0u);
	EXPECT_EQ(def.gates[1], UINT32_MAX);
}

TEST(PickBridgeSchema, WaitMustNameAGate)
{
	auto s = ReadSchema(R"(
[table b
  (input mode flags)
  (pick bridge to)
  (order to)]
mode: flags, >to, steps: command
)", "bridge.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasError(s.record, "validation", "'to'")) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "the wait 'to' is not a gate", "table b")) << s.text();
}

TEST(PickBridgeSchema, ThreeGatesAreRefused)
{
	auto s = ReadSchema(R"(
[table b
  (input a flags)
  (input b flags)
  (input c flags)
  (pick bridge)
  (order to)]
a: flags, b: flags, c: flags, >to, steps: command
)", "bridge.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasError(s.record, "validation", "is a third gate; a bridge table has one or two gates")) << s.text();
}

TEST(PickBridgeSchema, AHashInputOutsideABridgeTableIsRefused)
{
	auto s = ReadSchema(R"(
[table t
  (input from hash)
  (input mode flags)
  (pick best)
  (order k)]
from, mode: flags, >k: int, v: int
)", "bridge.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasError(s.record, "validation", "only a bridge table's input may be a hash")) << s.text();
}

TEST(PickBridgeSchema, ABandIsRefused)
{
	auto s = ReadSchema(R"(
[table b
  (input mode flags)
  (input t double 0..1)
  (pick bridge)
  (order to)]
mode: flags, t: band, >to, steps: command
)", "bridge.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasError(s.record, "validation", "is a band; a bridge table has no bands")) << s.text();
}

TEST(PickBridgeSchema, TwoKeysAreRefused)
{
	auto s = ReadSchema(R"(
[table b
  (input mode flags)
  (pick bridge)
  (order to also)]
mode: flags, >to, >also, steps: command
)", "bridge.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "has 2 key columns", "also")) << s.text();
}

TEST(PickBridgeSchema, EveryFaultOfEveryTableIsReported)
{
	auto s = ReadSchema(R"(
[table one
  (input mode flags)
  (pick bridge to)
  (order to)]
mode: flags, >to, steps: command

[table two
  (input mode flags)
  (pick bridge)
  (order to also)]
mode: flags, >to, >also, steps: command
)", "bridge.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "the wait 'to' is not a gate", "table one")) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "has 2 key columns", "table two")) << s.text();
}

TEST(PickBridgeSchema, TwoGatesStillRankNothing)
{
	auto s = ReadSchema(R"(
[table t
  (input a flags)
  (input b flags)
  (pick best)
  (order k)]
a: flags, b: flags, >k: int, v: int
)", "bridge.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasError(s.record, "validation", "ranks by two flags columns")) << s.text();
}

namespace
{

outcome<schema> Read(std::string_view text)
{
	return ReadSchema(text, "bridge.tabular");
}

size_t ErrorsAt(load_record const& record, std::string_view segment)
{
	size_t n = 0;
	for (load_entry const& entry : record.validation)
	{
		for (std::string const& part : entry.path)
		{
			n += part == segment ? 1 : 0;
		}
	}
	return n;
}

}

TEST(PickBridgeSchema, AKeyIsNotTheFromCondition)
{
	auto s = Read(R"(
[table b
  (input to hash)
  (input mode flags)
  (pick bridge)
  (order to)]
mode: flags, >to, steps: command
)");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "is the key", "to")) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "is the key", "table b")) << s.text();
}

TEST(PickBridgeSchema, AKeyIsNotAGate)
{
	auto s = Read(R"(
[table b
  (input to flags)
  (input mode flags)
  (pick bridge)
  (order to)]
mode: flags, >to: flags, steps: command
)");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "is the key", "to")) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "is the key", "table b")) << s.text();
}

// A bridge row's from is a hash and is compared with the key, so the key must be a hash too.
TEST(PickBridgeSchema, AnIntKeyIsRefused)
{
	auto s = Read(R"(
[table b
  (input mode flags)
  (pick bridge)
  (order to)]
mode: flags, >to: int, steps: command
)");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "is the key of a bridge table", "to")) << s.text();
}

TEST(PickBridgeSchema, AStringKeyIsRefused)
{
	auto s = Read(R"(
[table b
  (input mode flags)
  (pick bridge)
  (order to)]
mode: flags, >to: string, steps: command
)");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "is a string", "to")) << s.text();
}

TEST(PickBridgeSchema, ABridgeTableWithNoStepsIsRefused)
{
	auto s = Read(R"(
[table b
  (input mode flags)
  (pick bridge)
  (order to)]
mode: flags, >to
)");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "has no steps", "table b")) << s.text();
}

TEST(PickBridgeSchema, ABridgeTableWithNoGateIsRefused)
{
	auto s = Read(R"(
[table b
  (input from hash)
  (pick bridge)
  (order to)]
from, >to, steps: command
)");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "has no gate", "table b")) << s.text();
}

TEST(PickBridgeSchema, ASecondFromColumnIsRefused)
{
	auto s = Read(R"(
[table b
  (input from hash)
  (input also hash)
  (input mode flags)
  (pick bridge)
  (order to)]
from, also, mode: flags, >to, steps: command
)");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "is a second from column", "also")) << s.text();
}

TEST(PickBridgeSchema, ABandEdgeIsReportedOnce)
{
	auto s = Read(R"(
[table b
  (input mode flags)
  (input t double 0..1)
  (pick bridge)
  (order to)]
mode: flags, ^t: band, >to, steps: command
)");
	ASSERT_FALSE(s.has_value());
	EXPECT_EQ(ErrorsAt(s.record, "t"), 1u) << s.text();
}

TEST(PickBridgeSchema, APickBridgeNamesAtMostOneColumn)
{
	auto s = Read(R"(
[table b
  (input mode flags)
  (pick bridge mode mode)
  (order to)]
mode: flags, >to, steps: command
)");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasText(s.record, "at most one column")) << s.text();
}

namespace
{

int64_t Hash(std::string_view name)
{
	return static_cast<int64_t>(CityHash32(name.data(), name.size()));
}

constexpr std::string_view kHeader = "from,mode,phase,to,steps\n";

relation_store StoreOfBridge()
{
	auto s = ReadSchema(kBridge, "bridge.tabular");
	EXPECT_TRUE(s.has_value()) << s.text();
	return relation_store(std::move(*s));
}

// Loads rows (CSV lines under the header) as owner, and answers the load.
load_outcome LoadBridge(relation_store& store, std::string_view rows, uint64_t owner = 1)
{
	std::string const text = std::string(kHeader) + std::string(rows);
	return LoadCsv(store, csv_rows{0, owner, text});
}

relation_store LoadedBridge(std::string_view rows)
{
	relation_store store  = StoreOfBridge();
	auto           loaded = LoadBridge(store, rows);
	EXPECT_TRUE(loaded.has_value()) << loaded.text();
	return store;
}

bridge_answer Ask(relation_store const& store, std::string_view from, uint32_t mode, uint32_t phase, std::string_view to)
{
	cell const keys[]   = {cell::Integer(Hash(to))};
	cell const inputs[] = {cell::Integer(Hash(from)), cell::Integer(mode), cell::Integer(phase)};
	return PickBridge(*store.Version(0), pick_query{keys, inputs});
}

}

TEST(PickBridge, TheFirstHoldingRowHits)
{
	relation_store store = LoadedBridge(
		"run,2,0,walk,()\n"
		",1,0,walk,\"\"\"LandComplete\"\"\"\n"
		",3,0,walk,()\n");
	bridge_answer const a = Ask(store, "idle", 1, 0, "walk");
	EXPECT_EQ(a.outcome, bridge_outcome::Hit);
	EXPECT_EQ(a.row, 1u);
	EXPECT_EQ(store.CommandAt(0, 1, 4), "(\"LandComplete\")");
}

TEST(PickBridge, AnEarlierWildcardFromBeatsALaterSpecificOne)
{
	relation_store store = LoadedBridge(
		",2,0,walk,()\n"
		"run,0,0,walk,()\n");
	EXPECT_EQ(store.Value(0, 0, 0).i, 0) << "a blank from loads as hash 0, meaning any";
	bridge_answer const a = Ask(store, "run", 2, 0, "walk");
	EXPECT_EQ(a.outcome, bridge_outcome::Hit);
	EXPECT_EQ(a.row, 0u);
}

TEST(PickBridge, AGateOfZeroHoldsForAnyInput)
{
	relation_store store = LoadedBridge("run,0,0,walk,()\n");
	EXPECT_EQ(Ask(store, "run", 0b1000, 0b100, "walk").outcome, bridge_outcome::Hit);
	EXPECT_EQ(Ask(store, "run", 0, 0, "walk").outcome, bridge_outcome::Hit);
}

TEST(PickBridge, AGateHoldsOnAnySharedBit)
{
	relation_store store = LoadedBridge("run,6,0,walk,()\n");
	EXPECT_EQ(Ask(store, "run", 0b0010, 0, "walk").outcome, bridge_outcome::Hit);
	EXPECT_EQ(Ask(store, "run", 0b1000, 0, "walk").outcome, bridge_outcome::Miss);
}

TEST(PickBridge, PendingNamesTheLastRowThatFailedOnlyOnTheWaitGate)
{
	relation_store store = LoadedBridge(
		"walk,0,1,idle,()\n"
		"walk,0,2,idle,()\n"
		"walk,0,4,idle,()\n");
	bridge_answer const a = Ask(store, "walk", 0, 0, "idle");
	EXPECT_EQ(a.outcome, bridge_outcome::Pending);
	EXPECT_EQ(a.row, 2u);
	EXPECT_EQ(a.wait_bits, 4u);
}

TEST(PickBridge, ARowFailingAnotherGateIsNotPending)
{
	relation_store store = LoadedBridge("walk,1,2,idle,()\n");
	EXPECT_EQ(Ask(store, "walk", 2, 0, "idle").outcome, bridge_outcome::Miss);
}

TEST(PickBridge, AHitBeforeAPendingRowWins)
{
	relation_store store = LoadedBridge(
		"walk,0,1,idle,()\n"
		"walk,0,0,idle,()\n");
	bridge_answer const a = Ask(store, "walk", 0, 2, "idle");
	EXPECT_EQ(a.outcome, bridge_outcome::Hit);
	EXPECT_EQ(a.row, 1u);
}

TEST(PickBridge, ATargetWithNoRowsMisses)
{
	relation_store store = LoadedBridge("walk,0,0,idle,()\n");
	bridge_answer const a = Ask(store, "walk", 0, 0, "run");
	EXPECT_EQ(a.outcome, bridge_outcome::Miss);
	EXPECT_EQ(a.row, SIZE_MAX);
}

TEST(PickBridgeLoad, ABlankToIsRefusedNamingTheLine)
{
	relation_store store = StoreOfBridge();
	auto loaded = LoadBridge(store, "walk,0,0,idle,()\nwalk,0,0,,()\n");
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "empty", 3)) << loaded.text();
}

TEST(PickBridgeLoad, ARowFromAValueToItselfIsRefused)
{
	relation_store store = StoreOfBridge();
	auto loaded = LoadBridge(store, "walk,0,0,idle,()\nwalk,0,0,walk,()\n");
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "to itself", 3)) << loaded.text();
}

// A one-gate table leaves its second gate slot unused: the label and the cover test skip it.
TEST(PickBridgeLoad, AOneGateTableLabelsNoSecondGate)
{
	auto s = Read(R"(
[table b
  (input from hash)
  (input mode flags)
  (pick bridge)
  (order to)]
from, mode: flags, >to, steps: command
)");
	ASSERT_TRUE(s.has_value()) << s.text();
	relation_store store(std::move(*s));
	constexpr std::string_view header = "from,mode,to,steps\n";
	ASSERT_TRUE(LoadCsv(store, csv_rows{0, 1, std::string(header) + ",0,walk,()\n"}).has_value());
	auto loaded = LoadCsv(store, csv_rows{0, 2, std::string(header) + "run,2,walk,()\n"});
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasError(loaded.record, "validation", "owner 1's row (from 0, gates 0) covers it")) << loaded.text();
}

TEST(PickBridgeLoad, ARowAnEarlierRowCoversIsRefusedNamingBoth)
{
	relation_store store = StoreOfBridge();
	auto loaded = LoadBridge(store, ",0,0,walk,()\nrun,2,1,walk,()\n");
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorWithAtLine(loaded.record, "validation", {"line 3", "line 2", "never picked"}, 3)) << loaded.text();
}

TEST(PickBridgeLoad, ARowCoveredOnlyByTwoEarlierRowsTogetherLoads)
{
	relation_store store = StoreOfBridge();
	auto loaded = LoadBridge(store, "run,1,0,walk,()\nrun,2,0,walk,()\nrun,3,1,walk,()\n");
	EXPECT_TRUE(loaded.has_value()) << loaded.text();
}

TEST(PickBridgeLoad, ABridgeTableNeedsNoDefaultRow)
{
	relation_store store = StoreOfBridge();
	auto loaded = LoadBridge(store, "run,1,1,walk,()\n");
	EXPECT_TRUE(loaded.has_value()) << loaded.text();
}

TEST(PickBridgeLoad, TwoOwnersWithEqualFromToAndGatesAreRefused)
{
	relation_store store = StoreOfBridge();
	ASSERT_TRUE(LoadBridge(store, "run,1,1,walk,()\n", 1).has_value());
	auto loaded = LoadBridge(store, "run,1,1,walk,()\n", 2);
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasError(loaded.record, "validation", "two owners may not claim the same inputs")) << loaded.text();
}

TEST(PickBridgeLoad, EveryBadRowIsReported)
{
	relation_store store = StoreOfBridge();
	auto loaded = LoadBridge(store, "walk,0,0,walk,()\nrun,0,0,run,()\n");
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "to itself", 2)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "to itself", 3)) << loaded.text();
}

TEST(PickBridgeLoad, EveryCoveredRowIsReported)
{
	relation_store store = StoreOfBridge();
	auto loaded = LoadBridge(store, ",0,0,walk,()\nrun,1,0,walk,()\nrun,0,1,walk,()\n");
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "never picked", 3)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "never picked", 4)) << loaded.text();
}

TEST(PickBridgeLoad, ACoveredRowWithOtherWaitBitsLoadsAndIsPending)
{
	relation_store store = LoadedBridge("run,0,3,walk,()\nrun,0,1,walk,()\n");
	bridge_answer const a = Ask(store, "run", 0, 0, "walk");
	EXPECT_EQ(a.outcome, bridge_outcome::Pending);
	EXPECT_EQ(a.row, 1u);
	EXPECT_EQ(a.wait_bits, 1u);
}

TEST(PickBridgeLoad, ARowWithTheSameNonBlankWaitBitsAsAnEarlierRowLoads)
{
	relation_store store = LoadedBridge("run,0,1,walk,()\nrun,2,1,walk,()\n");
	EXPECT_EQ(Ask(store, "run", 0, 0, "walk").outcome, bridge_outcome::Pending);
}

TEST(PickBridgeLoad, ARowBetweenTwoEqualWaitRowsKeepsTheLaterOneAlive)
{
	relation_store store = LoadedBridge(
		",0,1,walk,()\n"
		"run,0,2,walk,()\n"
		",0,1,walk,()\n");
	bridge_answer const a = Ask(store, "run", 0, 0, "walk");
	EXPECT_EQ(a.outcome, bridge_outcome::Pending);
	EXPECT_EQ(a.row, 2u);
	EXPECT_EQ(a.wait_bits, 1u);
}

TEST(PickBridge, ARowOfALowerOwnerWinsWhereConditionsOverlapWithoutBeingEqual)
{
	relation_store store = StoreOfBridge();
	ASSERT_TRUE(LoadBridge(store, "run,3,0,walk,()\n", 2).has_value());
	ASSERT_TRUE(LoadBridge(store, "run,6,0,walk,()\n", 1).has_value());
	bridge_answer const a = Ask(store, "run", 2, 0, "walk");
	EXPECT_EQ(a.outcome, bridge_outcome::Hit);
	EXPECT_EQ(store.OwnerOf(0, a.row), 1u);
}

TEST(PickBridge, AQueryFromOfZeroMatchesOnlyBlankFromRows)
{
	relation_store store = LoadedBridge("run,0,0,walk,()\n,0,0,walk,()\n");
	cell const keys[]   = {cell::Integer(Hash("walk"))};
	cell const inputs[] = {cell::Integer(0), cell::Integer(0), cell::Integer(0)};
	bridge_answer const a = PickBridge(*store.Version(0), pick_query{keys, inputs});
	EXPECT_EQ(a.outcome, bridge_outcome::Hit);
	EXPECT_EQ(a.row, 1u);
}

TEST(PickBridgeLoad, AnEarlierRowWithNoWaitBitsKillsALaterOne)
{
	relation_store store = StoreOfBridge();
	auto loaded = LoadBridge(store, "run,0,0,walk,()\nrun,0,1,walk,()\n");
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "never picked", 3)) << loaded.text();
}

TEST(PickBridgeLoad, ACoveringRowOfALaterLoadIsNamedAtItsOwnLine)
{
	relation_store store = StoreOfBridge();
	ASSERT_TRUE(LoadBridge(store, "run,1,1,walk,()\n", 2).has_value());
	auto loaded = LoadBridge(store, "\n,0,0,walk,()\n", 1);
	ASSERT_FALSE(loaded.has_value());
	for (load_entry const& entry : loaded.record.validation)
	{
		EXPECT_NE(entry.line, 0) << loaded.text();
	}
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "never picked", 3)) << loaded.text();
}

TEST(PickBridge, AnEarlierPhaseOnlyFailureStaysPendingBesideALaterRowFailingBoth)
{
	relation_store store = LoadedBridge("walk,1,1,idle,()\nwalk,2,2,idle,()\n");
	bridge_answer const a = Ask(store, "walk", 1, 0, "idle");
	EXPECT_EQ(a.outcome, bridge_outcome::Pending);
	EXPECT_EQ(a.row, 0u);
	EXPECT_EQ(a.wait_bits, 1u);
}
