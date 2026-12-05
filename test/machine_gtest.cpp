#include <gtest/gtest.h>
#include "../src/machine_internal.h"
#include "../src/relation_internal.h"
#include "tabular/document.h"
#include "tabular/instance.h"
#include "tabular/machine.h"
#include "record_matchers.h"
#include "tabular/relation.h"
#include "tabular/rows_csv.h"
#include "cityhash/src/city.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace tabular;
using namespace tabular_test;

// Machines: create_machine, its file form, the definition-build refusals and
// Prepare's proof by layout over each clause's key domain. The worked example
// is the grazer of the remainder spec (§4), adapted to what the schema and CSV
// front ends read today (see GrazerTables).

namespace
{

bool Mentions(std::string const& message, std::string_view text)
{
	return message.find(text) != std::string::npos;
}

template<typename T>
std::string RefusalOf(tl::expected<T, ErrorContext> const& e)
{
	return e ? std::string("(accepted)") : e.error().format();
}

std::string H(std::string_view text)
{
	return std::to_string(static_cast<int64_t>(CityHash32(text.data(), text.size())));
}

int64_t Hash(std::string_view text)
{
	return static_cast<int64_t>(CityHash32(text.data(), text.size()));
}

// The spec's tables, with what today's front ends need and the spec's sketch
// leaves out: the inputs a band and a ranking flags column read, each key's
// domain, the order a pick's keys lead, and no `writes:` (a clause's set says
// which state column a value writes). The message key declares
// `fallthrough: true`: a blank cell is the blank run's, and a value no row
// keys on falls through to it. The host fills the message input for a step.
constexpr std::string_view kGrazerTables = R"(
[table grazer_brain
  (input energy double 0..1)
  (input near flags)
  (order mode message)]
>mode, >message?, energy: band, near: flags, when, next
[table grazer_enter
  (order mode)]
>mode, command
[table tally
  (order level)]
>level: int, count: int
[table kinds (pick none)]
>kind
)";

constexpr std::string_view kGrazerMachine = R"(
[machine grazer
  (state mode hash (members idle walk eat panic) (initial idle))
  (input energy double 0..1)
  (input food_near flags)
  (input message hash)]
list,from,where,given,set,emit,overrides
entry,grazer_enter,mode=state.mode,,,command,
step,grazer_brain,mode=state.mode message=input.message,energy=input.energy near=input.food_near,mode=next,,
)";

// The spec's rows, as written: a message no row of a mode keys on falls
// through to that mode's blank run, so nothing fills in the other pairs.
constexpr std::string_view kBrainRows = R"(# grazer_brain
mode,  message, energy,  near, when,        next
idle,      ,    0..0.3,  1,    ,            eat
idle,      ,    0..1,    0,    ,            walk
walk,      ,    0..1,    0,    ,            idle
eat,       ,    0..1,    0,    ,            idle
idle,  scared,  0..1,    0,    ,            panic
walk,  scared,  0..1,    0,    ,            panic
eat,   scared,  0..1,    0,    ,            panic
panic,     ,    0..1,    0,    ,            panic
panic, calm,    0..1,    0,    ,            idle
)";

constexpr std::string_view kEnterRows = R"csv(# grazer_enter
mode,  command
eat,   (anim chew), "(message food ""eat"")"
panic, (anim run), "(message this ""calm"" :delay random(0.4, 1.0))"
idle,  (anim stand)
walk,  (anim walk)
)csv";

enum grazer_table : uint32_t { Brain, Enter, Tally, Kinds };

outcome<schema_document> Document(std::string_view tables, std::string_view machines)
{
	return ReadDocument(std::string(tables) + std::string(machines), "grazer.tabular");
}

// The file line of the first place text has needle, 1-based.
uint32_t LineOf(std::string_view text, std::string_view needle)
{
	return uint32_t(std::count(text.begin(), text.begin() + text.find(needle), '\n')) + 1;
}

std::string Without(std::string_view text, std::string_view line)
{
	std::string out(text);
	size_t const at = out.find(line);
	EXPECT_NE(at, std::string::npos) << line;
	if (at != std::string::npos)
	{
		out.erase(at, line.size());
	}
	return out;
}

std::string Replace(std::string_view text, std::string_view from, std::string_view to)
{
	std::string out(text);
	size_t const at = out.find(from);
	EXPECT_NE(at, std::string::npos) << from;
	if (at != std::string::npos)
	{
		out.replace(at, from.size(), to);
	}
	return out;
}

// A store holding the grazer's tables, loaded with brain and enter rows.
struct grazer_fixture
{
	schema_document document;
	relation_store  store;

	grazer_fixture(schema_document&& d, std::string_view brain, std::string_view enter)
		: document(std::move(d)), store(std::move(document.tables))
	{
		EXPECT_EQ(RefusalOf(LoadCsv(store, csv_rows{Brain, 1, brain})), "(accepted)");
		EXPECT_EQ(RefusalOf(LoadCsv(store, csv_rows{Enter, 1, enter})), "(accepted)");
	}

	// A refused document already failed the test; an empty definition is
	// refused by Prepare instead of read past the end of no machines.
	create_machine const& Definition() const
	{
		static create_machine const none{"none"};   // Prepare asserts a name
		if (document.machines().empty())
		{
			ADD_FAILURE() << "the document has no machine";
			return none;
		}
		return document.machines()[0];
	}
};

schema_document Parsed(std::string_view tables, std::string_view machines)
{
	auto doc = Document(tables, machines);
	EXPECT_TRUE(doc.has_value()) << RefusalOf(doc);
	return doc ? std::move(*doc) : schema_document{};
}

// Prepare's result, read through the access struct the library's own code uses.
machine_access::Data const& Inside(counted_ptr<Machine const> const& m)
{
	return machine_access::Of(*m);
}

}

// ---- The worked example --------------------------------------------------------

TEST(GrazerMachine, TheSpecsBrainLoadsAndPrepares)
{
	grazer_fixture f(Parsed(kGrazerTables, kGrazerMachine), kBrainRows, kEnterRows);
	auto machine = Prepare(f.Definition(), f.store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	EXPECT_EQ((*machine)->name(), "grazer");
	EXPECT_FALSE((*machine)->Stale(f.store));

	auto const& data = Inside(*machine);
	ASSERT_EQ(data.lists[size_t(trigger::Step)].size(), 1u);
	ASSERT_EQ(data.lists[size_t(trigger::Entry)].size(), 1u);
	EXPECT_EQ(data.lists[size_t(trigger::Step)][0].tupleCount, 8u)
		<< "each member's blank run, and the four runs keyed on a message whose mode is a member";
	EXPECT_EQ(data.lists[size_t(trigger::Entry)][0].tupleCount, 4u) << "one run per member";
}

TEST(GrazerMachine, TheRunDirectoryNamesVersionRowsOfEachTuplesRun)
{
	grazer_fixture f(Parsed(kGrazerTables, kGrazerMachine), kBrainRows, kEnterRows);
	auto machine = Prepare(f.Definition(), f.store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	detail::prepared_clause const& step = Inside(*machine).lists[size_t(trigger::Step)][0];
	ASSERT_EQ(step.runs.runs.size(), step.tupleCount);
	size_t listedRows = 0;
	for (size_t t = 0; t < step.tupleCount; ++t)
	{
		detail::run_span const span = step.runs.runs[t];
		ASSERT_GT(span.count, 0u) << "tuple " << t << " has a run";
		uint32_t const firstCell = step.runs.layout.cellStart[span.first];
		uint32_t const lastCell  = step.runs.layout.cellStart[span.first + span.count];
		for (uint32_t c = firstCell; c < lastCell; ++c)
		{
			for (uint32_t i = step.runs.layout.listStart[c]; i < step.runs.layout.listStart[c + 1]; ++i)
			{
				uint32_t const row = step.runs.layout.lists[i];
				EXPECT_EQ(step.version->Value(row, 0).i, step.tuples[t * 2]) << "row " << row;
				EXPECT_EQ(step.version->Value(row, 1).i, step.tuples[t * 2 + 1]) << "row " << row;
				++listedRows;
			}
		}
	}
	EXPECT_GE(listedRows, 9u) << "every brain row is in some list";
}

TEST(GrazerMachine, LeavingOutPanicsCatchAllRowIsRefusedByTheLoad)
{
	// The spec's reading (§4): panic's calm row puts panic in mode's rows
	// domain, and a fall-through key demands the blank run of every tuple of the
	// other keys, so the load refuses before any machine is prepared.
	auto doc = Document(kGrazerTables, kGrazerMachine);
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	std::string const brain = Without(kBrainRows, "panic,     ,    0..1,    0,    ,            panic\n");
	auto const error = LoadCsv(store, csv_rows{Brain, 1, brain});
	EXPECT_TRUE(HasError(error.record, "validation", "table 'grazer_brain' key (" + H("panic")
		+ ", 0): energy 0 has no row with no flags and no script condition; no row has this key, and the key is in the "
		"table's domain")) << error.text();
}

TEST(GrazerMachine, LeavingOutPanicsCatchAllRowIsRefusedByTheLoadWhenTheTableClosesMode)
{
	// The spec's reading: the table itself declares mode's members, so the load
	// refuses before any machine is prepared.
	std::string const tables = Replace(kGrazerTables, "(order mode message)]",
		"(order mode message)\n  (domain mode idle walk eat panic)]");
	auto doc = Document(tables, kGrazerMachine);
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	std::string const brain = Without(kBrainRows, "panic,     ,    0..1,    0,    ,            panic\n");
	auto const error = LoadCsv(store, csv_rows{Brain, 1, brain});
	EXPECT_TRUE(HasError(error.record, "validation", "table 'grazer_brain' key (" + H("panic") + ", " + std::string("0")
		+ "): energy 0 has no row with no flags and no script condition; no row has this key, and the key is in the table's domain"))
		<< error.text();
}

TEST(GrazerMachine, AStateMemberWithNoRunIsRefused)
{
	std::string const machines = Replace(kGrazerMachine, "(members idle walk eat panic)",
		"(members idle walk eat panic sleep)");
	// Entry answers for sleep, so the brain is what is missing it.
	grazer_fixture f(Parsed(kGrazerTables, machines), kBrainRows, std::string(kEnterRows) + "sleep, (anim sleep)\n");
	auto const error = Prepare(f.Definition(), f.store);
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "table 'grazer_brain' key (" + H("sleep") + ", ", "step clause 0 (table 'grazer_brain')")) << error.text();
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "no row has this key, and the key is in the clause's domain", "step clause 0 (table 'grazer_brain')")) << error.text();
}

