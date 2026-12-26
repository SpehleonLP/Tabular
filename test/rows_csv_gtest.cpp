#include <gtest/gtest.h>
#include "tabular/document.h"
#include "tabular/rows_csv.h"
#include "cityhash/src/city.h"
#include "probe_closure.h"
#include "record_matchers.h"

#include <string>
#include <string_view>
#include <vector>

using namespace tabular;
using namespace tabular_test;

namespace
{

constexpr std::string_view kSchema = R"(
[table spawn_points
  (pick none)
  (order package section unique)]
>package, section: int, mask: flags, on_spawn: command, x: double
[table rules (pick none)]
when
)";

relation_store Store()
{
	auto s = ReadSchema(kSchema, "schema.tabular");
	EXPECT_TRUE(s.has_value()) << s.text();
	return relation_store(std::move(*s));
}

int64_t Hash(std::string_view name)
{
	return static_cast<int64_t>(CityHash32(name.data(), name.size()));
}

// "" when accepted, else every entry printed, so a test can still ask what a refusal says.
std::string Load(relation_store& store, std::string_view text, uint64_t owner = 1, uint32_t firstLine = 1)
{
	auto loaded = LoadCsv(store, csv_rows{0, owner, text, firstLine});
	return loaded ? std::string() : loaded.text();
}

// A refused load with a validation entry whose text holds `word`.
bool Refuses(relation_store& store, std::string_view text, std::string_view word)
{
	auto loaded = LoadCsv(store, csv_rows{0, 1, text});
	return !loaded.has_value() && HasError(loaded.record, "validation", word);
}

}

TEST(RowsCsv, ReadsEveryTypeInHeaderOrder)
{
	relation_store store = Store();
	ASSERT_EQ(Load(store,
		"x, on_spawn, package, section, mask\n"
		"1.5, (spawn grazer), meadow, 2, 0x10\n"
		"-0.25, (spawn moth), meadow, -1, 3\n"), "");
	ASSERT_EQ(store.RowCount(0), 2u);
	// Sorted by (package, section): section -1 first.
	EXPECT_EQ(store.Value(0, 0, 0).i, Hash("meadow"));
	EXPECT_EQ(store.Value(0, 0, 1).i, -1);
	EXPECT_EQ(store.Value(0, 0, 2).i, 3);
	EXPECT_EQ(store.Value(0, 0, 4).d, -0.25);
	EXPECT_EQ(store.CommandAt(0, 0, 3), "((spawn moth))") << "a command column holds a list of commands";
	EXPECT_EQ(store.Value(0, 1, 2).i, 16);
	EXPECT_EQ(store.Value(0, 1, 4).d, 1.5);
}

TEST(RowsCsv, ReloadReplacesTheOwnersRows)
{
	relation_store store = Store();
	std::string_view header = "package,section,mask,x,on_spawn\n";
	ASSERT_EQ(Load(store, std::string(header) + "a,1,0,0,()\na,2,0,0,()\n"), "");
	uint64_t before = store.Generation(0);
	ASSERT_EQ(Load(store, std::string(header) + "a,3,0,0,()\n"), "");
	EXPECT_EQ(store.RowCount(0), 1u);
	EXPECT_EQ(store.Value(0, 0, 1).i, 3);
	EXPECT_EQ(store.Generation(0), before + 1);
	EXPECT_EQ(store.Find(0, 0, cell::Integer(Hash("a"))).size(), 1u);
}

TEST(RowsCsv, BadCellsNameTheLineAndColumn)
{
	relation_store store = Store();
	std::string_view header = "package,section,mask,x,on_spawn\n";
	struct bad { std::string_view row; std::string_view mentions; };
	bad const cases[] = {
		{"a,12abc,0,0,()", "'section'"},
		{"a,1,0,1.5.2,()", "'x'"},
		{"a,1,0x100000000,0,()", "'mask'"},
		{"a,1,-1,0,()", "'mask'"},
		{"a,,0,0,()", "'section'"},
		{",1,0,0,()", "'package'"},
	};
	for (bad const& b : cases)
	{
		auto loaded = LoadCsv(store, csv_rows{0, 1, std::string(header) + "# a comment line\n" + std::string(b.row) + "\n", 10});
		EXPECT_FALSE(loaded.has_value()) << b.row;
		EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", b.mentions, 12)) << b.row << " -> " << loaded.text();
		EXPECT_TRUE(HasErrorAtSegment(loaded.record, "validation", b.mentions, "table spawn_points")) << loaded.text();
		EXPECT_EQ(store.RowCount(0), 0u) << b.row;
	}
}

