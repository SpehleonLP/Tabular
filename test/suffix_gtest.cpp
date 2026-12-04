#include <gtest/gtest.h>
#include "tabular/document.h"
#include "record_matchers.h"
#include "tabular/relation.h"
#include "tabular/rows_csv.h"
#include "cityhash/src/city.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace tabular;
using namespace tabular_test;

namespace
{

bool Mentions(std::string const& message, std::string_view text)
{
	return message.find(text) != std::string::npos;
}

int64_t Hash(std::string_view name)
{
	return static_cast<int64_t>(CityHash32(name.data(), name.size()));
}

// An entry table: the state keys the row, and the cells after it are its command.
constexpr std::string_view kSchema = R"(
[table enter
  (order mode)]
>mode, command
)";

relation_store Store()
{
	auto s = ReadSchema(kSchema, "suffix.tabular");
	EXPECT_TRUE(s.has_value()) << (s ? std::string() : s.error().format());
	return relation_store(std::move(*s));
}

std::string Load(relation_store& store, std::string_view text, uint64_t owner = 1)
{
	auto loaded = LoadCsv(store, csv_rows{0, owner, text});
	return loaded ? std::string() : loaded.text();
}

load_outcome Try(relation_store& store, std::string_view text, uint64_t owner = 1)
{
	return LoadCsv(store, csv_rows{0, owner, text});
}

std::string CommandOf(relation_store const& store, size_t row)
{
	auto command = store.CommandAt(0, row, 1);
	return std::string(command);
}

}

// The suffix's cells are one sequence of commands, and the store keeps it as
// one list: the row's command is the list, whatever the cells were.
TEST(SuffixCsv, TheCellsAreOneListOfCommands)
{
	relation_store store = Store();
	ASSERT_EQ(Load(store,
		"mode, command\n"
		"eat, (anim chew), \"(message food \"\"eat\"\")\"\n"
		"idle, (anim stand)\n"
		"panic, (anim run), \"(message this \"\"calm\"\" :delay random(0.4, 1.0))\", (sound gasp)\n"), "");
	ASSERT_EQ(store.RowCount(0), 3u);
	// Rows sort by hash; find each by its key.
	for (size_t r = 0; r < 3; ++r)
	{
		int64_t const mode = store.Value(0, r, 0).i;
		if (mode == Hash("eat"))
		{
			EXPECT_EQ(CommandOf(store, r), "((anim chew) (message food \"eat\"))");
		}
		else if (mode == Hash("idle"))
		{
			EXPECT_EQ(CommandOf(store, r), "((anim stand))");
		}
		else
		{
			EXPECT_EQ(mode, Hash("panic"));
			EXPECT_EQ(CommandOf(store, r), "((anim run) (message this \"calm\" :delay random(0.4, 1.0)) (sound gasp))")
				<< "three commands are a three-item list";
		}
	}
}

// Cell boundaries mean nothing inside an open parenthesis: authors spread a
// command over cells to keep the spreadsheet's columns neat.
TEST(SuffixCsv, ACommandAcrossTwoCellsReadsAsInOne)
{
	relation_store one = Store();
	relation_store two = Store();
	ASSERT_EQ(Load(one, "mode,command\neat,(emit sound),(play  particle)\n"), "");
	ASSERT_EQ(Load(two, "mode,command\neat,(emit,sound),(play,particle)\n"), "");
	EXPECT_EQ(CommandOf(two, 0), "((emit sound) (play particle))");
	EXPECT_EQ(CommandOf(one, 0), "((emit sound) (play  particle))") << "spacing inside a cell is the author's";
}

TEST(SuffixCsv, AnEmptySuffixIsTheEmptyList)
{
	relation_store store = Store();
	ASSERT_EQ(Load(store, "mode, command\neat, (anim chew)\nidle,\nwalk\nrun, ,  ,\n"), "");
	ASSERT_EQ(store.RowCount(0), 4u);
	for (size_t r = 0; r < 4; ++r)
	{
		if (store.Value(0, r, 0).i != Hash("eat"))
		{
			EXPECT_EQ(CommandOf(store, r), "()") << "no suffix cell, a blank one or only padding: nothing to do";
		}
	}
}