TEST(GrazerMachine, TheEntryClauseIsProvedOverTheMembersToo)
{
	grazer_fixture f(Parsed(kGrazerTables, kGrazerMachine), kBrainRows,
		Without(kEnterRows, "walk,  (anim walk)\n"));
	auto const error = Prepare(f.Definition(), f.store);
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "table 'grazer_enter' key (" + H("walk") + ") has no row with no script condition", "entry clause 0 (table 'grazer_enter')")) << error.text();
}

// Prepare names every clause it cannot prove, each at its own line, not the first.
TEST(GrazerMachine, EveryClausePrepareCannotProveIsAnEntryAtItsLine)
{
	std::string const machines = Replace(kGrazerMachine, "(members idle walk eat panic)",
		"(members idle walk eat panic sleep)");
	std::string const text = std::string(kGrazerTables) + machines;
	grazer_fixture    f(Parsed(kGrazerTables, machines), kBrainRows, kEnterRows);
	auto              machine = Prepare(f.Definition(), f.store);
	EXPECT_FALSE(machine.has_value());
	uint32_t const entry = LineOf(text, "entry,grazer_enter");
	uint32_t const step  = LineOf(text, "step,grazer_brain");
	EXPECT_TRUE(HasErrorAtLine(machine.record, "validation", "table 'grazer_enter' key (" + H("sleep") + ")", entry))
		<< machine.text();
	EXPECT_TRUE(HasErrorAtLine(machine.record, "validation", "table 'grazer_brain' key (" + H("sleep") + ", ", step))
		<< machine.text();
	EXPECT_TRUE(HasErrorAtSegment(machine.record, "validation", "has no row", "entry clause 0 (table 'grazer_enter')"));
	EXPECT_TRUE(HasErrorAtSegment(machine.record, "validation", "has no row", "step clause 0 (table 'grazer_brain')"));
	for (load_entry const& each : machine.record.validation)
	{
		EXPECT_EQ(each.path.front(), "machine grazer");
		EXPECT_TRUE(each.line == entry || each.line == step) << each.line;
	}
}

TEST(GrazerMachine, AClauseNamingALaterClauseIsRefusedAtDefinitionBuild)
{
	std::string const machines = Replace(kGrazerMachine, "mode=state.mode message=input.message",
		"mode=clause.1.next message=input.message");
	auto const error = Document(kGrazerTables, machines);
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "key 'mode' reads clause 1, which comes later; a clause reads only the clauses before it in its list", "step clause 0 (table 'grazer_brain')"))
		<< error.text();
}

TEST(GrazerMachine, AClauseNamingItselfIsRefusedAtDefinitionBuild)
{
	std::string const machines = Replace(kGrazerMachine, "mode=state.mode message=input.message",
		"mode=clause.0.next message=input.message");
	auto const error = Document(kGrazerTables, machines);
	EXPECT_TRUE(HasError(error.record, "validation", "key 'mode' reads clause 0, which is this clause")) << error.text();
}

TEST(GrazerMachine, ANextStateThatIsNotAMemberIsRefused)
{
	std::string const brain = Replace(kBrainRows, "panic, calm,    0..1,    0,    ,            idle",
		"panic, calm,    0..1,    0,    ,            sleep");
	grazer_fixture    f(Parsed(kGrazerTables, kGrazerMachine), brain, kEnterRows);
	auto const error = Prepare(f.Definition(), f.store);
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "sets state column 'mode' from column 'next' to " + H("sleep")
		+ ", which is not one of its members", "step clause 0 (table 'grazer_brain')")) << error.text();
}

TEST(GrazerMachine, TwoClausesWritingOneColumnAreOrderedByPosition)
{
	// R4 as accepted: the later write wins, so nothing is refused.
	std::string const machines = Replace(kGrazerMachine, ",mode=next,,\n",
		",mode=next,,\nstep,grazer_brain,mode=state.mode message=input.message,energy=input.energy near=input.food_near,mode=next,,\n");
	grazer_fixture f(Parsed(kGrazerTables, machines), kBrainRows, kEnterRows);
	auto machine = Prepare(f.Definition(), f.store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	EXPECT_EQ(Inside(*machine).lists[size_t(trigger::Step)].size(), 2u);
}

TEST(GrazerMachine, ALiteralKeyIsOneValue)
{
	// The fall-through key stays open, so the literal closes mode alone.
	std::string const machines = Replace(kGrazerMachine, "mode=state.mode message=", "mode=(literal idle) message=");
	grazer_fixture f(Parsed(kGrazerTables, machines), kBrainRows, kEnterRows);
	auto machine = Prepare(f.Definition(), f.store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	detail::prepared_clause const& step = Inside(*machine).lists[size_t(trigger::Step)][0];
	ASSERT_EQ(step.tupleCount, 2u) << "idle's blank run and its scared run";
	for (size_t t = 0; t < step.tupleCount; ++t)
	{
		EXPECT_EQ(step.tuples[t * 2], Hash("idle"));
	}
}

TEST(GrazerMachine, ChangingATableItReadsMakesTheMachineStale)
{
	grazer_fixture f(Parsed(kGrazerTables, kGrazerMachine), kBrainRows, kEnterRows);
	auto machine = Prepare(f.Definition(), f.store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	ASSERT_EQ(RefusalOf(LoadCsv(f.store, csv_rows{Tally, 1, "level,count\n0,1\n"})), "(accepted)");
	EXPECT_FALSE((*machine)->Stale(f.store)) << "a table the machine does not read";
	ASSERT_EQ(RefusalOf(LoadCsv(f.store, csv_rows{Enter, 1, Replace(kEnterRows, "(anim stand)", "(anim sit)")})), "(accepted)");
	EXPECT_TRUE((*machine)->Stale(f.store));
}

// ---- Clause sources ------------------------------------------------------------

namespace
{

constexpr std::string_view kChain = R"(
[table mood_of
  (order mode)]
>mode, mood
[table react
  (order mood)]
>mood, next
[machine chain (state mode hash (members calm alert) (initial calm))]
list,from,where,given,set,emit,overrides
step,mood_of,mode=state.mode,,,,
step,react,mood=clause.0.mood,,mode=next,,
)";

}

TEST(MachinePrepare, AnEarlierClauseClosesAKeyByWhatItCanAnswer)
{
	auto doc = Document(kChain, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, "mode,mood\ncalm,happy\nalert,tense\n"})), "(accepted)");
	// bored is never answered, so its run is outside the clause's domain.
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{1, 1, "mood,next\nhappy,calm\ntense,alert\nbored,calm\n"})),
		"(accepted)");
	auto machine = Prepare(doc->machines()[0], store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	detail::prepared_clause const& react = Inside(*machine).lists[size_t(trigger::Step)][1];
	EXPECT_EQ(react.tupleCount, 2u);
	std::vector<int64_t> moods(react.tuples.begin(), react.tuples.end());
	std::vector<int64_t> wanted = {Hash("happy"), Hash("tense")};
	std::sort(wanted.begin(), wanted.end());
	EXPECT_EQ(moods, wanted);
}

TEST(MachinePrepare, AValueAnEarlierClauseAnswersWithNoRunIsRefused)
{
	auto doc = Document(kChain, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, "mode,mood\ncalm,happy\nalert,tense\n"})), "(accepted)");
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{1, 1, "mood,next\nhappy,calm\n"})), "(accepted)");
	auto const error = Prepare(doc->machines()[0], store);
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "table 'react' key (" + H("tense")
		+ ") has no row with no script condition; no row has this key, and the key is in the clause's domain", "step clause 1 (table 'react')")) << error.text();
}

TEST(MachinePrepare, AnUnclosedSourceKeepsTheTablesDeclaredDomain)
{
	// An int state column holds any value, as an input does: neither closes the
	// key, so both keep tally's declared domain (its rows) and prove the same.
	auto doc = Document(kGrazerTables, R"(
[machine by_state (state level int (initial 0))]
list,from,where,given,set,emit,overrides
step,tally,level=state.level,,,,
[machine by_input (input level int)]
list,from,where,given,set,emit,overrides
step,tally,level=input.level,,,,
)");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{Tally, 1, "level,count\n0,1\n2,5\n"})), "(accepted)");
	auto byState = Prepare(doc->machines()[0], store);
	auto byInput = Prepare(doc->machines()[1], store);
	ASSERT_TRUE(byState.has_value()) << RefusalOf(byState);
	ASSERT_TRUE(byInput.has_value()) << RefusalOf(byInput);
	detail::prepared_clause const& s = Inside(*byState).lists[size_t(trigger::Step)][0];
	detail::prepared_clause const& i = Inside(*byInput).lists[size_t(trigger::Step)][0];
	EXPECT_EQ(s.tupleCount, 2u);
	EXPECT_EQ(std::vector<int64_t>(s.tuples.begin(), s.tuples.end()), (std::vector<int64_t>{0, 2}));
	EXPECT_EQ(std::vector<int64_t>(i.tuples.begin(), i.tuples.end()), (std::vector<int64_t>{0, 2}));
}

