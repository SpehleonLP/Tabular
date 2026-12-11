#include <gtest/gtest.h>
#include "../src/document_sections.h"

using namespace tabular::detail;

namespace
{

// What SplitSections read and what it recorded.
struct split
{
	load_record          record;
	std::vector<section> sections;
	std::optional<script_cut> script;

	bool read = false;

	bool ok() const { return read; }
	std::string text() const { return FormatLoadRecord(record); }
	size_t size() const { return sections.size(); }
	section const& operator[](size_t i) const { return sections[i]; }
};

split Split(std::string_view text)
{
	split out;
	out.read = SplitSections(text, out.record, out.sections, out.script);
	return out;
}

}

TEST(DocumentSections, SplitsHeadersAndBodies)
{
	std::string_view const text =
		"[table a (key k hash)]\n"
		"k\n"
		"x\n"
		"[table b (key k hash)]\n"
		"k\n"
		"y\n";
	auto sections = Split(text);
	ASSERT_TRUE(sections.ok()) << sections.text();
	ASSERT_EQ(sections.size(), 2u);
	EXPECT_EQ(sections[0].header.items[0].text, "table");
	EXPECT_EQ(sections[0].header.items[1].text, "a");
	EXPECT_EQ(sections[0].body, "k\nx\n");
	EXPECT_EQ(sections[0].body_line, 2u);
	EXPECT_EQ(sections[1].body, "k\ny\n");
	EXPECT_EQ(sections[1].body_line, 5u);
}

TEST(DocumentSections, MultiLineBracket)
{
	std::string_view const text =
		"[table t\n"
		"  (key k hash)\n"
		"  (column v double)]\n"
		"k,v\n";
	auto sections = Split(text);
	ASSERT_TRUE(sections.ok()) << sections.text();
	ASSERT_EQ(sections.size(), 1u);
	EXPECT_EQ(sections[0].header.items.size(), 4u);
	EXPECT_EQ(sections[0].header.items[3].line, 3u);
	EXPECT_EQ(sections[0].body, "k,v\n");
	EXPECT_EQ(sections[0].body_line, 4u);
}

TEST(DocumentSections, QuotedCellMayStartALineWithBracket)
{
	std::string_view const text =
		"[table t (key k hash)]\n"
		"k\n"
		"\"a\n"
		"[b]\"\n";
	auto sections = Split(text);
	ASSERT_TRUE(sections.ok()) << sections.text();
	ASSERT_EQ(sections.size(), 1u);
	EXPECT_EQ(sections[0].body, "k\n\"a\n[b]\"\n");
}

TEST(DocumentSections, UnclosedBracketNamesItsOpeningLine)
{
	std::string_view const text =
		"# note\n"
		"[table t\n"
		"  (key k hash)\n"
		"  (column v double)\n"
		"k,v\n";
	auto sections = Split(text);
	ASSERT_EQ(sections.record.reading.size(), 1u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].line, 2u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].path, std::vector<std::string>{"table t"});
	EXPECT_TRUE(sections.sections.empty());
}

TEST(DocumentSections, RowsBeforeAnyBracketAreRefused)
{
	auto sections = Split("# ok\n\nk,v\n[table t (key k hash)]\n");
	ASSERT_EQ(sections.record.reading.size(), 1u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].line, 3u) << sections.text();
	EXPECT_EQ(sections.size(), 1u) << "the bracket after the stray rows still reads";
}

TEST(DocumentSections, TextAfterTheClosingBracketIsRefused)
{
	auto sections = Split("[table t (key k hash)] stray\n");
	ASSERT_EQ(sections.record.reading.size(), 1u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].line, 1u) << sections.text();
	EXPECT_TRUE(Split("[table t (key k hash)] # fine\n").ok());
}

TEST(DocumentSections, CommentsAndBlanksAnywhere)
{
	std::string_view const text =
		"\n"
		"# leading\n"
		"[table t (key k hash)]\n"
		"# before the header row\n"
		"\n"
		"k\n"
		"# [not a bracket] and \"not a quote\n"
		"x\n";
	auto sections = Split(text);
	ASSERT_TRUE(sections.ok()) << sections.text();
	ASSERT_EQ(sections.size(), 1u);
	EXPECT_EQ(sections[0].body_line, 4u);
}

TEST(DocumentSections, AFileWithNoBracketsHasNoSections)
{
	auto sections = Split("# nothing\n\n");
	ASSERT_TRUE(sections.ok()) << sections.text();
	EXPECT_TRUE(sections.sections.empty());
}

TEST(DocumentSections, CommentsInsideABracketAreSkipped)
{
	auto sections = Split("[table t\n  # see [docs]\n  (key k hash)]\nk");
	ASSERT_TRUE(sections.ok()) << sections.text();
	ASSERT_EQ(sections.size(), 1u);
	auto const& header = sections[0].header;
	ASSERT_EQ(header.items.size(), 3u);
	EXPECT_EQ(header.items[1].text, "t");
	EXPECT_EQ(header.items[2].items[0].text, "key");
	EXPECT_EQ(header.items[2].line, 3u);
	EXPECT_EQ(sections[0].body, "k");
	EXPECT_EQ(sections[0].body_line, 4u);
}