// Every blank cell is refused except a condition's, which is "no condition".
// A command was the type this rule missed: an empty one loaded as a row that
// does nothing, which no author meant.
TEST(RowsCsv, ABlankCommandCellIsRefused)
{
	relation_store store = Store();
	auto loaded = LoadCsv(store, csv_rows{0, 1, "package,section,mask,x,on_spawn\na,1,0,0,\n"});
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'on_spawn' is empty", 2)) << loaded.text();
	EXPECT_EQ(store.RowCount(0), 0u);
	EXPECT_TRUE(Refuses(store, "package,section,mask,x,on_spawn\na,1,0,0,   \n", "'on_spawn'"))
		<< "a cell of spaces trims to empty";
}

TEST(RowsCsv, RaggedRowsNameTheirLine)
{
	relation_store store = Store();
	auto loaded = LoadCsv(store, csv_rows{0, 1, "package,section,mask,x,on_spawn\na,1,0,0,()\n\na,2,0\n"});
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "3 cells", 4)) << loaded.text();
	EXPECT_EQ(store.RowCount(0), 0u);
}

TEST(RowsCsv, HeaderMustNameEveryColumnOnce)
{
	relation_store store = Store();
	EXPECT_TRUE(Refuses(store, "package,section,mask,x\n", "'on_spawn'"));
	EXPECT_TRUE(Refuses(store, "package,section,mask,x,on_spawn,extra\n", "'extra'"));
	EXPECT_TRUE(Refuses(store, "package,package,section,mask,x,on_spawn\n", "'package'"));
	EXPECT_TRUE(Refuses(store, "", "header"));
}

TEST(RowsCsv, AHeaderWithNoRowsEmptiesTheOwner)
{
	relation_store store = Store();
	ASSERT_EQ(Load(store, "package,section,mask,x,on_spawn\na,1,0,0,()\n"), "");
	ASSERT_EQ(Load(store, "package,section,mask,x,on_spawn\n"), "");
	EXPECT_EQ(store.RowCount(0), 0u);
}

TEST(RowsCsv, TablesWithConditionsAreRefused)
{
	relation_store store = Store();
	auto loaded = LoadCsv(store, csv_rows{1, 1, "when\nx\n"});
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtSegment(loaded.record, "validation", "condition function", "when")) << loaded.text();
}

TEST(RowsCsv, AUniqueClashNamesBothLines)
{
	relation_store store = Store();
	auto loaded = LoadCsv(store, csv_rows{0, 1, "package,section,mask,x,on_spawn\nmeadow,3,0,0,()\nmoor,1,0,0,()\nmeadow,3,0,0,()\n"});
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "unique order", 4)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "same key as line 2", 4)) << loaded.text();
	EXPECT_EQ(ErrorCount(loaded.record, "validation"), 1u);
}

TEST(RowsCsv, AByteOrderMarkIsNotPartOfTheHeader)
{
	relation_store store = Store();
	ASSERT_EQ(Load(store, "\xEF\xBB\xBFpackage,section,mask,x,on_spawn\na,1,0,0,()\n"), "");
	EXPECT_EQ(store.RowCount(0), 1u);
}

TEST(RowsCsv, AHashIsOfTheBytesAsWrittenLikeNameHash)
{
	// "ﬁeld" with the U+FB01 ligature: Unicode normalisation would turn it into
	// "field" and hash a different name from the one a script's literal hashes.
	relation_store store = Store();
	std::string_view const name = "\xEF\xAC\x81" "eld";
	ASSERT_EQ(Load(store, "package,section,mask,x,on_spawn\n" + std::string(name) + ",1,0,0,()\n"), "");
	EXPECT_EQ(store.Value(0, 0, 0).i, Hash(name));
}

