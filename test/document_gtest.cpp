#include <gtest/gtest.h>
#include "record_matchers.h"
#include "tabular/cell_rows.h"
#include "tabular/document.h"
#include "tabular/grid.h"
#include "tabular/machine.h"
#include "tabular/pick.h"
#include "cityhash/src/city.h"

#include <array>
#include <functional>
#include <sstream>
#include <string>
#include <string_view>

using namespace tabular;
using namespace tabular_test;

static bool Mentions(std::string const& message, std::string_view text)
{
	return message.find(text) != std::string::npos;
}

namespace
{

// A document table's compiled rows as plain lines, cells joined by ',' with no quoting: what the
// compiled cells say, for tests that compare one compilation with another.
std::string Flat(section_rows const& rows)
{
	std::string out;
	for (size_t r = 0; r < rows.cells->rows(); ++r)
	{
		for (size_t c = 0; c < rows.cells->width(r); ++c)
		{
			out += c == 0 ? "" : ",";
			out += rows.cells->cell(c, r);
		}
		out += '\n';
	}
	return out;
}

constexpr std::string_view kSpawnPoints = R"(
[table spawn_points
  (pick none)
  (order section package unique)]
>package, section, x: double, y: double
[table rules
  (pick none)]
when, then: command, mask: flags, count: int
)";

// The first entry the record holds, reading before validation: the fault the file is refused for first.
load_entry const& FirstEntry(load_record const& record)
{
	static load_entry const none;
	if (record.reading.empty() && record.validation.empty())
	{
		ADD_FAILURE() << "the record holds no entry";
		return none;
	}
	return record.reading.empty() ? record.validation.front() : record.reading.front();
}

uint32_t FirstLine(load_record const& record)
{
	return FirstEntry(record).line;
}

std::string const& FirstText(load_record const& record)
{
	return FirstEntry(record).text;
}

}