TEST(DocumentSections, AnUnclosedParenDoesNotRunIntoLaterBrackets)
{
	auto sections = Split("[table t (key k hash]\nk\nx)\n[table u (key k hash)]\n");
	ASSERT_EQ(sections.record.reading.size(), 1u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].line, 1u) << sections.text();
	EXPECT_NE(sections.record.reading[0].text.find("'('"), std::string::npos) << sections.text();
	EXPECT_NE(sections.record.reading[0].text.find("next line that starts with '['"), std::string::npos) << sections.text();
	// The rest of that bracket is skipped, and reading resumes at the next bracket line.
	ASSERT_EQ(sections.size(), 1u);
	EXPECT_EQ(sections[0].header.items[1].text, "u");
}

TEST(DocumentSections, AnUnclosedStringNamesItsOpeningLine)
{
	auto sections = Split("# c\n[table t\n  (key k \"hash)]\nk\n");
	ASSERT_EQ(sections.record.reading.size(), 1u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].line, 3u) << sections.text();
}

TEST(DocumentSections, HeaderErrorsNameTheirLine)
{
	auto sections = Split("[table t\n  (key k \"h\\q\")]\n");
	ASSERT_EQ(sections.record.reading.size(), 1u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].line, 2u) << sections.text();
	EXPECT_TRUE(sections.sections.empty());
}

TEST(DocumentSections, EveryBadBracketIsRecordedAndTheGoodOnesStillRead)
{
	std::string_view const text =
		"[table a (key k hash]\n"     // 1: a '(' is lost
		"k\n"
		"[table b (key k hash)] stray\n"   // 3: text after ']'
		"k\n"
		"[]\n"                         // 5: empty
		"[table c (key k hash)]\n"     // 6: fine
		"k\n";
	auto sections = Split(text);
	ASSERT_EQ(sections.record.reading.size(), 3u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].line, 1u);
	EXPECT_EQ(sections.record.reading[1].line, 3u);
	EXPECT_EQ(sections.record.reading[2].line, 5u);
	ASSERT_EQ(sections.size(), 1u);
	EXPECT_EQ(sections[0].header.items[1].text, "c");
	EXPECT_EQ(sections[0].body, "k\n") << "a refused bracket's rows are not the next section's";
}

TEST(DocumentSections, AnUnclosedQuoteAtTheEndOfTheFileNamesTheSectionItIsIn)
{
	auto sections = Split("[table t (key k hash)]\nk\n\"never closed\n");
	ASSERT_EQ(sections.record.reading.size(), 1u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].path, (std::vector<std::string>{"table t"})) << sections.text();
}

TEST(DocumentSections, AFileEndingInsideAQuoteIsRefusedNamingTheQuotesLine)
{
	// Without the check the quote swallows [table u ...] as a continuation line.
	std::string_view const text =
		"[table t (key k hash)]\n"
		"k\n"
		"\"never closed\n"
		"[table u (key k hash)]\n"
		"k\n";
	auto sections = Split(text);
	ASSERT_EQ(sections.record.reading.size(), 1u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].line, 3u) << sections.text();
	EXPECT_TRUE(sections.sections.empty()) << "the section whose body cannot be read is left out";
}

TEST(DocumentSections, TheScriptMarkerEndsTheFileFormat)
{
	std::string_view const text =
		"[table a (key k hash)]\n"   // 1
		"k\n"                        // 2
		"x\n"                        // 3
		"--- script --- \t\n"       // 4: blanks may follow
		"[table b (key k hash)]\n"   // 5: AngelScript now, never a bracket
		"\"never closed\n"          // 6: nor a CSV quote
		"int f() { return 1; }\n";   // 7
	auto sections = Split(text);
	ASSERT_TRUE(sections.ok()) << sections.text();
	ASSERT_EQ(sections.size(), 1u);
	EXPECT_EQ(sections[0].body, "k\nx\n");
	ASSERT_TRUE(sections.script.has_value());
	EXPECT_EQ(sections.script->first_line, 5u);
	EXPECT_EQ(sections.script->text, "[table b (key k hash)]\n\"never closed\nint f() { return 1; }\n");
}

TEST(DocumentSections, OnlyTheExactLineIsTheMarker)
{
	for (std::string_view const notMarker : {" --- script ---", "--- script --- x", "--- scripts ---", "-- script ---"})
	{
		std::string const text = std::string("[table a (key k hash)]\nk\n") + std::string(notMarker) + "\n";
		auto sections = Split(text);
		EXPECT_FALSE(sections.script.has_value()) << notMarker;
	}
	auto atEnd = Split("[table a (key k hash)]\nk\n--- script ---");
	ASSERT_TRUE(atEnd.script.has_value()) << "no newline after the marker";
	EXPECT_TRUE(atEnd.script->text.empty());
	EXPECT_EQ(atEnd.script->first_line, 4u);
	EXPECT_FALSE(Split("[table a (key k hash)]\nk\n").script.has_value());
}

TEST(DocumentSections, ASecondScriptMarkerIsAnErrorAtItsLine)
{
	auto sections = Split(
		"[table a (key k hash)]\n"   // 1
		"--- script ---\n"           // 2
		"int f() { return 1; }\n"    // 3
		"--- script ---\n"           // 4
		"int g() { return 1; }\n");  // 5
	EXPECT_FALSE(sections.ok());
	ASSERT_EQ(sections.record.reading.size(), 1u) << sections.text();
	EXPECT_EQ(sections.record.reading[0].line, 4u) << sections.text();
	EXPECT_NE(sections.text().find("second '--- script ---'"), std::string::npos) << sections.text();
	EXPECT_NE(sections.text().find("line 2"), std::string::npos) << sections.text();
	ASSERT_TRUE(sections.script.has_value());
	EXPECT_EQ(sections.script->text, "int f() { return 1; }\n") << "the script ends before the second marker";
}