namespace
{

constexpr std::string_view kVecSchema = R"(
[table marks
  (pick none)]
id: int, at: vec2
)";

relation_store VecStore()
{
	auto s = ReadSchema(kVecSchema, "marks.tabular");
	EXPECT_TRUE(s.has_value()) << s.text();
	return relation_store(std::move(*s));
}

std::string LoadMarks(relation_store& store, std::string_view text)
{
	auto loaded = LoadCsv(store, csv_rows{0, 1, text});
	return loaded ? std::string() : loaded.text();
}

}

TEST(RowsCsv, Vec2IsWrittenAsARange)
{
	relation_store store = VecStore();
	ASSERT_EQ(LoadMarks(store, "id,at\n1,0.25..0.5\n"), "");
	EXPECT_EQ(store.Value(0, 0, 1).v[0], 0.25f);
	EXPECT_EQ(store.Value(0, 0, 1).v[1], 0.5f);
}

TEST(RowsCsv, MalformedVec2IsRefusedNamingTheColumn)
{
	for (std::string_view bad : {"1..", "..2", "1..2..3", "1;2", "a..b", "1...2", "1.0...2"})
	{
		relation_store store = VecStore();
		auto loaded = LoadCsv(store, csv_rows{0, 1, std::string("id,at\n1,") + std::string(bad) + "\n"});
		EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'at'", 2)) << bad << ": " << loaded.text();
	}
}

// from_chars reads "nan" and "inf"; the maths downstream is defined for finite numbers only.
TEST(RowsCsv, NonFiniteDoublesAndVec2sAreRefusedNamingTheColumn)
{
	for (std::string_view bad : {"nan", "inf", "-inf", "infinity", "NaN"})
	{
		relation_store store = Store();
		auto loaded = LoadCsv(store, csv_rows{0, 1, std::string("package,section,mask,on_spawn,x\nmeadow,1,0,(spawn moth),") + std::string(bad) + "\n"});
		EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'x'", 2)) << bad << ": " << loaded.text();
	}
	for (std::string_view bad : {"nan..nan", "0..inf", "-inf..1", "nan..1"})
	{
		relation_store store = VecStore();
		auto loaded = LoadCsv(store, csv_rows{0, 1, std::string("id,at\n1,") + std::string(bad) + "\n"});
		EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'at'", 2)) << bad << ": " << loaded.text();
	}
}

TEST(RowsCsv, Vec2AcceptsSignsAndExponentsAndRefusesInnerSpaces)
{
	relation_store store = VecStore();
	ASSERT_EQ(LoadMarks(store, "id,at\n1,-1..-0.5\n2,1e3..2\n"), "");
	EXPECT_EQ(store.Value(0, 0, 1).v[1], -0.5f);
	EXPECT_EQ(store.Value(0, 1, 1).v[0], 1000.0f);
	relation_store spaced = VecStore();
	EXPECT_TRUE(Refuses(spaced, "id,at\n1,1 .. 2\n", "'at'"));
}

TEST(RowsCsv, AStringCellIsItsTrimmedText)
{
	auto s = ReadSchema(
		"[table places (pick none)]\n>name: string, id: int\n", "places.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	relation_store store(std::move(*s));
	auto loaded = LoadCsv(store, csv_rows{0, 1, "id,name\n1,  north meadow \n"});
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	EXPECT_EQ(std::string_view(store.StringAt(0, 0, 0)), "north meadow");
	EXPECT_EQ(store.Find(0, 0, std::string_view("north meadow")), std::vector<size_t>{0});
}

TEST(RowsCsv, AnEmptyStringCellIsRefused)
{
	auto s = ReadSchema("[table places (pick none)]\nname: string, id: int\n", "places.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	relation_store store(std::move(*s));
	auto loaded = LoadCsv(store, csv_rows{0, 1, "name,id\n,1\n"});
	EXPECT_TRUE(HasErrorAtSegment(loaded.record, "validation", "'name'", "name")) << loaded.text();
}

// Padding around a cell is the editor's, not the string's; spaces inside it are the string's.
// A cell of only whitespace trims to empty and is refused like an empty one.
TEST(RowsCsv, StringCellsAreTrimmedButKeepInnerSpaces)
{
	auto s = ReadSchema("[table places (pick none)]\n>name: string, id: int\n", "places.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	relation_store store(std::move(*s));
	auto loaded = LoadCsv(store, csv_rows{0, 1, "name,id\n  forest  edge \t,1\n"});
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	EXPECT_EQ(std::string_view(store.StringAt(0, 0, 0)), "forest  edge");
	EXPECT_EQ(store.Find(0, 0, std::string_view("forest  edge")), std::vector<size_t>{0});

	relation_store blank(ReadSchema("[table places (pick none)]\nname: string, id: int\n", "places.tabular").value.value());
	auto refused = LoadCsv(blank, csv_rows{0, 1, "name,id\n \t ,1\n"});
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "'name'", 2)) << refused.text();
}

namespace
{

constexpr std::string_view kRuleSchema = R"(
[table rules
  (pick none)]
priority: int, when
)";

relation_store RuleStore()
{
	auto s = ReadSchema(kRuleSchema, "rules.tabular");
	EXPECT_TRUE(s.has_value()) << s.text();
	return relation_store(std::move(*s));
}

}

