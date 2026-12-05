#include <gtest/gtest.h>
#include "record_matchers.h"
#include "tabular/relation.h"

#include <string>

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
	EXPECT_TRUE(HasError(s.record, "validation", "gate")) << s.text();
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
	EXPECT_TRUE(HasError(s.record, "validation", "third gate")) << s.text();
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
	EXPECT_TRUE(HasError(s.record, "validation", "bridge table has no bands")) << s.text();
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
	EXPECT_TRUE(HasError(s.record, "validation", "2 key columns")) << s.text();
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
	EXPECT_TRUE(HasError(s.record, "validation", "gate")) << s.text();
	EXPECT_TRUE(HasError(s.record, "validation", "2 key columns")) << s.text();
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
