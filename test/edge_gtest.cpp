#include <gtest/gtest.h>
#include "Support/allocationtestingsupport.h"
#include "tabular/document.h"
#include "tabular/instance.h"
#include "tabular/machine.h"
#include "tabular/pick.h"
#include "record_matchers.h"
#include "tabular/relation.h"
#include "tabular/rows_csv.h"
#include "../src/pick_internal.h"
#include "cityhash/src/city.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace tabular;
using namespace tabular_test;

// Edges (P13): a band column marked edge holds when its input crossed into
// the band between the previous value and this one, so a short band is never
// skipped. An edge row is a conditional row for the proof, as a scripted one
// is; the instance keeps every input's previous value; the interpreted picks
// take the previous values beside the inputs and are the step's oracle.

namespace
{

template<typename T>
std::string RefusalOf(tl::expected<T, ErrorContext> const& e)
{
	return e ? std::string("(accepted)") : e.error().format();
}

bool Mentions(std::string const& message, std::string_view text)
{
	return message.find(text) != std::string::npos;
}

int64_t Hash(std::string_view text)
{
	return static_cast<int64_t>(CityHash32(text.data(), text.size()));
}

double const kNaN = std::numeric_limits<double>::quiet_NaN();

// One best table: label (key), zone (an edge over t), clip.
constexpr std::string_view kZone = R"(
[table zone
  (input zone double 0..1)
  (order label)]
>label: int, ^zone, clip: int
)";

relation_store StoreFrom(std::string_view source)
{
	auto s = ReadSchema(source, "edge.tabular");
	EXPECT_TRUE(s.has_value()) << RefusalOf(s);
	return relation_store(s ? std::move(*s) : schema{});
}

// A table whose bands share one input, which only the builder can declare: a
// file's band is named for the input it bands.
relation_store StoreFrom(std::string_view name, std::span<add_input const> inputs, std::span<add_column const> columns,
	std::span<uint32_t const> order)
{
	order_by const     by{order};
	create_table const table{name, columns, &by, true, inputs, pick_policy::Best};
	auto s = BuildSchema(std::span<create_table const>(&table, 1));
	EXPECT_TRUE(s.has_value()) << (s ? std::string() : s.text());
	return relation_store(s ? std::move(*s) : schema{});
}

load_outcome LoadText(relation_store& store, uint32_t table, std::string_view text, uint64_t owner = 1,
	bool pivoted = false)
{
	std::vector<std::string> names;
	csv_rows load;
	load.table      = table;
	load.owner      = owner;
	load.text       = text;
	load.pivoted    = pivoted;
	load.flag_names = pivoted ? &names : nullptr;
	return LoadCsv(store, load);
}

// One row of table 0 through the builder, owner 1.
load_outcome LoadOne(relation_store& store, std::span<cell const> values)
{
	load_rows load;
	load.table  = 0;
	load.owner  = 1;
	load.count  = 1;
	load.values = values;
	return LoadRows(store, load);
}

// The clip PickBest answers for (previous, now), -1 for none.
int64_t ZoneClip(relation_store const& store, double previous, double now)
{
	cell const keys[]     = {cell::Integer(1)};
	cell const inputs[]   = {cell::Real(now)};
	cell const previous_[] = {cell::Real(previous)};
	auto picked = PickBest(store, 0, pick_query{keys, inputs, nullptr, previous_});
	EXPECT_TRUE(picked.has_value()) << RefusalOf(picked);
	if (!picked || !*picked)
	{
		return -1;
	}
	return store.Value(0, **picked, 2).i;
}

}

// ---- Declaration ------------------------------------------------------------------

TEST(EdgeSchema, AnEdgeIsABandColumnAndNoOtherKind)
{
	auto accepted = ReadSchema(kZone, "edge.tabular");
	ASSERT_TRUE(accepted.has_value()) << RefusalOf(accepted);
	table_def const& def = accepted->tables()[0];
	EXPECT_TRUE(def.columns[1].edge);
	EXPECT_FALSE(def.columns[2].edge);
	EXPECT_TRUE(def.edges);

	// The builder refuses it the same way: it is the one place the rule lives.
	add_column const columns[] = {{"flag", column_type::Flags, false, UINT32_MAX, {}, true}};
	create_table table;
	table.name    = "t";
	table.columns = columns;
	auto const built = BuildSchema(std::span<create_table const>(&table, 1));
	EXPECT_TRUE(HasError(built.record, "validation", "only a band is an edge")) << built.text();
}

TEST(EdgeSchema, OrAndAllTablesCarryEdgesAndAPlainBandTableHasNone)
{
	auto s = ReadSchema(R"(
[table pulse
  (input zone double)
  (pick or bit)]
^zone, bit: flags
[table every
  (input zone double)
  (pick all)]
^zone, clip: int
[table plain
  (input zone double)
  (pick all)]
zone: band, clip: int
)", "edge.tabular");
	ASSERT_TRUE(s.has_value()) << RefusalOf(s);
	EXPECT_TRUE(s->tables()[0].edges);
	EXPECT_TRUE(s->tables()[1].edges);
	EXPECT_FALSE(s->tables()[2].edges);
}

TEST(EdgeSchema, ABlankEdgeCellIsNoEdgeAndOnlyAnEdgeTakesOne)
{
	relation_store store = StoreFrom(kZone);
	ASSERT_EQ(RefusalOf(LoadText(store, 0, "label,zone,clip\n1,0.4..0.5,10\n1,,11\n")), "(accepted)");
	EXPECT_EQ(store.RowCount(0), 2u);

	// A plain band has no blank: its catch-all is written as the whole range.
	relation_store plain = StoreFrom(R"(
[table zone
  (input zone double 0..1)
  (order label)]
>label: int, zone: band, clip: int
)");
	auto const emptyZone = LoadText(plain, 0, "label,zone,clip\n1,,11\n");
	EXPECT_TRUE(HasError(emptyZone.record, "validation", "column 'zone' is empty")) << emptyZone.text();
	cell const noEdgeRow[] = {cell::Integer(1), NoEdge(), cell::Integer(11)};
	EXPECT_FALSE(LoadOne(plain, noEdgeRow).has_value()) << "NoEdge is no band";

	// Through the builder: NoEdge is accepted in the edge column, half a NaN is not.
	relation_store edged = StoreFrom(kZone);
	EXPECT_EQ(RefusalOf(LoadOne(edged, noEdgeRow)), "(accepted)");
	cell const halfRow[] = {cell::Integer(1), cell::Vector(std::numeric_limits<float>::quiet_NaN(), 0.5f), cell::Integer(11)};
	EXPECT_FALSE(LoadOne(edged, halfRow).has_value());
}

// ---- The proof: an edge row is a conditional row ---------------------------------

TEST(EdgeLayout, ARunWhoseOnlyCatchAllIsAnEdgeIsNotTotal)
{
	relation_store store = StoreFrom(kZone);
	auto const refused = LoadText(store, 0, "label,zone,clip\n1,0.3..0.5,10\n");
	EXPECT_TRUE(HasError(refused.record, "validation", "key (1): zone 0 has no row with no script condition and no edge")) << refused.text();
}