TEST(MachinePrepare, AnInputKeyOverAForeignDomainWatchesThatTable)
{
	// Built here, not read: the test inserts into kinds at run time, and every
	// table a file declares is read-only.
	static add_column const kindsColumns[] = {{"kind", column_type::Hash}};
	static add_column const reactionColumns[] = {
		{"kind", column_type::Hash, true, UINT32_MAX, key_domain{domain_kind::Column, {}, "kinds", "kind"}},
		{"next", column_type::Hash}};
	static uint32_t const byKind[] = {0};
	static order_by const order{byKind, false};
	create_table const    tables[] = {{"kinds", kindsColumns},
	                                  {"reaction", reactionColumns, &order, true, {}, pick_policy::Best}};
	auto schemaOf = BuildSchema(tables);
	ASSERT_TRUE(schemaOf.has_value()) << RefusalOf(schemaOf);
	cell const         members[] = {cell::Integer(Hash("a")), cell::Integer(Hash("b"))};
	add_state const    state[]   = {{"mode", column_type::Hash, members, cell::Integer(Hash("a"))}};
	add_input const    inputs[]  = {{"kind", column_type::Hash}};
	source             kind;
	kind.kind = source_kind::Input;
	kind.name = "kind";
	clause_bind const  where[] = {{"kind", kind}};
	set_state const    sets[]  = {{"mode", "next"}};
	add_clause const   step[]  = {{"reaction", where, {}, sets, {}}};
	create_machine const watcher{"watcher", state, inputs, {}, {}, step, {}};
	relation_store store(std::move(*schemaOf));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{1, 1, "kind,next\nx,b\n"})), "(accepted)");
	cell const x[] = {cell::Integer(Hash("x"))};
	ASSERT_TRUE(store.Insert(insert_row{0, 7, x}));
	auto machine = Prepare(watcher, store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	EXPECT_EQ(Inside(*machine).lists[size_t(trigger::Step)][0].tupleCount, 1u);
	EXPECT_FALSE((*machine)->Stale(store));

	// The domain's table changes and the clause's table does not: the proof
	// read the domain, so the machine is stale all the same.
	uint64_t const reactionBefore = store.Generation(1);
	ASSERT_TRUE(store.Insert(insert_row{0, 8, x}));
	EXPECT_EQ(store.Generation(1), reactionBefore);
	EXPECT_TRUE((*machine)->Stale(store));
}

// ---- Definition build ----------------------------------------------------------

namespace
{

// The grazer machine with one edit, built against the grazer tables.
outcome<schema_document> BuildRefusal(std::string_view from, std::string_view to)
{
	return Document(kGrazerTables, Replace(kGrazerMachine, from, to));
}

}

TEST(MachineDefinition, TheGrazerIsWellFormed)
{
	auto doc = Document(kGrazerTables, kGrazerMachine);
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	ASSERT_EQ(doc->machines().size(), 1u);
	create_machine const& m = doc->machines()[0];
	EXPECT_EQ(m.name, "grazer");
	ASSERT_EQ(m.state.size(), 1u);
	EXPECT_EQ(m.state[0].members.size(), 4u);
	EXPECT_EQ(m.state[0].initial.i, Hash("idle"));
	ASSERT_EQ(m.step.size(), 1u);
	ASSERT_EQ(m.step[0].where.size(), 2u);
	EXPECT_EQ(m.step[0].where[0].target, "mode");
	EXPECT_EQ(m.step[0].where[0].from.kind, source_kind::State);
	EXPECT_EQ(m.step[0].where[0].from.name, "mode");
	EXPECT_EQ(m.step[0].where[1].from.kind, source_kind::Input);
	ASSERT_EQ(m.entry.size(), 1u);
	EXPECT_EQ(m.entry[0].emit, "command");
	EXPECT_EQ(RefusalOf(CheckMachine(m, doc->tables)), "(accepted)");
}

TEST(MachineDefinition, ItCarriesTheLinesAMachineAndItsClausesWereWrittenOn)
{
	std::string const text = std::string(kGrazerTables) + std::string(kGrazerMachine);
	auto              doc  = ReadDocument(text, "grazer.tabular");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	create_machine const& m = doc->machines()[0];
	EXPECT_EQ(m.line, LineOf(text, "[machine grazer"));
	ASSERT_EQ(m.entry.size(), 1u);
	EXPECT_EQ(m.entry[0].line, LineOf(text, "entry,grazer_enter"));
	ASSERT_EQ(m.step.size(), 1u);
	EXPECT_EQ(m.step[0].line, LineOf(text, "step,grazer_brain"));
}

// Every clause that does not hold is an entry on its own line, and a clause reading a clause already
// refused adds none.
TEST(MachineDefinition, EveryBadClauseIsAnEntryAtItsLineAndItsReadersAddNone)
{
	std::string machines = Replace(kGrazerMachine, "entry,grazer_enter,mode=state.mode,", "entry,grazer_enter,mood=state.mode,");
	machines             = Replace(machines, "mode=next,,", "mode=nxt,,\nstep,tally,level=clause.0.next,,,,");
	std::string const text = std::string(kGrazerTables) + machines;
	auto              doc  = ReadDocument(text, "grazer.tabular");
	EXPECT_FALSE(doc.has_value());
	ASSERT_EQ(doc.record.validation.size(), 2u) << doc.text();
	load_entry const& entry = doc.record.validation[0];
	load_entry const& step  = doc.record.validation[1];
	EXPECT_EQ(entry.path, (std::vector<std::string>{"machine grazer", "entry clause 0 (table 'grazer_enter')"}));
	EXPECT_EQ(entry.line, LineOf(text, "entry,grazer_enter"));
	EXPECT_NE(entry.text.find("where names column 'mood'"), std::string::npos) << entry.text;
	EXPECT_EQ(step.path, (std::vector<std::string>{"machine grazer", "step clause 0 (table 'grazer_brain')"}));
	EXPECT_EQ(step.line, LineOf(text, "step,grazer_brain"));
	EXPECT_NE(step.text.find("set reads column 'nxt'"), std::string::npos) << step.text;
}

TEST(MachineDefinition, EveryBadInputAndStateColumnIsAnEntryAtTheMachinesLine)
{
	std::string machines = Replace(kGrazerMachine, "(input energy double 0..1)", "(input energy hash)\n  (input energy double 0..1)");
	machines             = Replace(machines, "(initial idle))", "(initial walk))\n  (state mode int (initial 0))");
	std::string const text = std::string(kGrazerTables) + machines;
	auto              doc  = ReadDocument(text, "grazer.tabular");
	EXPECT_FALSE(doc.has_value());
	uint32_t const line = LineOf(text, "[machine grazer");
	EXPECT_TRUE(HasErrorAtLine(doc.record, "validation", "is declared twice", line)) << doc.text();
	EXPECT_TRUE(HasErrorAtLine(doc.record, "validation", "is declared twice", line)) << doc.text();
	EXPECT_TRUE(HasErrorAtSegment(doc.record, "validation", "declared twice", "state mode")) << doc.text();
	EXPECT_TRUE(HasErrorAtSegment(doc.record, "validation", "declared twice", "input energy")) << doc.text();
	EXPECT_EQ(ErrorCount(doc.record, "validation"), 2u) << doc.text();
}

TEST(MachineDefinition, ReadSchemaRefusesADocumentWithMachines)
{
	auto const error = ReadSchema(std::string(kGrazerTables) + std::string(kGrazerMachine), "g.tabular");
	EXPECT_TRUE(HasError(error.record, "validation", "read it with ReadDocument")) << error.text();
}

TEST(MachineDefinition, UnknownNamesAreRefused)
{
	EXPECT_TRUE(HasError(BuildRefusal(",grazer_enter,", ",grazer_exit,").record, "validation",
		"the schema has no such table"));
	EXPECT_TRUE(HasError(BuildRefusal("mode=state.mode message=", "mood=state.mode message=").record, "validation",
		"where names column 'mood', which the table does not have"));
	EXPECT_TRUE(HasError(BuildRefusal("energy=input.energy near", "vigour=input.energy near").record, "validation",
		"given names input 'vigour', which the table does not declare"));
	EXPECT_TRUE(HasError(BuildRefusal("mode=state.mode message=", "mode=state.mood message=").record, "validation",
		"key 'mode' reads state column 'mood', which the machine does not declare"));
	EXPECT_TRUE(HasError(BuildRefusal("message=input.message,", "message=input.msg,").record, "validation",
		"key 'message' reads input 'msg', which the machine does not declare"));
	EXPECT_TRUE(HasError(BuildRefusal(",mode=next,", ",mood=next,").record, "validation",
		"set writes state column 'mood', which the machine does not declare"));
	EXPECT_TRUE(HasError(BuildRefusal(",mode=next,", ",mode=nxt,").record, "validation",
		"set reads column 'nxt', which the table does not have"));
}

TEST(MachineDefinition, EveryKeyAndInputIsBoundOnceAndOnlyKeysByWhere)
{
	EXPECT_TRUE(HasError(BuildRefusal("mode=state.mode message=input.message", "mode=state.mode").record, "validation",
		"key 'message' is not bound; where gives every key a source"));
	EXPECT_TRUE(HasError(BuildRefusal("energy=input.energy near=input.food_near",
		"energy=input.energy").record, "validation",
		"input 'near' is not bound; given gives every input of the table a source"));
	EXPECT_TRUE(HasError(BuildRefusal("message=input.message,", "message=input.message next=state.mode,").record, "validation",
		"where binds column 'next', which is not a key"));
}