TEST(RowsCsv, ConditionCellsGoThroughTheFunction)
{
	int released = 0;
	std::vector<std::string> seen;
	{
		relation_store store = RuleStore();
		csv_rows rows{0, 1, "priority,when\n1, hp < 5 \n2,always\n"};
		rows.condition = [&](std::string_view text, std::string&) -> std::optional<closure>
		{
			seen.emplace_back(text);
			return MakeProbe(static_cast<int64_t>(seen.size()) * 10, &released);
		};
		auto loaded = LoadCsv(store, rows);
		ASSERT_TRUE(loaded.has_value()) << loaded.text();
		int64_t fifteen = 15;
		EXPECT_TRUE(*store.Holds(0, 0, 1, &fifteen));
		EXPECT_FALSE(*store.Holds(0, 1, 1, &fifteen));
	}
	EXPECT_EQ(seen, (std::vector<std::string>{"hp < 5", "always"}));
	EXPECT_EQ(released, 2);
}

TEST(RowsCsv, AFailingConditionNamesTheLineAndReleasesEarlierCells)
{
	int released = 0;
	relation_store store = RuleStore();
	csv_rows rows{0, 1, "priority,when\n1,fine\n2,broken\n"};
	rows.condition = [&](std::string_view text, std::string& why) -> std::optional<closure>
	{
		if (text == "broken")
		{
			why = "does not compile";
			return std::nullopt;
		}
		return MakeProbe(1, &released);
	};
	auto loaded = LoadCsv(store, rows);
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "does not compile", 3)) << loaded.text();
	EXPECT_TRUE(HasErrorAtSegment(loaded.record, "validation", "does not compile", "when")) << loaded.text();
	EXPECT_EQ(released, 1);
	EXPECT_EQ(store.RowCount(0), 0u);
}

TEST(RowsCsv, AConditionTableWithNoFunctionIsRefused)
{
	relation_store store = RuleStore();
	auto loaded = LoadCsv(store, csv_rows{0, 1, "priority,when\n1,fine\n"});
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "condition function", 2)) << loaded.text();
}

// The function is Tabular's part in compiling conditions, and a table whose
// condition cells are all blank has nothing to compile.
TEST(RowsCsv, ABlankConditionColumnNeedsNoFunction)
{
	relation_store store = RuleStore();
	auto loaded = LoadCsv(store, csv_rows{0, 1, "priority,when\n1,\n2,   \n"});
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	EXPECT_EQ(store.RowCount(0), 2u);
	auto refused = LoadCsv(store, csv_rows{0, 1, "priority,when\n1,\n2,fine\n"});
	ASSERT_FALSE(refused.has_value());
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "condition function", 3)) << refused.text();
	EXPECT_TRUE(HasErrorAtSegment(refused.record, "validation", "condition function", "when")) << refused.text();
	EXPECT_EQ(store.RowCount(0), 2u) << "the refused load changes nothing";
}