// A cell written without its parentheses is one command, and a single word
// stays a word for the consumer to read (a clip, a :directive).
TEST(SuffixCsv, ACellOfSeveralItemsIsWrappedAndAWordStaysAWord)
{
	relation_store store = Store();
	ASSERT_EQ(Load(store, "mode,command\nfall,message this hard-land, idle, :lock, \"\"\"a b\"\"\", \"x y\"\n"), "");
	EXPECT_EQ(CommandOf(store, 0), "((message this hard-land) idle :lock \"a b\" (x y))")
		<< "a string is one item, so it is not wrapped; CSV's own quotes are not a string";
}

TEST(SuffixCsv, UnbalancedParenthesesAreRefusedNamingTheLine)
{
	relation_store store = Store();
	auto const open = Try(store, "mode,command\nidle,(anim stand)\neat,(anim chew\n");
	EXPECT_TRUE(HasErrorAtLine(open.record, "validation", "", 3)) << open.text();
	EXPECT_TRUE(HasError(open.record, "validation", "'(' that is never closed")) << open.text();
	EXPECT_EQ(store.RowCount(0), 0u) << "all or none";
	auto const closed = Try(store, "mode,command\neat,(anim chew))\n");
	EXPECT_TRUE(HasErrorAtLine(closed.record, "validation", "", 2)) << closed.text();
	EXPECT_TRUE(HasError(closed.record, "validation", "')' that closes nothing")) << closed.text();
}

// Wrapping a cell that is not whole by itself would guess where its
// parenthesis was meant to go; balancing alone is not enough, since a later
// cell can close what an earlier one opened into the wrong shape.
TEST(SuffixCsv, ACellOfSeveralItemsThatIsNotWholeIsRefused)
{
	relation_store store = Store();
	auto const split = Try(store, "mode,command\neat,message food (say, \"\"\"hi\"\")\"\n");
	EXPECT_TRUE(HasErrorAtLine(split.record, "validation", "", 2)) << split.text();
	EXPECT_TRUE(HasError(split.record, "validation", "'message food (say' holds several items and is not whole")) << split.text();
	auto const inside = Try(store, "mode,command\neat,a) (b\n");
	EXPECT_TRUE(HasErrorAtLine(inside.record, "validation", "", 2)) << inside.text();
	EXPECT_TRUE(HasError(inside.record, "validation", "'a) (b' holds several items and is not whole")) << inside.text();
	EXPECT_EQ(store.RowCount(0), 0u);
	ASSERT_EQ(Load(store, "mode,command\neat,(message food (say, \"\"\"hi\"\"))\"\n"), "")
		<< "a command that starts with '(' may run across cells";
	EXPECT_EQ(CommandOf(store, 0), "((message food (say \"hi\")))");
}

// The joined list must be one list, not just balanced text: cells `a)` and
// `(b` balance to `(a) (b)`, two lists.
TEST(SuffixCsv, CellsThatJoinIntoTwoListsAreRefused)
{
	relation_store store = Store();
	auto const refused = Try(store, "mode,command\neat,a), (b\n");
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "", 2)) << refused.text();
	EXPECT_TRUE(HasError(refused.record, "validation", "is not one list")) << refused.text();
}

// () is the explicit "do nothing", in a suffix as in a declared column, and
// so is an empty list written with space inside it.
TEST(SuffixCsv, AnEmptyListCellAddsNothing)
{
	relation_store store = Store();
	ASSERT_EQ(Load(store, "mode,command\nidle,()\neat,(),idle\nrun,( ),(  ),walk\nsit,( )\n"), "");
	EXPECT_EQ(CommandOf(store, 0), "()");
	EXPECT_EQ(CommandOf(store, 1), "(idle)");
	EXPECT_EQ(CommandOf(store, 2), "(walk)") << "( ) is () and adds no empty command";
	EXPECT_EQ(CommandOf(store, 3), "()");
}