TEST(MachineDefinition, ASourceOfAnotherTypeIsRefused)
{
	EXPECT_TRUE(HasError(BuildRefusal("message=input.message,", "message=input.energy,").record, "validation",
		"key 'message' is a hash, and the input 'energy' it reads is a double"));
	EXPECT_TRUE(HasError(BuildRefusal("energy=input.energy near", "energy=input.food_near near").record, "validation",
		"input 'energy' is a double, and the input 'food_near' it reads is a flag set"));
}

TEST(MachineDefinition, SetReadsAValueColumnOfTheStatesType)
{
	EXPECT_TRUE(HasError(BuildRefusal(",mode=next,", ",mode=when,").record, "validation",
		"set reads column 'when', a condition; a state column is written from a value column"));
	EXPECT_TRUE(HasError(BuildRefusal(",mode=next,", ",mode=near,").record, "validation",
		"set writes hash state column 'mode' from column 'near', a flag set"));
}

TEST(MachineDefinition, EmitNamesACommandColumn)
{
	EXPECT_TRUE(HasError(BuildRefusal(",mode=next,,", ",mode=next,command,").record, "validation",
		"the clause emits 'command', and the table has no command column or suffix to emit"));
	EXPECT_TRUE(HasError(BuildRefusal(",,,command,", ",,,mode,").record, "validation",
		"the clause emits 'mode', which is not a command column of the table"));
}

TEST(MachineDefinition, AHashStatesInitialValueIsAMember)
{
	EXPECT_TRUE(HasError(BuildRefusal("(initial idle))", "(initial asleep))").record, "validation",
		"starts at " + H("asleep") + ", which is not one of its members"));
}

TEST(MachineDefinition, AMachineMemberIsHashedAsACellIs)
{
	EXPECT_TRUE(HasError(BuildRefusal("(members idle walk eat panic) (initial idle)",
		"(members idle n26963 n50336) (initial idle)").record, "validation", "'n50336' has the same hash as 'n26963'"));
}

TEST(MachineDefinition, AClauseReadsAPickedTable)
{
	auto const error = (Document(kGrazerTables, R"(
[machine lister]
list,from,where,given,set,emit,overrides
step,kinds,kind=(literal x),,,,
)"));
	EXPECT_TRUE(HasError(error.record, "validation", "the table has no pick; a clause reads a picked table")) << error.text();
}

TEST(MachineDefinition, AClauseOnAnAllTableIsRefused)
{
	auto const error = (Document(R"(
[table every
  (pick all)
  (order mode)]
>mode, next
)", R"(
[machine lister (state mode hash (members a) (initial a))]
list,from,where,given,set,emit,overrides
step,every,mode=state.mode,,,,
)"));
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "the table is an all table; a clause answers one value per column, and an all pick "
		"answers with every row that holds", "step clause 0 (table 'every')")) << error.text();
}

TEST(MachineDefinition, AClauseOnABridgeTableIsRefused)
{
	auto const error = (Document(R"(
[table moves
  (input mode flags)
  (pick bridge)
  (order to)]
mode: flags, >to, steps: command
)", R"(
[machine lister (state mode hash (members a) (initial a))]
list,from,where,given,set,emit,overrides
step,moves,to=state.mode,,,,
)"));
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "a machine clause cannot read a bridge table yet",
		"step clause 0 (table 'moves')")) << error.text();
}

TEST(MachineDefinition, ASourceIsOneOfTheFiveShapes)
{
	auto const shape = BuildRefusal("message=input.message,", "message=message,");
	EXPECT_TRUE(HasErrorAtSegment(shape.record, "validation", "'message' reads 'message'; a source is state.<column>, left.<column> (a bridge clause), "
		"input.<name>, clause.<n>.<column> or (literal <text>)", "step clause 0 (table 'grazer_brain')"))
		<< "the file reader and CheckMachine name a clause alike: " << shape.text();
	EXPECT_TRUE(HasError(BuildRefusal("message=input.message,", "message=clause.x.next,").record, "validation",
		"an earlier clause is named clause.<n>.<column>"));
	auto const literal = BuildRefusal("message=input.message,", "message=(literal (a)),");
	EXPECT_TRUE(HasError(literal.record, "validation", "'message' has the source '(literal (a))'; a literal is (literal <text>)")) << literal.text();
}

TEST(MachineDefinition, CommandStructsAreCheckedWithoutAFile)
{
	auto doc = Document(kGrazerTables, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	cell const        members[] = {cell::Integer(Hash("idle")), cell::Integer(Hash("walk"))};
	add_state const   state[]   = {{"mode", column_type::Hash, members, cell::Integer(Hash("idle"))}};
	set_state const   sets[]    = {{"mode", "next"}, {"mode", "next"}};
	add_input const   inputs[]  = {{"energy"}, {"food_near", column_type::Flags}, {"message", column_type::Hash}};
	source            mode;
	mode.kind = source_kind::State;
	mode.name = "mode";
	source message;
	message.kind = source_kind::Input;
	message.name = "message";
	source energy;
	energy.kind = source_kind::Input;
	energy.name = "energy";
	source near;
	near.kind = source_kind::Input;
	near.name = "food_near";
	clause_bind const where[] = {{"mode", mode}, {"message", message}};
	clause_bind const given[] = {{"energy", energy}, {"near", near}};
	add_clause const  step[]  = {{"grazer_brain", where, given, sets, {}}};
	create_machine    m{"grazer", state, inputs, {}, {}, step, {}};
	EXPECT_TRUE(HasError(CheckMachine(m, doc->tables).record, "validation", "set writes state column 'mode' twice"));

	add_clause const once[] = {{"grazer_brain", where, given, std::span<set_state const>(sets, 1), {}}};
	m.step = once;
	EXPECT_EQ(RefusalOf(CheckMachine(m, doc->tables)), "(accepted)");

	add_state const typed[] = {{"mode", column_type::Flags, members, cell::Integer(Hash("idle"))}};
	m.state = typed;
	EXPECT_TRUE(HasError(CheckMachine(m, doc->tables).record, "validation",
		"is a flag set; a state column is a hash, an int or a double"));
}

// ---- Prepare: what each clause keeps and reports ---------------------------------

TEST(GrazerMachine, TheStepClauseKeepsItsAxisAndRankingInputs)
{
	grazer_fixture f(Parsed(kGrazerTables, kGrazerMachine), kBrainRows, kEnterRows);
	auto machine = Prepare(f.Definition(), f.store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	detail::prepared_clause const& step = Inside(*machine).lists[size_t(trigger::Step)][0];
	ASSERT_EQ(step.axisInputs.size(), 1u) << "one band input, energy";
	EXPECT_EQ(step.axisInputs[0], 0u);
	EXPECT_EQ(step.rankingInput, 1u) << "near ranks by food_near";
	detail::prepared_clause const& entry = Inside(*machine).lists[size_t(trigger::Entry)][0];
	EXPECT_EQ(entry.axisInputs.size(), 0u);
	EXPECT_EQ(entry.rankingInput, UINT32_MAX);
}

TEST(GrazerMachine, PrepareReportsRunsOutsideTheClausesDomainAsOrphans)
{
	// A typo in a rows-declared key: the load cannot tell it from a value, and the
	// machine never reaches it.
	std::string const brain = std::string(kBrainRows) + "pnaic,     ,    0..1,    0,    ,            idle\n";
	grazer_fixture    f(Parsed(kGrazerTables, kGrazerMachine), brain, kEnterRows);
	std::vector<run_note> report = {run_note{Kinds, run_status::NotTotal, {}}};
	auto machine = Prepare(f.Definition(), f.store, &report);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	ASSERT_EQ(report.size(), 1u) << "cleared first, then the one orphan";
	EXPECT_EQ(report[0].table, uint32_t(Brain));
	EXPECT_EQ(report[0].status, run_status::Orphan);
	ASSERT_EQ(report[0].key.size(), 2u);
	EXPECT_EQ(report[0].key[0].i, Hash("pnaic"));
	EXPECT_EQ(report[0].key[1].i, 0);
}

TEST(GrazerMachine, ARefusedPrepareLeavesTheReportEmpty)
{
	// The entry clause notes its orphan before the step clause is refused for
	// a member the brain has no run for.
	std::string const machines = Replace(kGrazerMachine, "(members idle walk eat panic)",
		"(members idle walk eat panic sleep)");
	grazer_fixture f(Parsed(kGrazerTables, machines), kBrainRows,
		std::string(kEnterRows) + "sleep, (anim sleep)\npnaic, (anim run)\n");
	std::vector<run_note> report;
	auto machine = Prepare(f.Definition(), f.store, &report);
	ASSERT_FALSE(machine.has_value());
	EXPECT_TRUE(report.empty()) << report.size() << " notes";
}

TEST(GrazerMachine, AClauseReachingARunTheLoadNeverProvedIsRefused)
{
	// The table closes mode without eat, so the load never checks eat's runs; the
	// machine's state has eat, so its clause reaches them, and eat with no
	// message has only a flagged row.
	std::string const tables = Replace(kGrazerTables, "(order mode message)]",
		"(order mode message)\n  (domain mode idle walk panic)]");
	std::string const brain = Replace(kBrainRows, "eat,       ,    0..1,    0,    ,            idle",
		"eat,       ,    0..1,    1,    ,            idle");
	grazer_fixture    f(Parsed(tables, kGrazerMachine), brain, kEnterRows);
	auto const error = Prepare(f.Definition(), f.store);
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "table 'grazer_brain' key (" + H("eat") + ", " + std::string("0")
		+ "): energy 0 has no row with no flags and no script condition; its first row is owner 1's row with key ("
		+ H("eat") + ", " + std::string("0") + "), flags 1, energy 0..1", "step clause 0 (table 'grazer_brain')")) << error.text();
}

