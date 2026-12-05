#include <gtest/gtest.h>
#include "../src/document_header.h"

#include <string>
#include <string_view>

using namespace tabular;
using namespace tabular::detail;

namespace
{

bool Mentions(std::string const& message, std::string_view text)
{
	return message.find(text) != std::string::npos;
}

struct expected_cell
{
	std::string_view           text;
	header_cell::mark          what;
	bool                       fallthrough;
	std::string_view           name;
	std::optional<column_type> type;
	std::optional<std::string_view> fallback;
	column_type                resolved;
};

}

TEST(DocumentHeader, ReadsEveryForm)
{
	using mark = header_cell::mark;
	expected_cell const cases[] = {
		{">mode",              mark::Key,  false, "mode",   std::nullopt,          std::nullopt,  column_type::Hash},
		{">event?",            mark::Key,  true,  "event",  std::nullopt,          std::nullopt,  column_type::Hash},
		{">level: int",        mark::Key,  false, "level",  column_type::Int,      std::nullopt,  column_type::Int},
		{"hp: band",           mark::None, false, "hp",     column_type::Band,     std::nullopt,  column_type::Band},
		{"^x",                 mark::Edge, false, "x",      std::nullopt,          std::nullopt,  column_type::Band},
		{"^x: band",           mark::Edge, false, "x",      column_type::Band,     std::nullopt,  column_type::Band},
		{"next = mode",        mark::None, false, "next",   std::nullopt,          "mode",        column_type::Hash},
		{"status: hash = None", mark::None, false, "status", column_type::Hash,    "None",        column_type::Hash},
		{"when",               mark::None, false, "when",   std::nullopt,          std::nullopt,  column_type::Condition},
		{"command",            mark::None, false, "command", std::nullopt,         std::nullopt,  column_type::Command},
		{"weight",             mark::None, false, "weight", std::nullopt,          std::nullopt,  column_type::Double},
		{" >sub?:hash ",       mark::Key,  true,  "sub",    column_type::Hash,     std::nullopt,  column_type::Hash},
	};
	for (expected_cell const& c : cases)
	{
		std::string why;
		auto        cell = ParseHeaderCell(c.text, why);
		ASSERT_TRUE(cell.has_value()) << c.text << ": " << why;
		EXPECT_EQ(cell->what, c.what) << c.text;
		EXPECT_EQ(cell->fallthrough, c.fallthrough) << c.text;
		EXPECT_EQ(cell->name, c.name) << c.text;
		EXPECT_EQ(cell->type, c.type) << c.text;
		EXPECT_EQ(cell->fallback, c.fallback) << c.text;
		auto type = TypeOfCell(*cell, why);
		ASSERT_TRUE(type.has_value()) << c.text << ": " << why;
		EXPECT_EQ(*type, c.resolved) << c.text;
	}
}

TEST(DocumentHeader, RefusesMalformedCells)
{
	// Each is a typo that would otherwise read as some hash column.
	std::string_view const parse[][2] = {
		{">mode:",       ">mode:"},
		{"next =",       "next ="},
		{"?mode",        "?mode"},
		{"^x?",          "^x?"},
		{">mode = idle", ">mode = idle"},
		{"a b",          "a b"},
		{"",             "empty"},
		{">",            ">"},
		{"x: int: int",  "x: int: int"},
		{"x = a = b",    "x = a = b"},
	};
	for (auto const& c : parse)
	{
		std::string why;
		auto        cell = ParseHeaderCell(c[0], why);
		ASSERT_FALSE(cell.has_value()) << "'" << c[0] << "' was read";
		EXPECT_TRUE(Mentions(why, c[1])) << why;
	}
	// These parse, but their type names nothing or contradicts their name or mark.
	std::string_view const typed[][2] = {
		{"level: itn",    "itn"},
		{"^x: int",       "^x: int"},
		{"when: int",     "when: int"},
		{"weight: int",   "weight: int"},
		{"command: hash", "command: hash"},
	};
	for (auto const& c : typed)
	{
		std::string why;
		auto        cell = ParseHeaderCell(c[0], why);
		ASSERT_TRUE(cell.has_value()) << c[0] << ": " << why;
		auto type = TypeOfCell(*cell, why);
		ASSERT_FALSE(type.has_value()) << "'" << c[0] << "' was typed";
		EXPECT_TRUE(Mentions(why, c[1])) << why;
	}
}

TEST(DocumentHeader, ANewlineAroundAQuotedCellIsWhitespace)
{
	std::string why;
	auto        cell = ParseHeaderCell("\n>label: int\n", why);
	ASSERT_TRUE(cell.has_value()) << why;
	EXPECT_EQ(cell->name, "label");
	EXPECT_EQ(cell->what, header_cell::mark::Key);
}