// Cells are quoted (RFC 4180), so a string open at a cell's end is a comma
// inside it that split the cell: joining the cells would drop it.
TEST(SuffixCsv, AStringOpenAtACellsEndIsRefusedNamingTheLine)
{
	relation_store store = Store();
	auto const unquoted = Try(store, "mode,command\nidle,(anim stand)\neat,(say \"hi, there\")\n");
	EXPECT_TRUE(HasErrorAtLine(unquoted.record, "reading", "", 3)) << "the reader refuses a quote in an unquoted cell: " << unquoted.text();
	auto const split = Try(store, "mode,command\neat,\"(say \"\"hi\",\" there\"\")\"\n");
	EXPECT_TRUE(HasErrorAtLine(split.record, "validation", "", 2)) << split.text();
	EXPECT_TRUE(HasError(split.record, "validation", "the cell '(say \"hi' has a string that is never closed within it")) << split.text();
	EXPECT_EQ(store.RowCount(0), 0u);
	ASSERT_EQ(Load(store, "mode,command\neat,\"(say \"\"hi, there\"\")\"\n"), "") << "the quoted cell reads intact";
	EXPECT_EQ(CommandOf(store, 0), "((say \"hi, there\"))");
}

TEST(SuffixCsv, AnUnterminatedStringIsRefusedNamingTheLine)
{
	relation_store store = Store();
	auto const refused = Try(store, "mode,command\neat,\"(say \"\"hi)\"\n");
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "", 2)) << refused.text();
	EXPECT_TRUE(HasError(refused.record, "validation", "string that is never closed")) << refused.text();
	ASSERT_EQ(Load(store, "mode,command\neat,\"(say \"\"a \\\"\"quoted\\\"\" \\\\ word\"\")\"\n"), "")
		<< "\\\" and \\\\ are a string's escapes";
	EXPECT_EQ(CommandOf(store, 0), "((say \"a \\\"quoted\\\" \\\\ word\"))");
}

TEST(SuffixCsv, AHashInsideTheSuffixIsTextAndOnlyALineStartingWithOneIsAComment)
{
	relation_store store = Store();
	ASSERT_EQ(Load(store,
		"mode, command\n"
		"# a comment\n"
		"eat, (tag #1), (tag #2)\n"), "");
	ASSERT_EQ(store.RowCount(0), 1u);
	EXPECT_EQ(CommandOf(store, 0), "((tag #1) (tag #2))");
}

// The animation system's bridge table (spec Part 2, Bridge tables) as an
// ordinary table with a suffix: a clip is a bare word and a message is a
// (message ...) list, so quoting carries no meaning.
TEST(SuffixCsv, ABridgeRowIsOneListOfStepsAndMessages)
{
	constexpr std::string_view schema = R"(
[table bridge
  (pick none)]
from, phase, mode, to, steps: command
)";
	auto s = ReadSchema(schema, "bridge.tabular");
	ASSERT_TRUE(s.has_value()) << s.error().format();
	relation_store store(std::move(*s));
	auto loaded = LoadCsv(store, csv_rows{0, 1,
		"from,    phase, mode, to,    steps\n"
		"falling, hard,  _,    idle,  message this hard-land, :lock, hard-land, :unlock, stand-from-hard-land, idle\n"
		"_,       _,     _,    eat,   HeadDown\n"
		"eat,     _,     _,    chew,  HeadUp,     \"(message this \"\"chewed\"\")\"\n"});
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	ASSERT_EQ(store.RowCount(0), 3u);
	EXPECT_EQ(store.CommandAt(0, 0, 4), "((message this hard-land) :lock hard-land :unlock stand-from-hard-land idle)");
	EXPECT_EQ(store.CommandAt(0, 1, 4), "(HeadDown)");
	EXPECT_EQ(store.CommandAt(0, 2, 4), "(HeadUp (message this \"chewed\"))");
}

