#include "document_internal.h"
#include "document_header.h"
#include "csv_cells.h"

#include <algorithm>
#include <charconv>
#include <deque>

namespace tabular::detail
{

namespace
{

enum class option : uint8_t
{
	Input, Pick, Order, Pivot, Domain, Rows, Columns, Cells, Count
};

struct option_name
{
	std::string_view name;
	option           which;
	bool             grid;       // taken by a [grid] rather than a [table]
	bool             repeats;    // may appear more than once
};

constexpr option_name kOptions[] = {
	{"input",   option::Input,   false, true},
	{"pick",    option::Pick,    false, false},
	{"order",   option::Order,   false, false},
	{"pivot",   option::Pivot,   false, false},
	{"domain",  option::Domain,  false, true},
	{"rows",    option::Rows,    true,  false},
	{"columns", option::Columns, true,  false},
	{"cells",   option::Cells,   true,  false},
};

// A name some other option refers to, resolved once every option is read, since
// options come in any order.
struct reference
{
	std::string_view name;
	uint32_t         line = 0;
	bool             set  = false;
};

// What a blank cell of one header column compiles to.
struct column_fill
{
	enum class kind : uint8_t
	{
		Blank,      // left blank: the loader decides, as for a row written out
		Text,       // the column's default
		Key,        // the row's own cell of a key the default names
		Range,      // a band's input's whole range
		Unranged,   // a band whose input has no range to stand for: refused
	};
	kind        what = kind::Blank;
	std::string text;               // Text and Range
	uint32_t    key  = UINT32_MAX;  // Key: the key's header position
};

struct compiled_row
{
	std::vector<std::string_view> cells;
	uint32_t                      line = 0;      // the line the author wrote it on
	bool                          copy = false;  // one of a `*` row's copies
};

struct table_build
{
	std::string_view              name;
	std::vector<add_column>       columns;
	std::vector<add_input>        inputs;
	std::deque<std::vector<cell>> members;
	std::vector<uint32_t>         orderColumns;
	order_by                      order;
	bool                          ordered = false;
	std::vector<reference>        orderNames;
	pick_policy                   pick = pick_policy::Best;
	reference                     output;
	reference                     weight;
	uint32_t                      outputColumn = UINT32_MAX;
	uint32_t                      weightColumn = UINT32_MAX;
	std::string_view              suffix;
	pivot_by                      pivot;
	bool                          pivoted = false;
	reference                     pivotHeaders;   // the flags column of the headers
	std::string                   pivotCells;    // the cells column as the bracket writes it, `clip: string`
	grid_shape                    grid;
	bool                          pickGiven = false;
	// `(domain key ..)` options, resolved against the header's keys.
	std::vector<sexpr const*>     domains;
	// The header row's column names, bare, as the compiled body's header says
	// them; a pivot's flag headers follow its keys.
	std::vector<std::string_view> headerNames;
	// Per header cell, what a blank cell compiles to; empty for a pivot, whose
	// blank is a cell with no row.
	std::vector<column_fill>      fills;
	// Per column, for a key: the members its (domain ..) lists, which a `*`
	// copies its row for; with none, the rows' own values are. A key whose
	// domain is another table's column takes no `*`.
	std::vector<std::vector<std::string_view>> starMembers;
	std::vector<bool>                          foreignDomain;
	// Rows its [fragment ..] sections add after its own, in section order.
	std::vector<compiled_row>                  fragmentRows;
	cell_rows const*                            body     = nullptr;   // its own rows; null for a grid
	std::string_view                           text;                 // its section's body, as written
	bool                                       ownRows  = false;     // its body has rows, not just a header
	uint32_t                                   table    = 0;
	uint32_t                                   bodyLine = 0;
	bool                                       isGrid   = false;
	std::string                                section;              // its bracket as the file wrote it, for entries' paths
};

// Whether a grid's body has any row: its header is part of the grid, so one record is rows. A
// record is skipped as ReadCells skips it: blank, nothing but separators (a spreadsheet's empty
// row), or a first unquoted character of '#'. A quoted newline inside a cell only continues a
// record that already counts, so counting lines is exact for a grid; a table's bodies are read
// into records first and count those.
bool GridHasRows(std::string_view body)
{
	size_t at = 0;
	while (at < body.size())
	{
		size_t end = body.find('\n', at);
		if (end == std::string_view::npos)
		{
			end = body.size();
		}
		std::string_view const line = body.substr(at, end - at);
		size_t const first = line.find_first_not_of(" \t\r");
		size_t const data  = line.find_first_not_of(", \t\r");
		if (first != std::string_view::npos && line[first] != '#' && data != std::string_view::npos)
		{
			return true;
		}
		at = end + 1;
	}
	return false;
}

// `(key name type ...)` and its kin: the option's head word, for refusals.
std::string_view HeadOf(sexpr const& option)
{
	return option.items.empty() ? std::string_view() : option.items[0].text;
}

struct reader
{
	site const&      at;
	DocumentStorage& storage;
	table_build&     build;

	// A key's literal members, read as cells of its type. Every bad member is an entry.
	std::optional<key_domain> ReadMembers(std::span<sexpr const> items, std::string_view column, column_type type)
	{
		build.members.emplace_back();
		std::vector<cell>& members = build.members.back();
		hash_names         names;
		column_def const   asColumn{std::string(column), type};
		bool               ok = true;
		for (size_t m = 0; m < items.size(); ++m)
		{
			auto text = NameOf(items[m], storage, at, "a domain member");
			if (!text)
			{
				ok = false;
				continue;
			}
			// The builder refuses members on any key but a hash or an int, so
			// another type's members are passed uninterpreted and never read.
			if (type != column_type::Hash && type != column_type::Int)
			{
				members.push_back(cell::Integer(0));
				continue;
			}
			std::string why;
			auto        value = ReadCell(asColumn, *text, names, items[m].line, why);
			if (!value)
			{
				Refuse(at, items[m].line, why, " (member ", m, " of the domain of column '", column, "')");
				ok = false;
				continue;
			}
			members.push_back(*value);
		}
		if (!ok)
		{
			return std::nullopt;
		}
		return key_domain{domain_kind::Members, members, {}, {}};
	}