TEST(EdgeLayout, AnEdgeRowBeforeACatchAllIsNotDeadAndOneAfterItIs)
{
	relation_store store = StoreFrom(kZone);
	EXPECT_EQ(RefusalOf(LoadText(store, 0, "label,zone,clip\n1,0.3..0.5,10\n1,,11\n")), "(accepted)");
	relation_store late = StoreFrom(kZone);
	auto const refused = LoadText(late, 0, "label,zone,clip\n1,,11\n1,0.3..0.5,10\n");
	EXPECT_TRUE(HasErrorWith(refused.record, "validation", {"is never picked", "line 2 covers it"})) << refused.text();
}

TEST(EdgeLayout, AnEdgeNoInputCanCrossIntoIsDead)
{
	// The band is the whole range: no clamped value lies outside it, so no
	// previous value can cross into it.
	relation_store store = StoreFrom(kZone);
	auto const refused = LoadText(store, 0, "label,zone,clip\n1,0..1,10\n1,,11\n");
	EXPECT_TRUE(HasError(refused.record, "validation", "is never picked; its bands hold for no input")) << refused.text();
}

TEST(EdgeLayout, AnEdgeHoldsWhereACrossingCanEndNotOnlyInsideItsBand)
{
	// Upward into 0.6..1 ends at 0.6 or above; a plain row covering 0.6..1
	// before it leaves it no cell, so it is dead. Below 0.6 it never ends.
	add_input const  inputs[]  = {{"t", column_type::Double, true, 0, 1}};
	add_column const columns[] = {{"label", column_type::Int, true, UINT32_MAX, key_domain::Rows()},
		{"zone", column_type::Band, false, 0, {}, true}, {"window", column_type::Band, false, 0},
		{"clip", column_type::Int}};
	uint32_t const   order[]   = {0};
	relation_store   store     = StoreFrom("zone", inputs, columns, order);
	auto const dead = LoadText(store, 0, "label,zone,window,clip\n1,,0.6..1,9\n1,0.6..1,0..1,10\n1,,0..1,11\n");
	EXPECT_TRUE(HasError(dead.record, "validation", "is never picked")) << dead.text();
	// Downward into 0..0.2 ends below 0.2, so a plain row over 0..0.2 before it
	// leaves it no cell either.
	auto const deadBelow = LoadText(store, 0, "label,zone,window,clip\n1,,0..0.2,9\n1,0..0.2,0..1,10\n1,,0..1,11\n");
	EXPECT_TRUE(HasError(deadBelow.record, "validation", "is never picked")) << deadBelow.text();
	// A short band crossed downwards ends anywhere below it, so a plain row
	// covering only the band itself does not shadow it.
	EXPECT_EQ(RefusalOf(LoadText(store, 0, "label,zone,window,clip\n1,,0.4..0.42,9\n1,0.4..0.42,0..1,10\n1,,0..1,11\n")),
		"(accepted)");
}

TEST(EdgeLayout, AnOverlapRefusalWithAnEdgeRowSaysWhereAnEdgeHolds)
{
	add_input const  inputs[]  = {{"t", column_type::Double, true, 0, 1}, {"f", column_type::Flags}};
	add_column const columns[] = {{"label", column_type::Int, true, UINT32_MAX, key_domain::Rows()},
		{"near", column_type::Flags, false, 1}, {"zone", column_type::Band, false, 0, {}, true},
		{"window", column_type::Band, false, 0}, {"clip", column_type::Int}};
	uint32_t const   order[]   = {0};
	relation_store   store     = StoreFrom("zone", inputs, columns, order);
	ASSERT_EQ(RefusalOf(LoadText(store, 0, "label,near,zone,window,clip\n1,0,,0..1,9\n1,1,0.4..0.42,0..1,10\n", 1)), "(accepted)");
	// Owner 1's edge holds wherever a crossing into 0.4..0.42 ends, which is
	// all of 0..1, so owner 2's 0.8..1 under equal flags overlaps it.
	auto const refused = LoadText(store, 0, "label,near,zone,window,clip\n1,1,,0.8..1,12\n", 2);
	EXPECT_TRUE(HasError(refused.record, "validation", "zone edge 0.4..0.42")) << refused.text();
	EXPECT_TRUE(HasError(refused.record, "validation", "; two owners may not claim the same inputs; an edge holds wherever a crossing into it can end"))
		<< refused.text();

	// Two plain rows overlapping say nothing of edges.
	relation_store plain = StoreFrom(kZone);
	ASSERT_EQ(RefusalOf(LoadText(plain, 0, "label,zone,clip\n1,,9\n", 1)), "(accepted)");
	auto const noEdge = LoadText(plain, 0, "label,zone,clip\n1,,9\n", 2);
	EXPECT_TRUE(HasError(noEdge.record, "validation", "two owners may not claim the same inputs")) << noEdge.text();
	EXPECT_FALSE(HasError(noEdge.record, "validation", "an edge holds")) << noEdge.text();
}

// ---- The interpreted picks -------------------------------------------------------

TEST(EdgePick, PickBestHoldsAnEdgeOnlyWhenTheInputCrossedIntoItsBand)
{
	relation_store store = StoreFrom(kZone);
	ASSERT_EQ(RefusalOf(LoadText(store, 0, "label,zone,clip\n1,0.4..0.5,10\n1,,11\n")), "(accepted)");
	EXPECT_EQ(ZoneClip(store, 0.1, 0.45), 10) << "into the band from below";
	EXPECT_EQ(ZoneClip(store, 0.9, 0.45), 10) << "into the band from above";
	EXPECT_EQ(ZoneClip(store, 0.45, 0.47), 11) << "staying inside is no crossing";
	EXPECT_EQ(ZoneClip(store, 0.45, 0.9), 11) << "leaving from inside is no crossing";
	EXPECT_EQ(ZoneClip(store, 0.1, 0.9), 10) << "a jump through the band upwards";
	EXPECT_EQ(ZoneClip(store, 0.9, 0.1), 10) << "a jump through the band downwards";
	EXPECT_EQ(ZoneClip(store, 0.1, 0.4), 10) << "landing exactly on lo is inside";
	EXPECT_EQ(ZoneClip(store, 0.1, 0.5), 10) << "reaching hi from below passed through the band";
	EXPECT_EQ(ZoneClip(store, 0.9, 0.5), 11) << "reaching hi from above never entered it";
	EXPECT_EQ(ZoneClip(store, 0.5, 0.45), 10) << "previous on hi is outside, so this enters";
	EXPECT_EQ(ZoneClip(store, 0.4, 0.1), 11) << "previous on lo is inside";
	EXPECT_EQ(ZoneClip(store, 0.1, 0.39), 11);
	EXPECT_EQ(ZoneClip(store, 0.6, 0.9), 11);
	EXPECT_EQ(ZoneClip(store, 0.45, 0.45), 11);
	// Previous values are clamped as inputs are.
	EXPECT_EQ(ZoneClip(store, -5, 0.45), 10);
	EXPECT_EQ(ZoneClip(store, 7, 0.45), 10);
	EXPECT_EQ(ZoneClip(store, -5, -1), 11);
}