// The store checks the shape whichever surface writes the row.
TEST(SuffixStore, TheBuilderSurfaceIsShapeCheckedToo)
{
	relation_store store = Store();
	cell const                   values[]   = {cell::Integer(Hash("idle"))};
	std::string_view const       bad[]      = {"((anim stand)"};
	std::string const refused = [&]()
	{
		auto loaded = LoadRows(store, load_rows{0, 1, 1, values, bad});
		return loaded ? std::string() : loaded.text();
	}();
	EXPECT_TRUE(Mentions(refused, "never closed")) << refused;
	for (std::string_view const notOne : {"(a) (b)", "nop", "\"say\""})
	{
		std::string_view const texts[] = {notOne};
		auto loaded = LoadRows(store, load_rows{0, 1, 1, values, texts});
		ASSERT_FALSE(loaded.has_value()) << notOne;
		EXPECT_TRUE(Mentions(loaded.text(), "is not one list")) << loaded.text();
	}
	std::string_view const good[] = {"((anim stand))"};
	auto loaded = LoadRows(store, load_rows{0, 1, 1, values, good});
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	EXPECT_EQ(CommandOf(store, 0), "((anim stand))") << "the builder writes the list as the store keeps it";
}

// The header names the declared columns and then the suffix column, which is
// where the rest of every line begins. The reader needs it to know how many
// cells are columns.
TEST(SuffixCsv, TheHeaderMustEndWithTheSuffixColumn)
{
	relation_store store = Store();
	auto const missing = Try(store, "mode\nidle, (a)\n");
	EXPECT_TRUE(HasError(missing.record, "validation", "command")) << missing.text();
	EXPECT_TRUE(HasErrorAtLine(missing.record, "validation", "", 1)) << missing.text();

	auto const first = Try(store, "command, mode\n(a), idle\n");
	EXPECT_TRUE(HasError(first.record, "validation", "last")) << first.text();
	EXPECT_TRUE(HasErrorAtLine(first.record, "validation", "", 1)) << first.text();
}

TEST(SuffixCsv, AHeaderNamingAnExtraColumnIsRefused)
{
	relation_store store = Store();
	auto const refused = Try(store, "mode, command, extra\nidle, (a), 5\n");
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "", 1)) << refused.text();
	EXPECT_TRUE(HasError(refused.record, "validation", "extra")) << refused.text();
	EXPECT_EQ(store.RowCount(0), 0u);
}

TEST(SuffixCsv, TheSuffixFollowsSeveralDeclaredColumnsInHeaderOrder)
{
	constexpr std::string_view schema = R"(
[table moves
  (pick none)]
id: int, speed: double, steps: command
)";
	auto s = ReadSchema(schema, "moves.tabular");
	ASSERT_TRUE(s.has_value()) << s.error().format();
	relation_store store(std::move(*s));
	auto loaded = LoadCsv(store, csv_rows{0, 1, "speed, id, steps\n1.5, 7, (go, fast), (stop)\n"});
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	ASSERT_EQ(store.RowCount(0), 1u);
	EXPECT_EQ(store.Value(0, 0, 0).i, 7);
	EXPECT_EQ(store.Value(0, 0, 1).d, 1.5);
	EXPECT_EQ(store.CommandAt(0, 0, 2), "((go fast) (stop))") << "the cell boundary inside (go fast) means nothing";
}

TEST(SuffixSchema, TheSuffixIsOneMoreCommandColumnAfterTheDeclaredOnes)
{
	auto s = ReadSchema(kSchema, "suffix.tabular");
	ASSERT_TRUE(s.has_value()) << s.error().format();
	table_def const& def = s->tables()[0];
	ASSERT_EQ(def.columns.size(), 2u);
	EXPECT_EQ(def.columns[1].name, "command");
	EXPECT_EQ(def.columns[1].type, column_type::Command);
	EXPECT_TRUE(def.suffix);
}

