#ifndef TABULAR_DOCUMENT_INTERNAL_H
#define TABULAR_DOCUMENT_INTERNAL_H

// What the file-format reader's parts share: the storage a schema_document owns,
// and the small readers for names, types and inputs. Not a public header.

#include "tabular/document.h"
#include "tabular/machine.h"
#include "csv_text.h"
#include "document_sections.h"
#include "Support/load_record.h"
#include "Support/shared_array.hpp"
#include "Support/strings.h"

#include <array>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tabular
{

// Everything a machine's commands view. Each array is sized once, from a count
// taken before it is filled, so no view into it moves.
struct machine_storage
{
	shared_array<shared_array<cell>>                                     members;   // per state column
	shared_array<shared_array<std::string_view>>                         member_names;
	shared_array<add_state>                                              state;
	shared_array<add_input>                                              inputs;
	std::array<shared_array<shared_array<clause_bind>>, kTriggerCount> where;     // per clause
	std::array<shared_array<shared_array<clause_bind>>, kTriggerCount> given;
	std::array<shared_array<shared_array<set_state>>, kTriggerCount>   sets;
	std::array<shared_array<add_clause>, kTriggerCount>                clauses;
};

struct DocumentStorage
{
	std::string                    text;    // the file, which every view below points into
	shared_array<section_rows>     rows;
	// Per entry of rows: a table's body compiled to plain CSV, and the file
	// line of each of its records. A grid's entry is unused; its rows view text.
	shared_array<std::string>              compiled;
	shared_array<shared_array<uint32_t>>   compiled_lines;
	// Every table's name, by table number, so rows can be refused a store built
	// from another schema.
	shared_array<std::string>      table_names;
	shared_array<machine_storage>  machines;
	shared_array<create_machine>   commands;
	// Each machine's body, whose cells its clauses' names view.
	shared_array<detail::csv_text> bodies;
	// The sections the caller claimed, and every one's words end to end, which
	// each section's words views.
	shared_array<host_section>     hosts;
	shared_array<std::string_view> host_words;
	// Names that had escapes in the file and so are not a view of it; a deque
	// keeps each where it was put while the count is still unknown.
	std::deque<std::string>        owned;
};

namespace detail
{

inline bool IsAtom(sexpr const& item, std::string_view text)
{
	return item.what == sexpr::kind::Atom && item.text == text;
}

// Where a reader stands: the record it fills, and the path its entries start with, which is
// the bracket as the file wrote it ("table t", "machine m") and then what the reader is inside
// (a column, an input, a clause).
class site
{
public:
	site(load_record& record, std::string section) : _record(&record), _path{std::move(section)} {}

	site Under(std::string segment) const
	{
		site inner = *this;
		inner._path.push_back(std::move(segment));
		return inner;
	}

	load_record&                 record() const { return *_record; }
	std::span<std::string const> path() const { return _path; }

	// How many entries the record holds: a reader that read a section compares it before and
	// after to learn whether the section was refused.
	size_t Count() const { return _record->reading.size() + _record->validation.size(); }

private:
	load_record*             _record;
	std::vector<std::string> _path;
};

// Records an Error whose text is the message, in record.reading (the bytes are not a document:
// a bracket, an s-expression, a header cell, a command list) or, from Refuse, in
// record.validation (the document does not fit: a declaration, a name, a table or machine).
// Both answer nothing, for a reader that returns an optional; Fail answers false.
template<typename... Args>
std::nullopt_t Unreadable(site const& at, uint32_t line, Args const&... message)
{
	PushEntry(at.record().reading, load_severity::Error, at.path(), int(line), 0, cc(std::string(), message...));
	return std::nullopt;
}

template<typename... Args>
std::nullopt_t Refuse(site const& at, uint32_t line, Args const&... message)
{
	PushEntry(at.record().validation, load_severity::Error, at.path(), int(line), 0, cc(std::string(), message...));
	return std::nullopt;
}

template<typename... Args>
bool Fail(site const& at, uint32_t line, Args const&... message)
{
	Refuse(at, line, message...);
	return false;
}

// A body's rows as records, or nothing with the syntax problems in the record.
inline std::optional<csv_text> ReadBody(std::string_view text, uint32_t first_line, site const& at)
{
	return csv_text::Read(text, first_line, {}, at.record(), at.path());
}

// The words a bracket is called in an entry's path: "table t", "machine m"; the head alone when
// the bracket names nothing readable.
inline std::string SectionName(sexpr const& header)
{
	std::string name(header.items[0].what == sexpr::kind::List ? "bracket" : std::string(header.items[0].text));
	if (header.items.size() > 1 && header.items[1].what != sexpr::kind::List)
	{
		name += ' ';
		name += header.items[1].text;
	}
	return name;
}

// An atom or a string as a name; a list is not one. Escapes in a string are
// undone into the storage.
std::optional<std::string_view> NameOf(sexpr const& item, DocumentStorage& storage, site const& at,
	std::string_view what);

// A name a declaration introduces: a bare word, since a clause cell is split on
// whitespace and cannot refer to a quoted name or one holding a space.
std::optional<std::string_view> DeclaredName(sexpr const& item, DocumentStorage& storage, site const& at,
	std::string_view what);

std::optional<column_type> TypeOf(sexpr const& item, site const& at);

// `(input name type [range] [cyclic])`, of a table or a machine. Presence, not
// emptiness, decides whether it is ranged. whose names the owner in a refusal
// (" of table 't'"), or nothing.
std::optional<add_input> ReadInputOption(sexpr const& option, DocumentStorage& storage, site const& at,
	std::string const& whose);

// What the table sections came to: the schema of the tables that read and built, which a
// machine is checked against, and the names of those that did not. checkable is false when
// not even the sound tables built, and then a machine is not checked.
struct table_set
{
	schema                   tables;
	std::vector<std::string> refused;
	bool                     checkable = false;
};

// Tables and grids, in file order, built into out.tables; their bodies go into
// storage.rows. Every section that cannot be read is an entry in the record (a
// head that is not table, grid, fragment or machine too) and is left out; the
// others are still read. A table that fails to build is an entry on the table's
// line in record.validation.
void ReadTables(std::span<section const> sections, DocumentStorage& storage, load_record& record, table_set& out);

// Machines into storage.commands, each checked against tables.tables when it is
// checkable. A machine whose clause names a refused table is left out
// without an entry of its own: the table's entry says why.
void ReadMachines(std::span<section const> sections, table_set const& tables, DocumentStorage& storage,
	load_record& record);

}

}

#endif // TABULAR_DOCUMENT_INTERNAL_H