TEST(EdgePick, APickOfAnEdgeTableChecksThePreviousInputs)
{
	relation_store store = StoreFrom(kZone);
	ASSERT_EQ(RefusalOf(LoadText(store, 0, "label,zone,clip\n1,0.4..0.5,10\n1,,11\n")), "(accepted)");
	cell const keys[]   = {cell::Integer(1)};
	cell const inputs[] = {cell::Real(0.45)};
	cell const nan[] = {cell::Real(kNaN)};
	auto const refused = PickBest(store, 0, pick_query{keys, inputs, nullptr, nan});
	EXPECT_TRUE(Mentions(RefusalOf(refused), "input 'zone' of 'zone' is NaN")) << RefusalOf(refused);
	EXPECT_TRUE(Mentions(RefusalOf(refused), "the previous value")) << RefusalOf(refused);
}

TEST(EdgePick, OnlyThePreviousValuesAnEdgeReadsAreChecked)
{
	// u is a plain ranged input: its previous value is never looked at, so a NaN
	// there is no refusal; t is read by the edge, so a NaN there is.
	relation_store store = StoreFrom(R"(
[table zone
  (input zone double 0..1)
  (input level double 0..1)
  (order label)]
>label: int, ^zone, level: band, clip: int
)");
	ASSERT_EQ(RefusalOf(LoadText(store, 0, "label,zone,level,clip\n1,0.4..0.5,0..1,10\n1,,0..1,11\n")), "(accepted)");
	cell const keys[]     = {cell::Integer(1)};
	cell const inputs[]   = {cell::Real(0.45), cell::Real(0.5)};
	cell const plainNaN[] = {cell::Real(0.1), cell::Real(kNaN)};
	auto accepted = PickBest(store, 0, pick_query{keys, inputs, nullptr, plainNaN});
	EXPECT_TRUE(accepted.has_value()) << RefusalOf(accepted);
	cell const edgeNaN[] = {cell::Real(kNaN), cell::Real(0.1)};
	auto const refused = PickBest(store, 0, pick_query{keys, inputs, nullptr, edgeNaN});
	EXPECT_TRUE(Mentions(RefusalOf(refused), "input 'zone' of 'zone' is NaN")) << RefusalOf(refused);
	EXPECT_TRUE(Mentions(RefusalOf(refused), "the previous value of input 'zone'")) << RefusalOf(refused);
}

TEST(EdgePick, PickOrAndPickAllReadEdgesToo)
{
	relation_store store = StoreFrom(R"(
[table pulse
  (input zone double)
  (pick or bit)]
^zone, bit: flags
[table every
  (input zone double)
  (pick all)]
^zone, clip: int
)");
	ASSERT_EQ(RefusalOf(LoadText(store, 0, "zone,bit\n0.4..0.42,1\n0..0.2,2\n,4\n")), "(accepted)");
	ASSERT_EQ(RefusalOf(LoadText(store, 1, "zone,clip\n0.4..0.42,1\n0..0.2,2\n,4\n")), "(accepted)");
	auto bits = [&](double previous, double now)
	{
		cell const inputs[]    = {cell::Real(now)};
		cell const previous_[] = {cell::Real(previous)};
		auto ored = PickOr(store, 0, pick_query{{}, inputs, nullptr, previous_});
		EXPECT_TRUE(ored.has_value()) << RefusalOf(ored);
		return ored ? *ored : 0u;
	};
	EXPECT_EQ(bits(0.1, 0.9), 5u) << "through the short band";
	EXPECT_EQ(bits(0.9, 0.1), 7u) << "through it downwards, and into 0..0.2";
	EXPECT_EQ(bits(0.41, 0.41), 4u);
	cell const inputs[]    = {cell::Real(0.1)};
	cell const previous_[] = {cell::Real(0.9)};
	auto all = PickAll(store, 1, pick_query{{}, inputs, nullptr, previous_});
	ASSERT_TRUE(all.has_value()) << RefusalOf(all);
	EXPECT_EQ(*all, (std::vector<size_t>{0, 1, 2}));
}

// ---- Machines ----------------------------------------------------------------------

namespace
{

struct edge_host
{
	double threat  = 0.1;
	double energy  = 0.5;
	bool   unwired = false;   // the threat getter cannot answer
};

edge_host const& HostOf(void const* self)
{
	return *static_cast<edge_host const*>(self);
}

cell ReadThreat(void*, void const* self, ErrorContext* error_out)
{
	if (HostOf(self).unwired)
	{
		*error_out = ErrorContext(ErrorCode::FailedPrecondition, "no target");
		return cell::Real(0.77);
	}
	return cell::Real(HostOf(self).threat);
}

cell ReadEnergy(void*, void const* self, ErrorContext*)
{
	return cell::Real(HostOf(self).energy);
}

host_binding EdgeGetters()
{
	host_binding host;
	host.resolve = [](std::string_view name, std::string& why) -> std::optional<input_getter>
	{
		if (name == "threat")
		{
			return input_getter{&ReadThreat, nullptr, nullptr};
		}
		if (name == "energy")
		{
			return input_getter{&ReadEnergy, nullptr, nullptr};
		}
		why = cc(std::string("no wire named '"), name, "'");
		return std::nullopt;
	};
	return host;
}

struct edge_fixture
{
	schema_document            document;
	relation_store             store;
	counted_ptr<Binding const> binding;

	// pivoted names the tables whose rows are loaded as pivoted CSV.
	edge_fixture(std::string_view source, std::vector<std::string_view> const& rows, std::vector<uint32_t> const& pivoted = {})
		: document(Parse(source)), store(std::move(document.tables))
	{
		if (document.machines().empty())
		{
			return;
		}
		for (uint32_t t = 0; t < rows.size(); ++t)
		{
			bool const pivot = std::find(pivoted.begin(), pivoted.end(), t) != pivoted.end();
			EXPECT_EQ(RefusalOf(LoadText(store, t, rows[t], 1, pivot)), "(accepted)") << "table " << t;
		}
		auto prepared = Prepare(document.machines()[0], store);
		EXPECT_TRUE(prepared.has_value()) << RefusalOf(prepared);
		if (!prepared)
		{
			return;
		}
		auto bound = Bind(*prepared, EdgeGetters());
		EXPECT_TRUE(bound.has_value()) << RefusalOf(bound);
		if (bound)
		{
			binding = *bound;
		}
	}

	static schema_document Parse(std::string_view source)
	{
		auto doc = ReadDocument(source, "edge.tabular");
		EXPECT_TRUE(doc.has_value()) << RefusalOf(doc);
		return doc ? std::move(*doc) : schema_document{};
	}
};

// The worked example: a grazer startles when threat crosses 0.5 upwards. The
// startled state lasts one step; its entry emits the startle.
constexpr std::string_view kStartle = R"(
[table startle
  (input rise double 0..1)
  (input tired double 0..1)
  (order mode)]
>mode, ^rise, tired: band, next
[table startle_enter
  (order mode)]
>mode, command
[machine grazer
  (state mode hash (members graze startled) (initial graze))
  (input threat double 0..1)
  (input energy double 0..1)]
list,from,where,given,set,emit,overrides
entry,startle_enter,mode=state.mode,,,command,
step,startle,mode=state.mode,rise=input.threat tired=input.energy,mode=next,,
)";

constexpr std::string_view kStartleRows = R"(mode, rise, tired, next
graze,    0.5..1, 0..1, startled
graze,    ,       0..1, graze
startled, ,       0..1, graze
)";

