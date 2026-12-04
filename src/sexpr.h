#ifndef TABULAR_SEXPR_H
#define TABULAR_SEXPR_H

// The tree form of a bracket line's s-expression. Not a public header.
//
// command_text.h's lexer is separate on purpose: it lexes incrementally across
// the CSV cells of one command, so a command may run on past a cell's end. This
// reads one declaration whole into a tree. The lexical rules are the same
// (parentheses, double-quoted strings with \" and \\ escapes, atoms split on
// whitespace).

#include "Support/load_record.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tabular::detail
{

struct sexpr
{
	enum class kind : uint8_t { Atom, String, List };

	kind               what = kind::Atom;
	std::string_view   text;    // atom text, or string contents with escapes still in place
	uint32_t           line = 0;
	std::vector<sexpr> items;   // List only
};

// Exactly one list, `(` ... `)`, from text. line is the source line text starts on.
// A fault is an Error appended to `into` (a record's `reading`) at `path`, on the
// line it is found, and nothing is returned. A '#' at a token's start comments
// out the rest of the line, strings escape only \" and \\, and lists nest at most 64
// deep. The result views into text.
std::optional<sexpr> ParseList(std::string_view text, uint32_t line, std::vector<load_entry>& into,
	std::span<std::string const> path);

// The items of a list whose parentheses the caller has already taken off: the
// inside of a `[table ...]` bracket reads as the list `(table ...)`, and viewing
// the original text avoids a copy the tree would then dangle into. Faults as
// ParseList.
std::optional<sexpr> ParseItems(std::string_view inner, uint32_t line, std::vector<load_entry>& into,
	std::span<std::string const> path);

// \" and \\ undone.
std::string Unescape(sexpr const& string);

}

#endif // TABULAR_SEXPR_H