TEST(Document, BuildsEveryTableColumnAndOrder)
{
	auto s = ReadSchema(kSpawnPoints, "spawn.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	ASSERT_EQ(s->tables().size(), 2u);

	table_def const& spawn = s->tables()[0];
	EXPECT_EQ(spawn.name, "spawn_points");
	EXPECT_TRUE(spawn.read_only);
	ASSERT_EQ(spawn.columns.size(), 4u);
	EXPECT_EQ(spawn.columns[0].type, column_type::Hash);
	EXPECT_TRUE(spawn.columns[0].key);
	EXPECT_FALSE(spawn.columns[1].key);
	EXPECT_EQ(spawn.columns[3].type, column_type::Double);
	ASSERT_EQ(spawn.order.size(), 2u);
	EXPECT_EQ(spawn.order[0], 1u);   // by name: section is column 1
	EXPECT_EQ(spawn.order[1], 0u);
	EXPECT_TRUE(spawn.unique);

	table_def const& rules = s->tables()[1];
	EXPECT_TRUE(rules.read_only) << "a file's tables are all read-only";
	EXPECT_EQ(rules.order.size(), 0u);
	EXPECT_EQ(rules.columns[0].type, column_type::Condition);
	EXPECT_EQ(rules.columns[1].type, column_type::Command);
	EXPECT_EQ(rules.columns[2].type, column_type::Flags);
	EXPECT_EQ(rules.columns[3].type, column_type::Int);
}

TEST(Document, AnOrderNamingAMissingColumnIsRefused)
{
	auto s = ReadSchema("[table t (pick none) (order b)]\na: int\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasText(s.record, "'b'")) << s.text();
	EXPECT_EQ(s.record.where.string(), "t.tabular");
}

TEST(Document, AnUnknownTypeIsRefused)
{
	auto s = ReadSchema("[table t (pick none)]\na: vec3\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasText(s.record, "vec3")) << s.text();
	// The cell read; the name it gives names no type, which is meaning, as in an (input name type).
	EXPECT_TRUE(HasError(s.record, "validation", "vec3")) << s.text();
	EXPECT_TRUE(s.record.reading.empty()) << s.text();

	auto input = ReadSchema("[table t (pick none) (input w vec3)]\n>a: int\n", "t.tabular");
	ASSERT_FALSE(input.has_value());
	EXPECT_TRUE(HasError(input.record, "validation", "vec3")) << input.text();
	EXPECT_TRUE(input.record.reading.empty()) << input.text();
}

TEST(Document, AWarningInTheRecordDoesNotFailTheDocument)
{
	// No reader of a document pushes a Warning, so the entry is the caller's: a record is the caller's
	// to fill, and success is the reader's own answer, not what the record holds.
	load_record record;
	PushEntry(record.reading, load_severity::Warning, {}, 0, 0, "from an earlier read");
	auto document = ReadDocument("[table t (pick none)]\na: int\n", record);
	EXPECT_TRUE(document.has_value());
	EXPECT_EQ(record.reading.size(), 1u);
	EXPECT_TRUE(record.validation.empty());
}

TEST(Document, AMisspelledOptionIsRefusedNotIgnored)
{
	auto s = ReadSchema("[table t (pick none) (uniqe a)]\na: int\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasText(s.record, "uniqe")) << s.text();

	// Read as a column name, a misspelled flag is a missing column, not a quiet
	// non-unique table.
	auto flag = ReadSchema("[table t (pick none) (order a uniqe)]\na: int\n", "t.tabular");
	ASSERT_FALSE(flag.has_value());
	EXPECT_TRUE(HasText(flag.record, "uniqe")) << flag.text();
}

TEST(Document, MissingRequiredPartsAreRefused)
{
	EXPECT_FALSE(ReadSchema("[table (pick none)]\na: int\n", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table]", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table \"\" (pick none)]\na: int\n", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table t (pick none)]", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table t (pick none)]\na:\n", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table t (pick none)]\n>\n", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[something t]", "t.tabular").has_value());
}

TEST(Document, CoreRefusalsCarryTheLabel)
{
	// Two tables named t: BuildSchema refuses it, and the label says which file.
	auto s = ReadSchema(R"(
[table t (pick none)]
a: int
[table t (pick none)]
a: int
)", "dup.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_EQ(s.record.where.string(), "dup.tabular");
	EXPECT_TRUE(HasText(s.record, "is defined twice")) << s.text();
}

TEST(Document, MalformedBracketsAreRefused)
{
	auto s = ReadSchema("[table t (input a double\n", "bad.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_EQ(s.record.where.string(), "bad.tabular");
}

TEST(Document, ReadsTheVec2Type)
{
	auto s = ReadSchema("[table t (pick none)]\nat: vec2\n", "t.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	EXPECT_EQ(s->tables()[0].columns[0].type, column_type::Vec2);
}

TEST(Document, ReadsTheStringType)
{
	auto s = ReadSchema("[table t (pick none)]\n>n: string\n", "t.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	EXPECT_EQ(s->tables()[0].columns[0].type, column_type::String);
}

TEST(Document, APickedTableIsDeclaredByName)
{
	auto s = ReadSchema(R"(
[table phase
  (pick or bits)
  (input window double)
  (order clip)]
>clip: int, bits: flags, window: band
)", "phase.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	table_def const& def = s->tables()[0];
	EXPECT_EQ(def.pick, pick_policy::Or);
	EXPECT_EQ(def.output, 1u);
	EXPECT_EQ(def.columns[2].type, column_type::Band);
	EXPECT_EQ(def.columns[2].input, 0u);
}

TEST(Document, NoPickIsBest)
{
	constexpr std::string_view kBody = " (order clip)]\n>clip: int, v: int\n";
	auto none = ReadSchema(std::string("[table t") + std::string(kBody), "t.tabular");
	ASSERT_TRUE(none.has_value()) << none.text();
	EXPECT_EQ(none->tables()[0].pick, pick_policy::Best);

	auto spelled = ReadSchema(std::string("[table t (pick best)") + std::string(kBody), "t.tabular");
	ASSERT_TRUE(spelled.has_value()) << spelled.text();
	EXPECT_EQ(spelled->tables()[0].pick, pick_policy::Best);

	auto explicitNone = ReadSchema("[table t (pick none)]\nv: int\n", "t.tabular");
	ASSERT_TRUE(explicitNone.has_value()) << explicitNone.text();
	EXPECT_EQ(explicitNone->tables()[0].pick, pick_policy::None);
}

TEST(Document, EveryFileTableIsReadOnly)
{
	auto s = ReadSchema(R"(
[table a (pick none)]
v: int
[table b (pick all) (order clip)]
>clip: int
[table c (order clip)]
>clip: int
[grid g (rows r int) (columns c int) (cells int)]
)", "t.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	ASSERT_EQ(s->tables().size(), 4u);
	for (table_def const& def : s->tables())
	{
		EXPECT_TRUE(def.read_only) << def.name;
	}
	EXPECT_EQ(s->tables()[0].pick, pick_policy::None);
	EXPECT_EQ(s->tables()[1].pick, pick_policy::All);
}

TEST(Document, MutableIsRefused)
{
	auto s = ReadSchema("[table t (pick none) (mutable)]\na: int\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasText(s.record, "mutable")) << s.text();
	EXPECT_FALSE(ReadSchema("[table t (pick none) (read_only)]\na: int\n", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table t (pick none) mutable]\na: int\n", "t.tabular").has_value());
}

TEST(Document, AnUndeclaredInputOrOutputIsRefused)
{
	auto input = ReadSchema("[table t (pick none)]\nspeed: band\n", "t.tabular");
	ASSERT_FALSE(input.has_value());
	EXPECT_TRUE(HasText(input.record, "input 'speed'")) << input.text();

	auto output = ReadSchema("[table t (pick or bits)]\nclip: int\n", "t.tabular");
	ASSERT_FALSE(output.has_value());
	EXPECT_TRUE(HasText(output.record, "output 'bits'")) << output.text();
}

TEST(Document, AGridHasAxesAndCellsAndNoColumns)
{
	auto ok = ReadSchema("[grid g (rows creature hash) (columns kind hash) (cells command)]", "g.tabular");
	ASSERT_TRUE(ok.has_value()) << ok.text();
	table_def const& def = ok->tables()[0];
	EXPECT_TRUE(def.is_grid);
	EXPECT_EQ(def.grid_rows.name, "creature");
	EXPECT_EQ(def.grid_columns.name, "kind");
	EXPECT_EQ(def.grid_cells, column_type::Command);

	auto both = ReadSchema("[grid g (rows r int) (columns c int) (cells int) (input x double)]", "g.tabular");
	EXPECT_FALSE(both.has_value());

	auto lacking = ReadSchema("[grid g (rows r int) (cells int)]", "g.tabular");
	ASSERT_FALSE(lacking.has_value());
	EXPECT_TRUE(HasText(lacking.record, "columns")) << lacking.text();

	auto neither = ReadSchema("[table t (pick none)]", "t.tabular");
	ASSERT_FALSE(neither.has_value());
	EXPECT_TRUE(HasText(neither.record, "no columns")) << neither.text();
}

TEST(Document, AnEmptyInputOrOutputIsRefusedNotNone)
{
	auto output = ReadSchema("[table t (pick or \"\") (order clip)]\n>clip: int\n", "t.tabular");
	ASSERT_FALSE(output.has_value());
	EXPECT_TRUE(HasText(output.record, "output ''")) << output.text();
}

TEST(Document, ABandIsNamedInRefusals)
{
	auto s = ReadSchema("[table t (pick none) (input window double)]\n>window: band\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasText(s.record, "band")) << s.text();
	EXPECT_FALSE(HasText(s.record, "unknown type")) << s.text();
}

TEST(Document, AnInputReadsItsRange)
{
	auto s = ReadSchema(R"(
[table phase
  (pick or bits)
  (input window double -0.5..2)
  (order clip)]
>clip: int, bits: flags, window: band
)", "phase.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	input_def const& t = s->tables()[0].inputs[0];
	EXPECT_TRUE(t.ranged);
	EXPECT_EQ(t.lo, -0.5f);
	EXPECT_EQ(t.hi, 2.0f);

	auto bad = ReadSchema("[table phase (pick none) (input t double \"0-1\")]\nclip: int\n", "phase.tabular");
	ASSERT_FALSE(bad.has_value());
	EXPECT_TRUE(HasText(bad.record, "written lo..hi")) << bad.text();
}

TEST(Document, EveryOptionIsRead)
{
	auto s = ReadSchema(R"(
[table keys
  (order a b n unique)
  (domain a x y)
  (domain n 1 2)]
>a, >b?, >n: int, v: double, then: command
[table foreign
  (order f)
  (domain f keys.a)]
>f, v: int
[table bands
  (input win double 0..1 cyclic)
  (input m flags)
  (pick all)
  (order clip)]
>clip: int, ^win
[table ors
  (pick or bits)
  (order clip)]
>clip: int, bits: flags
[table weights
  (pick weighted w)
  (order clip)]
>clip: int, w: double
[table pivoted
  (input mood flags)
  (order label)
  (pivot mood cell: string)]
>label: int
[table ranked
  (input rank flags)
  (order clip)]
>clip: int, rank: flags
)", "all.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	ASSERT_EQ(s->tables().size(), 7u);

	table_def const& keys = s->tables()[0];
	EXPECT_EQ(keys.pick, pick_policy::Best);
	EXPECT_EQ(keys.key_count, 3u);
	EXPECT_TRUE(keys.unique);
	EXPECT_TRUE(keys.suffix);
	ASSERT_EQ(keys.domains.size(), 3u);
	EXPECT_EQ(keys.domains[0].kind, domain_kind::Members);
	EXPECT_EQ(keys.domains[1].kind, domain_kind::FallThrough);
	EXPECT_EQ(keys.domains[2].kind, domain_kind::Members);
	EXPECT_EQ(keys.domains[2].members.size(), 2u);

	EXPECT_EQ(s->tables()[1].domains[0].kind, domain_kind::Column);
	EXPECT_EQ(s->tables()[1].domains[0].table, 0u);
	EXPECT_EQ(s->tables()[1].domains[0].column, 0u);

	table_def const& bands = s->tables()[2];
	EXPECT_EQ(bands.pick, pick_policy::All);
	ASSERT_EQ(bands.inputs.size(), 2u);
	EXPECT_TRUE(bands.inputs[0].ranged);
	EXPECT_TRUE(bands.inputs[0].cyclic);
	EXPECT_EQ(bands.inputs[0].lo, 0.0f);
	EXPECT_EQ(bands.inputs[0].hi, 1.0f);
	EXPECT_EQ(bands.inputs[1].type, column_type::Flags);
	EXPECT_TRUE(bands.columns[1].edge);
	EXPECT_EQ(bands.columns[1].input, 0u);
	EXPECT_TRUE(bands.edges);

	EXPECT_EQ(s->tables()[3].pick, pick_policy::Or);
	EXPECT_EQ(s->tables()[3].output, 1u);
	EXPECT_EQ(s->tables()[4].pick, pick_policy::Weighted);
	EXPECT_EQ(s->tables()[4].weight, 1u);
	EXPECT_EQ(s->tables()[5].pivot_headers, 1u);
	EXPECT_EQ(s->tables()[5].pivot_cells, 2u);
	EXPECT_EQ(s->tables()[6].columns[1].input, 0u);
	EXPECT_EQ(s->tables()[6].ranking, 1u);
	for (table_def const& def : s->tables())
	{
		EXPECT_TRUE(def.read_only) << def.name;
	}
}

TEST(Document, RepeatedOptionIsRefused)
{
	auto pick = ReadSchema("[table t (pick best) (pick best)]\na: int\n", "t.tabular");
	ASSERT_FALSE(pick.has_value());
	EXPECT_TRUE(HasText(pick.record, "pick")) << pick.text();

	auto order = ReadSchema("[table t (pick none) (order a) (order a)]\na: int\n", "t.tabular");
	ASSERT_FALSE(order.has_value());
	EXPECT_TRUE(HasText(order.record, "order")) << order.text();

	auto domain = ReadSchema("[table t (domain a x) (domain a y)]\n>a, v: int\n", "t.tabular");
	ASSERT_FALSE(domain.has_value());
	EXPECT_TRUE(HasText(domain.record, "domain")) << domain.text();

	auto grid = ReadSchema("[grid g (rows r int) (rows r int) (columns c int) (cells int)]", "g.tabular");
	ASSERT_FALSE(grid.has_value());
	EXPECT_TRUE(HasText(grid.record, "rows")) << grid.text();
}

TEST(Document, OptionOnWrongHeadIsRefused)
{
	auto table = ReadSchema("[table t (pick none) (cells int)]\na: int\n", "t.tabular");
	ASSERT_FALSE(table.has_value());
	EXPECT_TRUE(HasText(table.record, "cells")) << table.text();

	auto grid = ReadSchema("[grid g (rows r int) (columns c int) (cells int) (pick all)]", "g.tabular");
	ASSERT_FALSE(grid.has_value());
	EXPECT_TRUE(HasText(grid.record, "pick")) << grid.text();
}

TEST(Document, ABadPickShapeIsRefused)
{
	EXPECT_FALSE(ReadSchema("[table t (pick)]\na: int\n", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table t (pick sorted)]\na: int\n", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table t (pick or)]\na: int\n", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table t (pick all bits)]\na: int\n", "t.tabular").has_value());
	EXPECT_FALSE(ReadSchema("[table t (pick weighted)]\na: int\n", "t.tabular").has_value());
}

TEST(Document, AFallThroughKeyDeclaresNoDomain)
{
	auto s = ReadSchema("[table t (domain a x)]\n>a?, v: int\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasText(s.record, "falls through")) << s.text();
}

TEST(Document, RefusalNamesFileLine)
{
	auto s = ReadSchema(
		"[table t\n"
		"  # columns a and b,\n"
		"  # in the header row\n"
		"  # a note\n"
		"  (pick none)\n"
		"  (order a)\n"
		"  (uniqe a)]\n"
		"a: int, b: int\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_EQ(FirstLine(s.record), 7u) << s.text();
	EXPECT_FALSE(Mentions(FirstText(s.record), "t.tabular")) << "the message carries no position";
	EXPECT_FALSE(Mentions(FirstText(s.record), "line")) << FirstText(s.record);
}

TEST(Document, RowsAreKeptForTablesWithBodies)
{
	auto d = ReadDocument(
		"[table a (pick none)]\n"
		"v: int\n"
		"1\n"
		"[table b (pick none)]\n"
		"v: int\n"
		"[table c (pick none)]\n"
		"v: int\n"
		"3\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	ASSERT_EQ(d->rows().size(), 2u);
	EXPECT_EQ(d->rows()[0].table, 0u);
	EXPECT_EQ(Flat(d->rows()[0]), "v\n1\n");
	EXPECT_EQ(d->rows()[0].first_line, 2u);
	EXPECT_EQ(d->rows()[1].table, 2u);
	EXPECT_EQ(d->rows()[1].first_line, 7u);
}

TEST(Document, ASchemaAloneRefusesWhatItWouldDrop)
{
	auto rows = ReadSchema("[table a (pick none)]\nv: int\n1\n", "t.tabular");
	ASSERT_FALSE(rows.has_value());
	EXPECT_TRUE(HasText(rows.record, "ReadDocument")) << rows.text();
}

// ---- Machines -----------------------------------------------------------------

namespace
{

int64_t Hash(std::string_view text)
{
	return static_cast<int64_t>(CityHash32(text.data(), text.size()));
}

// The override fixture of hierarchy_gtest: brain is total, brain_mod has rows
// only where it changes something and its clause overrides brain's, and a third
// clause reads the coalesced answer. A clause in each of the other lists too.
constexpr std::string_view kModded = R"(
[table brain
  (order mode)]
>mode, next, steps: int, command
[table brain_mod
  (order mode)]
>mode, next, command
[table label
  (order mode)]
>mode, code: int
[table tally
  (order level)]
>level: int, count: int
[machine grazer
  (state mode hash (members idle walk sleep) (initial idle))
  (state steps int (initial 0))
  (state code int (initial 0))
  (input energy double 0..1)]
list, from, where, given, set, emit, overrides
create, label, mode=(literal idle), , code=code, ,
entry, label, mode=state.mode, , code=code, ,
step, brain, mode=state.mode, , mode=next steps=steps, command,
step, brain_mod, mode=state.mode, , mode=next, command, 0
step, label, mode=clause.0.next, , code=code, ,
exit, label, mode=state.mode, , code=code, ,
)";

constexpr std::string_view kSmall =
	"[table t (order mode)]\n>mode, next\n"
	"[machine m (state mode hash (members a b) (initial a))]\n"
	"list,from,where,given,set,emit,overrides\n"
	"step,t,mode=state.mode,,mode=next,,\n";

}

TEST(Document, ReadsAMachine)
{
	auto d = ReadDocument(kModded, "m.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	ASSERT_EQ(d->machines().size(), 1u);
	create_machine const& m = d->machines()[0];
	EXPECT_EQ(m.name, "grazer");

	ASSERT_EQ(m.state.size(), 3u);
	EXPECT_EQ(m.state[0].name, "mode");
	EXPECT_EQ(m.state[0].type, column_type::Hash);
	ASSERT_EQ(m.state[0].members.size(), 3u);
	EXPECT_EQ(m.state[0].members[1].i, Hash("walk"));
	EXPECT_EQ(m.state[0].initial.i, Hash("idle"));
	EXPECT_EQ(m.state[1].type, column_type::Int);
	EXPECT_EQ(m.state[1].initial.i, 0);

	ASSERT_EQ(m.inputs.size(), 1u);
	EXPECT_EQ(m.inputs[0].name, "energy");
	EXPECT_TRUE(m.inputs[0].ranged);
	EXPECT_FALSE(m.inputs[0].cyclic);
	EXPECT_EQ(m.inputs[0].hi, 1.0f);

	ASSERT_EQ(m.create.size(), 1u);
	ASSERT_EQ(m.entry.size(), 1u);
	ASSERT_EQ(m.step.size(), 3u);
	ASSERT_EQ(m.exit.size(), 1u);
	EXPECT_EQ(m.create[0].table, "label");
	EXPECT_EQ(m.exit[0].table, "label");

	add_clause const& brain = m.step[0];
	EXPECT_EQ(brain.table, "brain");
	ASSERT_EQ(brain.where.size(), 1u);
	EXPECT_EQ(brain.where[0].target, "mode");
	EXPECT_EQ(brain.where[0].from.kind, source_kind::State);
	EXPECT_EQ(brain.where[0].from.name, "mode");
	EXPECT_EQ(brain.given.size(), 0u);
	ASSERT_EQ(brain.set.size(), 2u);
	EXPECT_EQ(brain.set[0].state, "mode");
	EXPECT_EQ(brain.set[0].column, "next");
	EXPECT_EQ(brain.set[1].state, "steps");
	EXPECT_EQ(brain.set[1].column, "steps");
	EXPECT_EQ(brain.emit, "command");
	EXPECT_EQ(brain.overrides, UINT32_MAX);

	EXPECT_EQ(m.step[1].table, "brain_mod");
	EXPECT_EQ(m.step[1].overrides, 0u);
	EXPECT_EQ(m.step[1].emit, "command");

	add_clause const& label = m.step[2];
	ASSERT_EQ(label.where.size(), 1u);
	EXPECT_EQ(label.where[0].from.kind, source_kind::Clause);
	EXPECT_EQ(label.where[0].from.clause, 0u);
	EXPECT_EQ(label.where[0].from.name, "next");
	EXPECT_EQ(label.emit, "");
}

TEST(Document, LiteralReadsByTargetType)
{
	auto hashed = ReadDocument(kModded, "m.tabular");
	ASSERT_TRUE(hashed.has_value()) << hashed.text();
	source const& idle = hashed->machines()[0].create[0].where[0].from;
	EXPECT_EQ(idle.kind, source_kind::Literal);
	EXPECT_EQ(idle.literal.i, Hash("idle"));

	auto numbered = ReadDocument(
		"[table tally (order level)]\n>level: int, count: int\n"
		"[machine m (state count int (initial 0))]\n"
		"list,from,where,given,set,emit,overrides\n"
		"step,tally,level=(literal 3),,count=count,,\n", "t.tabular");
	ASSERT_TRUE(numbered.has_value()) << numbered.text();
	EXPECT_EQ(numbered->machines()[0].step[0].where[0].from.literal.i, 3);

	auto quoted = ReadDocument(
		"[table t (order mode)]\n>mode, next\n"
		"[machine m (state mode hash (members \"a b\" c) (initial \"a b\"))]\n"
		"list,from,where,given,set,emit,overrides\n"
		"step,t,\"mode=(literal \"\"a b\"\")\",,mode=next,,\n", "t.tabular");
	ASSERT_TRUE(quoted.has_value()) << quoted.text();
	EXPECT_EQ(quoted->machines()[0].step[0].where[0].from.literal.i, Hash("a b"));
	EXPECT_EQ(quoted->machines()[0].state[0].initial.i, Hash("a b"));
}

TEST(Document, AMachineMayComeBeforeItsTables)
{
	std::string text(kSmall);
	// The table is its bracket line and its header row.
	std::string const tableLine = text.substr(0, text.find('\n', text.find('\n') + 1) + 1);
	text.erase(0, tableLine.size());
	text += tableLine;
	auto d = ReadDocument(text, "m.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	EXPECT_EQ(d->machines().size(), 1u);
	EXPECT_EQ(d->tables.tables().size(), 1u);
}

TEST(Document, ASmallMachineReads)
{
	auto d = ReadDocument(kSmall, "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	EXPECT_EQ(d->machines()[0].step.size(), 1u);
}

TEST(Document, PairWithoutEqualsIsRefused)
{
	std::string text(kSmall);
	text.replace(text.find("mode=state.mode"), 15, "mode state.mode");
	auto d = ReadDocument(text, "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasText(d.record, "mode")) << d.text();
	EXPECT_TRUE(HasEntryAtLine(d.record, 5)) << d.text();

	std::string empty(kSmall);
	empty.replace(empty.find("mode=state.mode"), 15, "mode=");
	EXPECT_FALSE(ReadDocument(empty, "t.tabular").has_value());
	std::string nameless(kSmall);
	nameless.replace(nameless.find("mode=state.mode"), 15, "=state.mode");
	EXPECT_FALSE(ReadDocument(nameless, "t.tabular").has_value());
}

TEST(Document, ARepeatedNameInAPairCellIsRefused)
{
	std::string text(kSmall);
	text.replace(text.find("mode=state.mode"), 15, "mode=state.mode mode=state.mode");
	auto d = ReadDocument(text, "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasText(d.record, "mode")) << d.text();
}

TEST(Document, UnknownListIsRefused)
{
	std::string text(kSmall);
	text.replace(text.find("step,t"), 6, "walk,t");
	auto d = ReadDocument(text, "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasText(d.record, "'walk'")) << d.text();
	EXPECT_TRUE(HasEntryAtLine(d.record, 5)) << d.text();
}

TEST(Document, WrongClauseHeaderIsRefused)
{
	std::string swapped(kSmall);
	swapped.replace(swapped.find("where,given"), 11, "given,where");
	auto d = ReadDocument(swapped, "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasText(d.record, "list, from, where, given, set, emit, overrides")) << d.text();
	EXPECT_TRUE(HasEntryAtLine(d.record, 4)) << d.text();

	std::string shorter(kSmall);
	shorter.replace(shorter.find(",overrides"), 10, "");
	EXPECT_FALSE(ReadDocument(shorter, "t.tabular").has_value());
	std::string longer(kSmall);
	longer.replace(longer.find(",overrides"), 10, ",overrides,extra");
	EXPECT_FALSE(ReadDocument(longer, "t.tabular").has_value());
}

TEST(Document, ClauseRefusalNamesFileLine)
{
	std::string text(kSmall);
	text += "step,t,mode=bogus.x,,mode=next,,\n";
	auto d = ReadDocument(text, "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasEntryAtLine(d.record, 6)) << d.text();
	EXPECT_TRUE(HasText(d.record, "bogus.x")) << d.text();
	EXPECT_TRUE(HasErrorAtSegment(d.record, "validation", "bogus.x", "machine m")) << d.text();
	EXPECT_FALSE(Mentions(FirstText(d.record), "t.tabular")) << FirstText(d.record);

	std::string literal(kSmall);
	literal.replace(literal.find("mode=state.mode"), 15, "mode=(literal)");
	EXPECT_FALSE(ReadDocument(literal, "t.tabular").has_value());
	std::string overrides(kSmall);
	overrides.replace(overrides.find("next,,"), 6, "next,,x");
	auto bad = ReadDocument(overrides, "t.tabular");
	ASSERT_FALSE(bad.has_value());
	EXPECT_TRUE(HasText(bad.record, "overrides")) << bad.text();
	std::string noFrom(kSmall);
	noFrom.replace(noFrom.find("step,t,"), 7, "step,,");
	EXPECT_FALSE(ReadDocument(noFrom, "t.tabular").has_value());
}

TEST(Document, AMachineIsCheckedAgainstTheTables)
{
	std::string text(kSmall);
	text.replace(text.find("step,t,"), 7, "step,nope,");
	auto d = ReadDocument(text, "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasText(d.record, "the schema has no such table")) << d.text();
	EXPECT_NE(d.text().find("(table 'nope')"), std::string::npos) << d.text();
	EXPECT_EQ(d.record.where.string(), "t.tabular");
}

TEST(Document, ALiteralForAnUnknownTargetNamesTheTarget)
{
	auto d = ReadDocument(
		"[table t (order mode)]\n>mode, next\nidle, walk\n"
		"[machine m (state mode hash (initial idle))]\n"
		"list,from,where,given,set,emit,overrides\n"
		"step,t,nope=(literal idle),,mode=next,,\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasError(d.record, "validation", "'nope' is neither a key column nor an input of table 't'")) << d.text();
}

TEST(Document, AQuotedMachineHeadIsRefusedOnceAndNotReadAsAMachine)
{
	auto d = ReadDocument(
		"[table t (order mode)]\n>mode, next\nidle, walk\n"
		"[\"machine\" m (state mode hash (initial idle))]\n"
		"list,from,where,given,set,emit,overrides\n"
		"step,nope,mode=state.mode,,mode=next,,\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_EQ(ErrorCount(d.record, "validation"), 1u) << d.text();
	EXPECT_TRUE(HasError(d.record, "validation", "a bracket starts with table, grid, fragment or machine")) << d.text();
}

TEST(Document, AMachineIsCheckedAgainstATableWhoseRowsDidNotCompile)
{
	auto d = ReadDocument(
		"[table t (order mode)]\n>mode, next\n*, rest\n"
		"[machine m (state mode hash (members idle walk) (initial idle))]\n"
		"list,from,where,given,set,emit,overrides\n"
		"step,t,nope=state.mode,,mode=next,,\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasError(d.record, "validation", "'*'")) << "the body's own entry: " << d.text();
	EXPECT_TRUE(HasError(d.record, "validation", "nope")) << "the schema is sound, so the machine is checked: " << d.text();
}

TEST(Document, AMachineIsCheckedAgainstATableAnotherOfItsNameRepeats)
{
	auto d = ReadDocument(
		"[table t (order mode)]\n>mode, next\nidle, walk\n"
		"[table t (order mode)]\n>mode, next\nidle, walk\n"
		"[machine m (state mode hash (members idle walk) (initial idle))]\n"
		"list,from,where,given,set,emit,overrides\n"
		"step,t,nope=state.mode,,mode=next,,\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasError(d.record, "validation", "defined twice")) << d.text();
	EXPECT_TRUE(HasError(d.record, "validation", "nope")) << "the first [table t] is sound: " << d.text();
}

TEST(Document, APivotKeyInAQuotedCellKeepsItsSpacesOutOfItsMark)
{
	auto d = ReadDocument(
		"[table lookup (input req flags) (order label) (pivot req clip: string)]\n"
		"\" >label: int\", None, Injured\n1,c1_none,c1_injured\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	EXPECT_EQ(d->rows().size(), 1u);
}

TEST(Document, AHeaderOnlyTableWithAQuotedNewlineHasNoRows)
{
	auto d = ReadDocument("[table t (order mode)]\n>mode, \"next\n\"\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	EXPECT_TRUE(d->rows().empty());
}

TEST(Document, ABracketInputsEntryIsOnTheBracketNotTheHeaderRow)
{
	auto d = ReadDocument(
		"[table t (input hp double 0..1) (input hp double 0..1) (order mode)]\n"
		">mode, next\nidle, walk\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasErrorAtLine(d.record, "validation", "is declared twice", 1)) << d.text();
}

TEST(Document, ATypeThatContradictsAReservedNameIsValidationNotReading)
{
	auto d = ReadDocument("[table t (order mode)]\n>mode, when: int\nidle, 1\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasError(d.record, "validation", "a column named 'when' is a condition")) << d.text();
	EXPECT_TRUE(d.record.reading.empty()) << d.text();
}

TEST(Document, ASchemaAloneRefusesMachines)
{
	auto s = ReadSchema(kSmall, "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasText(s.record, "ReadDocument")) << s.text();
}

TEST(Document, AMachineOptionIsKnown)
{
	std::string text(kSmall);
	text.replace(text.find("(state"), 6, "(stat");
	auto d = ReadDocument(text, "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasText(d.record, "'stat'")) << d.text();
	EXPECT_TRUE(HasEntryAtLine(d.record, 3)) << d.text();

	auto twice = ReadDocument(
		"[table t (order mode)]\n>mode, next\n"
		"[machine m (state mode hash (members a) (initial a)) (state mode hash (members a) (initial a))]\n", "t.tabular");
	EXPECT_FALSE(twice.has_value()) << "two state columns named mode";
	auto noInitial = ReadDocument("[machine m (state mode hash (members a))]\n", "t.tabular");
	EXPECT_FALSE(noInitial.has_value());
}

// ---- Rows in the file ---------------------------------------------------------

namespace
{

using condition_reader = condition_factory;

std::string Failure(load_outcome const& r)
{
	return r ? std::string() : r.text();
}

constexpr std::string_view kLookupFile = R"(
[table lookup
  (order label)]
>label: int, v: int
1, 10
2, 20
3, 30
)";

}

TEST(Document, RowsLoadFromTheFile)
{
	auto d = ReadDocument(kLookupFile, "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 7, condition_reader())), "");
	ASSERT_EQ(store.RowCount(0), 3u);
	EXPECT_EQ(store.OwnerOf(0, 0), 7u);

	cell const keys[] = {cell::Integer(2)};
	auto picked = PickBest(store, 0, pick_query{keys, {}});
	ASSERT_TRUE(picked.has_value()) << picked.error().format();
	ASSERT_TRUE(picked->has_value());
	EXPECT_EQ(store.Value(0, **picked, 1).i, 20);
}

// The store sorts rows by their order, so the line of a row found at fault
// after the load is reached through its place in the load.
TEST(Document, ARowsLoadIndexNamesItsLine)
{
	auto d = ReadDocument("[table lookup (order label)]\n"
		">label: int, v: int\n"
		"3, 30\n"
		"# a note\n"
		"1, 10\n"
		"2, 20\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 7, condition_reader())), "");
	ASSERT_EQ(d->rows().size(), 1u);
	cell_rows const& lines = *d->rows()[0].cells;
	ASSERT_EQ(lines.rows(), 4u);

	uint32_t const want[] = {5, 6, 3};   // labels 1, 2, 3 in row order
	for (size_t row = 0; row < 3; ++row)
	{
		size_t const index = store.LoadIndexOf(0, row);
		EXPECT_EQ(lines.line_of_row(index + 1), want[row]) << "row " << row;
	}
}

TEST(Document, PivotAndGridBodiesLoad)
{
	auto d = ReadDocument(R"(
[table lookup
  (input req flags)
  (order label)
  (pivot req clip: string)]
>label: int, None, Injured, Crouch, Injured|Crouch
1,c1_none,c1_injured,c1_crouch,
2,c2_none,c2_injured,c2_crouch,c2_combo
[grid g (rows r int) (columns c int) (cells int)]
r,1,2
1,10,11
2,20,21
)", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	ASSERT_EQ(d->rows().size(), 2u);
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");

	cell const keys[]   = {cell::Integer(2)};
	cell const inputs[] = {cell::Integer(3)};
	auto picked = PickBest(store, 0, pick_query{keys, inputs});
	ASSERT_TRUE(picked.has_value() && picked->has_value());
	EXPECT_EQ(std::string_view(store.StringAt(0, **picked, 2)), "c2_combo");

	auto grid = store.Grid(1);
	EXPECT_EQ(grid->Rows(), 2u);
	EXPECT_EQ(grid->Columns(), 2u);
}

TEST(Document, ABridgesGatesReadNamesAndBlankIsZero)
{
	auto d = ReadDocument(
		"[table other (order label)]\n"
		">label: int, mask: flags\n"
		"1, 9\n"
		"[table bridge.action (input from hash) (input mode flags) (input phase flags) (pick bridge phase) (order to)]\n"
		"from, mode: flags = 0, phase: flags = 0, >to, steps: command\n"
		"walk, , LFootDown, idle, stop_left\n"
		"walk, Femn | Eat, , idle,\n"
		"run, 0x2, , idle,\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	flag_name const    modes[]  = {{"Femn", 1}, {"Masc", 2}, {"Eat", 4}};
	flag_name const    phases[] = {{"LFootDown", 1}, {"RFootDown", 2}};
	column_flags const flags[]  = {{1, 1, modes}, {1, 2, phases}};
	auto loaded = LoadDocumentRows(store, *d, 1, condition_reader(), flags);
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	EXPECT_EQ(store.Value(0, 0, 1).i, 9) << "the names are the bridge's, not another table's";
	ASSERT_EQ(store.RowCount(1), 3u);
	int64_t const want[][2] = {{0, 1}, {5, 0}, {2, 0}};   // mode, phase, in file order
	for (size_t row = 0; row < 3; ++row)
	{
		size_t const index = store.LoadIndexOf(1, row);
		EXPECT_EQ(store.Value(1, row, 1).i, want[index][0]) << "mode of row " << index;
		EXPECT_EQ(store.Value(1, row, 2).i, want[index][1]) << "phase of row " << index;
	}
}

// A pivot's keys and cells are cells like any other; only its headers name their own bits.
TEST(Document, APivotsFlagsCellsReadNames)
{
	auto d = ReadDocument(
		"[table lookup (input req flags) (order label) (pivot req out: flags)]\n"
		">label: flags, None, Crouch\n"
		"A, B, A|B\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	flag_name const    names[] = {{"A", 1}, {"B", 2}};
	column_flags const flags[] = {{0, 0, names}, {0, 2, names}};
	auto loaded = LoadDocumentRows(store, *d, 1, condition_reader(), flags);
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	ASSERT_EQ(store.RowCount(0), 2u);
	EXPECT_EQ(store.Value(0, 0, 0).i, 1);
	EXPECT_EQ(store.Value(0, 0, 2).i + store.Value(0, 1, 2).i, 5) << "2 under None and 3 under Crouch";
}

TEST(Document, ATableNameMayHoldADot)
{
	auto d = ReadDocument(
		"[table lookup.action (input req flags) (order label) (pivot req clip: string)]\n"
		">label, None, Femn\n"
		"Wave, wave, wave_femn\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	ASSERT_EQ(store.definition().tables().size(), 1u);
	EXPECT_EQ(store.definition().tables()[0].name, "lookup.action");
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	EXPECT_EQ(store.RowCount(0), 2u);
}

TEST(Document, BodyRefusalNamesFileLine)
{
	auto d = ReadDocument(
		"[table lookup\n"
		"  # a key, label, and a value, v,\n"
		"  # declared by the header row\n"
		"  (order label)]\n"
		">label: int, v: int\n"
		"1,10\n"
		"2,20\n"
		"# a note\n"
		"3,30\n"
		"4,40\n"
		"5,50\n"
		"6,notanumber\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	auto loaded = LoadDocumentRows(store, *d, 1, condition_reader());
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasEntryAtLine(loaded.record, 12)) << loaded.text();
}

TEST(Document, ARefusedBodyNamesItsTable)
{
	auto d = ReadDocument(R"(
[table first
  (order label)]
>label: int, v: int
1, 10
[table second
  (order label)]
>label: int, v: int
1, oops
)", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	auto loaded = LoadDocumentRows(store, *d, 1, condition_reader());
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtSegment(loaded.record, "validation", "oops", "table second")) << loaded.text();
	EXPECT_FALSE(HasErrorAtSegment(loaded.record, "validation", "", "table first")) << loaded.text();
	EXPECT_EQ(store.RowCount(0), 1u) << "bodies before the refused one are loaded; a caller retracts the owner";
}

// ---- Review fixes -------------------------------------------------------------

namespace
{

}

TEST(Document, RowsIntoAStoreFromAnotherSchemaAreRefused)
{
	auto d = ReadDocument(R"(
[table first (pick none)]
v: int
[table second
  (order label)]
>label: int, v: int
1, 10
)", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();

	// Fewer tables than the document's body points at.
	auto fewer = ReadSchema("[table first (pick none)]\nv: int\n", "other.tabular");
	ASSERT_TRUE(fewer.has_value()) << fewer.text();
	relation_store small(std::move(*fewer));
	auto tooFew = LoadDocumentRows(small, *d, 1, condition_reader());
	ASSERT_FALSE(tooFew.has_value());
	EXPECT_TRUE(HasText(tooFew.record, "'second'")) << tooFew.text();

	// The same count, another table at that index.
	auto renamed = ReadSchema(R"(
[table first (pick none)]
v: int
[table other
  (order label)]
>label: int, v: int
)", "other.tabular");
	ASSERT_TRUE(renamed.has_value()) << renamed.text();
	relation_store other(std::move(*renamed));
	auto wrong = LoadDocumentRows(other, *d, 1, condition_reader());
	ASSERT_FALSE(wrong.has_value());
	EXPECT_TRUE(HasText(wrong.record, "'second'")) << wrong.text();
	EXPECT_EQ(other.RowCount(1), 0u);

	// Its own schema still loads.
	relation_store own(std::move(d->tables));
	EXPECT_EQ(Failure(LoadDocumentRows(own, *d, 1, condition_reader())), "");
}

TEST(Document, CheckMachineRefusalNamesTheRowLine)
{
	std::string text(kSmall);
	text.replace(text.find("mode=state.mode"), 15, "mode=state.nope");
	auto d = ReadDocument(text, "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasText(d.record, "nope")) << d.text();
	EXPECT_TRUE(HasEntryAtLine(d.record, 5)) << d.text();

	// A refusal about the machine itself, with no clause in it, names its bracket.
	std::string initial(kSmall);
	initial.replace(initial.find("(initial a)"), 11, "(initial c)");
	auto machine = ReadDocument(initial, "t.tabular");
	ASSERT_FALSE(machine.has_value());
	EXPECT_TRUE(HasEntryAtLine(machine.record, 3)) << machine.text();
}

TEST(Document, QuotedNamesAreRefused)
{
	auto refused = [](std::string_view text)
	{
		return !ReadDocument(text, "t.tabular").has_value();
	};
	EXPECT_TRUE(refused("[table \"my table\" (pick none)]\na: int\n"));
	EXPECT_TRUE(refused("[table t (pick none)]\nmy col: int\n"));
	EXPECT_TRUE(refused("[table t (pick none)]\n>\"k\": int\n"));
	EXPECT_TRUE(refused("[table t (pick none) (input \"in put\" double)]\na: int\n"));
	EXPECT_TRUE(refused("[grid \"g g\" (rows r int) (columns c int) (cells int)]"));
	EXPECT_TRUE(refused("[grid g (rows \"r\" int) (columns c int) (cells int)]"));
	EXPECT_TRUE(refused("[table t (pick none)]\na: int, then it: command\n"));
	EXPECT_TRUE(refused("[machine \"m m\"]"));
	EXPECT_TRUE(refused("[machine m (state \"mo de\" int (initial 0))]"));
	EXPECT_TRUE(refused("[machine m (input \"in put\" double)]"));

	auto d = ReadDocument("[table \"my table\" (pick none)]\na: int\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasText(d.record, "my table")) << d.text();
	EXPECT_TRUE(HasEntryAtLine(d.record, 1)) << d.text();
	EXPECT_TRUE(ReadDocument("[table t (pick none)]\na: int\n", "t.tabular").has_value());
}

TEST(Document, AMalformedLiteralNamesItsClauseOnce)
{
	for (std::string_view bad : {"mode=(literal)", "mode=(literal a b)", "mode=(literal (x))", "mode=(literal a"})
	{
		std::string text(kSmall);
		text.replace(text.find("mode=state.mode"), 15, bad);
		auto d = ReadDocument(text, "t.tabular");
		ASSERT_FALSE(d.has_value()) << bad;
		EXPECT_EQ(ErrorCount(d.record, "reading") + ErrorCount(d.record, "validation"), 1u) << bad << "\n" << d.text();
		EXPECT_TRUE(HasErrorWithAtLine(d.record, "reading", {}, 5, "step clause 0 (table 't')")
			|| HasErrorWithAtLine(d.record, "validation", {}, 5, "step clause 0 (table 't')")) << bad << "\n" << d.text();
	}
}

TEST(Document, SchemaRefusalNamesTheColumnsLine)
{
	auto s = ReadSchema(
		"# two tables\n"
		"[table fine (pick none)]\nv: int\n"
		"[table keyed\n"
		"  # a fall-through key is a hash\n"
		"  # and this one is an int\n"
		"  (order k)]\n"
		">k?: int, v: int\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	// The refusal is of key k, which the header row on line 8 declares.
	EXPECT_TRUE(HasErrorAtLine(s.record, "validation", "fall-through key", 8)) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "fall-through key", "table keyed")) << s.text();
}

TEST(Document, ADomainCycleNamesALine)
{
	auto s = ReadSchema(
		"# a cycle\n"
		"[table a (order k) (domain k b.k)]\n>k: int, v: int\n"
		"[table b (order k) (domain k a.k)]\n>k: int, v: int\n"
		"[table fine (pick none)]\nv: int\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasText(s.record, "cycle")) << s.text();
	EXPECT_TRUE(HasEntryAtLine(s.record, 2)) << s.text();
}

TEST(Document, AnUnclosedQuoteInABodyDoesNotSwallowTheNextSection)
{
	auto d = ReadDocument("[table t (order k)]\n>k\n\"open\n[table u (pick none)]\nv: int\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_EQ(FirstLine(d.record), 3u) << d.text();
}

TEST(Document, ATableWithOnlyAHeaderLineHasNoRows)
{
	constexpr std::string_view headerOnly = "[table t (order k)]\n>k, v: int\n# a note\n,\n\n";
	auto s = ReadSchema(headerOnly, "t.tabular");
	EXPECT_TRUE(s.has_value()) << (s ? std::string() : s.text());
	auto d = ReadDocument(headerOnly, "t.tabular");
	ASSERT_TRUE(d.has_value());
	EXPECT_TRUE(d->rows().empty());

	// A comment is a row whose first unquoted character is '#': a comma before
	// it makes a row, as csv_text reads it.
	auto row = ReadSchema("[table t (order k)]\n>k, v: int\n,# x\n", "t.tabular");
	EXPECT_FALSE(row.has_value());
}

TEST(Document, AGridsHeaderLineIsPartOfItsBody)
{
	auto d = ReadDocument("[grid g (rows r int) (columns c int) (cells int)]\nr,1\n", "g.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	EXPECT_EQ(d->rows().size(), 1u);
	EXPECT_FALSE(ReadSchema("[grid g (rows r int) (columns c int) (cells int)]\nr,1\n", "g.tabular").has_value());
}

// The example in document.h's header comment, as written there.
TEST(Document, TheHeaderCommentsExampleIsAValidFile)
{
	constexpr std::string_view example = R"([table grazer_brain
  (order mode)
  (domain mode idle walk)]
>mode, next, command
idle,walk,go
walk,idle,stop

[grid g (rows r int) (columns c int) (cells int)]

[machine grazer (state mode hash (members idle walk) (initial idle))]
list,from,where,given,set,emit,overrides
step,grazer_brain,mode=state.mode,,mode=next,command,
)";
	auto d = ReadDocument(example, "example.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	EXPECT_EQ(d->machines().size(), 1u);
	EXPECT_EQ(d->rows().size(), 1u);
}

// A host naming a state's value has only its hash in the cell.
TEST(Document, StateMembersKeepTheirNames)
{
	constexpr std::string_view text = "[machine m (state mode hash (members idle \"far walk\") (initial idle))\n"
		"  (state count int (initial 0))]\n";
	auto d = ReadDocument(text, "names.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	ASSERT_EQ(d->machines().size(), 1u);
	std::span<add_state const> const state = d->machines()[0].state;
	ASSERT_EQ(state.size(), 2u);
	ASSERT_EQ(state[0].member_names.size(), state[0].members.size());
	EXPECT_EQ(state[0].member_names[0], "idle");
	EXPECT_EQ(state[0].member_names[1], "far walk");
	EXPECT_EQ(state[0].members[1].i, int64_t(CityHash32("far walk", 8)));
	EXPECT_TRUE(state[1].member_names.empty()) << "an int state has no members";
}

// ---- Host sections --------------------------------------------------------------

namespace
{

// Line 1 is [class Grazer], line 2 [messages], whose body starts on line 3.
constexpr std::string_view kHosted =
	"[class Grazer]\n"
	"[messages]\n"
	"message,from,p1,p2\n"
	"Eat,,amount: int,\n"
	"[table t (order mode)]\n"
	">mode, next\n"
	"a,b\n"
	"b,a\n"
	"[machine m (state mode hash (members a b) (initial a))]\n"
	"list,from,where,given,set,emit,overrides\n"
	"step,t,mode=state.mode,,mode=next,,\n";

constexpr std::array<std::string_view, 2> kHostHeads{"class", "messages"};

}

TEST(Document, ClaimedHeadsPassThroughUnread)
{
	std::string buffer(kHosted);
	auto d = ReadDocument(buffer, "h.tabular", kHostHeads);
	// The views are into the document's copy, not the caller's buffer.
	buffer.assign(buffer.size(), 'x');
	ASSERT_TRUE(d.has_value()) << d.text();
	std::span<host_section const> const hosts = d->host_sections();
	ASSERT_EQ(hosts.size(), 2u);

	EXPECT_EQ(hosts[0].head, "class");
	ASSERT_EQ(hosts[0].words.size(), 1u);
	EXPECT_EQ(hosts[0].words[0], "Grazer");
	EXPECT_TRUE(hosts[0].body.empty()) << hosts[0].body;
	EXPECT_EQ(hosts[0].line, 1u);

	EXPECT_EQ(hosts[1].head, "messages");
	EXPECT_TRUE(hosts[1].words.empty());
	EXPECT_EQ(hosts[1].line, 2u);
	EXPECT_EQ(hosts[1].body_line, 3u);
	EXPECT_TRUE(Mentions(std::string(hosts[1].body), "Eat,,amount: int,")) << hosts[1].body;
	EXPECT_FALSE(Mentions(std::string(hosts[1].body), "[table")) << "the body ends at the next bracket";

	// The table and the machine read as they would without the host sections.
	EXPECT_EQ(d->tables.tables().size(), 1u);
	EXPECT_EQ(d->rows().size(), 1u);
	EXPECT_EQ(d->machines().size(), 1u);
}

TEST(Document, UnclaimedHeadIsStillRefused)
{
	auto d = ReadDocument(kHosted, "h.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(Mentions(FirstText(d.record), "unknown bracket 'class'")) << d.text();
	EXPECT_EQ(FirstLine(d.record), 1u) << d.text();

	// Claiming one head does not claim the other.
	constexpr std::array<std::string_view, 1> classOnly{"class"};
	auto partly = ReadDocument(kHosted, "h.tabular", classOnly);
	ASSERT_FALSE(partly.has_value());
	EXPECT_TRUE(Mentions(FirstText(partly.record), "unknown bracket 'messages'")) << partly.text();
	EXPECT_EQ(FirstLine(partly.record), 2u) << partly.text();
}

TEST(Document, AClaimedHeadTakesOnlyBareWords)
{
	auto list = ReadDocument("# note\n[class (Grazer)]\n", "h.tabular", kHostHeads);
	ASSERT_FALSE(list.has_value());
	EXPECT_TRUE(Mentions(FirstText(list.record), "a list")) << list.text();
	EXPECT_EQ(FirstLine(list.record), 2u) << list.text();

	auto quoted = ReadDocument("[class \"Grazer\"]\n", "h.tabular", kHostHeads);
	ASSERT_FALSE(quoted.has_value());
	EXPECT_TRUE(Mentions(FirstText(quoted.record), "a quoted string")) << quoted.text();
}

TEST(Document, ReadCellsUndoesQuotes)
{
	load_record record;
	auto cells = ReadCells("a,\"b,\"\"c\"\"\"\n# note\n\nd\n", 7, record);
	ASSERT_TRUE(cells.has_value()) << FormatLoadRecord(record);
	ASSERT_EQ(cells->rows(), 2u);
	EXPECT_EQ(cells->cell(0, 0), "a");
	EXPECT_EQ(cells->cell(1, 0), "b,\"c\"");
	EXPECT_EQ(cells->used_width(0), 2u);
	EXPECT_EQ(cells->cell(0, 1), "d");
	EXPECT_EQ(cells->line_of_row(0), 7u);
	EXPECT_EQ(cells->line_of_row(1), 10u);

	load_record unclosed;
	std::string const path[] = {"body"};
	auto open = ReadCells("a\n\"never closed\n", 7, unclosed, path);
	ASSERT_FALSE(open.has_value());
	ASSERT_EQ(unclosed.reading.size(), 1u) << FormatLoadRecord(unclosed);
	EXPECT_EQ(unclosed.reading[0].line, 8u);
	EXPECT_EQ(unclosed.reading[0].column, 1u);
	EXPECT_EQ(unclosed.reading[0].path, (std::vector<std::string>{"body"}));
	EXPECT_TRUE(unclosed.validation.empty());
}

namespace
{

// Every field of a table a declaration sets, as one text, so two tables
// compare whole and a failure says which field differs.
std::string Describe(table_def const& def)
{
	std::ostringstream out;
	out << def.name << " pick=" << int(def.pick) << " output=" << def.output << " weight=" << def.weight
		<< " ranking=" << def.ranking << " keys=" << def.key_count << " suffix=" << def.suffix << " unique=" << def.unique
		<< " pivot=" << def.pivot_headers << "/" << def.pivot_cells << " edges=" << def.edges << " grid=" << def.is_grid
		<< "\n";
	for (column_def const& c : def.columns)
	{
		out << "  column " << c.name << " type=" << int(c.type) << " key=" << c.key << " input=" << c.input
			<< " edge=" << c.edge << "\n";
	}
	for (input_def const& i : def.inputs)
	{
		out << "  input " << i.name << " type=" << int(i.type) << " ranged=" << i.ranged << " " << i.lo << ".." << i.hi
			<< " cyclic=" << i.cyclic << "\n";
	}
	for (uint32_t o : def.order)
	{
		out << "  order " << o << "\n";
	}
	for (domain_def const& d : def.domains)
	{
		out << "  domain kind=" << int(d.kind) << " table=" << d.table << " column=" << d.column << " members=";
		for (int64_t m : d.members)
		{
			out << m << " ";
		}
		out << "\n";
	}
	return out.str();
}

std::string Describe(schema const& s)
{
	std::string out;
	for (table_def const& def : s.tables())
	{
		out += Describe(def);
	}
	return out;
}

std::string DescribeFile(std::string_view text)
{
	auto d = ReadDocument(text, "t.tabular");
	return d ? Describe(d->tables) : "refused: " + d.text();
}

std::string DescribeBuilt(std::span<create_table const> tables)
{
	auto built = BuildSchema(tables);
	return built ? Describe(*built) : "refused: " + built.text();
}

// The refusal of a file that must not read: the record its read filled.
load_record Refused(std::string_view text)
{
	auto d = ReadDocument(text, "t.tabular");
	EXPECT_FALSE(d.has_value()) << "the file was accepted";
	return std::move(d.record);
}

}

TEST(Document, AHeaderDeclaresWhatTheOptionsDid)
{
	EXPECT_EQ(DescribeFile(R"(
[table spawn_points
  (pick none)
  (order section package unique)]
>package, section, x: double, y: double
[table rules
  (pick none)]
when, then: command, mask: flags, count: int
)"), DescribeFile(kSpawnPoints));

	EXPECT_EQ(DescribeFile(R"(
[table grazer_brain
  (domain mode idle walk)
  (order mode)]
>mode, next, command
idle,walk,go
walk,idle,stop
)"), ([] {
		cell const      walks[]  = {cell::Integer(Hash("idle")), cell::Integer(Hash("walk"))};
		add_column const cols[] = {{"mode", column_type::Hash, true, UINT32_MAX, {domain_kind::Members, walks, {}, {}}},
			{"next", column_type::Hash}};
		uint32_t const  byMode[] = {0};
		order_by const  order{byMode};
		create_table const t[] = {{"grazer_brain", cols, &order, true, {}, pick_policy::Best, UINT32_MAX, nullptr,
			nullptr, "command"}};
		return DescribeBuilt(t);
	}()));

	EXPECT_EQ(DescribeFile(R"(
[table keys
  (domain a x y)
  (domain n 1 2)
  (order a b n unique)]
>a, >b?, >n: int, v: double, then: command
[table foreign
  (domain f keys.a)
  (order f)]
>f, v: int
[table bands
  (input win double 0..1 cyclic)
  (input m flags)
  (pick all)
  (order clip)]
>clip: int, ^win
[table ors
  (pick or bits)
  (order clip)]
>clip: int, bits: flags
[table weights
  (pick weighted w)
  (order clip)]
>clip: int, w: double
[table pivoted
  (input mood flags)
  (order label)
  (pivot mood cell: string)]
>label: int
[table ranked
  (input rank flags)
  (order clip)]
>clip: int, rank: flags
)"), ([] {
		cell const      xy[]       = {cell::Integer(Hash("x")), cell::Integer(Hash("y"))};
		cell const      oneTwo[]   = {cell::Integer(1), cell::Integer(2)};
		add_column const keys[] = {{"a", column_type::Hash, true, UINT32_MAX, {domain_kind::Members, xy, {}, {}}},
			{"b", column_type::Hash, true, UINT32_MAX, key_domain::FallThrough()},
			{"n", column_type::Int, true, UINT32_MAX, {domain_kind::Members, oneTwo, {}, {}}},
			{"v", column_type::Double}};
		add_column const foreign[] = {{"f", column_type::Hash, true, UINT32_MAX, {domain_kind::Column, {}, "keys", "a"}},
			{"v", column_type::Int}};
		add_input const  bandInputs[] = {{"win", column_type::Double, true, 0, 1, true}, {"m", column_type::Flags}};
		add_column const bands[]   = {{"clip", column_type::Int, true}, {"win", column_type::Band, false, 0, {}, true}};
		add_column const ors[]     = {{"clip", column_type::Int, true}, {"bits", column_type::Flags}};
		add_column const weights[] = {{"clip", column_type::Int, true}, {"w", column_type::Double}};
		add_input const  mood[]    = {{"mood", column_type::Flags}};
		add_column const pivoted[] = {{"label", column_type::Int, true, UINT32_MAX, key_domain::Rows()},
			{"mood", column_type::Flags, false, 0}, {"cell", column_type::String}};
		add_input const  rank[]    = {{"rank", column_type::Flags}};
		add_column const ranked[]  = {{"clip", column_type::Int, true, UINT32_MAX, key_domain::Rows()},
			{"rank", column_type::Flags, false, 0}};
		uint32_t const   abn[]   = {0, 1, 2};
		uint32_t const   first[] = {0};
		order_by const   unique{abn, true};
		order_by const   byFirst{first};
		pivot_by const   pivot{1, 2};
		create_table const t[] = {
			{"keys", keys, &unique, true, {}, pick_policy::Best, UINT32_MAX, nullptr, nullptr, "then"},
			{"foreign", foreign, &byFirst, true, {}, pick_policy::Best},
			{"bands", bands, &byFirst, true, bandInputs, pick_policy::All},
			{"ors", ors, &byFirst, true, {}, pick_policy::Or, 1},
			{"weights", weights, &byFirst, true, {}, pick_policy::Weighted, UINT32_MAX, nullptr, nullptr, {}, 1},
			{"pivoted", pivoted, &byFirst, true, mood, pick_policy::Best, UINT32_MAX, &pivot},
			{"ranked", ranked, &byFirst, true, rank, pick_policy::Best},
		};
		return DescribeBuilt(t);
	}()));
}

TEST(Document, ALastCommandCellIsTheSuffix)
{
	auto d = ReadDocument("[table t (pick none)]\nk: int, then: command\n1, (a b), (c d)\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	table_def const& def = d->tables.tables()[0];
	EXPECT_TRUE(def.suffix);
	ASSERT_EQ(def.columns.size(), 2u);
	EXPECT_EQ(def.columns[1].name, "then");
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	EXPECT_EQ(store.CommandAt(0, 0, 1), "((a b) (c d))") << "the suffix takes the rest of the row";
}

TEST(Document, AMiddleCommandCellIsOneCell)
{
	auto d = ReadDocument("[table t (pick none)]\nthen: command, k: int\n(a b), 1\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	table_def const& def = d->tables.tables()[0];
	EXPECT_FALSE(def.suffix);
	EXPECT_EQ(def.columns[0].type, column_type::Command);
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	EXPECT_EQ(store.CommandAt(0, 0, 0), "((a b))");
	EXPECT_EQ(store.Value(0, 0, 1).i, 1);
}

TEST(Document, AWeightColumnMakesTheTableWeighted)
{
	auto weighted = ReadDocument("[table t (order clip)]\n>clip: int, weight\n", "t.tabular");
	ASSERT_TRUE(weighted.has_value()) << weighted.text();
	EXPECT_EQ(weighted->tables.tables()[0].pick, pick_policy::Weighted);
	EXPECT_EQ(weighted->tables.tables()[0].weight, 1u);
	EXPECT_EQ(weighted->tables.tables()[0].columns[1].type, column_type::Double);

	auto best = ReadDocument("[table t (pick best) (order clip)]\n>clip: int, weight\n", "t.tabular");
	ASSERT_TRUE(best.has_value()) << best.text();
	EXPECT_EQ(best->tables.tables()[0].pick, pick_policy::Best) << "a (pick ..) overrides the weight column";
	EXPECT_EQ(best->tables.tables()[0].weight, UINT32_MAX);
}

TEST(Document, ABandMustBeNamedForAnInput)
{
	EXPECT_EQ(DescribeFile("[table t (input hp double 0..10) (pick all)]\nhp: band, v: int\n"),
		([] {
			add_input const  hp[]   = {{"hp", column_type::Double, true, 0, 10}};
			add_column const cols[] = {{"hp", column_type::Band, false, 0}, {"v", column_type::Int}};
			create_table const t[] = {{"t", cols, nullptr, true, hp, pick_policy::All}};
			return DescribeBuilt(t);
		}()));
	load_record const refused = Refused("[table t (input t double 0..10) (pick all)]\nhp: band, v: int\n");
	EXPECT_TRUE(HasErrorWithAtLine(refused, "validation", {"'hp'", "input"}, 2)) << FormatLoadRecord(refused);
	load_record const edge = Refused("[table t (input t double 0..10) (pick all)]\n^x, v: int\n");
	EXPECT_TRUE(HasText(edge, "'x'")) << FormatLoadRecord(edge);
}

TEST(Document, AFlagsColumnNamedForAnInputRanks)
{
	auto s = ReadSchema("[table t (input mode flags) (order clip)]\n>clip: int, mode: flags, bits: flags\n", "t.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	table_def const& def = s->tables()[0];
	EXPECT_EQ(def.columns[1].input, 0u) << "named for an input: ranking";
	EXPECT_EQ(def.ranking, 1u);
	EXPECT_EQ(def.columns[2].input, UINT32_MAX) << "no input of its name: a value";
}

TEST(Document, DomainOptionsDeclareMembersAndOtherTables)
{
	auto s = ReadSchema(R"(
[table kinds (pick none)]
>kind
[table t
  (domain mode idle walk)
  (domain level 1 3)
  (domain kind kinds.kind)
  (order mode level kind)]
>mode, >level: int, >kind, v: int
)", "t.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	table_def const& def = s->tables()[1];
	ASSERT_EQ(def.domains.size(), 3u);
	EXPECT_EQ(def.domains[0].kind, domain_kind::Members);
	EXPECT_EQ(def.domains[0].members.size(), 2u);
	EXPECT_EQ(def.domains[1].kind, domain_kind::Members);
	EXPECT_EQ(def.domains[1].members[0], 1);
	EXPECT_EQ(def.domains[2].kind, domain_kind::Column);
	EXPECT_EQ(def.domains[2].table, 0u);

	load_record const noKey = Refused("[table t (domain nokey a) (order mode)]\n>mode, v: int\n");
	EXPECT_TRUE(HasErrorWithAtLine(noKey, "validation", {"'nokey'"}, 1)) << FormatLoadRecord(noKey);
	load_record const fall = Refused("[table t (domain sub a) (order mode)]\n>mode, >sub?, v: int\n");
	EXPECT_TRUE(HasErrorWith(fall, "validation", {"falls through"})) << FormatLoadRecord(fall);
	load_record const twice = Refused("[table t (domain mode a) (domain mode b) (order mode)]\n>mode, v: int\n");
	EXPECT_TRUE(HasText(twice, "a second (domain ..)")) << FormatLoadRecord(twice);
	EXPECT_FALSE(ReadSchema("[table t (domain mode) (order mode)]\n>mode, v: int\n", "t.tabular").has_value());
}

TEST(Document, APivotDeclaresItsTwoColumnsInTheBracket)
{
	constexpr std::string_view kHeaderForm = R"(
[table lookup
  (input req flags)
  (order label)
  (pivot req clip: string)]
>label: int, None, Injured, Crouch, Injured|Crouch
1,c1_none,c1_injured,c1_crouch,
2,c2_none,c2_injured,c2_crouch,c2_combo
)";
	EXPECT_EQ(DescribeFile(kHeaderForm), ([] {
		add_input const  req[]  = {{"req", column_type::Flags}};
		add_column const cols[] = {{"label", column_type::Int, true, UINT32_MAX, key_domain::Rows()},
			{"req", column_type::Flags, false, 0}, {"clip", column_type::String}};
		uint32_t const   first[] = {0};
		order_by const   order{first};
		pivot_by const   pivot{1, 2};
		create_table const t[] = {{"lookup", cols, &order, true, req, pick_policy::Best, UINT32_MAX, &pivot}};
		return DescribeBuilt(t);
	}()));
	auto d = ReadDocument(kHeaderForm, "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	cell const keys[]   = {cell::Integer(2)};
	cell const inputs[] = {cell::Integer(3)};
	auto picked = PickBest(store, 0, pick_query{keys, inputs});
	ASSERT_TRUE(picked.has_value() && picked->has_value());
	EXPECT_EQ(std::string_view(store.StringAt(0, **picked, 2)), "c2_combo");

	// The cells column untyped is a hash, and a band when named for an input.
	auto bands = ReadSchema("[table b (input req flags) (input t double 0..1) (order label) (pivot req t)]\n>label: int\n",
		"t.tabular");
	ASSERT_TRUE(bands.has_value()) << bands.text();
	EXPECT_EQ(bands->tables()[0].columns[2].type, column_type::Band);
	EXPECT_EQ(bands->tables()[0].columns[2].input, 1u);
	auto hashes = ReadSchema("[table h (input req flags) (order label) (pivot req clip)]\n>label: int\n", "t.tabular");
	ASSERT_TRUE(hashes.has_value()) << hashes.text();
	EXPECT_EQ(hashes->tables()[0].columns[2].type, column_type::Hash);
}

TEST(Document, EveryTableKnowsItsBracketsLine)
{
	// The second bracket spans two lines, and the third table has no rows: rows() alone could place neither.
	auto d = ReadDocument("[table a (pick none)]\nx: int\n1\n\n[table b\n  (pick none)]\nx: int\n2\n[table c (pick none)]\nx: int\n",
		"t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	ASSERT_EQ(d->table_lines().size(), 3u);
	EXPECT_EQ(d->table_lines()[0], 1u);
	EXPECT_EQ(d->table_lines()[1], 5u);
	EXPECT_EQ(d->table_lines()[2], 9u);
}

TEST(Document, ATableWithoutAHeaderRowIsRefused)
{
	load_record const neither = Refused("[table t (pick none)]\n");
	EXPECT_TRUE(HasText(neither, "no columns")) << FormatLoadRecord(neither);
}

TEST(Document, ACompiledRowRefusalNamesItsSourceLine)
{
	auto d = ReadDocument(
		"[table t (order k)]\n"
		"# the header follows a note\n"
		">k: int, v: int\n"
		"1, 10\n"
		"\n"
		"\"2\", \"20,\"\"x\"\"\"\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	ASSERT_EQ(d->rows().size(), 1u);
	EXPECT_EQ(d->rows()[0].cells->cell(1, 2), "20,\"x\"");
	relation_store store(std::move(d->tables));
	auto loaded = LoadDocumentRows(store, *d, 1, condition_reader());
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasEntryAtLine(loaded.record, 6)) << loaded.text();
}

// A cell with a comma, a quote and a line break is quoted in the file, and is the same text in the store.
TEST(Document, AQuotedCellWithACommaAndANewlineReachesTheStoreUnchanged)
{
	auto d = ReadDocument("[table t (order k)]\n>k: int, s: string\n1, \"a,b\nc\"\"d\"\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	ASSERT_EQ(store.RowCount(0), 1u);
	EXPECT_EQ(std::string_view(store.StringAt(0, 0, 1)), "a,b\nc\"d");
}

// The column is named as well as the line, for a cell the author wrote, a star copy and a fragment's.
TEST(Document, ACompiledCellErrorNamesTheAuthorsLineAndColumn)
{
	auto d = ReadDocument("[table t (domain mode idle walk) (order mode)]\n>mode, n: int\n# a note\n*, many\n"
		"[fragment t]\nmode, n\nidle, few\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	auto loaded = LoadDocumentRows(store, *d, 1, condition_reader());
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'n'", 4)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'n'", 7)) << loaded.text();
}

TEST(Document, TheRemovedOptionsAreUnknown)
{
	for (std::string_view option : {"(key k hash (domain rows))", "(column v int)", "(suffix command)"})
	{
		std::string const text = cc(std::string("[table t "), option, "]\n>k, v: int\n");
		load_record const refused = Refused(text);
		EXPECT_TRUE(HasErrorWithAtLine(refused, "validation", {"unknown option"}, 1)) << option << ": " << FormatLoadRecord(refused);
	}
}

namespace
{

// The row of table 0 whose key column 0 holds key.
size_t RowOf(relation_store const& store, cell key)
{
	std::vector<size_t> const rows = store.Find(0, 0, key);
	EXPECT_EQ(rows.size(), 1u);
	return rows.size() == 1u ? rows[0] : SIZE_MAX;
}

}

TEST(Document, ABlankCellTakesTheColumnDefault)
{
	auto d = ReadDocument("[table t (order k)]\n>k: int, status = None, n: int = 3, command = (idle)\n"
		"1, , \n"
		"2, Hurt, 4, (run) (stop)\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	EXPECT_EQ(Flat(d->rows()[0]), "k,status,n,command\n1,None,3,(idle)\n2,Hurt,4,(run) (stop)\n");
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	size_t const one = RowOf(store, cell::Integer(1));
	size_t const two = RowOf(store, cell::Integer(2));
	EXPECT_EQ(store.Value(0, one, 1).i, Hash("None"));
	EXPECT_EQ(store.Value(0, one, 2).i, 3);
	EXPECT_EQ(store.CommandAt(0, one, 3), "((idle))");
	EXPECT_EQ(store.Value(0, two, 1).i, Hash("Hurt")) << "a written cell is not defaulted";
	EXPECT_EQ(store.Value(0, two, 2).i, 4);
	EXPECT_EQ(store.CommandAt(0, two, 3), "((run) (stop))");
}

TEST(Document, ADefaultNamingAKeyTakesThatRowsKey)
{
	auto d = ReadDocument("[table t (order mode)]\n>mode, next = mode\nidle,\nwalk, idle\neat,\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	for (auto [mode, next] : {std::pair{"idle", "idle"}, std::pair{"walk", "idle"}, std::pair{"eat", "eat"}})
	{
		size_t const row = RowOf(store, cell::Integer(Hash(mode)));
		EXPECT_EQ(store.Value(0, row, 1).i, Hash(next)) << mode;
	}
}

TEST(Document, ABlankBandIsTheInputsWholeRange)
{
	constexpr std::string_view kBracket = "[table t (input hp double -100..1000) (pick all) (order k)]\n>k: int, hp: band, v: int\n";
	auto blank   = ReadDocument(cc(std::string(kBracket), "1, , 10\n2, 0..5, 20\n3,,30\n"), "t.tabular");
	auto written = ReadDocument(cc(std::string(kBracket), "1, -100..1000, 10\n2, 0..5, 20\n3,-100..1000,30\n"), "t.tabular");
	ASSERT_TRUE(blank.has_value()) << blank.text();
	ASSERT_TRUE(written.has_value()) << written.text();
	// A store reads no band cell back, so the compiled rows are compared: the
	// blank compiles to what the author could have written.
	EXPECT_EQ(Flat(blank->rows()[0]), Flat(written->rows()[0]));
	relation_store a(std::move(blank->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(a, *blank, 1, condition_reader())), "");
	EXPECT_EQ(a.Value(0, RowOf(a, cell::Integer(3)), 2).i, 30);
}

TEST(Document, ABlankBandOnAnUnrangedInputIsRefused)
{
	load_record const refused = Refused("[table t (input hp double) (pick all)]\nk: int, hp: band\n1, 0..1\n2, \n");
	EXPECT_TRUE(HasErrorWithAtLine(refused, "validation", {"'hp'", "range"}, 4)) << FormatLoadRecord(refused);
}

TEST(Document, ABlankEdgeIsStillNoEdge)
{
	auto d = ReadDocument("[table t (input x double 0..1) (pick all)]\nk: int, ^x\n1,\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	EXPECT_EQ(Flat(d->rows()[0]), "k,x\n1,\n");
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	EXPECT_EQ(store.RowCount(0), 1u) << "the loader reads a blank edge cell as no edge";
}

namespace
{

// The compiled rows of a file's one table, or its refusal.
std::string CompiledOf(std::string_view text)
{
	auto d = ReadDocument(text, "t.tabular");
	if (!d)
	{
		return "refused: " + d.text();
	}
	return d->rows().empty() ? std::string("no rows") : std::string(Flat(d->rows()[0]));
}

// What a best pick of table 0 answers in column 2, keyed on mode with one
// double input.
int64_t Picked(relation_store const& store, std::string_view mode, double hp)
{
	cell const keys[]   = {cell::Integer(Hash(mode))};
	cell const inputs[] = {cell::Real(hp)};
	auto       picked   = PickBest(store, 0, pick_query{keys, inputs});
	EXPECT_TRUE(picked.has_value() && picked->has_value()) << mode << " " << hp;
	return picked.has_value() && picked->has_value() ? store.Value(0, **picked, 2).i : 0;
}

}

TEST(Document, AStarRowIsCopiedPerKeyValueWhereItIsWritten)
{
	constexpr std::string_view kTable = "[table t (input hp double 0..1) (order mode)]\n>mode, hp: band, next\n"
		"*, 0..0.5, flee\n"
		"idle, 0..1, idle\n"
		"walk, 0..1, walk\n";
	EXPECT_EQ(CompiledOf(kTable), "mode,hp,next\nidle,0..0.5,flee\nwalk,0..0.5,flee\nidle,0..1,idle\nwalk,0..1,walk\n");
	auto d = ReadDocument(kTable, "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	EXPECT_EQ(Picked(store, "idle", 0.25), Hash("flee")) << "the * row is first, so it beats idle's own row";
	EXPECT_EQ(Picked(store, "walk", 0.25), Hash("flee"));
	EXPECT_EQ(Picked(store, "idle", 0.75), Hash("idle"));
}

TEST(Document, ABottomStarRowYieldsToAKeysOwnUnconditionalRow)
{
	constexpr std::string_view kTable = "[table t (input hp double 0..1) (order mode)]\n>mode, hp: band, next\n"
		"idle, , idle\n"
		"walk, 0..0.5, walk\n"
		"*, , rest\n";
	EXPECT_EQ(CompiledOf(kTable), "mode,hp,next\nidle,0..1,idle\nwalk,0..0.5,walk\nwalk,0..1,rest\n")
		<< "idle's copy is dropped: idle's own row answers every input first";
	auto d = ReadDocument(kTable, "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	EXPECT_EQ(Picked(store, "idle", 0.75), Hash("idle"));
	EXPECT_EQ(Picked(store, "walk", 0.25), Hash("walk"));
	EXPECT_EQ(Picked(store, "walk", 0.75), Hash("rest")) << "walk's own row is conditional, so the * row is its fallback";
}

TEST(Document, AStarRowAfterAConditionalRowIsNotDropped)
{
	EXPECT_EQ(CompiledOf("[table t (order mode)]\n>mode, when, next\nidle, (near), idle\n*, , rest\n"),
		"mode,when,next\nidle,(near),idle\nidle,,rest\n") << "a condition";
	EXPECT_EQ(CompiledOf("[table t (input x double 0..1) (order mode)]\n>mode, ^x, next\nidle, 0..1, idle\n*, , rest\n"),
		"mode,x,next\nidle,0..1,idle\nidle,,rest\n") << "an edge";
	EXPECT_EQ(CompiledOf("[table t (input hp double 0..1) (order mode)]\n>mode, hp: band, next\nidle, 0..1, idle\n"
		"walk, 0..0.75, walk\n*, , rest\n"),
		"mode,hp,next\nidle,0..1,idle\nwalk,0..0.75,walk\nwalk,0..1,rest\n") << "a band short of the range; a whole range written out is unconditional";
	EXPECT_EQ(CompiledOf("[table t (input m flags) (order mode)]\n>mode, m: flags, next\nidle, A, idle\n*, , rest\n"),
		"mode,m,next\nidle,A,idle\nidle,,rest\n") << "other ranking flags";
}

TEST(Document, AStarCopiesTheUnescapedMemberName)
{
	EXPECT_EQ(CompiledOf("[table t (domain mode \"a\\\"b\" c) (order mode)]\n>mode, next\n*, rest\n"),
		"mode,next\na\"b,rest\nc,rest\n");
}

TEST(Document, AStarUsesDomainMembersOverRowValues)
{
	EXPECT_EQ(CompiledOf("[table t (domain mode idle walk eat) (order mode)]\n>mode, next\nwalk, idle\n*, rest\n"),
		"mode,next\nwalk,idle\nidle,rest\neat,rest\n");
}

TEST(Document, TwoStarsGiveTheProductTheFirstKeySlowest)
{
	EXPECT_EQ(CompiledOf("[table t (domain a x y) (domain b p q) (order a b)]\n>a, >b, v: int\n*, *, 1\n"),
		"a,b,v\nx,p,1\nx,q,1\ny,p,1\ny,q,1\n");
}

TEST(Document, AStarOnAnotherTablesDomainIsRefused)
{
	load_record const refused = Refused(
		"[table kinds (pick none)]\n>kind\n[table t (domain kind kinds.kind) (order kind)]\n>kind, v: int\n*, 1\n");
	EXPECT_TRUE(HasErrorWithAtLine(refused, "validation", {"'kind'", "members"}, 5)) << FormatLoadRecord(refused);
}

TEST(Document, AStarDefaultTakesTheExpandedKey)
{
	EXPECT_EQ(CompiledOf("[table t (domain mode idle walk) (order mode)]\n>mode, next = mode\n*,\n"),
		"mode,next\nidle,idle\nwalk,walk\n") << "next = mode reads the copy's mode, not '*'";
}

TEST(Document, AnExpandedRowRefusalNamesTheStarRowsLine)
{
	auto d = ReadDocument("[table t (domain mode idle walk) (order mode)]\n>mode, n: int\n# a note\n*, many\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	auto loaded = LoadDocumentRows(store, *d, 1, condition_reader());
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasEntryAtLine(loaded.record, 4)) << loaded.text();
}

TEST(Document, AFragmentAppendsRowsInSectionOrder)
{
	EXPECT_EQ(CompiledOf("[table t (pick none)]\nk: int, v: int\n1, 10\n"
		"[fragment t]\nk, v\n2, 20\n"
		"[table u (pick none)]\nk: int\n"
		"[fragment t]\nv, k\n30, 3\n"),
		"k,v\n1,10\n2,20\n3,30\n");
	EXPECT_EQ(CompiledOf("[table t (pick none)]\nk: int, v: int\n[fragment t]\nk, v\n2, 20\n"), "k,v\n2,20\n")
		<< "a table with no rows of its own takes a fragment's";
}

TEST(Document, AFragmentConstantCopiesPerListedValue)
{
	EXPECT_EQ(CompiledOf("[table t (pick none) (order k mode)]\n>k: int, >mode, v: int\n"
		"[fragment t (mode idle walk)]\nk, v\n1, 10\n2, 20\n"),
		"k,mode,v\n1,idle,10\n1,walk,10\n2,idle,20\n2,walk,20\n");
	EXPECT_EQ(CompiledOf("[table b (domain mode idle walk) (order mode)]\n>mode, next\n[fragment b (mode *)]\nnext\nrest\n"),
		"mode,next\nidle,rest\nwalk,rest\n") << "(mode *) copies per value as a * cell does";
	load_record const both = Refused("[table t (pick none) (order k mode)]\n>k: int, >mode, v: int\n"
		"[fragment t (mode idle)]\nmode, k, v\nwalk, 1, 10\n");
	EXPECT_TRUE(HasErrorWithAtLine(both, "validation", {"'mode'"}, 3)) << FormatLoadRecord(both);
	load_record const unknown = Refused("[table t (pick none)]\nk: int\n[fragment t (nope 1)]\nk\n1\n");
	EXPECT_TRUE(HasText(unknown, "'nope'")) << FormatLoadRecord(unknown);
}

TEST(Document, AFragmentLeavesOutColumnsBlankThenDefaulted)
{
	constexpr std::string_view kFile = "[table t (input hp double 0..1) (order mode)]\n>mode, hp: band, next = mode, command\n"
		"idle, , , (stand)\n"
		"[fragment t]\nmode\nwalk\n";
	EXPECT_EQ(CompiledOf(kFile), "mode,hp,next,command\nidle,0..1,idle,(stand)\nwalk,0..1,walk,\n");
	auto d = ReadDocument(kFile, "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(store, *d, 1, condition_reader())), "");
	EXPECT_EQ(store.RowCount(0), 2u);
}

TEST(Document, AFragmentHeaderNamesOnlyDeclaredColumns)
{
	for (std::string_view header : {"k, nope", "k, v: int", ">k, v", "k, v = 1", "k, k"})
	{
		load_record const refused = Refused(cc(std::string("[table t (pick none)]\nk: int, v: int\n[fragment t]\n"),
			header, "\n1, 2\n"));
		EXPECT_TRUE(HasErrorWithAtLine(refused, "validation", {""}, 4)) << header << ": " << FormatLoadRecord(refused);
	}
}

TEST(Document, AFragmentBeforeItsTableIsRefused)
{
	load_record const before = Refused("[fragment t]\nk\n1\n[table t (pick none)]\nk: int\n");
	EXPECT_TRUE(HasErrorWithAtLine(before, "validation", {"names no table declared above it"}, 1)) << FormatLoadRecord(before);
	load_record const unknown = Refused("[table t (pick none)]\nk: int\n[fragment u]\nk\n1\n");
	EXPECT_TRUE(HasText(unknown, "names no table declared above it")) << FormatLoadRecord(unknown);
	load_record const grid = Refused("[grid g (rows r int) (columns c int) (cells int)]\n,1\n1,2\n[fragment g]\nr\n1\n");
	EXPECT_TRUE(HasText(grid, "grid")) << FormatLoadRecord(grid);
	load_record const pivot = Refused("[table p (input req flags) (order label) (pivot req clip: string)]\n>label: int, None\n"
		"[fragment p]\nlabel\n1\n");
	EXPECT_TRUE(HasText(pivot, "pivot")) << FormatLoadRecord(pivot);
}

TEST(Document, AFragmentRowRefusalNamesItsOwnLine)
{
	auto d = ReadDocument("[table t (pick none)]\nk: int, v: int\n1, 10\n[fragment t]\nk, v\n# a note\n2, many\n", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	auto loaded = LoadDocumentRows(store, *d, 1, condition_reader());
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasEntryAtLine(loaded.record, 7)) << loaded.text();
}

TEST(Document, TheShorthandGrazerCompilesToTheExplicitRows)
{
	constexpr std::string_view kBracket = R"([table grazer_brain
  (input energy double 0..1)
  (input threat double 0..1)
  (domain mode idle walk eat panic)
  (order mode)]
)";
	// next = mode, blank bands, a top * that bolts from any mode, and a
	// fragment's bottom * that holds a mode its own rows leave unanswered.
	std::string const shorthand = cc(std::string(kBracket), R"(>mode, threat: band, energy: band, next = mode, command
*,     0.8..1, ,        panic, (flee)
idle,  ,       0..0.3,  eat,   (graze)
walk,  ,       0.3..1,  ,      (amble)
eat,   ,       ,        ,      (chew)
panic, ,       ,        idle,  (calm)
[fragment grazer_brain]
mode, command
*,    (hold)
)");
	std::string const explicitRows = cc(std::string(kBracket), R"(>mode, threat: band, energy: band, next, command
idle,0.8..1,0..1,panic,(flee)
walk,0.8..1,0..1,panic,(flee)
eat,0.8..1,0..1,panic,(flee)
panic,0.8..1,0..1,panic,(flee)
idle,0..1,0..0.3,eat,(graze)
walk,0..1,0.3..1,walk,(amble)
eat,0..1,0..1,eat,(chew)
panic,0..1,0..1,idle,(calm)
idle,0..1,0..1,idle,(hold)
walk,0..1,0..1,walk,(hold)
)");
	auto a = ReadDocument(shorthand, "shorthand.tabular");
	auto b = ReadDocument(explicitRows, "explicit.tabular");
	ASSERT_TRUE(a.has_value()) << a.text();
	ASSERT_TRUE(b.has_value()) << b.text();
	EXPECT_EQ(Describe(a->tables), Describe(b->tables));
	ASSERT_EQ(a->rows().size(), 1u);
	EXPECT_EQ(Flat(a->rows()[0]), Flat(b->rows()[0]));

	relation_store sa(std::move(a->tables));
	relation_store sb(std::move(b->tables));
	ASSERT_EQ(Failure(LoadDocumentRows(sa, *a, 1, condition_reader())), "");
	ASSERT_EQ(Failure(LoadDocumentRows(sb, *b, 1, condition_reader())), "");
	size_t swept = 0;
	for (std::string_view mode : {"idle", "walk", "eat", "panic"})
	{
		for (double threat : {0.0, 0.5, 0.79, 0.8, 0.99})
		{
			for (double energy : {0.0, 0.29, 0.3, 0.6, 0.99})
			{
				cell const keys[]   = {cell::Integer(Hash(mode))};
				cell const inputs[] = {cell::Real(energy), cell::Real(threat)};
				auto       pa       = PickBest(sa, 0, pick_query{keys, inputs});
				auto       pb       = PickBest(sb, 0, pick_query{keys, inputs});
				ASSERT_TRUE(pa.has_value() && pa->has_value()) << mode << " " << threat << " " << energy;
				ASSERT_TRUE(pb.has_value() && pb->has_value()) << mode << " " << threat << " " << energy;
				EXPECT_EQ(sa.Value(0, **pa, 3).i, sb.Value(0, **pb, 3).i) << mode << " " << threat << " " << energy;
				EXPECT_EQ(sa.CommandAt(0, **pa, 4), sb.CommandAt(0, **pb, 4)) << mode << " " << threat << " " << energy;
				++swept;
			}
		}
	}
	EXPECT_EQ(swept, 100u);
	cell const walkKey[]   = {cell::Integer(Hash("walk"))};
	cell const lowEnergy[] = {cell::Real(0.1), cell::Real(0.1)};
	auto       held        = PickBest(sa, 0, pick_query{walkKey, lowEnergy});
	ASSERT_TRUE(held.has_value() && held->has_value());
	EXPECT_EQ(sa.CommandAt(0, **held, 4), "((hold))") << "the fragment's * answers what walk's own row leaves";
}

TEST(Document, OnlyABestTableDropsAStarCopy)
{
	// Outside a best table no row is dead: a later row of the same keys is
	// another answer (all), another candidate (weighted) or another value (or).
	EXPECT_EQ(CompiledOf("[table fx (pick all) (order k)]\n>k, v: int\na, 1\n*, 2\n"), "k,v\na,1\na,2\n");
	EXPECT_EQ(CompiledOf("[table w (order k)]\n>k, weight\na, 1\n*, 2\n"), "k,weight\na,1\na,2\n");
	EXPECT_EQ(CompiledOf("[table b (order k)]\n>k, v: int\na, 1\n*, 2\n"), "k,v\na,1\n") << "a best table's copy yields";
}

// ---- A bad section is recorded and the reading goes on -------------------------

TEST(Document, TwoBadSectionsAreTwoEntriesAtTheirLines)
{
	auto d = ReadDocument(
		"[table a (pick none) (order nope)]\n"   // 1: names a column the table lacks
		"x: int\n"
		"[table good (pick none)]\n"             // 3
		"v: int\n"
		"[table b (pick none) (uniqe v)]\n"      // 5: a misspelled option
		"v: int\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_EQ(ErrorCount(d.record, "validation"), 2u) << d.text();
	EXPECT_TRUE(HasErrorAtLine(d.record, "validation", "nope", 1)) << d.text();
	EXPECT_TRUE(HasErrorAtLine(d.record, "validation", "uniqe", 5)) << d.text();
	EXPECT_TRUE(HasErrorAtSegment(d.record, "validation", "nope", "table a")) << d.text();
	EXPECT_TRUE(HasErrorAtSegment(d.record, "validation", "uniqe", "table b")) << d.text();
	EXPECT_EQ(ErrorCount(d.record, "reading"), 0u) << d.text();
}

TEST(Document, EveryBadDeclarationInABracketIsAnEntry)
{
	auto d = ReadDocument("[table t (pick none) (uniqe a) (input x vec9) (order a b)]\na: int, b: int\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasErrorAtLine(d.record, "validation", "uniqe", 1)) << d.text();
	EXPECT_TRUE(HasErrorAtLine(d.record, "validation", "vec9", 1)) << d.text();
	EXPECT_EQ(ErrorCount(d.record, "validation"), 2u) << "the sound (order a b) adds none: " << d.text();
}

TEST(Document, ALostParenIsOneEntryAndTheNextBracketStillReads)
{
	auto d = ReadDocument(
		"[table a (pick none (order x)]\n"        // 1: the ')' of (pick none is lost
		"x: int\n"
		"y)\n"
		"[table b (pick none) (order nope)]\n"    // 4: a fault of its own
		"v: int\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	ASSERT_EQ(ErrorCount(d.record, "reading"), 1u) << d.text();
	EXPECT_TRUE(HasErrorAtLine(d.record, "reading", "rest of the bracket cannot be read in step", 1)) << d.text();
	EXPECT_TRUE(HasErrorAtLine(d.record, "validation", "nope", 4)) << d.text();
}

TEST(Document, AMachineNamingARefusedTableAddsNoSecondEntry)
{
	auto d = ReadDocument(
		"[table brain (order mode)]\n"
		">mode, next: hash, nope: vec9\n"                 // 2: refused column type
		"idle, walk, x\n"
		"[machine m (state mode hash (initial idle))]\n"
		"list,from,where,given,set,emit,overrides\n"
		"step,brain,mode=state.mode,,mode=next,,\n", "t.tabular");
	ASSERT_FALSE(d.has_value());
	EXPECT_TRUE(HasErrorAtLine(d.record, "validation", "vec9", 2)) << d.text();
	EXPECT_TRUE(HasErrorAtSegment(d.record, "validation", "vec9", "table brain")) << d.text();
	EXPECT_FALSE(HasErrorAtSegment(d.record, "validation", "", "machine m")) << "the table's entry says why: " << d.text();
}

TEST(Document, EveryRefusedTableBodyIsAnEntryNotJustTheFirst)
{
	auto d = ReadDocument(R"(
[table first
  (order label)]
>label: int, v: int
1, oops
[table fine
  (order label)]
>label: int, v: int
1, 10
[table third
  (order label)]
>label: int, v: int
2, nope
)", "t.tabular");
	ASSERT_TRUE(d.has_value()) << d.text();
	relation_store store(std::move(d->tables));
	auto loaded = LoadDocumentRows(store, *d, 1, condition_reader());
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtSegment(loaded.record, "validation", "oops", "table first")) << loaded.text();
	EXPECT_TRUE(HasErrorAtSegment(loaded.record, "validation", "nope", "table third")) << loaded.text();
	EXPECT_EQ(ErrorCount(loaded.record, "validation"), 2u) << loaded.text();
	EXPECT_EQ(store.RowCount(1), 1u) << "the sound body between them loads";
}

// A schema alone would drop both the machines and the rows; each is its own entry.
TEST(DocumentSchema, ReadSchemaNamesMachinesAndRowsBoth)
{
	auto bad = ReadSchema("[table t (order k)]\n>k, v: int\n1,2\n[machine m (state s hash (members a b) (initial a))]\nlist,from,where,given,set,emit,overrides\n",
		"x.tabular");
	ASSERT_FALSE(bad.has_value());
	EXPECT_EQ(ErrorCount(bad.record, "validation"), 2u) << bad.text();
	EXPECT_TRUE(HasText(bad.record, "declares machines")) << bad.text();
	EXPECT_TRUE(HasText(bad.record, "has rows")) << bad.text();
}

// A row that leaves two unranged bands blank names both columns.
TEST(Document, EveryBlankUnrangedBandOfARowIsAnEntry)
{
	auto bad = ReadDocument("[table t (input hp double) (input mp double) (pick all)]\nk: int, hp: band, mp: band\n1, , \n", "t.tabular");
	ASSERT_FALSE(bad.has_value());
	EXPECT_EQ(ErrorCount(bad.record, "validation"), 2u) << bad.text();
	EXPECT_TRUE(HasErrorAtLine(bad.record, "validation", "is blank, and its input", 3)) << bad.text();
	EXPECT_TRUE(HasErrorAtLine(bad.record, "validation", "is blank, and its input", 3)) << bad.text();
}

TEST(Document, TheScriptSectionReachesTheHostUnread)
{
	std::string buffer =
		"[class Grazer]\n"            // 1
		"[table t (order mode)]\n"    // 2
		">mode, next\n"               // 3
		"a,b\n"                       // 4
		"--- script ---\n"            // 5
		"[table u (order mode)]\n"    // 6
		"int f() { return 1; }\n";    // 7
	auto d = ReadDocument(buffer, "s.tabular", kHostHeads);
	buffer.assign(buffer.size(), 'x');
	ASSERT_TRUE(d.has_value()) << d.text();
	auto const script = d->script();
	ASSERT_TRUE(script.has_value());
	EXPECT_EQ(script->first_line, 6u);
	EXPECT_EQ(script->text, "[table u (order mode)]\nint f() { return 1; }\n") << "a view into the document's copy";
	EXPECT_EQ(d->tables.tables().size(), 1u) << "the bracket after the marker is not a table";

	auto plain = ReadDocument("[table t (order mode)]\n>mode, next\na,b\n", "p.tabular");
	ASSERT_TRUE(plain.has_value()) << plain.text();
	EXPECT_FALSE(plain->script().has_value());
}

TEST(Document, ASchemaRefusesAScriptSection)
{
	auto s = ReadSchema("[table t (pick none)]\na: int\n--- script ---\nint f() { return 1; }\n", "t.tabular");
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(Mentions(FirstText(s.record), "script section")) << s.text();
}