constexpr std::string_view kStartleEnterRows = "mode,command\ngraze,(anim graze)\nstartled,(anim startle)\n";

edge_fixture Startle()
{
	return edge_fixture(kStartle, {kStartleRows, kStartleEnterRows});
}

int Startles(std::span<emitted const> results)
{
	int n = 0;
	for (emitted const& e : results)
	{
		n += e.command == "((anim startle))" ? 1 : 0;
	}
	return n;
}

outcome<schema_document> MachineRefusal(std::string_view given)
{
	std::string source(kStartle);
	std::string const from = "rise=input.threat tired=input.energy";
	source.replace(source.find(from), from.size(), given);
	return ReadDocument(source, "edge.tabular");
}

}

TEST(GrazerEdge, AStartleFiresOnceWhenThreatCrossesUpwards)
{
	edge_fixture f = Startle();
	ASSERT_TRUE(f.binding);
	edge_host host;
	instance  grazer = CreateInstance(*f.binding, 1, 0, &host);
	int startles = 0;
	// 0.6 crosses 0.5; staying above never refires; down and up again fires;
	// a jump from 0.1 to 0.9 fires once.
	double const walk[]  = {0.6, 0.7, 0.8, 0.95, 0.3, 0.55, 0.55, 0.1, 0.9, 0.9, 0.49, 0.5};
	int const    fired[] = {1,   1,   1,   1,    1,   2,    2,    2,   3,   3,   3,    4};
	for (size_t i = 0; i < std::size(walk); ++i)
	{
		host.threat = walk[i];
		startles += Startles(Step(grazer, &host, i));
		EXPECT_EQ(startles, fired[i]) << "step " << i << " threat " << walk[i];
	}
}

TEST(MachineEdge, TheFirstStepSeesACrossingOnlyIfTheInputMovedSinceCreation)
{
	edge_fixture f = Startle();
	ASSERT_TRUE(f.binding);
	edge_host high;
	high.threat = 0.6;
	instance created = CreateInstance(*f.binding, 1, 0, &high);
	EXPECT_EQ(created.State(0).i, Hash("graze")) << "creation runs no step list";
	Step(created, &high, 1);
	EXPECT_EQ(created.State(0).i, Hash("graze")) << "previous is the value read at creation";

	edge_host low;
	instance  moved = CreateInstance(*f.binding, 2, 0, &low);
	low.threat = 0.6;
	Step(moved, &low, 1);
	EXPECT_EQ(moved.State(0).i, Hash("startled"));
}

TEST(MachineEdge, AnInputNeverReadHasNoPreviousValueAndCrossesNothing)
{
	// The getter fails at creation, so the first value read has nothing to
	// cross from; the one after it does.
	edge_fixture f = Startle();
	ASSERT_TRUE(f.binding);
	edge_host host;
	host.unwired    = true;
	instance grazer = CreateInstance(*f.binding, 1, 0, &host);
	host.unwired = false;
	host.threat  = 0.6;
	Step(grazer, &host, 1);
	EXPECT_EQ(grazer.Answer(trigger::Step, 0).outcome, clause_outcome::Answered);
	EXPECT_EQ(grazer.State(0).i, Hash("graze"));
	host.threat = 0.2;
	Step(grazer, &host, 2);
	host.threat = 0.6;
	Step(grazer, &host, 3);
	EXPECT_EQ(grazer.State(0).i, Hash("startled"));
}

TEST(MachineEdge, AHeldStepStillAdvancesThePreviousValue)
{
	// Inputs are read once per step, whatever the clauses do with them: a
	// crossing on a step whose clause holds (a NaN energy) is spent.
	edge_fixture f = Startle();
	ASSERT_TRUE(f.binding);
	edge_host host;
	instance  grazer = CreateInstance(*f.binding, 1, 0, &host);
	host.threat = 0.6;
	host.energy = kNaN;
	Step(grazer, &host, 1);
	EXPECT_EQ(grazer.Answer(trigger::Step, 0).outcome, clause_outcome::Failed);
	host.energy = 0.5;
	host.threat = 0.7;
	Step(grazer, &host, 2);
	EXPECT_EQ(grazer.Answer(trigger::Step, 0).outcome, clause_outcome::Answered);
	EXPECT_EQ(grazer.State(0).i, Hash("graze")) << "the crossing was on the held step";
}

TEST(MachineEdge, AValueThatIsNotReadLeavesThePreviousValueAtTheLastOneRead)
{
	// A getter that fails and a NaN are no value: the next crossing is
	// measured from the last value read, so it is not skipped.
	edge_fixture f = Startle();
	ASSERT_TRUE(f.binding);
	edge_host host;
	instance  grazer = CreateInstance(*f.binding, 1, 0, &host);
	host.unwired = true;
	Step(grazer, &host, 1);
	EXPECT_EQ(grazer.Answer(trigger::Step, 0).outcome, clause_outcome::SourceHeld);
	host.unwired = false;
	host.threat  = 0.6;
	Step(grazer, &host, 2);
	EXPECT_EQ(grazer.State(0).i, Hash("startled")) << "from 0.1, not from what the failed getter returned";

	Step(grazer, &host, 3);   // back to graze, threat still 0.6
	host.threat = 0.1;
	Step(grazer, &host, 4);
	host.threat = kNaN;
	Step(grazer, &host, 5);
	EXPECT_EQ(grazer.Answer(trigger::Step, 0).outcome, clause_outcome::Failed);
	host.threat = 0.6;
	Step(grazer, &host, 6);
	EXPECT_EQ(grazer.State(0).i, Hash("startled")) << "from 0.1, across the NaN";
}

TEST(MachineEdge, AnEdgeReadsAMachineInputThroughItsGetter)
{
	EXPECT_EQ(RefusalOf(MachineRefusal("rise=input.threat tired=input.energy")), "(accepted)");
	auto const literal = MachineRefusal("rise=(literal 0.6) tired=input.energy");
	EXPECT_TRUE(HasError(literal.record, "validation", "input 'rise' is read by edge 'rise', which compares it with its value on the "
		"previous step; it comes from a machine input's getter, and here from a literal")) << literal.text();
	auto const state = MachineRefusal("rise=input.energy tired=input.energy");
	EXPECT_EQ(RefusalOf(state), "(accepted)") << "any getter's input will do";

}

TEST(MachineEdge, AnEdgeFromAStateOrAnEarlierClauseIsRefused)
{
	auto refused = ReadDocument(R"(
[table level
  (order mode)]
>mode, value: double
[table zone
  (input zone double 0..1)
  (order mode)]
>mode, ^zone, next
[machine m
  (state mode hash (members a) (initial a))
  (state level double (initial 0))]
list,from,where,given,set,emit,overrides
step,level,mode=state.mode,,,,
step,zone,mode=state.mode,zone=clause.0.value,mode=next,,
)", "edge.tabular");
	EXPECT_TRUE(HasError(refused.record, "validation", "and here from column 'value' of clause 0")) << refused.text();
	auto fromState = ReadDocument(R"(
[table zone
  (input zone double 0..1)
  (order mode)]
>mode, ^zone, next
[machine m
  (state mode hash (members a) (initial a))
  (state level double (initial 0))]
list,from,where,given,set,emit,overrides
step,zone,mode=state.mode,zone=state.level,mode=next,,
)", "edge.tabular");
	EXPECT_TRUE(HasError(fromState.record, "validation", "and here from state column 'level'")) << fromState.text();
}

