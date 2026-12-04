#include <gtest/gtest.h>
#include "../src/sexpr.h"

using namespace tabular::detail;

namespace
{

// ParseList with a record of its own: the entries it appended and the tree it answered.
struct parsed
{
	std::vector<load_entry> entries;
	std::optional<sexpr>    list;

	bool                has_value() const { return list.has_value(); }
	sexpr const*        operator->() const { return &*list; }
	sexpr const&        operator*() const { return *list; }
	std::string         text() const { return entries.empty() ? std::string() : entries.front().text; }
};

parsed ParseList(std::string_view text, uint32_t line)
{
	parsed out;
	out.list = ::tabular::detail::ParseList(text, line, out.entries, {});
	return out;
}

}

TEST(Sexpr, ReadsNestedLists)
{
	auto list = ParseList("(table t (pick or bits) (key c hash))", 1);
	ASSERT_TRUE(list.has_value()) << list.text();
	ASSERT_EQ(list->items.size(), 4u);
	EXPECT_EQ(list->items[0].text, "table");
	ASSERT_EQ(list->items[2].items.size(), 3u);
	EXPECT_EQ(list->items[2].items[2].text, "bits");
	EXPECT_EQ(list->items[3].items[0].text, "key");
}

TEST(Sexpr, TracksLines)
{
	auto list = ParseList("(a\n (b))", 10);
	ASSERT_TRUE(list.has_value()) << list.text();
	EXPECT_EQ(list->line, 10u);
	EXPECT_EQ(list->items[0].line, 10u);
	EXPECT_EQ(list->items[1].line, 11u);
}

TEST(Sexpr, StringsMayHoldParensAndBrackets)
{
	auto list = ParseList("(x \"a ) ] (\")", 1);
	ASSERT_TRUE(list.has_value()) << list.text();
	ASSERT_EQ(list->items.size(), 2u);
	EXPECT_EQ(list->items[1].what, sexpr::kind::String);
	EXPECT_EQ(list->items[1].text, "a ) ] (");
}

TEST(Sexpr, UnescapeUndoesQuoteAndBackslash)
{
	auto list = ParseList(R"((x "a\"b\\c"))", 1);
	ASSERT_TRUE(list.has_value()) << list.text();
	EXPECT_EQ(list->items[1].text, R"(a\"b\\c)");
	EXPECT_EQ(Unescape(list->items[1]), R"(a"b\c)");
}

TEST(Sexpr, RefusesUnclosed)
{
	auto list = ParseList("(a (b)", 10);
	ASSERT_FALSE(list.has_value());
	ASSERT_EQ(list.entries.size(), 1u);
	EXPECT_EQ(list.entries[0].line, 10u) << list.text();
	EXPECT_EQ(list.entries[0].severity, load_severity::Error);
	EXPECT_EQ(list.text().find("line"), std::string::npos) << list.text();
	EXPECT_FALSE(ParseList("(a \"b)", 3).has_value());
}

TEST(Sexpr, RefusesTrailingText)
{
	EXPECT_FALSE(ParseList("(a) b", 1).has_value());
	EXPECT_FALSE(ParseList("(a) (b)", 1).has_value());
	EXPECT_FALSE(ParseList("a", 1).has_value());
	EXPECT_FALSE(ParseList("", 1).has_value());
}

TEST(Sexpr, CommentsRunToTheEndOfTheLine)
{
	auto list = ParseList("(a # (b \"c\n  d)", 1);
	ASSERT_TRUE(list.has_value()) << list.text();
	ASSERT_EQ(list->items.size(), 2u);
	EXPECT_EQ(list->items[1].text, "d");
	EXPECT_EQ(list->items[1].line, 2u);
	// A '#' inside an atom or a string is text.
	auto text = ParseList("(a#b \"#c\")", 1);
	ASSERT_TRUE(text.has_value()) << text.text();
	EXPECT_EQ(text->items[0].text, "a#b");
	EXPECT_EQ(text->items[1].text, "#c");
}

TEST(Sexpr, OnlyQuoteAndBackslashEscape)
{
	auto bad = ParseList("(a\n \"b\\n\")", 5);
	ASSERT_FALSE(bad.has_value());
	ASSERT_EQ(bad.entries.size(), 1u);
	EXPECT_EQ(bad.entries[0].line, 6u) << bad.text();
	EXPECT_FALSE(ParseList("(\"b\\", 1).has_value());
}

TEST(Sexpr, NestingIsCappedAt64)
{
	auto nested = [](size_t levels)
	{
		return std::string(levels, '(') + std::string(levels, ')');
	};
	EXPECT_TRUE(ParseList(nested(64), 1).has_value());
	auto deep = ParseList("\n" + nested(65), 1);
	ASSERT_FALSE(deep.has_value());
	ASSERT_EQ(deep.entries.size(), 1u);
	EXPECT_EQ(deep.entries[0].line, 2u) << deep.text();
}