TEST(RowsCsv, ABlankConditionCellIsNoConditionAndNeverReachesTheFunction)
{
	int released = 0;
	std::vector<std::string> seen;
	relation_store store = RuleStore();
	csv_rows rows{0, 1, "priority,when\n1,fine\n2,\n3,   \n"};
	rows.condition = [&](std::string_view text, std::string& why) -> std::optional<closure>
	{
		seen.emplace_back(text);
		return MakeProbe(100, &released);
	};
	auto loaded = LoadCsv(store, rows);
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	EXPECT_EQ(seen, (std::vector<std::string>{"fine"}));
	int64_t one = 1;
	auto holds = [&](size_t row)
	{
		auto h = store.Holds(0, row, 1, &one);
		EXPECT_TRUE(h.has_value()) << (h ? std::string() : h.error().format());
		return h && *h;
	};
	EXPECT_FALSE(holds(0));
	EXPECT_TRUE(holds(1));
	EXPECT_TRUE(holds(2)) << "cells are trimmed, so spaces are blank";
}

TEST(RowsCsv, TwoNamesWithOneHashAreRefusedNamingBothLines)
{
	ASSERT_EQ(Hash("n26963"), Hash("n50336")) << "the pinned collision no longer collides";
	relation_store store = Store();
	auto loaded = LoadCsv(store, csv_rows{0, 1,
		"package,section,mask,x,on_spawn\nn26963,1,0,0,(a)\nother,2,0,0,(b)\nn50336,3,0,0,(c)\n"});
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'n50336' has the same hash as 'n26963' on line 2", 4)) << loaded.text();
	EXPECT_EQ(store.RowCount(0), 0u);
}

TEST(RowsCsv, TheSameNameOnManyLinesIsNoCollision)
{
	relation_store store = Store();
	EXPECT_EQ(Load(store, "package,section,mask,x,on_spawn\nbase,1,0,0,(a)\nbase,2,0,0,(b)\n"), "");
}

TEST(RowsCsv, AHashCollisionAcrossColumnsIsRefused)
{
	auto s = ReadSchema(R"(
[table links
  (pick none)]
from, to
)", "links.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	relation_store store(std::move(*s));
	auto loaded = LoadCsv(store, csv_rows{0, 1, "from,to\nn26963,a\nb,n50336\n"});
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "same hash", 3)) << loaded.text();
}

TEST(RowsCsv, ADeadRowNamesTheLineThatCoversIt)
{
	auto s = ReadSchema(R"(
[table reaction
  (input energy double 0..1)
  (order stimulus)]
>stimulus, energy: band, reaction: string
)", "reaction.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	relation_store store(std::move(*s));
	auto loaded = LoadCsv(store, csv_rows{0, 1,
		"stimulus,energy,reaction\npredator,0..1,flee\npredator,0.2..1,fight\n"});
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "line 3 is never picked; line 2 covers it", 3)) << loaded.text();
	EXPECT_FALSE(HasError(loaded.record, "validation", "same key as")) << loaded.text();
}

// A run another owner's bare retract stranded names no loaded row, so the
// refusal carries no line that is not the author's.
TEST(RowsCsv, AStrandedRunIsRefusedAtNoLine)
{
	auto s = ReadSchema(R"(
[table lookup
  (input req flags)
  (order label)]
>label: int, req: flags, clip: string
)", "lookup.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	relation_store store(std::move(*s));
	ASSERT_TRUE(LoadCsv(store, csv_rows{0, 1, "label,req,clip\n1,0,base\n"}).has_value());
	ASSERT_TRUE(LoadCsv(store, csv_rows{0, 3, "label,req,clip\n1,1,flagged\n"}).has_value());
	store.Retract(retract_owner{1});   // key 1 now has no row with no flags
	auto loaded = LoadCsv(store, csv_rows{0, 2, "label,req,clip\n2,0,other\n"});
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "owner 3's row with key (1), flags 1", 0)) << loaded.text();
	for (load_entry const& entry : loaded.record.validation)
	{
		EXPECT_EQ(entry.line, 0u) << "no loaded row is at fault: " << loaded.text();
	}
}