TEST(MachineEdge, PrepareProvesAnEdgeRowConditionalOverTheClausesDomain)
{
	// Load proves the table's declared domain, [graze]; the machine's state
	// closes the key over [graze, startled], and startled's only row is an
	// edge: an orphan to Load, not total to Prepare.
	std::string source(kStartle);
	std::string const domain = "(order mode)]\n>mode, ^rise";
	source.replace(source.find(domain), domain.size(), "(order mode)\n  (domain mode graze)]\n>mode, ^rise");
	auto doc = ReadDocument(source, "edge.tabular");
	ASSERT_TRUE(doc.has_value()) << RefusalOf(doc);
	relation_store store(std::move(doc->tables));
	ASSERT_EQ(RefusalOf(LoadText(store, 0, "mode, rise, tired, next\ngraze, 0.5..1, 0..1, startled\ngraze, , 0..1, graze\n"
		"startled, 0.5..1, 0..1, graze\n")), "(accepted)");
	ASSERT_EQ(RefusalOf(LoadText(store, 1, kStartleEnterRows)), "(accepted)");
	auto const refused = Prepare(doc->machines()[0], store);
	EXPECT_TRUE(HasError(refused.record, "validation", "has no row with no script condition and no edge")) << refused.text();
}

// ---- Parity: Step against PickBest and PickOr over random walks ------------------

namespace
{

// A short edge band 0.40..0.42 crossed either way, an edge entered only from
// above (0..0.2), one entered only from below and ending high (0.6..1 inside
// 0.8..1), and plain bands; an or table pulses on the same edges.
constexpr std::string_view kWalker = R"(
[table walk
  (input zone double 0..1) (input window double 0..1)
  (order mode)]
>mode, ^zone, window: band, next
[table pulse
  (input zone double 0..1)
  (pick or bit)]
^zone, bit: flags
[machine walker
  (state mode hash (members a b c d) (initial a))
  (input threat double 0..1)]
list,from,where,given,set,emit,overrides
step,walk,mode=state.mode,zone=input.threat window=input.threat,mode=next,,
step,pulse,,zone=input.threat,,,
)";

constexpr std::string_view kWalkRows = R"(mode, zone, window, next
a, 0.40..0.42, 0..1,   b
a, 0..0.2,     0..1,   c
a, 0.6..1,     0.8..1, d
a, ,           0..0.5, a
a, ,           0.5..1, c
b, 0.40..0.42, 0..1,   a
b, ,           0..1,   b
c, ,           0..1,   a
d, 0..0.2,     0..1,   a
d, ,           0..1,   d
)";

constexpr std::string_view kPulseRows = "zone, bit\n0.40..0.42, 1\n0..0.2, 2\n0.6..1, 4\n, 8\n";

// Values that probe an edge: its ends, just either side of them, big jumps,
// staying inside, the range's ends and beyond, and NaN.
double WalkValue(std::mt19937_64& rng, double last)
{
	static double const probes[] = {0.40, 0.42, 0.41, 0.41, double(std::nextafter(0.4f, 0.f)),
		double(std::nextafter(0.42f, 1.f)), 0.1, 0.9, 0.0, 0.2, 0.6, 0.8, 1.0, -1.0, 2.0, kNaN};
	std::uniform_int_distribution<size_t> pick(0, std::size(probes) + 3);
	size_t const i = pick(rng);
	if (i < std::size(probes))
	{
		return probes[i];
	}
	if (i == std::size(probes))
	{
		return last;   // staying put
	}
	return std::uniform_real_distribution<double>(-0.1, 1.1)(rng);
}

template<typename Picked>
void ExpectSameAnswer(tl::expected<std::optional<size_t>, ErrorContext> const& oracle, clause_answer got,
	Picked const& where)
{
	if (!oracle)
	{
		EXPECT_EQ(got.outcome, clause_outcome::Failed) << where() << oracle.error().format();
		return;
	}
	ASSERT_TRUE(oracle->has_value()) << where() << "a proved run always picks";
	EXPECT_EQ(got.outcome, clause_outcome::Answered) << where();
	EXPECT_EQ(got.row, **oracle) << where();
}

}

namespace
{

// Walks the walker's threat at random and checks each step against PickBest
// (walk) and PickOr (pulse) given the same value and previous value.
void WalkParity(std::string_view source, uint64_t seed)
{
	edge_fixture f(source, {kWalkRows, kPulseRows});
	ASSERT_TRUE(f.binding);
	auto walk  = f.store.Version(0);
	auto pulse = f.store.Version(1);
	std::mt19937_64 rng(seed);
	edge_host       host;
	host.threat     = 0.1;
	instance walker = CreateInstance(*f.binding, 1, 0, &host);
	double   last   = 0.1;   // the last value read that was not NaN
	int      crossings = 0;
	int      failed    = 0;
	int      pulses    = 0;
	for (int i = 0; i < 6000; ++i)
	{
		host.threat = WalkValue(rng, host.threat);
		cell const before = walker.State(0);
		cell const keys[]     = {before};
		cell const inputs[]   = {cell::Real(host.threat)};
		cell const previous[] = {cell::Real(last)};
		// walk's two bands read the threat, each through its own input.
		cell const walkInputs[]   = {inputs[0], inputs[0]};
		cell const walkPrevious[] = {previous[0], previous[0]};
		auto const oracle = PickBest(*walk, pick_query{keys, walkInputs, nullptr, walkPrevious});
		auto const ored   = PickOr(*pulse, pick_query{{}, inputs, nullptr, previous});
		Step(walker, &host, uint64_t(i));
		auto where = [&]() { return "step " + std::to_string(i) + " x " + std::to_string(host.threat) + " previous "
			+ std::to_string(last) + " "; };
		ExpectSameAnswer(oracle, walker.Answer(trigger::Step, 0), where);
		clause_answer const bitsGot = walker.Answer(trigger::Step, 1);
		if (ored)
		{
			EXPECT_EQ(bitsGot.outcome, clause_outcome::Answered) << where();
			EXPECT_EQ(bitsGot.bits, *ored) << where();
			pulses += (*ored & 7u) != 0 ? 1 : 0;
		}
		else
		{
			EXPECT_EQ(bitsGot.outcome, clause_outcome::Failed) << where();
			++failed;
		}
		if (oracle && *oracle && walker.State(0).i != before.i)
		{
			++crossings;
		}
		if (!std::isnan(host.threat))
		{
			last = host.threat;
		}
		if (::testing::Test::HasFailure())
		{
			break;
		}
	}
	EXPECT_GT(crossings, 600);
	EXPECT_GT(failed, 200) << "NaN";
	EXPECT_GT(pulses, 1000);
}

}

TEST(EdgeParity, RandomWalksMatchPickBestAndPickOrStepByStep)
{
	WalkParity(kWalker, 0xed6e);
}