TEST(SuffixSchema, TheBuilderTakesTheSameDeclaration)
{
	static add_column const columns[] = {{"id", column_type::Int}};
	create_table t{"table", columns};
	t.suffix = "rest";
	auto s = BuildSchema(std::span<create_table const>(&t, 1));
	ASSERT_TRUE(s.has_value()) << s.text();
	EXPECT_EQ(s->tables()[0].columns.size(), 2u);
	EXPECT_EQ(s->tables()[0].columns[1].name, "rest");
}

TEST(SuffixSchema, ASuffixNamingADeclaredColumnIsRefused)
{
	constexpr std::string_view schema = R"(
[table clash
  (pick none)]
command: int
)";
	auto s = ReadSchema(schema, "clash.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(Mentions(s.error().format(), "command")) << s.error().format();
}

TEST(SuffixSchema, TheBuilderRefusesAGridWithASuffixTheReaderNeverPasses)
{
	static grid_shape const shape{{"r", column_type::Int}, {"c", column_type::Int}, column_type::Int};
	create_table            table{"array", {}, nullptr, true, {}, pick_policy::None, UINT32_MAX, nullptr, &shape, "command"};
	auto                    s = BuildSchema(std::span<create_table const>(&table, 1));
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(Mentions(s.text(), "grid 'array' has axes and cells")) << s.text();
	EXPECT_TRUE(Mentions(s.text(), "suffix")) << s.text();
}

// Every command column holds a list of commands, so a declared one reads its
// one cell by the suffix's rule: a host never has to ask which kind of column
// a result came from.
TEST(SuffixCsv, ADeclaredCommandColumnIsAListOfCommandsToo)
{
	constexpr std::string_view schema = R"(
[table plain
  (pick none)]
on_spawn: command, id: int
)";
	auto s = ReadSchema(schema, "plain.tabular");
	ASSERT_TRUE(s.has_value()) << s.error().format();
	relation_store store(std::move(*s));
	auto loaded = LoadCsv(store, csv_rows{0, 1, "id, on_spawn\n1, anim chew\n2, (anim chew)\n3, ()\n4, idle\n"});
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	std::vector<std::string> got;
	for (size_t r = 0; r < 4; ++r)
	{
		auto command = store.CommandAt(0, r, 0);
		got.push_back(std::string(command));
	}
	EXPECT_EQ(got, (std::vector<std::string>{"((anim chew))", "((anim chew))", "()", "(idle)"}));
	auto blank = LoadCsv(store, csv_rows{0, 1, "id, on_spawn\n1,\n"});
	ASSERT_FALSE(blank.has_value()) << "a declared command cell left blank is still a slip; () does nothing";
	auto split = LoadCsv(store, csv_rows{0, 1, "id, on_spawn\n1, a) (b\n"});
	ASSERT_FALSE(split.has_value());
	EXPECT_TRUE(HasErrorAtLine(split.record, "validation", "'on_spawn'", 2)) << split.text();
}

TEST(SuffixCsv, ATableWithoutASuffixStillTakesACommaAsACellBoundary)
{
	constexpr std::string_view schema = R"(
[table plain
  (pick none)]
on_spawn: command, id: int
)";
	auto s = ReadSchema(schema, "plain.tabular");
	ASSERT_TRUE(s.has_value()) << s.error().format();
	relation_store store(std::move(*s));
	auto loaded = LoadCsv(store, csv_rows{0, 1, "id, on_spawn\n1, (a), (b)\n"});
	ASSERT_FALSE(loaded.has_value()) << "unquoted, the comma is a cell boundary and the extra cell a width error";
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "cells", 2)) << loaded.text();
}