TEST(MachinePrepare, AnEarlierClauseAnswersOnlyFromRowsItsDomainReaches)
{
	// sleepy is no state member, so mood_of's sleepy run is never picked and its
	// bored is never answered: react need not have it.
	auto doc = Document(kChain, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, "mode,mood\ncalm,happy\nalert,tense\nsleepy,bored\n"})),
		"(accepted)");
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{1, 1, "mood,next\nhappy,calm\ntense,alert\n"})), "(accepted)");
	auto machine = Prepare(doc->machines()[0], store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	EXPECT_EQ(Inside(*machine).lists[size_t(trigger::Step)][1].tupleCount, 2u);
}

TEST(MachinePrepare, AnInputKeyOverMembersIsProvedOverEveryMember)
{
	// kinds is empty, so the load's domain is empty and c's missing run goes
	// unchecked; the clause closes mode by the state and keeps who's members.
	auto doc = ReadDocument(R"(
[table kinds (pick none)]
>kind
[table greet
  (order who mode)
  (domain who a b c)
  (domain mode kinds.kind)]
>who, >mode, next
[machine greeter
  (state mode hash (members x) (initial x))
  (input who hash)]
list,from,where,given,set,emit,overrides
step,greet,who=input.who mode=state.mode,,mode=next,,
)", "greet.tabular");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{1, 1, "who,mode,next\na,x,x\nb,x,x\n"})), "(accepted)");
	auto const error = Prepare(doc->machines()[0], store);
	EXPECT_TRUE(HasError(error.record, "validation", "table 'greet' key (" + H("c") + ", " + H("x")
		+ ") has no row with no script condition; no row has this key, and the key is in the clause's domain")) << error.text();
}

// ---- Literal inputs --------------------------------------------------------------

namespace
{

// The grazer's step clause on the command structs, its energy given lit.
load_outcome EnergyLiteralRefusal(schema const& tables, double lit)
{
	cell const      members[] = {cell::Integer(Hash("idle")), cell::Integer(Hash("walk")), cell::Integer(Hash("eat")),
		cell::Integer(Hash("panic"))};
	add_state const state[]   = {{"mode", column_type::Hash, members, cell::Integer(Hash("idle"))}};
	add_input const inputs[]  = {{"food_near", column_type::Flags}, {"message", column_type::Hash}};
	source mode;
	mode.kind = source_kind::State;
	mode.name = "mode";
	source message;
	message.kind = source_kind::Input;
	message.name = "message";
	source energy;
	energy.literal = cell::Real(lit);
	source near;
	near.kind = source_kind::Input;
	near.name = "food_near";
	clause_bind const where[] = {{"mode", mode}, {"message", message}};
	clause_bind const given[] = {{"energy", energy}, {"near", near}};
	add_clause const  step[]  = {{"grazer_brain", where, given, {}, {}}};
	create_machine    m{"grazer", state, inputs, {}, {}, step, {}};
	return CheckMachine(m, tables);
}

}

TEST(MachineDefinition, ALiteralForARangedInputIsFiniteAndInItsRange)
{
	auto doc = Document(kGrazerTables, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	EXPECT_EQ(RefusalOf(EnergyLiteralRefusal(doc->tables, 0.5)), "(accepted)");
	EXPECT_EQ(RefusalOf(EnergyLiteralRefusal(doc->tables, 1.0)), "(accepted)") << "the top of the range is an input a pick clamps";
	auto const nan = EnergyLiteralRefusal(doc->tables, std::nan(""));
	EXPECT_TRUE(HasError(nan.record, "validation", "input 'energy' has range 0..1, and its literal is nan; a literal for a ranged input is "
		"finite and inside its range")) << nan.text();
	auto const inf = EnergyLiteralRefusal(doc->tables, INFINITY);
	EXPECT_TRUE(HasError(inf.record, "validation", "input 'energy' has range 0..1, and its literal is inf")) << inf.text();
	auto const low = EnergyLiteralRefusal(doc->tables, -0.25);
	EXPECT_TRUE(HasError(low.record, "validation", "input 'energy' has range 0..1, and its literal is -0.25")) << low.text();
	auto const five = BuildRefusal("energy=input.energy near", "energy=(literal 5) near");
	EXPECT_TRUE(HasErrorAtSegment(five.record, "validation", "input 'energy' has range 0..1, and its literal is 5", "step clause 0 (table 'grazer_brain')")) << five.text();
}

// ---- Or, weighted and all clauses ------------------------------------------------

namespace
{

// The definition's chain: an or table answers a flag set, and a best table keyed
// by flags reads it. bits is no closed set, so lookup keeps its declared rows.
constexpr std::string_view kPhaseChain = R"(
[table phase
  (pick or bits)
  (order mode)]
>mode, bits: flags, label
[table lookup
  (order bits)]
>bits: flags, next
[machine chain (state mode hash (members idle walk) (initial idle))]
list,from,where,given,set,emit,overrides
step,phase,mode=state.mode,,,,
step,lookup,bits=clause.0.bits,,mode=next,,
)";

constexpr std::string_view kPhaseRows  = "mode,bits,label\nidle,1,a\nwalk,2,b\nwalk,4,c\n";
// 4 is a value phase's rows hold and lookup has no run for: an or output closes
// nothing, so lookup is proved over its own rows, which do not name it.
constexpr std::string_view kLookupRows = "bits,next\n0,idle\n1,walk\n2,idle\n6,idle\n";

struct chain_fixture
{
	schema_document document;
	relation_store  store;

	chain_fixture(std::string_view source, std::string_view phase, std::string_view lookup)
		: document(Parsed(source, "")), store(std::move(document.tables))
	{
		EXPECT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, phase})), "(accepted)");
		EXPECT_EQ(RefusalOf(LoadCsv(store, csv_rows{1, 1, lookup})), "(accepted)");
	}
};

size_t TupleOf(detail::prepared_clause const& clause, int64_t key)
{
	for (size_t t = 0; t < clause.tupleCount; ++t)
	{
		if (clause.tuples[t] == key)
		{
			return t;
		}
	}
	return SIZE_MAX;
}

}

TEST(MachinePrepare, AnOrClauseInAPhaseChainPrepares)
{
	chain_fixture f(kPhaseChain, kPhaseRows, kLookupRows);
	auto machine = Prepare(f.document.machines()[0], f.store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	auto const& step = Inside(*machine).lists[size_t(trigger::Step)];
	ASSERT_EQ(step.size(), 2u);
	ASSERT_EQ(step[0].tupleCount, 2u);
	size_t const walk = TupleOf(step[0], Hash("walk"));
	ASSERT_NE(walk, SIZE_MAX);
	EXPECT_EQ(step[0].rowRuns[walk].count, 2u) << "an or clause keeps its whole run";
	EXPECT_EQ(step[1].tupleCount, 4u) << "lookup's declared rows: 0, 1, 2, 6";
}

TEST(MachinePrepare, AnOrClauseTupleWithNoRunIsAnEmptyRun)
{
	chain_fixture f(kPhaseChain, "mode,bits,label\nidle,1,a\n", kLookupRows);
	auto machine = Prepare(f.document.machines()[0], f.store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	detail::prepared_clause const& phase = Inside(*machine).lists[size_t(trigger::Step)][0];
	ASSERT_EQ(phase.tupleCount, 2u);
	size_t const walk = TupleOf(phase, Hash("walk"));
	ASSERT_NE(walk, SIZE_MAX);
	EXPECT_EQ(phase.rowRuns[walk].count, 0u) << "it answers 0";
}

TEST(MachineDefinition, AnOrClauseEmitsNothing)
{
	std::string const tables = Replace(kPhaseChain, ">mode, bits: flags, label\n",
		">mode, bits: flags, label, say: command\n");
	std::string const machines = Replace(tables, "step,phase,mode=state.mode,,,,", "step,phase,mode=state.mode,,,say,");
	auto const error = Document(machines, "");
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "the clause emits 'say', and an or table answers the OR of every row that holds, "
		"which may be several rows; it has no one row to emit", "step clause 0 (table 'phase')")) << error.text();
}

TEST(MachineDefinition, AnOrClauseAnswersOnlyItsOutput)
{
	auto const read = Document(Replace(kPhaseChain, "clause.0.bits", "clause.0.label"), "");
	EXPECT_TRUE(HasErrorAtSegment(read.record, "validation", "key 'bits' reads column 'label' of clause 0, and or table 'phase' answers only its output "
		"'bits'", "step clause 1 (table 'lookup')")) << read.text();
	auto const set = Document(Replace(kPhaseChain, "step,phase,mode=state.mode,,,,", "step,phase,mode=state.mode,,mode=label,,"), "");
	EXPECT_TRUE(HasErrorAtSegment(set.record, "validation", "set reads column 'label', which answers only its output 'bits'", "step clause 0 (table 'phase')")) << set.text();
}

namespace
{

constexpr std::string_view kWander = R"(
[table wander
  (pick weighted w)
  (order mode)]
>mode, w: double, next
[machine drift (state mode hash (members idle walk) (initial idle))]
list,from,where,given,set,emit,overrides
step,wander,mode=state.mode,,mode=next,,
)";

}

