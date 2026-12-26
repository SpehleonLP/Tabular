#include "tabular/rows_csv.h"
#include "csv_cells.h"
#include "load_entries.h"
#include "table_layout.h"
#include "command_text.h"
#include "Support/strings.h"
#include "cityhash/src/city.h"

#include <algorithm>
#include <cassert>
#include <optional>
#include <string>
#include <vector>

namespace tabular
{

namespace
{

// Closures built for the cells read so far. Load adopts them all, refused or
// not; until it is called they are ours, so an early return releases them.
struct pending_conditions
{
	std::vector<closure> list;
	bool                 handedOver = false;

	explicit pending_conditions(size_t count) : list(count) {}
	pending_conditions(pending_conditions const&)            = delete;
	pending_conditions& operator=(pending_conditions const&) = delete;
	~pending_conditions()
	{
		if (handedOver)
		{
			return;
		}
		for (closure const& c : list)
		{
			if (c.release)
			{
				c.release(c.data);
			}
		}
	}
};

// A suffix row's command: its cells from the first undeclared one on, as one
// list (see CommandList). Nothing, with what is wrong in why, when they are not.
std::optional<std::string> SuffixList(cell_rows const& file, size_t row, size_t first, std::string& why)
{
	std::vector<std::string_view> cells;
	for (size_t c = first; c < file.width(row); ++c)
	{
		cells.push_back(file.cell(c, row));
	}
	auto list = detail::CommandList(cells, why);
	if (!list)
	{
		return std::nullopt;
	}
	return std::move(*list);
}

// The bits of `A|B` in flags' names. Nothing, with every name that is not one of them in why, when
// any is not.
std::optional<uint32_t> ReadFlagNames(column_def const& column, std::string_view text, std::span<flag_name const> flags,
	std::string& why)
{
	uint32_t    bits = 0;
	std::string unknown;
	for (size_t begin = 0; begin <= text.size();)
	{
		size_t const           end  = std::min(text.find('|', begin), text.size());
		std::string_view const part = trim(text.substr(begin, end - begin));
		auto const             at   = std::find_if(flags.begin(), flags.end(), [&](flag_name const& f) { return f.name == part; });
		if (at != flags.end())
		{
			bits |= at->bits;
		}
		else
		{
			unknown += cc(std::string(unknown.empty() ? "'" : ", '"), part, "'");
		}
		begin = end + 1;
	}
	if (unknown.empty())
	{
		return bits;
	}
	why = cc(std::string("column '"), column.name, "' has no flag ", unknown, "; its flags are ");
	for (size_t i = 0; i < flags.size(); ++i)
	{
		why += cc(std::string(i == 0 ? "" : ", "), flags[i].name);
	}
	return std::nullopt;
}

}

namespace detail
{

std::span<flag_name const> FlagNames(csv_rows const& command, uint32_t column)
{
	for (column_flags const& given : command.flags)
	{
		if (given.table == command.table && given.column == column)
		{
			return given.names;
		}
	}
	return {};
}

bool ParseRange(std::string_view text, float& start, float& end)
{
	size_t const dots = text.find("..");
	return dots != std::string_view::npos && text.find("...") == std::string_view::npos
		&& ParseWhole(text.substr(0, dots), start) && ParseWhole(text.substr(dots + 2), end);
}

bool RequirePresent(column_def const& column, std::string_view text, std::string& why)
{
	if (text.empty())
	{
		why = cc(std::string("column '"), column.name, "' is empty");
		return false;
	}
	return true;
}

std::optional<cell> ReadCell(column_def const& column, std::string_view text, std::string& why,
	std::span<flag_name const> flags)
{
	if (!RequirePresent(column, text, why))
	{
		return std::nullopt;
	}
	switch (column.type)
	{
	case column_type::Hash:
		return cell::Integer(static_cast<int64_t>(CityHash32(text.data(), text.size())));
	case column_type::Flags:
	{
		uint64_t v    = 0;
		bool     hex  = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
		bool     read = hex ? ParseWhole(text.substr(2), v, 16) : ParseWhole(text, v);
		// No name starts with a digit, so a cell that does is a number, well written or not.
		if (!read && !flags.empty() && !(text[0] >= '0' && text[0] <= '9'))
		{
			auto const bits = ReadFlagNames(column, text, flags, why);
			return bits ? std::optional(cell::Integer(*bits)) : std::nullopt;
		}
		if (!read || v > UINT64_C(0xFFFFFFFF))
		{
			why = cc(std::string("column '"), column.name, "' is a flag set, unsigned decimal or 0x hex below 2^32; got '", text, "'");
			return std::nullopt;
		}
		return cell::Integer(static_cast<int64_t>(v));
	}
	case column_type::Int:
	{
		int64_t v = 0;
		if (!ParseWhole(text, v))
		{
			why = cc(std::string("column '"), column.name, "' is an integer; got '", text, "'");
			return std::nullopt;
		}
		return cell::Integer(v);
	}
	case column_type::Double:
	{
		double v = 0;
		if (!ParseWhole(text, v))
		{
			why = cc(std::string("column '"), column.name, "' is a number; got '", text, "'");
			return std::nullopt;
		}
		return cell::Real(v);
	}
	case column_type::Vec2:
	case column_type::Band:
	{
		float x = 0;
		float y = 0;
		if (!ParseRange(text, x, y))
		{
			why = cc(std::string("column '"), column.name, "' is a ", column.type == column_type::Band ? "band" : "vec2",
				", written a..b; got '", text, "'");
			return std::nullopt;
		}
		// A band's well-formedness is Load's to check, where every front end's
		// rows enter a table and the refusal still maps to the CSV line.
		return cell::Vector(x, y);
	}
	default:
		why = cc(std::string("column '"), column.name, "' holds no value");
		return std::nullopt;
	}
}

bool hash_names::Note(std::string_view text, int64_t hash, uint32_t line, std::string& why)
{
	if (hash == 0)
	{
		why = cc(std::string("'"), text, "' hashes to 0, which no name may");
		return false;
	}
	// Looked up first: a key repeats on many lines, and only its first copy is kept.
	auto it = _seen.find(hash);
	if (it == _seen.end())
	{
		_seen.emplace(hash, std::pair<std::string, uint32_t>(std::string(text), line));
		return true;
	}
	if (it->second.first != text)
	{
		why = cc(std::string("'"), text, "' has the same hash as '", it->second.first, "' on line ", it->second.second);
		return false;
	}
	return true;
}

std::optional<cell> ReadCell(column_def const& column, std::string_view text, hash_names& names, uint32_t line,
	std::string& why, std::span<flag_name const> flags)
{
	auto value = ReadCell(column, text, why, flags);
	if (value && column.type == column_type::Hash && !names.Note(text, value->i, line, why))
	{
		return std::nullopt;
	}
	return value;
}

std::optional<cell> ReadCell(table_def const& def, uint32_t column, std::string_view text, hash_names& names,
	uint32_t line, std::string& why, std::span<flag_name const> flags)
{
	if (text.empty() && IsFallThroughKey(def, column))
	{
		return cell::Integer(0);
	}
	// A bridge row's blank from is any from. Hash 0 stays refused as a name
	// (hash_names), so the blank is the only way to write it.
	if (text.empty() && column == def.from_column)
	{
		return cell::Integer(0);
	}
	// A blank edge is no edge, as a blank condition is no condition.
	if (text.empty() && def.columns[column].edge)
	{
		return NoEdge();
	}
	return ReadCell(def.columns[column], text, names, line, why, flags);
}

bool RowHasHeaderCells(site const& at, cell_rows const& file, size_t row, size_t header, size_t declared,
	bool open)
{
	if (file.width(row) >= declared && (open || file.used_width(row) <= header))
	{
		return true;
	}
	Fail(at, file.line_of_row(row), "row has ", file.width(row) < declared ? file.width(row) : file.used_width(row),
		" cells, but the header has ", header);
	return false;
}

std::optional<std::string> ReadCommandCell(column_def const& column, std::string_view text, std::string& why)
{
	if (!RequirePresent(column, text, why))
	{
		return std::nullopt;
	}
	std::string_view const cells[] = {text};
	std::string            shape;
	auto                   list = CommandList(cells, shape);
	if (!list)
	{
		why = cc(std::string("column '"), column.name, "': ", shape);
	}
	return list;
}

}

bool LoadCsv(relation_store& store, csv_rows const& command, load_record& record)
{
	auto defs = store.definition().tables();
	assert(command.table < defs.size());
	assert(!defs[command.table].is_grid);
	if (command.report)
	{
		command.report->clear();
	}
	std::vector<std::string> const path{SectionSegment(defs[command.table])};
	auto read = ReadCells(command.text, command.first_line, record, path);
	return read && LoadCells(store, command, *read, record);
}

bool LoadCells(relation_store& store, csv_rows const& command, cell_rows const& file, load_record& record)
{
	// A refusal leaves the report empty, and most refusals here come before
	// the store sees the load.
	if (command.report)
	{
		command.report->clear();
	}
	auto defs = store.definition().tables();
	assert(command.table < defs.size());
	table_def const& def = defs[command.table];
	assert(!def.is_grid);
	if (command.pivoted)
	{
		return detail::LoadPivotedCells(store, command, file, record);
	}
	detail::site const at(record, SectionSegment(def));

	// Each column's position among the columns of its kind, as the store numbers them.
	slot_layout const layout(def);
	std::vector<uint32_t> const& slot = layout.slot;
	uint32_t const valueCount     = layout.valueCount;
	uint32_t const commandCount   = layout.commandCount;
	uint32_t const stringCount    = layout.stringCount;
	uint32_t const conditionCount = layout.conditionCount;

	if (file.rows() == 0)
	{
		return detail::Fail(at, command.first_line, "no header row naming the columns of '", def.name, "'");
	}

	// Header cell -> column. Every problem of the header is named, and then the
	// rows are not read: without the header's columns they have no meaning.
	// Trailing empty header cells are a spreadsheet's padding.
	uint32_t const        headerLine = file.line_of_row(0);
	size_t const          width = file.used_width(0);
	std::vector<uint32_t> columnOf(width);
	std::vector<bool>     named(def.columns.size(), false);
	bool                  headerOk = true;
	auto                  badHeader = [&](std::string&& why)
	{
		headerOk = false;
		detail::Fail(at, headerLine, why);
	};
	for (size_t h = 0; h < width; ++h)
	{
		std::string_view name  = file.cell(h, 0);
		auto             found = store.definition().FindColumn(command.table, name);
		if (!found)
		{
			badHeader(cc(std::string("table '"), def.name, "' has no column '", name, "'"));
			continue;
		}
		if (named[*found])
		{
			badHeader(cc(std::string("the header names column '"), name, "' twice"));
			continue;
		}
		named[*found] = true;
		columnOf[h]   = *found;
	}
	for (uint32_t c = 0; c < def.columns.size(); ++c)
	{
		if (!named[c])
		{
			badHeader(cc(std::string("the header does not name column '"), def.columns[c].name, "'"));
		}
	}
	// The suffix is every cell from the header's last one on, so the suffix
	// column must be that cell. With every column named once, columnOf is whole.
	if (headerOk && def.suffix && columnOf[width - 1] != def.columns.size() - 1)
	{
		badHeader(cc(std::string("the suffix column '"), def.columns.back().name,
			"' must be the header's last cell, because it takes every cell from there to the end of the row"));
	}
	if (!headerOk)
	{
		return false;
	}
	std::vector<std::span<flag_name const>> flagsOf(width);
	for (size_t h = 0; h < width; ++h)
	{
		flagsOf[h] = detail::FlagNames(command, columnOf[h]);
	}
	// Cells a row has beyond the declared ones: the suffix's, or else padding.
	size_t const declared = def.suffix ? width - 1 : width;

	size_t const                  count = file.rows() - 1;
	std::vector<cell>             values(count * valueCount);
	std::vector<std::string_view> commands(count * commandCount);
	std::vector<string_in>        strings(count * stringCount);
	pending_conditions            conditions(count * conditionCount);
	std::vector<std::string>      lists(count * commandCount);   // commands views them until Load
	std::vector<uint32_t>         lines(count);
	detail::hash_names            names;
	bool                          cellsOk = true;
	for (size_t r = 0; r < count; ++r)
	{
		uint32_t const line = file.line_of_row(r + 1);
		lines[r]            = line;
		// A spreadsheet pads every row to its widest with empty cells, so
		// trailing empties past the declared cells say nothing.
		if (!detail::RowHasHeaderCells(at, file, r + 1, width, declared, def.suffix))
		{
			cellsOk = false;
			continue;
		}
		for (size_t h = 0; h < width; ++h)
		{
			column_def const& column = def.columns[columnOf[h]];
			bool const        suffix = def.suffix && h == declared;
			std::string_view  text   = file.cell(h, r + 1);
			// Every bad cell of the row is named; what the cell's why says is the cell's.
			std::string why;
			auto        bad = [&]()
			{
				cellsOk = false;
				detail::Fail(detail::InColumn(at, column.name), line, why);
			};
			if (suffix)
			{
				// An empty suffix is (), so it is never refused as blank.
				auto list = SuffixList(file, r + 1, declared, why);
				if (!list)
				{
					bad();
					continue;
				}
				std::string& kept = lists[r * commandCount + slot[columnOf[h]]];
				kept = std::move(*list);
				commands[r * commandCount + slot[columnOf[h]]] = kept;
				continue;
			}
			// The one blank cell CSV accepts is a condition's: "no condition",
			// which the loader must see to prove a table total.
			if (column.type == column_type::Condition && text.empty())
			{
				conditions.list[r * conditionCount + slot[columnOf[h]]] = closure{};
				continue;
			}
			if (column.type == column_type::Condition)
			{
				// Only a cell with text needs the function that compiles it.
				if (!command.condition)
				{
					why = cc(std::string("table '"), def.name, "' has condition column '", column.name,
						"', and no condition function was given");
					bad();
					continue;
				}
				auto built = command.condition(text, why);
				if (!built)
				{
					bad();
					continue;
				}
				conditions.list[r * conditionCount + slot[columnOf[h]]] = *built;
				continue;
			}
			if (column.type == column_type::Command || column.type == column_type::String)
			{
				if (column.type == column_type::Command)
				{
					// Every command column is a list of commands, a declared one
					// read as a suffix of one cell.
					auto list = detail::ReadCommandCell(column, text, why);
					if (!list)
					{
						bad();
						continue;
					}
					std::string& kept = lists[r * commandCount + slot[columnOf[h]]];
					kept = std::move(*list);
					commands[r * commandCount + slot[columnOf[h]]] = kept;
				}
				else if (!detail::RequirePresent(column, text, why))
				{
					bad();
					continue;
				}
				else
				{
					strings[r * stringCount + slot[columnOf[h]]] = text;
				}
				continue;
			}
			auto value = detail::ReadCell(def, columnOf[h], text, names, line, why, flagsOf[h]);
			if (!value)
			{
				bad();
				continue;
			}
			values[r * valueCount + slot[columnOf[h]]] = *value;
		}
	}
	if (!cellsOk)
	{
		return false;
	}

	conditions.handedOver = true;   // Load adopts them, whatever it decides
	return store.Load(load_rows{command.table, command.owner, count, values, commands, conditions.list, strings, command.report, lines}, record);
}

}
