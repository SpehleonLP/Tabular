#include "csv_cells.h"
#include "table_layout.h"
#include "csv_text.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <string>
#include <vector>

namespace tabular::detail
{

namespace
{

// The CSV reader trims whole cells; a combo's parts are trimmed here.
std::string_view Trim(std::string_view s)
{
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
	{
		s.remove_prefix(1);
	}
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
	{
		s.remove_suffix(1);
	}
	return s;
}

bool IsNone(std::string_view name)
{
	if (name.size() != 4)
	{
		return false;
	}
	char const* none = "none";
	for (size_t i = 0; i < 4; ++i)
	{
		if ((name[i] | 0x20) != none[i])
		{
			return false;
		}
	}
	return true;
}

struct flag_header
{
	std::string name;
	uint32_t    flags  = 0;
	bool        simple = true;
};

// The flag domain the headers spell, read once, left to right. Every header
// that is not one is named in problems (a header's column in the file is its
// index + the keys' count + 1) and left out; a combo naming such a header is
// not named again, since the header is what is wrong. False when there is one.
bool ReadHeaders(std::vector<std::string_view> const& headers, bool firstIsNone, std::vector<flag_header>& out,
	std::vector<std::string>& problems)
{
	uint32_t                 nextBit = 0;
	std::vector<std::string> refused;
	auto refuse = [&](std::string_view name, std::string&& why)
	{
		refused.emplace_back(name);
		problems.push_back(std::move(why));
	};
	for (size_t h = 0; h < headers.size(); ++h)
	{
		std::string_view const name = headers[h];
		if (name.empty())
		{
			refuse(name, cc(std::string("flag header "), h + 1, " is empty"));
			continue;
		}
		if (h == 0 && firstIsNone)
		{
			if (!IsNone(name))
			{
				refuse(name, cc(std::string("the first flag header is None, the 0 value; got '"), name, "'"));
				continue;
			}
			out.push_back({std::string(name), 0, false});
			continue;
		}
		// None is the 0 value, a best table's first header; spelled anywhere
		// else it would silently become a flag bit that no one meant.
		if (IsNone(name))
		{
			refuse(name, cc(std::string("flag header "), h + 1, " is '", name,
				"'; None names the 0 value, which only a best table's first header is"));
			continue;
		}
		bool twice = false;
		for (flag_header const& earlier : out)
		{
			twice = twice || earlier.name == name;
		}
		if (twice)
		{
			refuse(name, cc(std::string("flag header '"), name, "' twice"));
			continue;
		}
		if (name.find('|') == std::string_view::npos)
		{
			if (nextBit == 32)
			{
				refuse(name, cc(std::string("flag header '"), name, "' would be a 33rd bit; a flag set has 32 bits"));
				continue;
			}
			out.push_back({std::string(name), uint32_t(1) << nextBit++, true});
			continue;
		}
		uint32_t         flags = 0;
		std::string_view rest  = name;
		bool             whole = true;
		while (true)
		{
			size_t const     bar  = rest.find('|');
			std::string_view part = Trim(rest.substr(0, bar));
			uint32_t         found = 0;
			for (flag_header const& earlier : out)
			{
				if (earlier.simple && earlier.name == part)
				{
					found = earlier.flags;
				}
			}
			if (found == 0)
			{
				// A part that was itself refused is already named.
				bool const named = !part.empty() && std::find(refused.begin(), refused.end(), part) != refused.end();
				if (!named)
				{
					problems.push_back(cc(std::string("combo header '"), name, "' names '", part,
						"', which is not a simple header to its left"));
				}
				whole = false;
				break;
			}
			flags |= found;
			if (bar == std::string_view::npos)
			{
				break;
			}
			rest = rest.substr(bar + 1);
		}
		if (!whole)
		{
			refused.emplace_back(name);
			continue;
		}
		// Two spellings of one flag set would be two columns with one rank,
		// and nothing but row order to tell them apart: refused by value.
		bool same = false;
		for (flag_header const& earlier : out)
		{
			if (earlier.flags == flags)
			{
				refuse(name, cc(std::string("flag headers '"), earlier.name, "' and '", name,
					"' are the same flag set; headers are distinct flag sets"));
				same = true;
				break;
			}
		}
		if (!same)
		{
			out.push_back({std::string(name), flags, false});
		}
	}
	return problems.empty();
}

}

bool LoadPivotedCsv(relation_store& store, csv_rows const& command, load_record& record)
{
	table_def const& def = store.definition().tables()[command.table];
	assert(def.pivot_headers != UINT32_MAX);
	std::string const section = SectionSegment(def);

	// Slots as the store numbers them: keys and headers are values; the cells
	// column is a value, a band or a string.
	slot_layout const layout(def);
	std::vector<uint32_t> const& slot       = layout.slot;
	uint32_t const               valueCount = layout.valueCount;
	column_def const&            cells      = def.columns[def.pivot_cells];

	std::vector<std::string> const path{section};
	auto read = csv_text::Read(command.text, command.first_line, command.record_lines, record, path);
	if (!read)
	{
		return false;
	}
	csv_text const& file = *read;
	if (file.rows() == 0)
	{
		PushEntry(record.validation, load_severity::Error, path, static_cast<int>(command.first_line), 0,
			cc(std::string("no header row for pivoted table '"), def.name, "'"));
		return false;
	}
	// Trailing empty header cells are a spreadsheet's padding.
	size_t const width      = file.used_width(0);
	uint32_t const headerLine = file.line_of_row(0);

	// Every problem of the header is named, and then the rows are not read: they
	// mean nothing without the header's flags.
	bool headerOk = true;
	auto badHeader = [&](std::string&& why)
	{
		headerOk = false;
		RecordCell(record, section, {}, headerLine, std::move(why));
	};
	// The keys, in key order (a picked table's keys are its leading order columns).
	if (width < def.key_count)
	{
		badHeader(cc(std::string("the header names "), width, " columns; table '", def.name, "' has ", def.key_count, " keys"));
	}
	for (uint32_t k = 0; k < def.key_count && width >= def.key_count; ++k)
	{
		column_def const& key = def.columns[def.order[k]];
		if (file.cell(k, 0) != key.name)
		{
			badHeader(cc(std::string("header cell "), k + 1, " is key column '", key.name, "'; got '", file.cell(k, 0), "'"));
		}
	}
	// No flag headers would load no rows: a silent retract of the owner.
	if (width == def.key_count)
	{
		badHeader(cc(std::string("the header names no flag headers after the keys of '"), def.name, "'"));
	}
	std::vector<flag_header> headers;
	if (width > def.key_count)
	{
		std::vector<std::string_view> names;
		for (size_t h = def.key_count; h < width; ++h)
		{
			names.push_back(file.cell(h, 0));
		}
		std::vector<std::string> problems;
		ReadHeaders(names, def.pick == pick_policy::Best, headers, problems);
		for (std::string& why : problems)
		{
			badHeader(std::move(why));
		}
	}
	if (!headerOk)
	{
		return false;
	}

	std::vector<cell>      values;
	std::vector<string_in> strings;
	std::vector<uint32_t>  lineOf;   // per loaded row
	hash_names             hashed;
	bool                   cellsOk = true;
	for (size_t r = 1; r < file.rows(); ++r)
	{
		uint32_t const line = file.line_of_row(r);
		// A spreadsheet pads every row to its widest with empty cells, so
		// trailing empties past the header say nothing.
		if (file.width(r) < width || file.used_width(r) > width)
		{
			cellsOk = false;
			RecordCell(record, section, {}, line, cc(std::string("row has "),
				file.width(r) < width ? file.width(r) : file.used_width(r), " cells, but the header has ", width));
			continue;
		}
		std::vector<cell> keys;
		bool              keysOk = true;
		for (uint32_t k = 0; k < def.key_count; ++k)
		{
			std::string why;
			auto        key = ReadCell(def, def.order[k], file.cell(k, r), hashed, line, why);
			if (!key)
			{
				keysOk = false;
				RecordCell(record, section, def.columns[def.order[k]].name, line, std::move(why));
				continue;
			}
			keys.push_back(*key);
		}
		cellsOk = cellsOk && keysOk;
		for (size_t h = 0; h < headers.size(); ++h)
		{
			std::string_view const cellText = file.cell(def.key_count + h, r);
			if (cellText.empty())
			{
				continue;   // a blank cell is no row
			}
			std::vector<cell> row(valueCount);
			if (cells.type != column_type::String)
			{
				std::string why;
				auto        value = ReadCell(column_def{headers[h].name, cells.type}, cellText, hashed, line, why);
				if (!value)
				{
					cellsOk = false;
					RecordCell(record, section, headers[h].name, line, std::move(why));
					continue;
				}
				row[slot[def.pivot_cells]] = *value;
			}
			if (!keysOk)
			{
				continue;   // the row is refused for its key already
			}
			if (cells.type == column_type::String)
			{
				strings.emplace_back(cellText);   // one per loaded row, in step with lineOf
			}
			for (uint32_t k = 0; k < def.key_count; ++k)
			{
				row[slot[def.order[k]]] = keys[k];
			}
			row[slot[def.pivot_headers]] = cell::Integer(headers[h].flags);
			values.insert(values.end(), row.begin(), row.end());
			lineOf.push_back(line);
		}
	}
	if (!cellsOk)
	{
		return false;
	}

	if (!store.Load(load_rows{command.table, command.owner, lineOf.size(), values, {}, {}, strings, command.report, lineOf}, record))
	{
		return false;
	}
	// Only now: a refused load changes nothing, the caller's names included.
	if (command.flag_names)
	{
		command.flag_names->clear();
		for (flag_header const& h : headers)
		{
			if (h.simple)
			{
				command.flag_names->push_back(h.name);
			}
		}
	}
	return true;
}

}