	// `(domain key a b ..)` for members, `(domain key table.column)` for
	// another table's column.
	std::optional<key_domain> ReadDomainOption(sexpr const& option, std::string_view column, column_type type)
	{
		sexpr const& first = option.items[2];
		size_t const dot   = first.what == sexpr::kind::Atom ? first.text.find('.') : std::string_view::npos;
		if (option.items.size() == 3 && dot != std::string_view::npos)
		{
			std::string_view const table = first.text.substr(0, dot);
			std::string_view const other = first.text.substr(dot + 1);
			if (table.empty() || other.empty() || other.find('.') != std::string_view::npos)
			{
				return Refuse(at, first.line, "the domain of column '", column, "' names '", first.text,
					"'; another table's column is written table.column");
			}
			return key_domain{domain_kind::Column, {}, table, other};
		}
		return ReadMembers(std::span<sexpr const>(option.items).subspan(2), column, type);
	}

	bool ReadPick(sexpr const& option)
	{
		constexpr char const* kShapes = "; a pick is best, all, none, (pick or <flags column>) or (pick weighted <double column>)";
		if (option.items.size() < 2 || option.items[1].what != sexpr::kind::Atom)
		{
			return Fail(at, option.line, "(pick ..) names a policy", kShapes);
		}
		build.pickGiven = true;
		std::string_view const policy = option.items[1].text;
		size_t                 arity  = 2;
		if (policy == "best")
		{
			build.pick = pick_policy::Best;
		}
		else if (policy == "all")
		{
			build.pick = pick_policy::All;
		}
		else if (policy == "none")
		{
			build.pick = pick_policy::None;
		}
		else if (policy == "or")
		{
			build.pick = pick_policy::Or;
			arity      = 3;
		}
		else if (policy == "weighted")
		{
			build.pick = pick_policy::Weighted;
			arity      = 3;
		}
		else
		{
			return Fail(at, option.line, "table '", build.name, "' picks '", policy, "'", kShapes);
		}
		if (option.items.size() != arity)
		{
			return Fail(at, option.line, "(pick ", policy, arity == 3 ? " ..) names the column it reads" : ") takes nothing more", kShapes);
		}
		if (arity == 3)
		{
			// Presence, not emptiness: an empty name is a mistake, not "no column".
			auto column = NameOf(option.items[2], storage, at, "a pick's column");
			if (!column)
			{
				return false;
			}
			(policy == "or" ? build.output : build.weight) = reference{*column, option.line, true};
		}
		return true;
	}

	bool ReadOrder(sexpr const& option)
	{
		size_t end = option.items.size();
		bool   unique = false;
		// Only a bare `unique` is the flag; a column of that name is quoted.
		if (end > 1 && IsAtom(option.items[end - 1], "unique"))
		{
			unique = true;
			--end;
		}
		if (end < 2)
		{
			return Fail(at, option.line, "(order ..) names at least one column");
		}
		bool ok = true;
		for (size_t i = 1; i < end; ++i)
		{
			auto name = NameOf(option.items[i], storage, at, "an order column");
			if (!name)
			{
				ok = false;
				continue;
			}
			build.orderNames.push_back(reference{*name, option.items[i].line, true});
		}
		build.ordered = true;
		build.order.unique = unique;
		return ok;
	}

	std::optional<grid_axis> ReadAxis(sexpr const& option)
	{
		if (option.items.size() != 3)
		{
			return Refuse(at, option.line, "(", HeadOf(option), " name type) needs a name and a type");
		}
		auto name = DeclaredName(option.items[1], storage, at, "an axis's name");
		auto read = TypeOf(option.items[2], at);
		if (!name || !read)
		{
			return std::nullopt;
		}
		return grid_axis{*name, *read};
	}

