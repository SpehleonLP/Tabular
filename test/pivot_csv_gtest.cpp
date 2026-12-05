#include <gtest/gtest.h>
#include "tabular/document.h"
#include "tabular/pick.h"
#include "tabular/relation.h"
#include "tabular/rows_csv.h"
#include "record_matchers.h"

#include <string>
#include <string_view>
#include <vector>

using namespace tabular;
using namespace tabular_test;

namespace
{

constexpr std::string_view kLookup = R"(
[table lookup
  (input req flags)
  (order label)
  (pivot req clip: string)]
>label: int
)";

// animation's bit_value lookup fixture with int labels for its cases.
constexpr std::string_view kBitValue =
	"label,None,Injured,Crouch,Injured|Crouch,Prone,Crouch|Prone\n"
	"1,c1_none,c1_injured,c1_crouch,,,\n"
	"2,c2_none,c2_injured,c2_crouch,c2_combo,,\n"
	"3,c3_none,,,c3_combo,c3_prone,\n"
	"4,c4_none,,c4_crouch,c4_combo,,\n"
	"5,c5_none,,,c5_combo,,c5_crouchprone\n"
	"6,c6_none,,,c6_combo,,\n";

relation_store StoreFrom(std::string_view source)
{
	auto s = ReadSchema(source, "pivot.tabular");
	EXPECT_TRUE(s.has_value()) << (s ? std::string() : s.text());
	return relation_store(std::move(*s));
}

load_outcome LoadPivot(relation_store& store, std::string_view text,
	std::vector<std::string>* names = nullptr, uint64_t owner = 1)
{
	csv_rows rows{0, owner, text};
	rows.pivoted    = true;
	rows.flag_names = names;
	return LoadCsv(store, rows);
}

std::string Clip(relation_store const& store, int64_t label, int64_t mode)
{
	cell const keys[]   = {cell::Integer(label)};
	cell const inputs[] = {cell::Integer(mode)};
	auto picked = PickBest(store, 0, pick_query{keys, inputs});
	EXPECT_TRUE(picked.has_value()) << (picked ? std::string() : picked.error().format());
	if (!picked || !*picked)
	{
		return "";
	}
	auto clip = store.StringAt(0, **picked, 2);
	return std::string(std::string_view(clip));
}

std::string Error(load_outcome const& r)
{
	return r ? std::string() : r.text();
}

// A refused load with one validation entry holding every word.
bool RefusedWith(load_outcome const& r, std::initializer_list<std::string_view> words)
{
	return !r.has_value() && HasErrorWith(r.record, "validation", words);
}

}

TEST(PivotCsv, AnimationsLookupFixturePicksAnimationsCells)
{
	relation_store store = StoreFrom(kLookup);
	std::vector<std::string> names;
	ASSERT_EQ(Error(LoadPivot(store, kBitValue, &names)), "");
	EXPECT_EQ(names, (std::vector<std::string>{"Injured", "Crouch", "Prone"}));
	int64_t const injured = 1, crouch = 2, prone = 4;
	EXPECT_EQ(Clip(store, 1, injured | crouch), "c1_crouch");
	EXPECT_EQ(Clip(store, 2, injured | crouch), "c2_combo");
	EXPECT_EQ(Clip(store, 3, injured | crouch | prone), "c3_prone");
	EXPECT_EQ(Clip(store, 4, injured), "c4_combo");
	EXPECT_EQ(Clip(store, 5, crouch), "c5_crouchprone");
	EXPECT_EQ(Clip(store, 6, prone), "c6_none");
}

TEST(PivotCsv, ALabelWithoutNoneIsRefusedNamingItsLine)
{
	relation_store store = StoreFrom(kLookup);
	std::string text = std::string(kBitValue) + "7,,c7_injured,,,,\n";
	auto loaded = LoadPivot(store, text);
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "no row with no flags", 8)) << loaded.text();
}

TEST(PivotCsv, ADefaultMayComeFromAnUnpivotedFile)
{
	relation_store store = StoreFrom(kLookup);
	ASSERT_EQ(Error(LoadCsv(store, csv_rows{0, 2, "label,req,clip\n7,0,c7_none\n"})), "");
	ASSERT_EQ(Error(LoadPivot(store, "label,None,Injured\n7,,c7_injured\n", nullptr, 3)), "");
	EXPECT_EQ(Clip(store, 7, 1), "c7_injured");
	EXPECT_EQ(Clip(store, 7, 2), "c7_none");
}

TEST(PivotCsv, HeadersAreTrimmedAndNoneIgnoresCase)
{
	relation_store store = StoreFrom(kLookup);
	std::vector<std::string> names;
	ASSERT_EQ(Error(LoadPivot(store, "label, none ,Injured,Crouch, Injured | Crouch \n1,n,i,c,ic\n", &names)), "");
	EXPECT_EQ(names, (std::vector<std::string>{"Injured", "Crouch"}));
	EXPECT_EQ(Clip(store, 1, 3), "ic");
}