TEST(RowsCsv, ALoadFillsTheReportWithItsOrphans)
{
	auto s = ReadSchema(R"(
[table lookup
  (order label)
  (domain label 1)]
>label: int, clip: int
)", "lookup.tabular");
	ASSERT_TRUE(s.has_value()) << s.text();
	relation_store        store(std::move(*s));
	std::vector<run_note> report;
	csv_rows rows{0, 1, "label,clip\n1,10\n2,20\n"};
	rows.report = &report;
	auto loaded = LoadCsv(store, rows);
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	ASSERT_EQ(report.size(), 1u);
	EXPECT_EQ(report[0].status, run_status::Orphan);
	ASSERT_EQ(report[0].key.size(), 1u);
	EXPECT_EQ(report[0].key[0].i, 2);
	EXPECT_EQ(report[0].row, 1u) << "the run of key 2 starts after key 1's row";

	report.push_back(run_note{});
	csv_rows bad{0, 1, "label,clip\n1,x\n"};
	bad.report = &report;
	EXPECT_FALSE(LoadCsv(store, bad).has_value());
	EXPECT_TRUE(report.empty()) << "a refused load, refused before the store sees it, leaves the report empty too";
}

TEST(RowsCsv, CellsOnLinesNameTheSourceLineOfARefusedRow)
{
	relation_store store = Store();
	uint32_t const lines[] = {10, 40, 41};
	auto const cells = CellsOnLines(
		"package,section,mask,x,on_spawn\n"
		"a,1,0,0,()\n"
		"b,notanumber,0,0,()\n", lines);
	auto loaded = LoadCells(store, csv_rows{0, 1}, cells);
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'section'", 41)) << loaded.text();
}

TEST(RowsCsv, CellsOnLinesNameThePartnerRowOfAClashByItsLine)
{
	relation_store store = Store();
	uint32_t const lines[] = {10, 40, 41};
	auto const cells = CellsOnLines(
		"package,section,mask,x,on_spawn\n"
		"a,1,0,0,()\n"
		"a,1,0,0,()\n", lines);
	auto loaded = LoadCells(store, csv_rows{0, 1}, cells);
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "same key as line 40", 41)) << loaded.text();
}

// Every bad cell and every bad row is an entry of its own, so an author fixes the file in one pass.
TEST(RowsCsv, EveryBadCellAndRowIsNamed)
{
	relation_store store = Store();
	auto loaded = LoadCsv(store, csv_rows{0, 1,
		"package,section,mask,x,on_spawn\n"
		"a,12abc,0,0,()\n"          // line 2: one bad cell
		"a,1,0,0,()\n"              // line 3: fine
		"b,2,-1,1.5.2,()\n"         // line 4: two bad cells
		"c,3,0\n"});                // line 5: a ragged row
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'section'", 2)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'mask'", 4)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'x'", 4)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "3 cells", 5)) << loaded.text();
	EXPECT_EQ(ErrorCount(loaded.record, "validation"), 4u);
	EXPECT_EQ(store.RowCount(0), 0u);
}

// A header problem is each named, and the rows are not read without it.
TEST(RowsCsv, EveryHeaderProblemIsNamed)
{
	relation_store store = Store();
	auto loaded = LoadCsv(store, csv_rows{0, 1, "package,package,extra,x\na,a,1,2\n"});
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'package' twice", 1)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "no column 'extra'", 1)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "does not name column 'section'", 1)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "does not name column 'mask'", 1)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "does not name column 'on_spawn'", 1)) << loaded.text();
}

// Quoting is the bytes' syntax: a problem is a `reading` entry with its line and column, and one that
// leaves the cells after it readable does not stop the reading.
TEST(RowsCsv, ASyntaxProblemIsAReadingEntryWithItsPosition)
{
	relation_store store = Store();
	auto loaded = LoadCsv(store, csv_rows{0, 1,
		"package,section,mask,x,on_spawn\n"
		"a,1,0,\"0\"x,()\n"        // line 2: text after a closing quote
		"b,2,0,0\"0,()\n"});       // line 3: a quote inside an unquoted cell
	ASSERT_FALSE(loaded.has_value());
	EXPECT_EQ(ErrorCount(loaded.record, "reading"), 2u) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "reading", "text follows the closing quote", 2)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "reading", "not quoted holds", 3)) << loaded.text();
	EXPECT_EQ(loaded.record.reading[0].column, 10u) << "the 'x' after the closing quote";
	EXPECT_EQ(loaded.record.reading[1].column, 8u) << "the quote inside the cell";
	EXPECT_TRUE(loaded.record.validation.empty()) << "a body that did not read is not validated";
}