TEST(MachinePrepare, AWeightedClauseWithEveryTuplePrepares)
{
	auto doc = Document(kWander, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, "mode,w,next\nidle,1,walk\nidle,3,idle\nwalk,1,idle\n"})),
		"(accepted)");
	auto machine = Prepare(doc->machines()[0], store);
	ASSERT_TRUE(machine.has_value()) << RefusalOf(machine);
	detail::prepared_clause const& wander = Inside(*machine).lists[size_t(trigger::Step)][0];
	ASSERT_EQ(wander.tupleCount, 2u);
	size_t const idle = TupleOf(wander, Hash("idle"));
	ASSERT_NE(idle, SIZE_MAX);
	EXPECT_EQ(wander.rowRuns[idle].count, 2u);
	EXPECT_EQ(wander.rowRuns[1 - idle].count, 1u);
}

TEST(MachinePrepare, AWeightedClauseTupleWithNoRunIsRefused)
{
	auto doc = Document(kWander, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, "mode,w,next\nidle,1,walk\nidle,3,idle\n"})), "(accepted)");
	auto const error = Prepare(doc->machines()[0], store);
	EXPECT_TRUE(HasErrorAtSegment(error.record, "validation", "table 'wander' key (" + H("walk")
		+ ") has no row to draw; no row has this key, and the key is in the clause's domain", "step clause 0 (table 'wander')")) << error.text();
}

TEST(MachinePrepare, AWeightedRowSettingANonMemberIsRefused)
{
	auto doc = Document(kWander, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, "mode,w,next\nidle,1,walk\nwalk,1,sleep\n"})),
		"(accepted)");
	auto const error = Prepare(doc->machines()[0], store);
	EXPECT_TRUE(HasError(error.record, "validation", "sets state column 'mode' from column 'next' to " + H("sleep")
		+ ", which is not one of its members")) << error.text();
}

// ---- An int input feeds a band --------------------------------------------------

namespace
{

constexpr std::string_view kCounter = R"(
[table count_brain
  (input pending double 0..1e9)
  (order level)]
>level: int, pending: band, command
[machine counter (input pending int)]
list,from,where,given,set,emit,overrides
step,count_brain,level=(literal 0),pending=input.pending,,command,
)";

int64_t g_pending = 0;

cell ReadPending(void*, void const*, ErrorContext*)
{
	return cell::Integer(g_pending);
}

}

TEST(Machine, AnIntInputFeedsABand)
{
	auto doc = Document(kCounter, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, "level,pending,command\n0,0..1,(anim none)\n0,1..1e9,(anim some)\n"})),
		"(accepted)");
	auto prepared = Prepare(doc->machines()[0], store);
	ASSERT_TRUE(prepared.has_value()) << RefusalOf(prepared);
	host_binding host;
	host.resolve = [](std::string_view, std::string&) -> std::optional<input_getter>
	{
		return input_getter{&ReadPending, nullptr, nullptr};
	};
	auto bound = Bind(*prepared, std::move(host));
	ASSERT_TRUE(bound.has_value()) << RefusalOf(bound);
	instance counter = CreateInstance(**bound, 1, 1, nullptr);

	g_pending = 2;
	std::span<emitted const> results = Step(counter, nullptr, 1);
	ASSERT_EQ(results.size(), 1u);
	EXPECT_TRUE(Mentions(std::string(results[0].command), "some")) << results[0].command;

	g_pending = 0;
	results = Step(counter, nullptr, 2);
	ASSERT_EQ(results.size(), 1u);
	EXPECT_TRUE(Mentions(std::string(results[0].command), "none")) << results[0].command;

	// The band's own edge: 1 is the first count.
	g_pending = 1;
	results = Step(counter, nullptr, 3);
	ASSERT_EQ(results.size(), 1u);
	EXPECT_TRUE(Mentions(std::string(results[0].command), "some")) << results[0].command;
}

// A band compares in float, so 2^24 is the last count it holds exactly.
TEST(Machine, AnIntInputBeyondFloatPrecisionHasNoValueAndReportsOnce)
{
	auto doc = Document(kCounter, "");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, "level,pending,command\n0,0..1,(anim none)\n0,1..1e9,(anim some)\n"})),
		"(accepted)");
	auto prepared = Prepare(doc->machines()[0], store);
	ASSERT_TRUE(prepared.has_value()) << RefusalOf(prepared);
	int          reports = 0;
	host_binding host;
	host.resolve = [](std::string_view, std::string&) -> std::optional<input_getter>
	{
		return input_getter{&ReadPending, nullptr, nullptr};
	};
	host.report = [&](uint64_t, uint32_t, size_t, ErrorContext const&) { ++reports; };
	auto bound = Bind(*prepared, std::move(host));
	ASSERT_TRUE(bound.has_value()) << RefusalOf(bound);
	instance counter = CreateInstance(**bound, 1, 1, nullptr);

	int64_t const edge = int64_t(1) << 24;
	g_pending = edge;
	std::span<emitted const> results = Step(counter, nullptr, 1);
	ASSERT_EQ(results.size(), 1u);
	EXPECT_TRUE(Mentions(std::string(results[0].command), "some")) << "2^24 is exact and inside 1..1e9";
	EXPECT_EQ(reports, 0);

	g_pending = edge + 1;
	results = Step(counter, nullptr, 2);
	EXPECT_TRUE(results.empty()) << "2^24 + 1 is not a float";
	EXPECT_EQ(reports, 1);

	g_pending = -edge - 1;
	results = Step(counter, nullptr, 3);
	EXPECT_TRUE(results.empty()) << "a negative count past 2^24 has no value either";
	EXPECT_EQ(reports, 1) << "the failure is reported once per instance";

	g_pending = std::numeric_limits<int64_t>::min();
	results = Step(counter, nullptr, 4);
	EXPECT_TRUE(results.empty());
}

TEST(MachineDefinition, AnEdgeBandOverAnIntInputIsRefused)
{
	std::string const tables = R"(
[table count_edge
  (input pending double 0..1e9)
  (order level)]
>level: int, ^pending, command
[machine counter (input pending int)]
list,from,where,given,set,emit,overrides
step,count_edge,level=(literal 0),pending=input.pending,,command,
)";
	auto const error = Document(tables, "");
	EXPECT_TRUE(HasError(error.record, "validation", "an int machine input has no previous double")) << error.text();
}

// ---- Exit tables ---------------------------------------------------------------------

namespace
{

// A machine with no inputs whose exit table is keyed like its entry table. go moves mode;
// say's rows give each mode its words, and the exit list is keyed on the mode being left.
constexpr std::string_view kExitTables = R"(
[table go
  (order mode)]
>mode, next
[table say
  (order mode)]
>mode, command
[table leave
  (order mode)]
>mode, command
[table tick
  (order mode)]
>mode, command
)";

constexpr std::string_view kExitMachine = R"(
[machine door (state mode hash (members a b c) (initial a))]
list,from,where,given,set,emit,overrides
entry,say,mode=state.mode,,,command,
step,go,mode=state.mode,,mode=next,,
step,tick,mode=state.mode,,,command,
exit,leave,mode=state.mode,,,command,
)";

constexpr std::string_view kExitGo    = "mode,next\na,b\nb,c\nc,c\n";
constexpr std::string_view kExitSay   = "mode,command\na,(in a)\nb,(in b)\nc,(in c)\n";
constexpr std::string_view kExitLeave = "mode,command\na,(left a)\nb,(left b)\nc,(left c)\n";
constexpr std::string_view kExitTick  = "mode,command\na,(tick a)\nb,(tick b)\nc,(tick c)\n";

struct exit_fixture
{
	schema_document            document;
	relation_store             store;
	counted_ptr<Machine const> machine;
	counted_ptr<Binding const> binding;

	exit_fixture() : document(Parsed(kExitTables, kExitMachine)), store(std::move(document.tables))
	{
		std::string_view const rows[] = {kExitGo, kExitSay, kExitLeave, kExitTick};
		for (uint32_t t = 0; t < 4; ++t)
		{
			EXPECT_EQ(RefusalOf(LoadCsv(store, csv_rows{t, 1, rows[t]})), "(accepted)") << "table " << t;
		}
		auto prepared = Prepare(Definition(), store);
		EXPECT_TRUE(prepared.has_value()) << RefusalOf(prepared);
		if (!prepared)
		{
			return;
		}
		machine = *prepared;
		host_binding host;
		host.resolve = [](std::string_view name, std::string& why) -> std::optional<input_getter>
		{
			why = cc(std::string("no wire named '"), name, "'");
			return std::nullopt;
		};
		host.report = [](uint64_t, uint32_t, size_t, ErrorContext const&) {};
		auto bound = Bind(machine, std::move(host));
		EXPECT_TRUE(bound.has_value()) << RefusalOf(bound);
		if (bound)
		{
			binding = *bound;
		}
	}

	create_machine const& Definition() const
	{
		static create_machine const none;
		if (document.machines().empty())
		{
			ADD_FAILURE() << "the document has no machine";
			return none;
		}
		return document.machines()[0];
	}
};

std::vector<std::string> Texts(std::span<emitted const> results)
{
	std::vector<std::string> out;
	for (emitted const& e : results)
	{
		out.emplace_back(e.command);
	}
	return out;
}

}

TEST(Machine, AnExitListEmitsOnLeavingAMode)
{
	exit_fixture f;
	ASSERT_TRUE(f.binding);
	int const host = 0;
	instance door  = CreateInstance(*f.binding, 1, 1, &host);
	EXPECT_EQ(Texts(door.Emitted()), (std::vector<std::string>{"((in a))"})) << "creation leaves nothing, so no exit";

	std::vector<std::string> const first = Texts(Step(door, &host, 1));   // a -> b
	EXPECT_NE(std::find(first.begin(), first.end(), "((left a))"), first.end())
		<< "the exit list, keyed on the mode being left";

	Step(door, &host, 2);   // b -> c
	std::vector<std::string> const same = Texts(Step(door, &host, 3));   // c -> c
	EXPECT_EQ(same, (std::vector<std::string>{"((tick c))"})) << "a self-transition is no change of mode: no exit, no entry";
}