// A two-input table (an edge on threat, a plain band on energy) walked on both
// inputs: Step answers what PickBest answers for the same values.
TEST(EdgeParity, TwoInputsWalkedTogetherMatchPickBestStepByStep)
{
	edge_fixture f = Startle();
	ASSERT_TRUE(f.binding);
	auto startle = f.store.Version(0);
	std::mt19937_64 rng(0x2d);
	edge_host       host;
	instance        grazer = CreateInstance(*f.binding, 1, 0, &host);
	double          lastThreat = host.threat;
	double          lastEnergy = host.energy;
	int             startled   = 0;
	int             failed     = 0;
	for (int i = 0; i < 4000; ++i)
	{
		host.threat = WalkValue(rng, host.threat);
		host.energy = WalkValue(rng, host.energy);
		cell const before     = grazer.State(0);
		cell const keys[]     = {before};
		cell const inputs[]   = {cell::Real(host.threat), cell::Real(host.energy)};
		cell const previous[] = {cell::Real(lastThreat), cell::Real(lastEnergy)};
		auto const oracle     = PickBest(*startle, pick_query{keys, inputs, nullptr, previous});
		Step(grazer, &host, uint64_t(i));
		auto where = [&]() { return "step " + std::to_string(i) + " threat " + std::to_string(host.threat) + " from "
			+ std::to_string(lastThreat) + " energy " + std::to_string(host.energy) + " "; };
		ExpectSameAnswer(oracle, grazer.Answer(trigger::Step, 0), where);
		startled += grazer.State(0).i == Hash("startled") ? 1 : 0;
		failed   += oracle ? 0 : 1;
		if (!std::isnan(host.threat))
		{
			lastThreat = host.threat;
		}
		if (!std::isnan(host.energy))
		{
			lastEnergy = host.energy;
		}
		if (::testing::Test::HasFailure())
		{
			break;
		}
	}
	EXPECT_GT(startled, 100);
	EXPECT_GT(failed, 200) << "NaN on either input";
}

// An edge row in a ranked group: when its edge does not hold the pick falls to
// the group below, here the default.
constexpr std::string_view kRanked = R"(
[table ranked
  (input rise double 0..1)
  (input near flags)
  (order mode)]
>mode, near: flags, ^rise, next
[machine ranker
  (state mode hash (members a b) (initial a))
  (input threat double 0..1)]
list,from,where,given,set,emit,overrides
step,ranked,mode=state.mode,rise=input.threat near=(literal 1),mode=next,,
)";

constexpr std::string_view kRankedRows = R"(mode, near, rise, next
a, 1, 0.5..1, b
a, 0, ,       a
b, 0, ,       a
)";

TEST(EdgeParity, ARankedEdgeRowThatDoesNotHoldFallsToTheGroupBelow)
{
	edge_fixture f(kRanked, {kRankedRows});
	ASSERT_TRUE(f.binding);
	auto ranked = f.store.Version(0);
	edge_host host;
	instance  ranker = CreateInstance(*f.binding, 1, 0, &host);
	double    last   = host.threat;
	auto step = [&](double now, uint64_t at)
	{
		cell const keys[]     = {ranker.State(0)};
		cell const inputs[]   = {cell::Real(now), cell::Integer(1)};
		cell const previous[] = {cell::Real(last), cell::Integer(1)};
		auto const oracle     = PickBest(*ranked, pick_query{keys, inputs, nullptr, previous});
		host.threat = now;
		Step(ranker, &host, at);
		last = now;
		EXPECT_TRUE(oracle.has_value() && oracle->has_value()) << RefusalOf(oracle);
		clause_answer const got = ranker.Answer(trigger::Step, 0);
		EXPECT_EQ(got.outcome, clause_outcome::Answered);
		if (oracle && *oracle)
		{
			EXPECT_EQ(got.row, **oracle) << "at " << now;
			return **oracle;
		}
		return size_t(SIZE_MAX);
	};
	EXPECT_EQ(step(0.2, 1), 1u) << "inside no edge: the ranked row's edge does not hold, the default answers";
	EXPECT_EQ(ranker.State(0).i, Hash("a"));
	EXPECT_EQ(step(0.7, 2), 0u) << "the crossing: the ranked row wins";
	EXPECT_EQ(ranker.State(0).i, Hash("b"));
	EXPECT_EQ(step(0.8, 3), 2u) << "b has only its default";
	// Back in a, with the input already inside the edge's box: the ranked row is
	// in the cell's list, its edge does not hold, and the pick goes on down.
	EXPECT_EQ(step(0.9, 4), 1u) << "staying inside 0.5..1 crosses nothing";
	EXPECT_EQ(step(0.1, 5), 1u) << "leaving downwards is not into 0.5..1";
	EXPECT_EQ(step(0.9, 6), 0u);
}

// A pivoted or table whose cells column is an edge: the pivot only lays the
// rows out, so the edge reads the same through PickOr and an or clause.
constexpr std::string_view kPivotedPulse = R"(
[table pulse
  (input zone double 0..1)
  (pick or bits)
  (pivot bits ^zone)]
[machine pulser (input threat double 0..1)]
list,from,where,given,set,emit,overrides
step,pulse,,zone=input.threat,,,
)";

TEST(EdgeParity, APivotedOrTableWithAnEdgeCellsColumnPicksAndStepsAlike)
{
	edge_fixture f(kPivotedPulse, {"Low,High\n0.40..0.42,\n0..0.2,0.6..1\n"}, {0});
	ASSERT_TRUE(f.binding);
	auto pulse = f.store.Version(0);
	auto bits = [&](double previous, double now)
	{
		cell const inputs[]    = {cell::Real(now)};
		cell const previous_[] = {cell::Real(previous)};
		auto ored = PickOr(*pulse, pick_query{{}, inputs, nullptr, previous_});
		EXPECT_TRUE(ored.has_value()) << RefusalOf(ored);
		return ored ? *ored : 0xFFFFFFFFu;
	};
	EXPECT_EQ(bits(0.1, 0.9), 3u) << "through the short band, and into 0.6..1";
	EXPECT_EQ(bits(0.9, 0.1), 1u) << "down through it, and into 0..0.2";
	EXPECT_EQ(bits(0.41, 0.41), 0u);

	std::mt19937_64 rng(0x91);
	edge_host       host;
	instance        pulser = CreateInstance(*f.binding, 1, 0, &host);
	double          last   = host.threat;
	int             pulses = 0;
	for (int i = 0; i < 2000; ++i)
	{
		host.threat = WalkValue(rng, host.threat);
		cell const inputs[]    = {cell::Real(host.threat)};
		cell const previous[]  = {cell::Real(last)};
		auto const ored        = PickOr(*pulse, pick_query{{}, inputs, nullptr, previous});
		Step(pulser, &host, uint64_t(i));
		clause_answer const got = pulser.Answer(trigger::Step, 0);
		if (ored)
		{
			EXPECT_EQ(got.outcome, clause_outcome::Answered) << "step " << i;
			EXPECT_EQ(got.bits, *ored) << "step " << i << " x " << host.threat << " from " << last;
			pulses += *ored != 0 ? 1 : 0;
		}
		else
		{
			EXPECT_EQ(got.outcome, clause_outcome::Failed) << "step " << i;
		}
		if (!std::isnan(host.threat))
		{
			last = host.threat;
		}
		if (::testing::Test::HasFailure())
		{
			break;
		}
	}
	EXPECT_GT(pulses, 300);
}

// ---- Allocation --------------------------------------------------------------------