TEST(RowsCsv, AnUnclosedQuoteStopsTheReadingAndSaysSo)
{
	relation_store store = Store();
	auto loaded = LoadCsv(store, csv_rows{0, 1,
		"package,section,mask,x,on_spawn\n"
		"a,1,0,0,\"(never closed\n"
		"b,2,0,0,()\n"});
	ASSERT_FALSE(loaded.has_value());
	ASSERT_EQ(loaded.record.reading.size(), 1u) << loaded.text();
	EXPECT_EQ(loaded.record.reading[0].line, 2u);
	EXPECT_EQ(loaded.record.reading[0].column, 9u);
	EXPECT_TRUE(HasError(loaded.record, "reading", "cannot be read in step")) << loaded.text();
}

namespace
{

constexpr flag_name kAbc[] = {{"A", 1}, {"B", 2}, {"C", 4}};
// spawn_points' mask column.
constexpr column_flags kMaskNames[] = {{0, 2, kAbc}};

load_outcome LoadNamed(relation_store& store, std::string_view rows, std::span<column_flags const> flags = kMaskNames)
{
	std::string const text = "package,section,mask,x,on_spawn\n" + std::string(rows);
	csv_rows command{0, 1, text};
	command.flags = flags;
	return LoadCsv(store, command);
}

}

TEST(RowsCsv, AFlagsCellNamesItsMembers)
{
	relation_store store = Store();
	auto loaded = LoadNamed(store, "p,1,A,0,()\np,2,A | C,0,()\np,3,6,0,()\np,4,A|A,0,()\n");
	ASSERT_TRUE(loaded.has_value()) << loaded.text();
	EXPECT_EQ(store.Value(0, 0, 2).i, 1);
	EXPECT_EQ(store.Value(0, 1, 2).i, 5);
	EXPECT_EQ(store.Value(0, 2, 2).i, 6);
	EXPECT_EQ(store.Value(0, 3, 2).i, 1) << "a name written twice is one bit, never a sum";
}

TEST(RowsCsv, AnUnknownFlagNameIsRefusedAtItsCell)
{
	relation_store store = Store();
	auto loaded = LoadNamed(store, "p,1,A,0,()\np,2,A|X,0,()\np,3,B,0,()\np,4,Y,0,()\np,5,A|,0,()\n");
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorWithAtLine(loaded.record, "validation", {"'X'", "A, B, C"}, 3, "mask")) << loaded.text();
	EXPECT_TRUE(HasErrorWithAtLine(loaded.record, "validation", {"'Y'", "A, B, C"}, 5, "mask")) << loaded.text();
	EXPECT_TRUE(HasErrorWithAtLine(loaded.record, "validation", {"''", "A, B, C"}, 6, "mask")) << loaded.text();
	EXPECT_EQ(loaded.record.validation.size(), 3u) << loaded.text();
	EXPECT_EQ(store.RowCount(0), 0u);
}

TEST(RowsCsv, WithoutNamesAFlagsCellIsANumber)
{
	relation_store store = Store();
	// Names given for another table, or for another column, are not this column's.
	constexpr column_flags elsewhere[] = {{1, 2, kAbc}, {0, 1, kAbc}};
	for (std::span<column_flags const> flags : {std::span<column_flags const>(), std::span<column_flags const>(elsewhere)})
	{
		auto refused = LoadNamed(store, "p,1,A,0,()\n", flags);
		EXPECT_TRUE(HasErrorAtLine(refused.record, "validation",
			"column 'mask' is a flag set, unsigned decimal or 0x hex below 2^32; got 'A'", 2)) << refused.text();
		auto loaded = LoadNamed(store, "p,1,0x3,0,()\n", flags);
		ASSERT_TRUE(loaded.has_value()) << loaded.text();
		EXPECT_EQ(store.Value(0, 0, 2).i, 3);
	}
}