TEST(Machine, ExitThenStepThenEntryOrder)
{
	exit_fixture f;
	ASSERT_TRUE(f.binding);
	int const host = 0;
	instance door  = CreateInstance(*f.binding, 1, 1, &host);
	EXPECT_EQ(Texts(Step(door, &host, 1)), (std::vector<std::string>{"((left a))", "((tick b))", "((in b))"}))
		<< "exit (the mode left), the step list (read after the move), then entry";
}

// ---- Bridge tables and staying commands (decision 11) ---------------------------------

namespace
{

// The door of kExitTables with a bridge table on mode, keyed on the exact pair. Only a -> b
// has a bridge row; b -> c has none, so it is exit then entry.
constexpr std::string_view kBridgeTables = R"(
[table go
  (order mode)]
>mode, next
[table say
  (order mode)]
>mode, command
[table leave
  (order mode)]
>mode, command
[table tick
  (order mode)]
>mode, command
[table cross
  (order from to)]
>from, >to, command
)";

constexpr std::string_view kBridgeMachine = R"(
[machine door (state mode hash (members a b c) (initial a))]
list,from,where,given,set,emit,overrides
entry,say,mode=state.mode,,,command,
step,go,mode=state.mode,,mode=next,,
step,tick,mode=state.mode,,,command,
exit,leave,mode=state.mode,,,command,
bridge,cross,from=left.mode to=state.mode,,,command,
)";

constexpr std::string_view kBridgeCross = "from,to,command\na,b,(cross a b)\n";

// A document's first machine, with rows per table in table order, prepared and bound with no
// inputs; refusal says why not. reports counts what the binding was told.
struct table_machine
{
	schema_document            document;
	relation_store             store;
	counted_ptr<Machine const> machine;
	counted_ptr<Binding const> binding;
	load_record                refusal;   // Prepare's, when it refused
	int                        reports = 0;

	table_machine(std::string_view tables, std::string_view machines, std::vector<std::string_view> const& rows)
		: document(Parsed(tables, machines)), store(std::move(document.tables))
	{
		for (uint32_t t = 0; t < rows.size(); ++t)
		{
			EXPECT_EQ(RefusalOf(LoadCsv(store, csv_rows{t, 1, rows[t]})), "(accepted)") << "table " << t;
		}
		if (document.machines().empty())
		{
			ADD_FAILURE() << "the document has no machine";
			return;
		}
		auto prepared = Prepare(document.machines()[0], store);
		if (!prepared)
		{
			refusal = std::move(prepared.record);
			return;
		}
		machine = *prepared;
		host_binding host;
		host.resolve = [](std::string_view name, std::string& why) -> std::optional<input_getter>
		{
			why = cc(std::string("no wire named '"), name, "'");
			return std::nullopt;
		};
		host.report = [this](uint64_t, uint32_t, size_t, ErrorContext const&) { ++reports; };
		auto bound = Bind(machine, std::move(host));
		EXPECT_TRUE(bound.has_value()) << RefusalOf(bound);
		if (bound)
		{
			binding = *bound;
		}
	}
};

std::vector<std::string_view> BridgeRows(std::string_view cross = kBridgeCross)
{
	return {kExitGo, kExitSay, kExitLeave, kExitTick, cross};
}

}

TEST(BridgeTable, AHitIsTheColumnsWholeTransition)
{
	table_machine f(kBridgeTables, kBridgeMachine, BridgeRows());
	ASSERT_TRUE(f.binding) << FormatLoadRecord(f.refusal);
	int const host = 0;
	instance door  = CreateInstance(*f.binding, 1, 1, &host);
	EXPECT_EQ(Texts(Step(door, &host, 1)), (std::vector<std::string>{"((cross a b))", "((tick b))"}))   // a -> b
		<< "the bridge in the exit's place, then the step's own piece; no exit, no entry";
	EXPECT_EQ(door.Answer(trigger::Bridge, 0).outcome, clause_outcome::Answered);
	EXPECT_EQ(door.Answer(trigger::Exit, 0).outcome, clause_outcome::NotRun) << "a hit skips the column's exit";
	EXPECT_EQ(door.Answer(trigger::Entry, 0).outcome, clause_outcome::NotRun) << "a hit skips the column's entry";
}

TEST(BridgeTable, AMissIsExitThenEntryAndNoError)
{
	table_machine f(kBridgeTables, kBridgeMachine, BridgeRows());
	ASSERT_TRUE(f.binding) << FormatLoadRecord(f.refusal);
	int const host = 0;
	instance door  = CreateInstance(*f.binding, 1, 1, &host);
	Step(door, &host, 1);   // a -> b, bridged
	EXPECT_EQ(Texts(Step(door, &host, 2)), (std::vector<std::string>{"((left b))", "((tick c))", "((in c))"}))   // b -> c
		<< "no (b, c) bridge: exit, the step's own piece, then entry";
	EXPECT_EQ(door.Answer(trigger::Bridge, 0).outcome, clause_outcome::Missed);
	EXPECT_EQ(f.reports, 0) << "a bridge's miss is no hold and is never reported";
	EXPECT_EQ(Texts(Step(door, &host, 3)), (std::vector<std::string>{"((tick c))"})) << "c -> c changes nothing";
	EXPECT_EQ(door.Answer(trigger::Bridge, 0).outcome, clause_outcome::NotRun);
}

// A bridge keys on its own column: a step that moves another hash column (lamp) and leaves mode where
// it was runs no mode bridge (NotRun, where running it would be a Missed (c, c) lookup), and lamp's own
// entry still runs.
TEST(BridgeTable, ItRunsOnlyWhenItsOwnColumnChanged)
{
	constexpr std::string_view tables = R"(
[table flip
  (order lamp)]
>lamp, next
[table lit
  (order lamp)]
>lamp, command
[table cross
  (order from to)]
>from, >to, command
)";
	constexpr std::string_view machines = R"(
[machine door (state mode hash (members a b c) (initial c)) (state lamp hash (members off on) (initial off))]
list,from,where,given,set,emit,overrides
step,flip,lamp=state.lamp,,lamp=next,,
entry,lit,lamp=state.lamp,,,command,
bridge,cross,from=left.mode to=state.mode,,,command,
)";
	table_machine f(tables, machines, {"lamp,next\noff,on\non,off\n", "lamp,command\noff,(dark)\non,(light)\n",
		"from,to,command\na,b,(cross a b)\n"});
	ASSERT_TRUE(f.binding) << FormatLoadRecord(f.refusal);
	int const host = 0;
	instance door  = CreateInstance(*f.binding, 1, 1, &host);
	EXPECT_EQ(Texts(Step(door, &host, 1)), (std::vector<std::string>{"((light))"}))   // lamp off -> on, mode c -> c
		<< "lamp's entry alone: mode stayed, so its bridge does not run";
	EXPECT_EQ(door.Answer(trigger::Bridge, 0).outcome, clause_outcome::NotRun);
}

// Review m9: a bridge runs only when its column changed, so a row from a value to itself is dead.
TEST(BridgeTable, ARowFromAValueToItselfIsRefused)
{
	table_machine dead(kBridgeTables, kBridgeMachine, BridgeRows("from,to,command\na,b,(cross a b)\nb,b,(stay b)\n"));
	EXPECT_FALSE(dead.machine);
	EXPECT_TRUE(HasErrorAtSegment(dead.refusal, "validation", "row 1", "bridge clause 0 (table 'cross')")) << FormatLoadRecord(dead.refusal);
	EXPECT_TRUE(HasErrorAtSegment(dead.refusal, "validation", "bridges state column 'mode' from a value to itself", "bridge clause 0 (table 'cross')")) << FormatLoadRecord(dead.refusal);

	table_machine live(kBridgeTables, kBridgeMachine, BridgeRows("from,to,command\na,b,(cross a b)\nb,a,(back)\n"));
	EXPECT_TRUE(live.machine) << "the control: a row that changes the column. " << FormatLoadRecord(live.refusal);
}

TEST(BridgeTable, OnlyABridgeTableIsExcusedFromTotality)
{
	// The same partial table read as an exit clause is proved total over mode's members.
	std::string const asExit = Replace(kBridgeMachine, "bridge,cross,from=left.mode", "exit,cross,from=state.mode");
	table_machine partial(kBridgeTables, asExit, BridgeRows());
	EXPECT_FALSE(partial.machine);
	EXPECT_TRUE(HasErrorAtSegment(partial.refusal, "validation", "has no row with no script condition", "exit clause 1 (table 'cross')")) << FormatLoadRecord(partial.refusal);

	table_machine bridged(kBridgeTables, kBridgeMachine, BridgeRows());
	EXPECT_TRUE(bridged.machine) << "the control: as a bridge it may miss. " << FormatLoadRecord(bridged.refusal);
}

