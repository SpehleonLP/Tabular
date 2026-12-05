#include "command_text.h"
#include "csv_cells.h"
#include "csv_text.h"
#include "load_entries.h"

#include <cassert>
#include <string>
#include <vector>

namespace tabular
{

bool LoadGridCsv(relation_store& store, csv_grid const& command, load_record& record)
{
	auto defs = store.definition().tables();
	assert(command.table < defs.size());
	table_def const& def = defs[command.table];
	assert(def.is_grid);
	std::string const section = SectionSegment(def);

	std::vector<std::string> const path{section};
	auto read = detail::csv_text::Read(command.text, command.first_line, {}, record, path);
	if (!read)
	{
		return false;
	}
	detail::csv_text const& file = *read;
	if (file.rows() == 0 || file.used_width(0) < 2)
	{
		// Comment and blank lines may lead, so the header is the first row's own line.
		uint32_t const headerAt = file.rows() == 0 ? command.first_line : file.line_of_row(0);
		PushEntry(record.validation, load_severity::Error, path, static_cast<int>(headerAt), 0,
			cc(std::string("grid '"), def.name, "' needs a header row naming its ", def.grid_columns.name, " keys"));
		return false;
	}
	// Trailing empty header cells are a spreadsheet's padding.
	size_t const   width      = file.used_width(0);
	uint32_t const headerLine = file.line_of_row(0);
	bool           cellsOk    = true;

	std::vector<cell> columnKeys;
	detail::hash_names names;
	for (size_t h = 1; h < width; ++h)
	{
		std::string why;
		auto        key = detail::ReadCell(def.grid_columns, file.cell(h, 0), names, headerLine, why);
		if (!key)
		{
			cellsOk = false;
			detail::RecordCell(record, section, {}, headerLine, std::move(why));
			continue;
		}
		columnKeys.push_back(*key);
	}

	bool const text_cells = def.grid_cells == column_type::String || def.grid_cells == column_type::Command;
	std::vector<cell>      rowKeys;
	std::vector<cell>      values;
	std::vector<string_in> strings;
	std::vector<uint32_t>  lineOf;
	// A command cell's list, built here and viewed by strings: sized once, so
	// the views stay put.
	std::vector<std::string> lists(def.grid_cells == column_type::Command ? (file.rows() - 1) * (width - 1) : 0);
	for (size_t r = 1; r < file.rows(); ++r)
	{
		uint32_t const line = file.line_of_row(r);
		// A spreadsheet pads every row to its widest with empty cells, so
		// trailing empties past the header say nothing.
		if (file.width(r) < width || file.used_width(r) > width)
		{
			cellsOk = false;
			detail::RecordCell(record, section, {}, line, cc(std::string("row has "),
				file.width(r) < width ? file.width(r) : file.used_width(r), " cells, but the header has ", width));
			continue;
		}
		std::string keyWhy;
		auto        key = detail::ReadCell(def.grid_rows, file.cell(0, r), names, line, keyWhy);
		if (!key)
		{
			cellsOk = false;
			detail::RecordCell(record, section, {}, line, std::move(keyWhy));
		}
		else
		{
			rowKeys.push_back(*key);
			lineOf.push_back(line);
		}
		for (size_t h = 1; h < width; ++h)
		{
			std::string_view const cellText = file.cell(h, r);
			// The header names the column, so an error points at the cell.
			column_def const column{std::string(file.cell(h, 0)), def.grid_cells};
			std::string why;
			auto        bad = [&]()
			{
				cellsOk = false;
				detail::RecordCell(record, section, column.name, line, std::move(why));
			};
			if (text_cells)
			{
				if (!detail::RequirePresent(column, cellText, why))
				{
					bad();
					continue;
				}
				if (def.grid_cells == column_type::Command)
				{
					// Every command column is a list of commands, a grid's cells
					// read as a declared column's are.
					std::string_view const cells[] = {cellText};
					std::string shape;
					auto list = detail::CommandList(cells, shape);
					if (!list)
					{
						why = cc(std::string("column '"), column.name, "': ", shape);
						bad();
						continue;
					}
					std::string& kept = lists[(r - 1) * (width - 1) + (h - 1)];
					kept = std::move(*list);
					strings.emplace_back(std::string_view(kept));
					continue;
				}
				strings.emplace_back(cellText);
				continue;
			}
			auto value = detail::ReadCell(column, cellText, names, line, why);
			if (!value)
			{
				bad();
				continue;
			}
			values.push_back(*value);
		}
	}
	if (!cellsOk)
	{
		return false;
	}

	return store.LoadGrid(load_grid{command.table, command.owner, rowKeys, columnKeys, values, strings, lineOf, headerLine}, record);
}

}