TEST(PivotCsv, BadHeadersAreRefusedByName)
{
	relation_store store = StoreFrom(kLookup);
	EXPECT_TRUE(RefusedWith(LoadPivot(store, "label,Injured\n1,i\n"), {"first flag header is None"}));
	EXPECT_TRUE(RefusedWith(LoadPivot(store, "label,None,Injured,Injured\n1,n,i,j\n"), {"'Injured' twice"}));
	EXPECT_TRUE(RefusedWith(LoadPivot(store, "label,None,Injured|Crouch,Crouch\n1,n,ic,c\n"),
		{"names 'Injured', which is not a simple header to its left"}));
	EXPECT_TRUE(RefusedWith(LoadPivot(store, "x,None\n1,n\n"), {"'label'"}));
	std::string wide = "label,None";
	std::string row  = "1,n";
	for (int b = 0; b < 33; ++b)
	{
		wide += cc(std::string(), ",f", b);
		row  += ",x";
	}
	EXPECT_TRUE(RefusedWith(LoadPivot(store, wide + "\n" + row + "\n"), {"32 bits"}));
}

// An empty header is named; a combo with an empty part is a problem of its own, and the
// refused empty header must not stand in for it.
TEST(PivotCsv, EmptyComboPartsAreNamedEvenAfterAnEmptyHeader)
{
	relation_store store = StoreFrom(kLookup);
	auto const refused = LoadPivot(store, "label,None,Injured,,Injured|\n1,n,i,x,j\n");
	EXPECT_EQ(refused.record.validation.size(), 2u) << refused.text();
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "flag header 3 is empty", 1)) << refused.text();
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "combo header 'Injured|' names ''", 1)) << refused.text();
}

// A row shorter than the header says how many cells it has, trailing blanks counted.
TEST(PivotCsv, AShortRowSaysHowManyCellsItHas)
{
	relation_store store = StoreFrom(kLookup);
	auto const refused = LoadPivot(store, "label,None,Injured,Crouch\n1,,\n");
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "row has 3 cells, but the header has 4", 2)) << refused.text();
}

TEST(PivotCsv, APhaseTableHasNoNoneColumn)
{
	relation_store store = StoreFrom(R"(
[table phase
  (input window double)
  (pick or bits)
  (order clip)
  (pivot bits window)]
>clip: int
)");
	std::vector<std::string> names;
	csv_rows rows{0, 1, "clip,Footstep,Pivot\n1,0.0..0.4,\n2,0.0..0.3,0.4..0.5\n2,0.6..0.9,\n"};
	rows.pivoted    = true;
	rows.flag_names = &names;
	ASSERT_EQ(Error(LoadCsv(store, rows)), "");
	EXPECT_EQ(names, (std::vector<std::string>{"Footstep", "Pivot"}));
	auto bits = [&](int64_t clip, double t)
	{
		cell const keys[]   = {cell::Integer(clip)};
		cell const inputs[] = {cell::Real(t)};
		auto picked = PickOr(store, 0, pick_query{keys, inputs});
		EXPECT_TRUE(picked.has_value()) << (picked ? std::string() : picked.error().format());
		return picked ? *picked : 0xFFFFFFFFu;
	};
	EXPECT_EQ(bits(2, 0.45), 2u);
	EXPECT_EQ(bits(2, 0.7), 1u);
	EXPECT_EQ(bits(1, 0.5), 0u);
}

TEST(PivotCsv, APivotIsDeclaredOnAShapeThatCanHoldIt)
{
	auto unranked = ReadSchema(R"(
[table lookup
  (order label)
  (pivot req clip: string)]
>label: int
)", "x.tabular");
	ASSERT_FALSE(unranked.has_value());
	EXPECT_TRUE(HasText(unranked.record, "ranking column")) << unranked.text();
}

// Two names for one flag set would make two columns with one rank, and a tie
// only the pivot could break. Headers are distinct flag sets, so the author is
// told instead.
TEST(PivotCsv, EqualFlagSetsAreRefusedNamingBothHeaders)
{
	relation_store store = StoreFrom(kLookup);
	auto loaded = LoadPivot(store, "label,None,Injured,Crouch,Crouch|Injured,Injured|Crouch\n1,n,,,left,right\n");
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'Crouch|Injured' and 'Injured|Crouch' are the same flag set", 1)) << loaded.text();
	EXPECT_EQ(store.RowCount(0), 0u);
	EXPECT_TRUE(RefusedWith(LoadPivot(store, "label,None,Injured,Injured|Injured\n1,n,i,j\n"), {"same flag set"}))
		<< "a combo of one header is that header";
}