	bool Read(sexpr const& option, option_name const& which)
	{
		switch (which.which)
		{
		case option::Input:
		{
			auto input = ReadInputOption(option, storage, at, cc(std::string(" of table '"), build.name, "'"));
			if (!input)
			{
				return false;
			}
			build.inputs.push_back(*input);
			return true;
		}
		case option::Pick:
			return ReadPick(option);
		case option::Order:
			return ReadOrder(option);
		case option::Pivot:
		{
			if (option.items.size() < 3)
			{
				return Fail(at, option.line, "(pivot headers cells) names the flags column of the headers and the column of the cells");
			}
			auto headers = NameOf(option.items[1], storage, at, "a pivot column");
			if (!headers)
			{
				return false;
			}
			build.pivotHeaders = reference{*headers, option.line, true};
			// The cells column is declared here, as a header cell is: `clip: string`
			// may be read as one atom or as several.
			for (size_t i = 2; i < option.items.size(); ++i)
			{
				if (option.items[i].what == sexpr::kind::List)
				{
					return Fail(at, option.items[i].line, "(pivot headers cells) has a list where the cells column belongs");
				}
				build.pivotCells += (i > 2 ? " " : "");
				build.pivotCells += option.items[i].text;
			}
			build.pivoted = true;
			return true;
		}
		case option::Domain:
			if (option.items.size() < 3)
			{
				return Fail(at, option.line, "(domain key ..) names a key and its members, or a key and table.column");
			}
			build.domains.push_back(&option);
			return true;
		case option::Rows:
		{
			auto axis = ReadAxis(option);
			if (!axis)
			{
				return false;
			}
			build.grid.rows = *axis;
			return true;
		}
		case option::Columns:
		{
			auto axis = ReadAxis(option);
			if (!axis)
			{
				return false;
			}
			build.grid.columns = *axis;
			return true;
		}
		case option::Cells:
		{
			if (option.items.size() != 2)
			{
				return Fail(at, option.line, "(cells type) names the type of a grid's cells");
			}
			auto type = TypeOf(option.items[1], at);
			if (!type)
			{
				return false;
			}
			build.grid.cells = *type;
			return true;
		}
		case option::Count:
			break;
		}
		return true;
	}
};

uint32_t IndexOfColumn(table_build const& build, std::string_view name)
{
	for (uint32_t c = 0; c < build.columns.size(); ++c)
	{
		if (build.columns[c].name == name)
		{
			return c;
		}
	}
	return UINT32_MAX;
}

uint32_t IndexOfInput(table_build const& build, std::string_view name)
{
	for (uint32_t i = 0; i < build.inputs.size(); ++i)
	{
		if (build.inputs[i].name == name)
		{
			return i;
		}
	}
	return UINT32_MAX;
}

// The columns a header row declares, in its order, as the Spellings in the
// shorthand plan have them: `>key`, `>key?`, `^edge`, `name: type`, a band or a
// ranking flags column named for its input, and a last command cell that is the
// suffix. A pivot's row is its keys, then flag headers; its other two columns
// are the bracket's.
bool ReadHeader(reader& in, cell_rows const& body)
{
	table_build&           build = in.build;
	site const&            at    = in.at;
	bool const             any   = body.rows() > 0;   // a keyless pivot may have no header row
	uint32_t const         line  = any ? body.line_of_row(0) : 0;
	size_t const           width = any ? body.used_width(0) : 0;
	std::vector<bool>      fallsThrough;
	std::vector<std::optional<std::string_view>> fallbacks;
	bool                   ok = true;   // every bad header cell is an entry; the rest of the header needs them all
	for (size_t h = 0; h < width; ++h)
	{
		std::string_view const text = body.cell(h, 0);
		// A quoted cell keeps its spaces, which ParseHeaderCell trims, so a key is `>` after them.
		size_t const markAt = text.find_first_not_of(" \t\r\n");
		if (build.pivoted && (markAt == std::string_view::npos || text[markAt] != '>'))
		{
			for (size_t f = h; f < width; ++f)
			{
				build.headerNames.push_back(body.cell(f, 0));
			}
			break;
		}
		std::string why;
		auto        cell = ParseHeaderCell(text, why);
		if (!cell)
		{
			Unreadable(at.Under(std::string(text)), line, why);
			ok = false;
			continue;
		}
		site const column_at = at.Under(std::string(cell->name));
		auto       type      = TypeOfCell(*cell, why);
		if (!type)
		{
			// The cell read; its annotation contradicts what the name means, so this is validation.
			Refuse(column_at, line, why);
			ok = false;
			continue;
		}
		if (build.pivoted && cell->what != header_cell::mark::Key)
		{
			Refuse(column_at, line, "pivoted table '", build.name, "' has '", cell->text,
				"' among its keys; a pivot's header row is its keys, then its flag headers");
			ok = false;
			continue;
		}
		build.headerNames.push_back(cell->name);
		fallbacks.push_back(cell->fallback);
		bool const key = cell->what == header_cell::mark::Key;
		if (!key && *type == column_type::Command && h + 1 == width)
		{
			build.suffix = cell->name;
			continue;
		}
		add_column column{cell->name, *type, key};
		column.edge          = cell->what == header_cell::mark::Edge;
		uint32_t const input = IndexOfInput(build, cell->name);
		if (*type == column_type::Band)
		{
			if (input == UINT32_MAX)
			{
				Refuse(column_at, line, "column '", cell->name, "' of table '", build.name,
					"' is a band, and the table has no input '", cell->name, "'; a band is named for the input it bands");
				ok = false;
				continue;
			}
			column.input = input;
		}
		else if (*type == column_type::Flags)
		{
			column.input = input;   // named for an input, it ranks; otherwise it is a value
		}
		build.columns.push_back(column);
		fallsThrough.push_back(cell->fallthrough);
	}

	if (!ok)
	{
		return false;
	}

	if (build.pivoted)
	{
		uint32_t const line = build.pivotHeaders.line;
		std::string    why;
		auto           cell = ParseHeaderCell(build.pivotCells, why);
		if (!cell)
		{
			Unreadable(at, line, "the pivot of table '", build.name, "': ", why);
			return false;
		}
		if (cell->what == header_cell::mark::Key || cell->fallback)
		{
			return Fail(at, line, "the pivot of table '", build.name, "' declares its cells column '", cell->text,
				"'; it is a name, a type and '^' for an edge");
		}
		auto type = TypeOfCell(*cell, why);
		if (!type)
		{
			Refuse(at, line, "the pivot of table '", build.name, "': ", why);
			return false;
		}
		uint32_t const input = IndexOfInput(build, cell->name);
		if (!cell->type && *type == column_type::Hash && input != UINT32_MAX)
		{
			*type = column_type::Band;   // named for an input, the cells band it
		}
		if (*type == column_type::Band && input == UINT32_MAX)
		{
			return Fail(at, line, "the pivot of table '", build.name, "' has the band '", cell->name,
				"', and the table has no input '", cell->name, "'; a band is named for the input it bands");
		}
		uint32_t const keys = static_cast<uint32_t>(build.columns.size());
		build.columns.push_back(add_column{build.pivotHeaders.name, column_type::Flags, false,
			IndexOfInput(build, build.pivotHeaders.name)});
		build.columns.push_back(add_column{cell->name, *type, false,
			*type == column_type::Band || *type == column_type::Flags ? input : UINT32_MAX, {},
			cell->what == header_cell::mark::Edge});
		build.pivot = pivot_by{keys, keys + 1};
	}

	if (!build.pivoted)
	{
		build.fills.resize(fallbacks.size());
		for (size_t h = 0; h < fallbacks.size(); ++h)
		{
			column_fill& fill = build.fills[h];
			if (fallbacks[h])
			{
				// The suffix is last, so a column's header position is its index.
				uint32_t const named = IndexOfColumn(build, *fallbacks[h]);
				bool const     key   = named != UINT32_MAX && build.columns[named].key;
				fill.what = key ? column_fill::kind::Key : column_fill::kind::Text;
				fill.text = key ? std::string() : std::string(*fallbacks[h]);
				fill.key  = key ? named : UINT32_MAX;
				continue;
			}
			if (h >= build.columns.size() || build.columns[h].type != column_type::Band || build.columns[h].edge)
			{
				continue;
			}
			add_input const& input = build.inputs[build.columns[h].input];
			if (!input.ranged)
			{
				fill.what = column_fill::kind::Unranged;
				continue;
			}
			// Shortest round-trip text, so the loader reads back the very floats.
			char lo[32];
			char hi[32];
			char* const loEnd = std::to_chars(lo, lo + sizeof(lo), input.lo).ptr;
			char* const hiEnd = std::to_chars(hi, hi + sizeof(hi), input.hi).ptr;
			fill.what = column_fill::kind::Range;
			fill.text = cc(std::string(lo, loEnd), "..", std::string_view(hi, hiEnd - hi));
		}
	}

	// A column named weight weighs the rows unless a (pick ..) says otherwise.
	if (!build.pickGiven && IndexOfColumn(build, "weight") != UINT32_MAX)
	{
		build.pick   = pick_policy::Weighted;
		build.weight = reference{"weight", line, true};
	}
	// Only a best table's keys have domains: its rows unless a (domain ..)
	// lists them.
	bool const best = build.pick == pick_policy::Best;
	for (size_t c = 0; c < fallsThrough.size(); ++c)
	{
		if (build.columns[c].key)
		{
			build.columns[c].domain = fallsThrough[c] ? key_domain::FallThrough() : best ? key_domain::Rows() : key_domain{};
		}
	}
	std::vector<bool> given(build.columns.size(), false);
	build.starMembers.resize(build.columns.size());
	build.foreignDomain.resize(build.columns.size());
	for (sexpr const* option : build.domains)
	{
		auto name = NameOf(option->items[1], in.storage, at, "a domain's key");
		if (!name)
		{
			ok = false;
			continue;
		}
		uint32_t const c = IndexOfColumn(build, *name);
		if (c == UINT32_MAX || !build.columns[c].key)
		{
			Refuse(at, option->line, "(domain ", *name, " ..) on table '", build.name, "' names '", *name,
				"', which is not one of its keys");
			ok = false;
			continue;
		}
		site const column_at = at.Under(std::string(*name));
		if (fallsThrough[c])
		{
			Refuse(column_at, option->line, "key '", *name, "' of table '", build.name,
				"' falls through, so its domain is open; it takes no (domain ..)");
			ok = false;
			continue;
		}
		if (given[c])
		{
			Refuse(column_at, option->line, "table '", build.name, "' gives key '", *name, "' a second (domain ..)");
			ok = false;
			continue;
		}
		given[c]    = true;
		reader inner{column_at, in.storage, build};
		auto   domain = inner.ReadDomainOption(*option, *name, build.columns[c].type);
		if (!domain)
		{
			ok = false;
			continue;
		}
		build.columns[c].domain = *domain;
		build.foreignDomain[c]  = domain->kind == domain_kind::Column;
		for (size_t m = 2; domain->kind == domain_kind::Members && m < option->items.size(); ++m)
		{
			// The name ReadMembers read, unescaped: the cells a `*` copies are those names.
			if (auto member = NameOf(option->items[m], in.storage, at, "a domain member"))
			{
				build.starMembers[c].push_back(*member);
			}
		}
	}
	return ok;
}

bool IsStar(std::string_view cell)
{
	return cell == "*";
}

// The values each key's `*` copies a row for: its domain's members, or else the
// distinct values the rows name for it, in the order they first appear.
// Every key whose `*` has nothing to stand for is an entry, and the answer is nothing.
std::optional<std::vector<std::vector<std::string_view>>> StarValues(table_build const& build,
	std::span<compiled_row const> rows, site const& at)
{
	bool ok = true;
	std::vector<std::vector<std::string_view>> values(build.columns.size());
	for (size_t c = 0; c < build.columns.size(); ++c)
	{
		if (!build.columns[c].key)
		{
			continue;
		}
		auto const star = std::find_if(rows.begin(), rows.end(),
			[c](compiled_row const& row) { return c < row.cells.size() && IsStar(row.cells[c]); });
		if (star == rows.end())
		{
			continue;
		}
		std::string_view const name = build.columns[c].name;
		if (c < build.foreignDomain.size() && build.foreignDomain[c])
		{
			Refuse(at, star->line, "key '", name, "' of table '", build.name,
				"' has '*', and its domain is another table's column; '*' copies its row for each member, so list its members with (domain ",
				name, " a b ..)");
			ok = false;
			continue;
		}
		if (c < build.starMembers.size() && !build.starMembers[c].empty())
		{
			values[c] = build.starMembers[c];
			continue;
		}
		for (compiled_row const& row : rows)
		{
			std::string_view const value = c < row.cells.size() ? row.cells[c] : std::string_view();
			if (!value.empty() && !IsStar(value) && std::find(values[c].begin(), values[c].end(), value) == values[c].end())
			{
				values[c].push_back(value);
			}
		}
		if (values[c].empty())
		{
			Refuse(at, star->line, "key '", name, "' of table '", build.name,
				"' has '*' and no value for it to stand for; list its members with (domain ", name, " a b ..)");
			ok = false;
		}
	}
	if (!ok)
	{
		return std::nullopt;
	}
	return values;
}

// Each `*` row as its copies, where it is written: one per value of each
// starred key, the first starred key varying slowest.
void Expand(compiled_row const& row, std::span<std::vector<std::string_view> const> values,
	std::vector<compiled_row>& out)
{
	std::vector<size_t> stars;
	for (size_t c = 0; c < row.cells.size() && c < values.size(); ++c)
	{
		if (IsStar(row.cells[c]) && !values[c].empty())
		{
			stars.push_back(c);
		}
	}
	if (stars.empty())
	{
		out.push_back(row);
		return;
	}
	std::vector<size_t> at(stars.size(), 0);
	while (true)
	{
		compiled_row copy = row;
		copy.copy         = true;
		for (size_t s = 0; s < stars.size(); ++s)
		{
			copy.cells[stars[s]] = values[stars[s]][at[s]];
		}
		out.push_back(std::move(copy));
		size_t s = stars.size();
		while (s > 0 && ++at[s - 1] == values[stars[s - 1]].size())
		{
			at[--s] = 0;
		}
		if (s == 0)
		{
			return;
		}
	}
}

// A blank cell takes its column's fill, after expansion, so a default naming a
// key takes the copy's key.
bool Fill(table_build const& build, compiled_row& row, site const& at)
{
	using kind = column_fill::kind;
	std::vector<std::string_view>& cells = row.cells;
	size_t const suffixAt = build.suffix.empty() ? SIZE_MAX : build.headerNames.size() - 1;
	// The suffix runs to the row's end, so it is blank only if all of it is.
	bool const suffixBlank = suffixAt < cells.size()
		&& std::all_of(cells.begin() + suffixAt, cells.end(), [](std::string_view c) { return c.empty(); });
	// Every blank band with no range to stand for is its own entry: a row names each column it left out.
	bool ok = true;
	for (size_t c = 0; c < cells.size() && c < build.fills.size(); ++c)
	{
		column_fill const& fill = build.fills[c];
		if (!cells[c].empty() || fill.what == kind::Blank || (c == suffixAt && !suffixBlank))
		{
			continue;
		}
		switch (fill.what)
		{
		case kind::Text:
		case kind::Range:
			cells[c] = fill.text;
			break;
		case kind::Key:
			cells[c] = fill.key < cells.size() ? cells[fill.key] : std::string_view();
			break;
		case kind::Unranged:
			ok = Fail(at.Under(std::string(build.headerNames[c])), row.line, "column '", build.headerNames[c], "' of table '", build.name,
				"' is blank, and its input '", build.inputs[build.columns[c].input].name,
				"' has no range for a blank band to stand for; write the band, or give the input a range");
			break;
		case kind::Blank:
			break;
		}
	}
	return ok;
}

// Whether a row answers every input it is picked with: no condition, no edge,
// and every band its input's whole range.
bool Unconditional(table_build const& build, compiled_row const& row)
{
	for (size_t c = 0; c < build.columns.size() && c < row.cells.size(); ++c)
	{
		add_column const&      column = build.columns[c];
		std::string_view const cell   = row.cells[c];
		if (column.type == column_type::Condition || (column.type == column_type::Band && column.edge))
		{
			if (!cell.empty())
			{
				return false;
			}
		}
		else if (column.type == column_type::Band)
		{
			add_input const& input = build.inputs[column.input];
			float            lo    = 0;
			float            hi    = 0;
			if (!input.ranged || !ParseRange(cell, lo, hi) || lo != input.lo || hi != input.hi)
			{
				return false;
			}
		}
	}
	return true;
}

// A copy an earlier unconditional row with the same keys and ranking flags
// already answers would be a dead row: the `*` yields to the key's own row.
bool Answered(table_build const& build, std::span<compiled_row const> earlier, compiled_row const& copy)
{
	for (compiled_row const& row : earlier)
	{
		bool same = true;
		for (size_t c = 0; same && c < build.columns.size(); ++c)
		{
			add_column const& column  = build.columns[c];
			bool const        ranking = column.type == column_type::Flags && column.input != UINT32_MAX;
			if (column.key || ranking)
			{
				std::string_view const a = c < row.cells.size() ? row.cells[c] : std::string_view();
				std::string_view const b = c < copy.cells.size() ? copy.cells[c] : std::string_view();
				same = a == b;
			}
		}
		if (same && Unconditional(build, row))
		{
			return true;
		}
	}
	return false;
}

// The one place a table's rows are rewritten into the cells the loaders type:
// the header becomes bare names, fragments' rows follow the table's own, `*`
// rows become their copies, blank cells take their column's fill, and every
// row keeps the file line it came from.
bool CompileBody(table_build const& build, cell_rows const& body, site const& at, cell_rows& out)
{
	// A row shorter than the header still takes the fills it has cells for.
	size_t fillWidth = 0;
	for (size_t h = 0; h < build.fills.size(); ++h)
	{
		if (build.fills[h].what != column_fill::kind::Blank)
		{
			fillWidth = h + 1;
		}
	}
	std::vector<compiled_row> written;
	for (size_t r = 1; r < body.rows(); ++r)
	{
		compiled_row& row = written.emplace_back();
		row.line          = body.line_of_row(r);
		row.cells.assign(std::max(body.width(r), fillWidth), std::string_view());
		for (size_t c = 0; c < body.width(r); ++c)
		{
			row.cells[c] = body.cell(c, r);
		}
	}
	for (compiled_row const& fragment : build.fragmentRows)
	{
		compiled_row& row = written.emplace_back(fragment);
		row.cells.resize(std::max(row.cells.size(), fillWidth));
	}
	auto values = StarValues(build, written, at);
	if (!values)
	{
		return false;
	}
	std::vector<compiled_row> expanded;
	for (compiled_row const& row : written)
	{
		Expand(row, *values, expanded);
	}
	std::vector<compiled_row> kept;
	bool                      filledAll = true;
	for (compiled_row& row : expanded)
	{
		if (!Fill(build, row, at))
		{
			filledAll = false;
			continue;
		}
		// Only a best table has dead rows: under any other pick a later row of
		// the same keys is another answer. A pivot's cells are its columns'
		// flag headers, so no copy of one is judged here; the loader judges it.
		if (row.copy && build.pick == pick_policy::Best && !build.pivoted && Answered(build, kept, row))
		{
			continue;
		}
		kept.push_back(std::move(row));
	}
	if (!filledAll)
	{
		return false;
	}

	cell_rows::builder compiled;
	auto const         put = [&](uint32_t line, auto const& cells)
	{
		compiled.BeginRow(line);
		for (std::string_view const cell : cells)
		{
			compiled.Append(cell);
			compiled.EndCell();
		}
		compiled.EndRow(true);
	};
	if (body.rows() > 0)
	{
		put(body.line_of_row(0), build.headerNames);
	}
	for (compiled_row const& row : kept)
	{
		put(row.line, row.cells);
	}
	out = std::move(compiled).Take();
	return true;
}

// Options come in any order, so the names they refer to resolve after the last.
bool Resolve(table_build& build, site const& at)
{
	bool ok = true;
	for (reference const& name : build.orderNames)
	{
		uint32_t const found = IndexOfColumn(build, name.name);
		if (found == UINT32_MAX)
		{
			ok = Fail(at, name.line, "the order of table '", build.name, "' names column '", name.name,
				"', which the table does not have");
			continue;
		}
		build.orderColumns.push_back(found);
	}
	build.order.columns = build.orderColumns;

	auto resolve = [&](reference const& ref, char const* what, uint32_t& out) -> bool
	{
		if (!ref.set)
		{
			return true;
		}
		out = IndexOfColumn(build, ref.name);
		if (out == UINT32_MAX)
		{
			return Fail(at, ref.line, "table '", build.name, "' names ", what, " '", ref.name,
				"', which the table does not have");
		}
		return true;
	};
	ok = resolve(build.output, "output", build.outputColumn) && ok;
	ok = resolve(build.weight, "weight", build.weightColumn) && ok;
	return ok;
}

std::string_view OptionHead(sexpr const& item)
{
	return item.what == sexpr::kind::List ? HeadOf(item) : item.text;
}

// `[fragment t (col v ..)..]`: rows for a table declared above it. Its header
// names the table's columns, bare; a bracket constant sets a column on every
// row, one copy per value it lists. A fragment with any fault adds no rows; each
// fault is an entry.
bool ReadFragment(section const& section, std::deque<table_build>& builds, std::deque<cell_rows>& bodies,
	DocumentStorage& storage, site const& at, std::span<std::string const> refused)
{
	sexpr const& header = section.header;
	if (header.items.size() < 2)
	{
		return Fail(at, header.line, "[fragment] names the table it adds rows to");
	}
	auto name = NameOf(header.items[1], storage, at, "a fragment's table");
	if (!name)
	{
		return false;
	}
	auto const found = std::find_if(builds.rbegin(), builds.rend(), [&](table_build const& b) { return b.name == *name; });
	if (found == builds.rend())
	{
		if (std::find(refused.begin(), refused.end(), *name) != refused.end())
		{
			return false;   // the table's own entry says why
		}
		return Fail(at, header.line, "fragment of '", *name,
			"' names no table declared above it; a [fragment ..] follows the [table ..] it adds rows to");
	}
	table_build& table = *found;
	if (table.isGrid || table.pivoted)
	{
		return Fail(at, header.line, "fragment of '", *name, "' adds rows to a ", table.isGrid ? "grid" : "pivot",
			", which is written whole in its own section");
	}
	auto positionOf = [&](std::string_view column) -> size_t
	{
		auto const place = std::find(table.headerNames.begin(), table.headerNames.end(), column);
		return place == table.headerNames.end() ? SIZE_MAX : static_cast<size_t>(place - table.headerNames.begin());
	};

	struct constant
	{
		size_t                        at = SIZE_MAX;
		std::vector<std::string_view> values;
		uint32_t                      line = 0;
	};
	bool                  ok = true;
	std::vector<constant> constants;
	for (size_t i = 2; i < header.items.size(); ++i)
	{
		sexpr const& option = header.items[i];
		if (option.what != sexpr::kind::List || option.items.size() < 2)
		{
			ok = Fail(at, option.line, "fragment of '", *name, "' has '", OptionHead(option),
				"' where a constant (column value ..) belongs");
			continue;
		}
		auto column = NameOf(option.items[0], storage, at, "a fragment constant's column");
		if (!column)
		{
			ok = false;
			continue;
		}
		constant& c = constants.emplace_back();
		c.at        = positionOf(*column);
		c.line      = option.line;
		if (c.at == SIZE_MAX)
		{
			ok = Fail(at, option.line, "fragment of '", *name, "' sets column '", *column,
				"', which table '", *name, "' does not declare");
			continue;
		}
		if (std::any_of(constants.begin(), constants.end() - 1, [&](constant const& o) { return o.at == c.at; }))
		{
			ok = Fail(at, option.line, "fragment of '", *name, "' sets column '", *column, "' twice");
			continue;
		}
		for (size_t v = 1; v < option.items.size(); ++v)
		{
			auto value = NameOf(option.items[v], storage, at, "a fragment constant's value");
			if (!value)
			{
				ok = false;
				continue;
			}
			c.values.push_back(*value);
		}
		bool const star = std::any_of(c.values.begin(), c.values.end(), IsStar);
		if (star && (c.values.size() != 1 || c.at >= table.columns.size() || !table.columns[c.at].key))
		{
			ok = Fail(at, option.line, "fragment of '", *name, "' sets column '", *column,
				"' to '*' among other values or on a column that is not a key; (key *) alone copies per key value");
		}
	}

	auto read = ReadBody(section.body, section.body_line, at);
	if (!read)
	{
		return false;
	}
	bodies.push_back(std::move(*read));
	cell_rows const& body = bodies.back();
	if (body.rows() == 0)
	{
		return ok;
	}
	uint32_t const      headerLine = body.line_of_row(0);
	size_t const        width      = body.used_width(0);
	std::vector<size_t> positions;
	for (size_t h = 0; h < width; ++h)
	{
		std::string why;
		auto        cell = ParseHeaderCell(body.cell(h, 0), why);
		if (!cell)
		{
			Unreadable(at, headerLine, "fragment of '", *name, "': ", why);
			ok = false;
			continue;
		}
		if (cell->what != header_cell::mark::None || cell->fallthrough || cell->type || !cell->unknown_type.empty() || cell->fallback)
		{
			ok = Fail(at, headerLine, "fragment of '", *name, "' has the header cell '", cell->text,
				"'; a fragment's header names the table's columns, bare, and the table declares them");
			continue;
		}
		size_t const place = positionOf(cell->name);
		if (place == SIZE_MAX)
		{
			ok = Fail(at, headerLine, "fragment of '", *name, "' names column '", cell->name, "', which table '",
				*name, "' does not declare");
			continue;
		}
		if (std::find(positions.begin(), positions.end(), place) != positions.end())
		{
			ok = Fail(at, headerLine, "fragment of '", *name, "' names column '", cell->name, "' twice");
			continue;
		}
		auto const constant = std::find_if(constants.begin(), constants.end(), [place](auto const& c) { return c.at == place; });
		if (constant != constants.end())
		{
			ok = Fail(at, constant->line, "fragment of '", *name, "' sets column '", cell->name,
				"' in its bracket and names it in its header too");
			continue;
		}
		positions.push_back(place);
	}
	if (!ok)
	{
		return false;
	}
	// The suffix is the table's last column, so a fragment that names it last
	// runs it to the row's end as the table does.
	bool const suffixLast = !table.suffix.empty() && !positions.empty()
		&& positions.back() == table.headerNames.size() - 1;
	std::vector<compiled_row> added;
	for (size_t r = 1; r < body.rows(); ++r)
	{
		uint32_t const line = body.line_of_row(r);
		if (body.used_width(r) > width && !suffixLast)
		{
			ok = Fail(at, line, "a row of the fragment of '", *name, "' has more cells than its header names");
			continue;
		}
		std::vector<std::string_view> cells(table.headerNames.size());
		for (size_t h = 0; h < width && h < body.width(r); ++h)
		{
			cells[positions[h]] = body.cell(h, r);
		}
		for (size_t extra = width; suffixLast && extra < body.width(r); ++extra)
		{
			cells.push_back(body.cell(extra, r));
		}
		// One copy per value of each constant, the first constant varying slowest.
		std::vector<size_t> place(constants.size(), 0);
		while (true)
		{
			compiled_row& row = added.emplace_back();
			row.cells         = cells;
			row.line          = line;
			for (size_t c = 0; c < constants.size(); ++c)
			{
				row.cells[constants[c].at] = constants[c].values[place[c]];
			}
			size_t c = constants.size();
			while (c > 0 && ++place[c - 1] == constants[c - 1].values.size())
			{
				place[--c] = 0;
			}
			if (c == 0)
			{
				break;
			}
		}
	}
	if (ok)
	{
		for (compiled_row& row : added)
		{
			table.fragmentRows.push_back(std::move(row));
		}
	}
	return ok;
}

}

std::optional<std::string_view> NameOf(sexpr const& item, DocumentStorage& storage, site const& at,
	std::string_view what)
{
	if (item.what == sexpr::kind::List)
	{
		return Refuse(at, item.line, what, " is a list; it is a name");
	}
	if (item.what == sexpr::kind::String && item.text.find('\\') != std::string_view::npos)
	{
		storage.owned.push_back(Unescape(item));
		return std::string_view(storage.owned.back());
	}
	return item.text;
}

std::optional<std::string_view> DeclaredName(sexpr const& item, DocumentStorage& storage, site const& at,
	std::string_view what)
{
	auto name = NameOf(item, storage, at, what);
	if (!name)
	{
		return name;
	}
	if (item.what == sexpr::kind::String)
	{
		return Refuse(at, item.line, what, " '", *name, "' is quoted; a declared name is a bare word");
	}
	return name;
}

std::optional<column_type> TypeOf(sexpr const& item, site const& at)
{
	if (item.what != sexpr::kind::List)
	{
		if (auto type = TypeNamed(item.text))
		{
			return *type;
		}
	}
	return Refuse(at, item.line, "unknown type '", item.text, "'; a type is hash, flags, int, double, condition, command, vec2, string or band");
}

std::optional<add_input> ReadInputOption(sexpr const& option, DocumentStorage& storage, site const& at,
	std::string const& whose)
{
	if (option.items.size() < 3)
	{
		return Refuse(at, option.line, "(input name type) needs a name and a type");
	}
	auto name = DeclaredName(option.items[1], storage, at, "an input's name");
	if (!name)
	{
		return std::nullopt;
	}
	site const here = at.Under(cc(std::string("input "), *name));
	auto       type = TypeOf(option.items[2], here);
	if (!type)
	{
		return std::nullopt;
	}
	add_input input{*name, *type};
	bool      hasRange = false;
	bool      ok       = true;
	for (size_t i = 3; i < option.items.size(); ++i)
	{
		sexpr const& part = option.items[i];
		if (IsAtom(part, "cyclic"))
		{
			if (input.cyclic)
			{
				Refuse(here, part.line, "input '", *name, "'", whose, " repeats 'cyclic'");
				ok = false;
			}
			input.cyclic = true;
			continue;
		}
		if (part.what == sexpr::kind::List)
		{
			Refuse(here, part.line, "input '", *name, "'", whose, " has the unknown option '", OptionHead(part),
				"'; an input takes a range and cyclic");
			ok = false;
			continue;
		}
		if (hasRange)
		{
			Refuse(here, part.line, "input '", *name, "'", whose, " has a second range '", part.text, "'");
			ok = false;
			continue;
		}
		hasRange = true;
		auto text = NameOf(part, storage, here, "an input's range");
		if (!text)
		{
			ok = false;
			continue;
		}
		input.ranged = ParseRange(*text, input.lo, input.hi);
		if (!input.ranged)
		{
			Refuse(here, part.line, "input '", *name, "'", whose, " has range '", *text,
				"'; a range is written lo..hi");
			ok = false;
		}
	}
	if (!ok)
	{
		return std::nullopt;
	}
	return input;
}

namespace
{

// A table or grid section, read into builds; false when it was refused, with every fault an
// entry. Its commands entry is pushed only when the whole section read.
bool ReadTable(section const& section, bool isGrid, std::deque<table_build>& builds, std::deque<cell_rows>& bodies,
	std::vector<create_table>& commands, std::vector<uint32_t>& headerLines, DocumentStorage& storage, site const& at)
{
	sexpr const&           header = section.header;
	std::string_view const head   = header.items[0].text;
	if (header.items.size() < 2)
	{
		return Fail(at, header.line, "[", head, "] needs a name");
	}
	auto name = DeclaredName(header.items[1], storage, at, "a table's name");
	if (!name)
	{
		return false;
	}
	builds.emplace_back();
	table_build& build = builds.back();
	build.name    = *name;
	build.section = std::string(at.path().front());
	if (isGrid)
	{
		build.pick = pick_policy::None;
	}

	bool ok = true;
	std::array<bool, static_cast<size_t>(option::Count)> seen{};
	reader in{at, storage, build};
	for (size_t i = 2; i < header.items.size(); ++i)
	{
		sexpr const& opt = header.items[i];
		if (opt.what != sexpr::kind::List || opt.items.empty() || opt.items[0].what != sexpr::kind::Atom)
		{
			ok = Fail(at, opt.line, "table '", build.name, "' has '", opt.what == sexpr::kind::List ? "a list" : opt.text,
				"' where an option in parentheses belongs, like (input x double)");
			continue;
		}
		option_name const* found = nullptr;
		for (option_name const& candidate : kOptions)
		{
			if (candidate.name == opt.items[0].text)
			{
				found = &candidate;
			}
		}
		if (found == nullptr)
		{
			ok = Fail(at, opt.line, "unknown option '", opt.items[0].text, "' on ", head, " '", build.name, "'");
			continue;
		}
		if (found->grid != isGrid)
		{
			ok = Fail(at, opt.line, "option '", found->name, "' is not taken by a [", head, "]; it belongs to a [",
				isGrid ? "table" : "grid", "]");
			continue;
		}
		bool& flag = seen[static_cast<size_t>(found->which)];
		if (flag && !found->repeats)
		{
			ok = Fail(at, opt.line, "option '", found->name, "' is given twice on ", head, " '", build.name, "'");
			continue;
		}
		flag = true;
		ok   = in.Read(opt, *found) && ok;
	}
	if (isGrid)
	{
		for (option_name const& required : kOptions)
		{
			if (required.grid && !seen[static_cast<size_t>(required.which)])
			{
				ok = Fail(at, header.line, "grid '", build.name, "' needs (", required.name, " ..)");
			}
		}
	}
	if (!isGrid)
	{
		auto read = ReadBody(section.body, section.body_line, at);
		if (!read)
		{
			return false;
		}
		bodies.push_back(std::move(*read));
		cell_rows const& body = bodies.back();
		// A pivot's bracket declares its two columns, so one with no keys
		// needs no header row.
		if (body.rows() == 0 && !build.pivoted)
		{
			return Fail(at, header.line, "table '", build.name,
				"' has no columns; the first row of its body declares them, as `>key, name: type`");
		}
		// The options a bad bracket could not read leave the header nothing sound to resolve against.
		if (!ok)
		{
			return false;
		}
		if (!ReadHeader(in, body))
		{
			return false;
		}
	}
	if (!ok || !Resolve(build, at))
	{
		return false;
	}
	// Every table a file declares is read-only: a reload loads a new version,
	// and a mutable table is declared elsewhere.
	storage.table_names[commands.size()] = std::string(*name);
	headerLines.push_back(header.line);
	commands.push_back(create_table{build.name, build.columns, build.ordered ? &build.order : nullptr, true,
		build.inputs, build.pick, build.outputColumn, build.pivoted ? &build.pivot : nullptr,
		isGrid ? &build.grid : nullptr, build.suffix, build.weightColumn});
	build.table    = static_cast<uint32_t>(commands.size() - 1);
	build.isGrid   = isGrid;
	build.text     = section.body;
	build.bodyLine = section.body_line;
	build.body     = isGrid ? nullptr : &bodies.back();
	// A table's first record is its header, so it needs a second.
	build.ownRows  = isGrid ? GridHasRows(section.body) : build.body->rows() > 1;
	return true;
}

}

bool ReadTables(std::span<section const> sections, DocumentStorage& storage, load_record& record, table_set& out)
{
	bool ok = true;
	std::deque<table_build>  builds;
	// Each table's body as records. Header-form names view into them, so they
	// live until the schema is built.
	std::deque<cell_rows>      bodies;
	std::vector<create_table> commands;
	std::vector<uint32_t>     headerLines;   // per table, the line its bracket opens on

	size_t tableCount = 0;
	for (section const& section : sections)
	{
		std::string_view const head = section.header.items[0].text;
		if (section.header.items[0].what == sexpr::kind::Atom && (head == "table" || head == "grid"))
		{
			++tableCount;
		}
	}
	storage.table_names = shared_array<std::string>(tableCount);

	for (size_t s = 0; s < sections.size(); ++s)
	{
		section const& section = sections[s];
		sexpr const&   header  = section.header;
		site const     at(record, SectionName(header));
		if (header.items[0].what != sexpr::kind::Atom)
		{
			ok = Fail(at, header.line, "a bracket starts with table, grid, fragment or machine");
			continue;
		}
		std::string_view const head = header.items[0].text;
		if (head == "machine")
		{
			continue;
		}
		if (head == "fragment")
		{
			ok = ReadFragment(section, builds, bodies, storage, at, out.refused) && ok;
			continue;
		}
		if (head != "table" && head != "grid")
		{
			ok = Fail(at, header.line, "unknown bracket '", head,
				"'; a file declares [table ..], [grid ..], [fragment ..] and [machine ..]");
			continue;
		}
		size_t const kept = builds.size();
		if (!ReadTable(section, head == "grid", builds, bodies, commands, headerLines, storage, at))
		{
			ok = false;
			// What the section read before it failed is not a table a fragment may add rows to; the
			// section's own entries say why it is not there.
			while (builds.size() > kept)
			{
				builds.pop_back();
			}
			if (header.items.size() > 1 && header.items[1].what == sexpr::kind::Atom)
			{
				out.refused.emplace_back(header.items[1].text);
			}
		}
	}
	// Fragments add to tables above them, so a table compiles once the whole
	// file is read, and only then is it known which tables have rows.
	auto const hasRows = [](table_build const& b) { return b.ownRows || !b.fragmentRows.empty(); };
	size_t const rowsCount = static_cast<size_t>(std::count_if(builds.begin(), builds.end(), hasRows));
	storage.rows           = shared_array<section_rows>(rowsCount);
	storage.compiled       = shared_array<cell_rows>(rowsCount);
	size_t rowsAt          = 0;
	for (table_build const& build : builds)
	{
		if (!hasRows(build))
		{
			continue;
		}
		if (build.isGrid)
		{
			storage.rows[rowsAt++] = section_rows{build.table, build.text, build.bodyLine};
			continue;
		}
		cell_rows& compiled = storage.compiled[rowsAt];
		storage.rows[rowsAt++] = section_rows{build.table, {}, build.bodyLine, &compiled};
		// A body that does not compile leaves its schema sound, so machines are still checked
		// against the table; its own entries say why its rows are not there.
		ok = CompileBody(build, *build.body, site(record, build.section), compiled) && ok;
	}

	// BuildSchema's entries carry no lines, since it reads no file: each is placed on the line of
	// its table's bracket, or of the header row when it names one of the table's columns or inputs.
	// A local record takes them so the lines are set before they join the caller's.
	load_record built;
	auto        schema = BuildSchema(commands, built);
	auto const  tableOf = [&](load_entry const& entry) -> size_t
	{
		size_t found = commands.size();
		for (size_t t = 0; t < commands.size() && !entry.path.empty(); ++t)
		{
			if (entry.path.front() == SectionSegment(commands[t]))
			{
				found = t;
			}
		}
		return found;
	};
	for (load_entry& entry : built.validation)
	{
		size_t const t = tableOf(entry);
		if (t < commands.size())
		{
			table_build const& build = *std::next(builds.begin(), static_cast<std::ptrdiff_t>(t));
			// An input is declared by the bracket's (input ..), not by the header; a band column named
			// for it is the header's.
			auto const named = [&](auto const& list) { return std::any_of(list.begin(), list.end(),
				[&](auto const& item) { return entry.path.size() > 1 && item.name == entry.path[1]; }); };
			bool const         bracketInput = named(build.inputs) && !named(build.columns);
			bool const         onHeader = entry.path.size() > 1 && build.body != nullptr && build.body->rows() > 0
				&& !bracketInput;
			entry.line = onHeader ? build.body->line_of_row(0) : headerLines[t];
		}
		record.validation.push_back(entry);
	}
	if (schema)
	{
		out.tables    = std::move(*schema);
		out.checkable = true;
		return ok;
	}
	// Machines are still checked, against the tables that built.
	// An entry belongs to the last table of its name: a second [table t] is the one a name clash
	// refuses, and the first stays a table machines are checked against.
	std::vector<bool> entered(commands.size(), false);
	for (load_entry const& entry : built.validation)
	{
		if (size_t const t = tableOf(entry); t < commands.size())
		{
			entered[t] = true;
		}
	}
	std::vector<create_table> sound;
	for (size_t t = 0; t < commands.size(); ++t)
	{
		if (!entered[t])
		{
			sound.push_back(commands[t]);
		}
	}
	// A name is refused when none of the tables bearing it is sound.
	for (size_t t = 0; t < commands.size(); ++t)
	{
		if (entered[t] && std::none_of(sound.begin(), sound.end(),
			[&](create_table const& ok) { return ok.name == commands[t].name; }))
		{
			out.refused.emplace_back(commands[t].name);
		}
	}
	load_record scratch;
	if (auto partial = BuildSchema(sound, scratch))
	{
		out.tables    = std::move(*partial);
		out.checkable = true;
	}
	return false;
}

}