TEST(BridgeTable, ItsShapeIsChecked)
{
	auto refusal = [](std::string_view tables, std::string const& machines) -> outcome<schema_document>
	{
		return Document(tables, machines);
	};
	std::string const machine(kBridgeMachine);
	auto with = [&machine](std::string_view from, std::string_view to) { return Replace(machine, from, to); };
	auto const leftOutside = refusal(kBridgeTables, with("step,tick,mode=state.mode", "step,tick,mode=left.mode"));
	EXPECT_TRUE(HasErrorAtSegment(leftOutside.record, "validation", "only a bridge clause reads one", "step clause 1 (table 'tick')")) << leftOutside.text();

	auto const noTo = refusal(kBridgeTables, with("to=state.mode", "to=left.mode"));
	EXPECT_TRUE(HasError(noTo.record, "validation", "binds no key to state.mode")) << noTo.text();

	auto const noFrom = refusal(kBridgeTables, with("from=left.mode", "from=state.mode"));
	EXPECT_TRUE(HasError(noFrom.record, "validation", "binds no key to left.<col>")) << noFrom.text();

	auto const falls = refusal(Replace(kBridgeTables, ">from, >to, command", ">from, >to?, command"), machine);
	EXPECT_TRUE(HasError(falls.record, "validation", "a bridge's from and to keys never fall through")) << falls.text();

	auto const sets = refusal(Replace(kBridgeTables, ">from, >to, command", ">from, >to, next, command"),
		with("from=left.mode to=state.mode,,,", "from=left.mode to=state.mode,,mode=next,"));
	EXPECT_TRUE(HasError(sets.record, "validation", "a bridge clause sets hash state column 'mode'")) << sets.text();

	// A bridge keys on a hash column: left.<col> of an int column is refused, whether its key is a
	// hash (the types disagree) or an int (it names no hash column).
	std::string const withLevel = with("(initial a))]", "(initial a)) (state level int (initial 0))]");
	auto const intLeft   = refusal(kBridgeTables, Replace(withLevel, "from=left.mode", "from=left.level"));
	EXPECT_TRUE(HasError(intLeft.record, "validation", "the left state column 'level' it reads is a int")) << intLeft.text();

	auto const intKeyed = refusal(Replace(kBridgeTables, ">from, >to, command", ">from: int, >to, command"),
		Replace(withLevel, "from=left.mode", "from=left.level"));
	EXPECT_TRUE(HasError(intKeyed.record, "validation", "binds no key to left.<col> of a hash state column")) << intKeyed.text();
}

namespace
{

// A blank mode key falls through, so drift's row changes mode only from a (a -> b) and stays in b.
constexpr std::string_view kDriftTables = R"(
[table drift
  (order mode)]
>mode?, next, command
)";

constexpr std::string_view kDriftMachine = R"(
[machine drifter (state mode hash (members a b c) (initial a))]
list,from,where,given,set,emit,overrides
step,drift,mode=state.mode,,mode=next,command,
)";

}

TEST(StayingCommand, AStepClausesCommandRunsOnlyWhereItsColumnStays)
{
	table_machine f(kDriftTables, kDriftMachine, {"mode,next,command\n,b,(poked)\nc,c,(still c)\n"});
	ASSERT_TRUE(f.binding) << FormatLoadRecord(f.refusal);
	int const host = 0;
	instance drifter = CreateInstance(*f.binding, 1, 1, &host);
	EXPECT_EQ(Texts(Step(drifter, &host, 1)), (std::vector<std::string>{})) << "a -> b: the row moved mode, so no command";
	EXPECT_EQ(drifter.State(0).i, Hash("b"));
	EXPECT_EQ(drifter.Answer(trigger::Step, 0).outcome, clause_outcome::Answered);
	EXPECT_EQ(Texts(Step(drifter, &host, 2)), (std::vector<std::string>{"((poked))"})) << "b -> b: the same row stays";
}

TEST(StayingCommand, ARowThatAlwaysChangesItsColumnMayNotCarryACommand)
{
	table_machine refused(kDriftTables, kDriftMachine, {"mode,next,command\n,b,()\nc,a,(leave c)\n"});
	EXPECT_FALSE(refused.machine);
	EXPECT_TRUE(HasErrorAtSegment(refused.refusal, "validation", "row 1", "step clause 0 (table 'drift')")) << FormatLoadRecord(refused.refusal);
	EXPECT_TRUE(HasErrorAtSegment(refused.refusal, "validation", "always changes state column 'mode'", "step clause 0 (table 'drift')")) << FormatLoadRecord(refused.refusal);
	EXPECT_TRUE(HasErrorAtSegment(refused.refusal, "validation", "move the command to an entry, exit or bridge table", "step clause 0 (table 'drift')")) << FormatLoadRecord(refused.refusal);

	table_machine empty(kDriftTables, kDriftMachine, {"mode,next,command\n,b,()\nc,a,()\n"});
	EXPECT_TRUE(empty.machine) << "the control: () is no command. " << FormatLoadRecord(empty.refusal);
}

// Review m11: a state.<col> key reads next as written so far, so after an earlier clause moved mode a
// row whose key and set differ can be a net stay (a -> b by push, b -> a by drift). The load does not
// refuse it, and its command runs, since mode stayed.
TEST(StayingCommand, AColumnAnEarlierClauseMovedIsNotRefused)
{
	constexpr std::string_view tables = R"(
[table push
  (order mode)]
>mode, next
[table drift
  (order mode)]
>mode?, next, command
)";
	constexpr std::string_view machines = R"(
[machine drifter (state mode hash (members a b c) (initial a))]
list,from,where,given,set,emit,overrides
step,push,mode=state.mode,,mode=next,,
step,drift,mode=state.mode,,mode=next,command,
)";
	table_machine f(tables, machines, {"mode,next\na,b\nb,b\nc,c\n", "mode,next,command\n,a,()\nb,a,(back)\n"});
	ASSERT_TRUE(f.binding) << FormatLoadRecord(f.refusal);
	int const host = 0;
	instance drifter = CreateInstance(*f.binding, 1, 1, &host);
	EXPECT_EQ(Texts(Step(drifter, &host, 1)), (std::vector<std::string>{"((back))"})) << "a -> b -> a stays: the command runs";
	EXPECT_EQ(drifter.State(0).i, Hash("a"));
}

// ---- Every independent fault of a clause is an entry -----------------------------------------

namespace
{

constexpr std::string_view kTwoHashTables = R"(
[table drift2
  (order mode phase)]
>mode, >phase, next, nphase, command
)";

constexpr std::string_view kTwoHashMachine = R"(
[machine drifter (state mode hash (members a b) (initial a)) (state phase hash (members x y) (initial x))]
list,from,where,given,set,emit,overrides
step,drift2,mode=state.mode phase=state.phase,,mode=next phase=nphase,command,
)";

std::string TwoHashRows(std::string_view next, std::string_view nphase)
{
	std::string rows = "mode,phase,next,nphase,command\n";
	for (std::string_view mode : {"a", "b"})
	{
		for (std::string_view phase : {"x", "y"})
		{
			rows += cc(std::string(mode), ",", phase, ",", next, ",", nphase, ",()\n");
		}
	}
	return rows;
}

}

TEST(MachineDefinition, ABadWhereAndABadSetAreBothEntriesOfTheClause)
{
	std::string machines = Replace(kGrazerMachine, "mode=state.mode message=", "mood=state.mode message=");
	machines             = Replace(machines, "mode=next,,", "mode=nxt,,");
	std::string const text = std::string(kGrazerTables) + machines;
	auto              doc  = ReadDocument(text, "grazer.tabular");
	ASSERT_FALSE(doc.has_value());
	uint32_t const step = LineOf(text, "step,grazer_brain");
	EXPECT_EQ(ErrorCount(doc.record, "validation"), 2u) << doc.text();
	EXPECT_TRUE(HasErrorAtLine(doc.record, "validation", "where names column 'mood'", step)) << doc.text();
	EXPECT_TRUE(HasErrorAtLine(doc.record, "validation", "set reads column 'nxt'", step)) << doc.text();
}

TEST(MachinePrepare, EachStateColumnARowSendsToANonMemberIsAnEntry)
{
	schema_document document = Parsed(kTwoHashTables, kTwoHashMachine);
	relation_store  store(std::move(document.tables));
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, TwoHashRows("z", "w")})), "(accepted)");
	auto machine = Prepare(document.machines()[0], store);
	ASSERT_FALSE(machine.has_value());
	EXPECT_EQ(ErrorCount(machine.record, "validation"), 2u) << machine.text();
	EXPECT_TRUE(HasErrorAtSegment(machine.record, "validation", "sets state column 'mode'", "step clause 0 (table 'drift2')")) << machine.text();
	EXPECT_TRUE(HasErrorAtSegment(machine.record, "validation", "sets state column 'phase'", "step clause 0 (table 'drift2')")) << machine.text();
}

TEST(StayingCommand, EachColumnAStepRowAlwaysChangesWithACommandIsAnEntry)
{
	schema_document document = Parsed(kTwoHashTables, kTwoHashMachine);
	relation_store  store(std::move(document.tables));
	std::string rows = "mode,phase,next,nphase,command\n";
	for (std::string_view mode : {"a", "b"})
	{
		for (std::string_view phase : {"x", "y"})
		{
			rows += cc(std::string(mode), ",", phase, ",", mode == "a" ? "b" : "a", ",", phase == "x" ? "y" : "x", ",(go)\n");
		}
	}
	ASSERT_EQ(RefusalOf(LoadCsv(store, csv_rows{0, 1, rows})), "(accepted)");
	auto machine = Prepare(document.machines()[0], store);
	ASSERT_FALSE(machine.has_value());
	EXPECT_EQ(ErrorCount(machine.record, "validation"), 2u) << machine.text();
	EXPECT_TRUE(HasErrorAtSegment(machine.record, "validation", "always changes state column 'mode'", "step clause 0 (table 'drift2')")) << machine.text();
	EXPECT_TRUE(HasErrorAtSegment(machine.record, "validation", "always changes state column 'phase'", "step clause 0 (table 'drift2')")) << machine.text();
}