TEST(PivotCsv, ALaterNoneHeaderIsRefusedNotMadeAFlagBit)
{
	relation_store store = StoreFrom(kLookup);
	for (char const* none : {"none", "None", "NONE", "nOnE"})
	{
		std::vector<std::string> names = {"kept"};
		auto const refused = LoadPivot(store, std::string("label,None,Injured,") + none + "\n1,n,i,x\n", &names);
		EXPECT_TRUE(RefusedWith(refused, {"None", "0 value"})) << none << ": " << refused.text();
		EXPECT_EQ(names, (std::vector<std::string>{"kept"})) << none;
	}
	EXPECT_EQ(store.RowCount(0), 0u);
}

TEST(PivotCsv, AHeaderWithNoFlagHeadersIsRefused)
{
	relation_store store = StoreFrom(kLookup);
	ASSERT_EQ(Error(LoadPivot(store, "label,None\n1,n\n")), "");
	auto const refused = LoadPivot(store, "label\n1\n");
	EXPECT_TRUE(RefusedWith(refused, {"no flag headers"})) << refused.text();
	EXPECT_EQ(Clip(store, 1, 0), "n") << "the refused load did not retract the owner's rows";
}

TEST(PivotCsv, ARefusedLoadLeavesTheFlagNames)
{
	relation_store store = StoreFrom(kLookup);
	std::vector<std::string> names = {"kept"};
	EXPECT_TRUE(RefusedWith(LoadPivot(store, "label,None,Injured\n7,,c7_injured\n", &names), {"no row with no flags"}));
	EXPECT_EQ(names, (std::vector<std::string>{"kept"}));
}

TEST(PivotCsv, KeysThatCollideAreRefused)
{
	relation_store store = StoreFrom(R"(
[table lookup
  (input req flags)
  (order label)
  (pivot req clip: string)]
>label
)");
	auto loaded = LoadPivot(store, "label,None,Injured\nn26963,a,b\nn50336,c,d\n");
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'n26963'", 3)) << loaded.text();
}

TEST(PivotCsv, HashCellsThatCollideAreRefused)
{
	relation_store store = StoreFrom(R"(
[table lookup
  (input req flags)
  (order label)
  (pivot req clip)]
>label: int
)");
	auto loaded = LoadPivot(store, "label,None,Injured\n1,n26963,n50336\n");
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'n50336' has the same hash as 'n26963'", 2)) << loaded.text();
}

// The same rows must meet the same verdict whichever front end brings them in.
// Owner 2's row for label 1 with req A overlaps owner 1's, which has the
// same flags, however the file spelled it: refused as an overlap between owners.
TEST(PivotCsv, RowsAndPivotedCsvGiveOneOutcome)
{
	constexpr std::string_view kBands = R"(
[table lookup
  (input req flags)
  (input window double 0..1)
  (order label)
  (pivot req window)]
>label: int
)";
	for (bool pivoted : {false, true})
	{
		relation_store store = StoreFrom(kBands);
		ASSERT_EQ(Error(LoadPivot(store, "label,None,A\n1,0..1,0..1\n")), "") << "owner 1, pivoted";
		auto const refused = pivoted ? LoadPivot(store, "label,None,A\n1,,0..0.5\n", nullptr, 2)
			: LoadCsv(store, csv_rows{0, 2, "label,req,window\n1,1,0..0.5\n"});
		EXPECT_TRUE(RefusedWith(refused, {"owner 1's row with key (1), flags 1, window 0..1 and owner 2's line 2 have equal flags and overlap"}))
			<< (pivoted ? "pivoted: " : "rows: ") << refused.text();
		EXPECT_EQ(store.RowCount(0), 2u) << "the refused load changes nothing";
	}
}

TEST(PivotCsv, APivotedLoadFillsTheReportWithItsOrphans)
{
	relation_store store = StoreFrom(R"(
[table lookup
  (input req flags)
  (order label)
  (pivot req clip: string)
  (domain label 1)]
>label: int
)");
	std::vector<run_note> report;
	csv_rows rows{0, 1, "label,None,A\n1,c1,c1a\n2,c2,\n"};
	rows.pivoted = true;
	rows.report  = &report;
	ASSERT_EQ(Error(LoadCsv(store, rows)), "");
	ASSERT_EQ(report.size(), 1u);
	EXPECT_EQ(report[0].status, run_status::Orphan);
	ASSERT_EQ(report[0].key.size(), 1u);
	EXPECT_EQ(report[0].key[0].i, 2);
}