TEST(MachineEdge, StepsThatCrossEdgesAllocateNothing)
{
	if (!kCountsAllocations)
	{
		GTEST_SKIP() << "a sanitizer owns operator new in this build, so nothing counts allocations";
	}
	edge_fixture f(kWalker, {kWalkRows, kPulseRows});
	ASSERT_TRUE(f.binding);
	edge_host host;
	instance  walker = CreateInstance(*f.binding, 1, 0, &host);
	double const walk[] = {0.9, 0.1, 0.41, 0.41, 0.9, kNaN, 0.3, 0.05, 0.85, 0.5};
	int answered = 0;
	AllocationCount count;
	for (int i = 0; i < 200; ++i)
	{
		host.threat  = walk[i % std::size(walk)];
		host.unwired = i % 17 == 0;
		Step(walker, &host, uint64_t(i));
		answered += walker.Answer(trigger::Step, 0).outcome == clause_outcome::Answered ? 1 : 0;
	}
	EXPECT_EQ(count.Count(), 0u);
	EXPECT_GT(answered, 100);
}

// ---- Cyclic inputs -----------------------------------------------------------------

// A cyclic input's range is a period, as an animation phase's is: a pick wraps
// it into the range, and a crossing goes the shorter way around, exactly half
// a period upward. A footstep at the walk cycle's middle fires as the phase
// passes 0.5, not when it wraps from 0.95 to 0.05.

namespace
{

std::string Cyclic(std::string_view source)
{
	std::string text(source);
	for (std::string_view input : {"zone", "window"})
	{
		std::string const from = cc(std::string("(input "), input, " double 0..1)");
		std::string const to   = cc(std::string("(input "), input, " double 0..1 cyclic)");
		for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
		{
			text.replace(at, from.size(), to);
		}
	}
	return text;
}

constexpr std::string_view kStep = R"(
[table zone
  (input zone double 0..1)
  (order label)]
>label: int, ^zone, clip: int
)";

}

TEST(CyclicSchema, ARangedDoubleInputMayWrapAndNoOtherInput)
{
	auto accepted = ReadSchema(Cyclic(kStep), "edge.tabular");
	ASSERT_TRUE(accepted.has_value()) << RefusalOf(accepted);
	EXPECT_TRUE(accepted->tables()[0].inputs[0].cyclic);
	auto linear = ReadSchema(kStep, "edge.tabular");
	ASSERT_TRUE(linear.has_value()) << RefusalOf(linear);
	EXPECT_FALSE(linear->tables()[0].inputs[0].cyclic);

	std::string unranged(kStep);
	std::string const from = "(input zone double 0..1)";
	unranged.replace(unranged.find(from), from.size(), "(input zone double cyclic)");
	auto const noRange = ReadSchema(unranged, "edge.tabular");
	EXPECT_TRUE(HasError(noRange.record, "validation", "input 'zone' of table 'zone' is cyclic and has no range; a cyclic input's range is its period"))
		<< noRange.text();

	// The table input whose bands read a machine input wraps; the machine's
	// own declaration would be accepted and ignored.
	std::string machine(kStartle);
	std::string const machineInputs = "  (input threat double 0..1)\n  (input energy double 0..1)]";
	machine.replace(machine.find(machineInputs), machineInputs.size(),
		"  (input threat double 0..1 cyclic)\n  (input energy double 0..1)]");
	auto const onMachine = ReadDocument(machine, "edge.tabular");
	EXPECT_TRUE(HasError(onMachine.record, "validation", "input 'threat' of the machine is cyclic; a table input whose bands read it declares that"))
		<< onMachine.text();
}

TEST(CyclicPick, AFootstepFiresAsThePhasePassesItNotWhenThePhaseWraps)
{
	relation_store store = StoreFrom(Cyclic(kStep));
	ASSERT_EQ(RefusalOf(LoadText(store, 0, "label,zone,clip\n1,0.5..0.55,10\n1,,11\n")), "(accepted)");
	EXPECT_EQ(ZoneClip(store, 0.95, 0.05), 11) << "the wrap goes up through 1, not down through the band";
	EXPECT_EQ(ZoneClip(store, 0.45, 0.6), 10) << "up through the band";
	EXPECT_EQ(ZoneClip(store, 0.6, 0.45), 10) << "down through the band";
	EXPECT_EQ(ZoneClip(store, 0.05, 0.95), 11) << "down through 0, nowhere near the band";
	EXPECT_EQ(ZoneClip(store, 0.52, 0.53), 11) << "staying inside is no crossing";
	// Exactly half a period is taken upward, so one pair of values crosses one way only.
	EXPECT_EQ(ZoneClip(store, 0.25, 0.75), 10);
	EXPECT_EQ(ZoneClip(store, 0.75, 0.25), 11);
	// Values wrap into the period instead of clamping, previous values too.
	EXPECT_EQ(ZoneClip(store, 0.45, 1.52), 10) << "1.52 is 0.52";
	EXPECT_EQ(ZoneClip(store, -0.55, 0.52), 10) << "-0.55 is 0.45";
	EXPECT_EQ(ZoneClip(store, 0.45, 7.0), 11) << "7 is 0, not the top of the range";

	// The same rows on the linear input: the wrap sweeps down through every band.
	relation_store linear = StoreFrom(kStep);
	ASSERT_EQ(RefusalOf(LoadText(linear, 0, "label,zone,clip\n1,0.5..0.55,10\n1,,11\n")), "(accepted)");
	EXPECT_EQ(ZoneClip(linear, 0.95, 0.05), 10);
}

TEST(CyclicPick, ABandAtEitherEndIsEnteredAcrossTheWrap)
{
	relation_store top = StoreFrom(Cyclic(kStep));
	ASSERT_EQ(RefusalOf(LoadText(top, 0, "label,zone,clip\n1,0.9..1,10\n1,,11\n")), "(accepted)");
	EXPECT_EQ(ZoneClip(top, 0.05, 0.95), 10) << "down across the wrap into the top band";
	EXPECT_EQ(ZoneClip(top, 0.95, 0.05), 11) << "up out of it";
	EXPECT_EQ(ZoneClip(top, 0.05, 0.85), 10) << "down across the wrap and through it";

	relation_store bottom = StoreFrom(Cyclic(kStep));
	ASSERT_EQ(RefusalOf(LoadText(bottom, 0, "label,zone,clip\n1,0..0.1,10\n1,,11\n")), "(accepted)");
	EXPECT_EQ(ZoneClip(bottom, 0.95, 0.05), 10) << "up across the wrap into the bottom band";
	EXPECT_EQ(ZoneClip(bottom, 0.05, 0.95), 11) << "down out of it";
}

TEST(CyclicPick, ACyclicInputRefusesAnInfinityAsWellAsNaN)
{
	relation_store store = StoreFrom(Cyclic(kStep));
	ASSERT_EQ(RefusalOf(LoadText(store, 0, "label,zone,clip\n1,0.5..0.55,10\n1,,11\n")), "(accepted)");
	cell const keys[]     = {cell::Integer(1)};
	cell const inputs[]   = {cell::Real(std::numeric_limits<double>::infinity())};
	cell const previous[] = {cell::Real(0.1)};
	auto const refused = PickBest(store, 0, pick_query{keys, inputs, nullptr, previous});
	EXPECT_TRUE(Mentions(RefusalOf(refused), "a cyclic input is wrapped into its period, which has no place for it")) << RefusalOf(refused);
	cell const nan[] = {cell::Real(kNaN)};
	EXPECT_FALSE(PickBest(store, 0, pick_query{keys, nan, nullptr, previous}).has_value());

	// A linear range clamps an infinity to its top.
	relation_store linear = StoreFrom(kStep);
	ASSERT_EQ(RefusalOf(LoadText(linear, 0, "label,zone,clip\n1,0.5..0.55,10\n1,,11\n")), "(accepted)");
	EXPECT_TRUE(PickBest(linear, 0, pick_query{keys, inputs, nullptr, previous}).has_value());
}

TEST(CyclicLayout, ACrossingCanEndAnywhereOnThePeriod)
{
	// Up through 0.6..1 the short way ends past 1, below 0.6 once wrapped, so a
	// plain row over 0.6..1 before the edge no longer leaves it no cell.
	auto windowed = [](bool cyclic)
	{
		add_input const  inputs[]  = {{"x", column_type::Double, true, 0, 1, cyclic}};
		add_column const columns[] = {{"label", column_type::Int, true, UINT32_MAX, key_domain::Rows()},
			{"zone", column_type::Band, false, 0, {}, true}, {"window", column_type::Band, false, 0},
			{"clip", column_type::Int}};
		uint32_t const   order[]   = {0};
		return StoreFrom("zone", inputs, columns, order);
	};
	constexpr std::string_view kRows = "label,zone,window,clip\n1,,0.6..1,9\n1,0.6..1,0..1,10\n1,,0..1,11\n";
	relation_store linear = windowed(false);
	auto const never = LoadText(linear, 0, kRows);
	EXPECT_TRUE(HasError(never.record, "validation", "is never picked")) << never.text();
	relation_store cyclic = windowed(true);
	EXPECT_EQ(RefusalOf(LoadText(cyclic, 0, kRows)), "(accepted)");

	// A band that is the whole period still holds for no input.
	relation_store whole = StoreFrom(Cyclic(kStep));
	auto const refused = LoadText(whole, 0, "label,zone,clip\n1,0..1,10\n1,,11\n");
	EXPECT_TRUE(HasError(refused.record, "validation", "is never picked; its bands hold for no input")) << refused.text();
}

TEST(CyclicPick, AWholePeriodBandIsNeverCrossedOnTheSeam)
{
	// docs/definition.md: a crossing needs a value outside the band, and the
	// whole period leaves none; the proof (EdgeBox) says so, so the runtime
	// test must too.
	input_def in;
	in.ranged = true;
	in.cyclic = true;
	in.lo     = 0;
	in.hi     = 1;
	cell whole;
	whole.v[0] = 0;
	whole.v[1] = 1;
	EXPECT_FALSE(detail::Crossed(in, whole, 0.9f, 0.1f));
	EXPECT_FALSE(detail::Crossed(in, whole, 0.1f, 0.9f));
	// A band short of the period still fires across the seam it ends at.
	cell top;
	top.v[0] = 0.9f;
	top.v[1] = 1;
	EXPECT_TRUE(detail::Crossed(in, top, 0.05f, 0.95f));
}

TEST(KeyDomainBound, AJointDomainPastTheBoundIsRefusedNotWrapped)
{
	// Six int keys of 2048 members: 2^66 tuples, which wrapped size_t to 0 and
	// proved nothing.
	std::vector<add_column> columns;
	std::vector<std::string> names;   // add_column holds views
	names.reserve(7);
	std::vector<cell>       members;
	for (int64_t m = 0; m < 2048; ++m)
	{
		members.push_back(cell::Integer(m));
	}
	std::vector<uint32_t> order;
	std::string           header;
	std::string           row;
	for (uint32_t k = 0; k < 6; ++k)
	{
		names.push_back("k" + std::to_string(k));
		columns.push_back({names.back(), column_type::Int, true, UINT32_MAX, key_domain{domain_kind::Members, members}});
		order.push_back(k);
		header += "k" + std::to_string(k) + ",";
		row += "0,";
	}
	columns.push_back({"clip", column_type::Int});
	order_by const   by{order, false};
	create_table const t{"wide", columns, &by, true, {}, pick_policy::Best};
	auto               built = BuildSchema(std::span<create_table const>(&t, 1));
	ASSERT_TRUE(built.has_value()) << built.text();
	relation_store store(std::move(*built));
	auto const refused = LoadText(store, 0, header + "clip\n" + row + "1\n");
	EXPECT_TRUE(HasError(refused.record, "validation", "key domain")) << refused.text();
}

TEST(CyclicMachine, AFootstepStepsOncePerPassOfThePhase)
{
	// kStartle with its edge on a cyclic phase: startled is the footstep.
	std::string source(kStartle);
	std::string const table = "  (input rise double 0..1)\n";
	source.replace(source.find(table), table.size(), "  (input rise double 0..1 cyclic)\n");
	edge_fixture f(source, {"mode, rise, tired, next\ngraze, 0.5..0.55, 0..1, startled\ngraze, , 0..1, graze\nstartled, , 0..1, graze\n",
		kStartleEnterRows});
	ASSERT_TRUE(f.binding);
	edge_host host;
	host.threat     = 0.1;
	instance walker = CreateInstance(*f.binding, 1, 0, &host);
	int startles = 0;
	double const phase[] = {0.3, 0.52, 0.7, 0.95, 0.05, 0.2, 0.45, 0.6, 0.9, 0.15, 0.4, 0.8};
	int const    steps[] = {0,   1,    1,   1,    1,    1,   1,    2,   2,   2,    2,   3};
	for (size_t i = 0; i < std::size(phase); ++i)
	{
		host.threat = phase[i];
		startles += Startles(Step(walker, &host, i));
		EXPECT_EQ(startles, steps[i]) << "step " << i << " phase " << phase[i];
	}
}

TEST(CyclicParity, RandomWalksOnAPeriodMatchPickBestAndPickOrStepByStep)
{
	// The walk's values beyond 0..1 wrap, and its jumps go the short way round.
	WalkParity(Cyclic(kWalker), 0xc1c1);
}

TEST(CyclicMachine, StepsThatWrapAllocateNothing)
{
	if (!kCountsAllocations)
	{
		GTEST_SKIP() << "a sanitizer owns operator new in this build, so nothing counts allocations";
	}
	edge_fixture f(Cyclic(kWalker), {kWalkRows, kPulseRows});
	ASSERT_TRUE(f.binding);
	edge_host host;
	instance  walker = CreateInstance(*f.binding, 1, 0, &host);
	double const walk[] = {0.95, 0.05, 0.41, 1.41, -0.6, kNaN, 0.3, 0.8, 0.3, 7.5};
	int answered = 0;
	AllocationCount count;
	for (int i = 0; i < 200; ++i)
	{
		host.threat = walk[i % std::size(walk)];
		Step(walker, &host, uint64_t(i));
		answered += walker.Answer(trigger::Step, 0).outcome == clause_outcome::Answered ? 1 : 0;
	}
	EXPECT_EQ(count.Count(), 0u);
	EXPECT_GT(answered, 100);
}