TEST(PivotCsv, CellsOnLinesNameTheSourceLine)
{
	relation_store store = StoreFrom(kLookup);
	uint32_t const lines[] = {10, 40, 41};
	auto const cells = CellsOnLines(
		"label,None,Injured\n"
		"1,c1_none,c1_injured\n"
		"notanumber,c2_none,c2_injured\n", lines);
	csv_rows rows{0, 1};
	rows.pivoted = true;
	auto loaded = LoadCells(store, rows, cells);
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'label'", 41)) << loaded.text();
}

// Every bad cell and every bad header is named; a header problem stops the rows, which mean nothing without it.
TEST(PivotCsv, EveryBadCellIsNamedAtItsLineUnderItsHeader)
{
	relation_store store = StoreFrom(R"(
[table phase
  (input window double)
  (pick or bits)
  (order clip)
  (pivot bits window)]
>clip: int
)");
	std::vector<std::string> names;
	csv_rows rows{0, 1, "clip,Footstep,Pivot\nx,0.0..0.4,\n2,0.0..zz,0.4..0.5\n3,0.6..0.9,nope\n"};
	rows.pivoted = true;
	auto loaded = LoadCsv(store, rows);
	ASSERT_FALSE(loaded.has_value());
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'clip' is an integer", 2)) << loaded.text();
	EXPECT_TRUE(HasErrorAtSegment(loaded.record, "validation", "'Footstep' is a band", "Footstep")) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'Footstep' is a band", 3)) << loaded.text();
	EXPECT_TRUE(HasErrorAtLine(loaded.record, "validation", "'Pivot' is a band", 4)) << loaded.text();
	EXPECT_EQ(ErrorCount(loaded.record, "validation"), 3u);

	auto badHeader = LoadPivot(store, "label,Injured,Injured,x|y\n1,a,b,c\n");
	EXPECT_FALSE(badHeader.has_value());
}

// A combo names every part that is not a simple header to its left, not only the first.
TEST(PivotCsv, EveryBadPartOfAComboHeaderIsNamed)
{
	relation_store store = StoreFrom(kLookup);
	auto const refused = LoadPivot(store, "label,None,Bad1|Bad2\n1,n,x\n");
	EXPECT_EQ(ErrorCount(refused.record, "validation"), 2u) << refused.text();
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "names 'Bad1'", 1)) << refused.text();
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "names 'Bad2'", 1)) << refused.text();
}

// A header too short for the keys still checks the key headers it has.
TEST(PivotCsv, AShortHeaderStillChecksTheKeyHeadersItHas)
{
	relation_store store = StoreFrom(R"(
[table lookup2
  (input req flags)
  (order a b)
  (pivot req clip: string)]
>a: int, >b: int
)");
	auto const refused = LoadPivot(store, "x\n1\n");
	EXPECT_EQ(ErrorCount(refused.record, "validation"), 2u) << refused.text();
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "the header names 1 columns", 1)) << refused.text();
	EXPECT_TRUE(HasErrorAtLine(refused.record, "validation", "header cell 1 is key column 'a'", 1)) << refused.text();
}

// The headers and the cells of a pivot are each their own fault.
TEST(PivotCsv, ThePivotsHeadersAndCellsAreEachChecked)
{
	auto bad = ReadSchema("[table lookup (order label) (pivot req clip: command)]\n>label: int\n", "x.tabular");
	ASSERT_FALSE(bad.has_value());
	EXPECT_EQ(ErrorCount(bad.record, "validation"), 2u) << bad.text();
	EXPECT_TRUE(HasText(bad.record, "the pivot headers of table 'lookup'")) << bad.text();
	EXPECT_TRUE(HasText(bad.record, "the pivot cells of table 'lookup'")) << bad.text();
}

// A suffix on a pivot does not hide the rest of the table's faults.
TEST(PivotCsv, ASuffixOnAPivotDoesNotHideAnOrderFault)
{
	add_column const columns[] = {
		{"label", column_type::Int, true, UINT32_MAX, key_domain::Rows()},
		{"req",   column_type::Flags, false, 0},
		{"clip",  column_type::String},
	};
	add_input const inputs[] = {{"req", column_type::Flags}};
	uint32_t const  twice[]  = {0, 0};
	order_by const  order{twice, false};
	pivot_by const  pivot{1, 2};
	create_table    table{"lookup", columns, &order, true, inputs, pick_policy::Best};
	table.pivot  = &pivot;
	table.suffix = "command";
	auto bad = BuildSchema(std::span<create_table const>(&table, 1));
	ASSERT_FALSE(bad.has_value());
	EXPECT_EQ(ErrorCount(bad.record, "validation"), 2u) << bad.text();
	EXPECT_TRUE(HasText(bad.record, "is pivoted and has a suffix")) << bad.text();
	EXPECT_TRUE(HasText(bad.record, "names column 'label' twice")) << bad.text();
}
