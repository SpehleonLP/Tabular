#include "tabular/grid.h"

#include "command_text.h"
#include "load_entries.h"
#include "relation_internal.h"

#include <algorithm>
#include <cassert>
#include <tuple>
#include <vector>

namespace tabular
{

namespace
{

bool IsTextGrid(column_type cells)
{
	return cells == column_type::String || cells == column_type::Command;
}

// Sorted (key, position) pairs, and every pair of equal keys as (later position,
// earlier position).
struct sorted_keys
{
	shared_array<std::pair<int64_t, uint32_t>> keys;
	std::vector<std::pair<size_t, size_t>>     clashes;
};

sorted_keys SortKeys(std::span<cell const> in)
{
	sorted_keys out;
	out.keys = shared_array<std::pair<int64_t, uint32_t>>(in.size());
	for (uint32_t i = 0; i < in.size(); ++i)
	{
		out.keys[i] = {in[i].i, i};
	}
	std::sort(out.keys.begin(), out.keys.end());
	for (size_t i = 1; i < out.keys.size(); ++i)
	{
		if (out.keys[i].first == out.keys[i - 1].first)
		{
			out.clashes.emplace_back(std::max(out.keys[i].second, out.keys[i - 1].second),
				std::min(out.keys[i].second, out.keys[i - 1].second));
		}
	}
	return out;
}

std::optional<uint32_t> Find(immutable_array<std::pair<int64_t, uint32_t>> const& keys, cell key)
{
	auto found = std::lower_bound(keys.begin(), keys.end(), std::pair<int64_t, uint32_t>{key.i, 0});
	if (found == keys.end() || found->first != key.i)
	{
		return std::nullopt;
	}
	return found->second;
}

}

GridVersion::GridVersion(std::unique_ptr<Data>&& data) : _data(std::move(data)) {}
GridVersion::~GridVersion() = default;

void GridVersion::Release() const
{
	if (_refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
	{
		delete this;
	}
}

table_def const& GridVersion::definition() const { return _data->def; }
uint32_t GridVersion::Rows() const               { return _data->rows; }
uint32_t GridVersion::Columns() const            { return _data->columns; }
uint64_t GridVersion::Owner() const              { return _data->owner; }
uint64_t GridVersion::Generation() const         { return _data->generation; }

std::optional<uint32_t> GridVersion::RowOf(cell key) const
{
	return Find(_data->rowKeys, key);
}

std::optional<uint32_t> GridVersion::ColumnOf(cell key) const
{
	return Find(_data->columnKeys, key);
}

std::optional<cell> GridVersion::At(cell row_key, cell column_key) const
{
	assert(!IsTextGrid(_data->def.grid_cells));
	std::optional<uint32_t> const r = RowOf(row_key);
	std::optional<uint32_t> const c = ColumnOf(column_key);
	if (!r || !c)
	{
		return std::nullopt;
	}
	return At(*r, *c);
}

std::optional<counted_string> GridVersion::StringAt(cell row_key, cell column_key) const
{
	assert(IsTextGrid(_data->def.grid_cells));
	std::optional<uint32_t> const r = RowOf(row_key);
	std::optional<uint32_t> const c = ColumnOf(column_key);
	if (!r || !c)
	{
		return std::nullopt;
	}
	return StringAt(*r, *c);
}

cell GridVersion::At(uint32_t row, uint32_t column) const
{
	assert(row < _data->rows && column < _data->columns && !IsTextGrid(_data->def.grid_cells));
	return _data->values[size_t(row) * _data->columns + column];
}

counted_string const& GridVersion::StringAt(uint32_t row, uint32_t column) const
{
	assert(row < _data->rows && column < _data->columns && IsTextGrid(_data->def.grid_cells));
	return _data->strings[size_t(row) * _data->columns + column];
}

bool relation_store::LoadGrid(load_grid const& command, load_record& record)
{
	// The caller holds the schema and the grid's shape, so the call's shape is its
	// own to get right.
	auto defs = _storage->definition.tables();
	assert(command.table < defs.size() && defs[command.table].is_grid);
	table_def const& def  = defs[command.table];
	bool const       text = IsTextGrid(def.grid_cells);
	size_t const     given = text ? command.strings.size() : command.values.size();
	size_t const     rows    = command.row_keys.size();
	size_t const     columns = command.column_keys.size();
	// Divided, not multiplied: the product of two span sizes could wrap.
	assert(rows == 0 || columns == 0 ? given == 0 : given % rows == 0 && given / rows == columns);
	assert(text ? command.values.empty() : command.strings.empty());
	assert(rows <= UINT32_MAX && columns <= UINT32_MAX);

	// Everything wrong with the keys and cells is named before the grid is refused.
	assert(command.row_lines.empty() || command.row_lines.size() == rows);
	std::vector<load_entry>& errors = record.validation;
	bool                     whole  = true;
	std::string const        grid   = SectionSegment(def);
	// An entry at `path`, on the line the front end read the key or cell from (0: none).
	auto refuse = [&](std::initializer_list<std::string> path, uint32_t line, std::string&& what)
	{
		whole = false;
		PushEntry(errors, load_severity::Error, std::span(path.begin(), path.size()), static_cast<int>(line), 0, std::move(what));
	};
	auto rowLine = [&](size_t row) { return command.row_lines.empty() ? 0u : command.row_lines[row]; };
	// The row key a text names a partner by: its line when the front end gave lines.
	auto rowName = [&](size_t row)
	{
		return command.row_lines.empty() ? cc(std::string("row "), row) : cc(std::string("line "), command.row_lines[row]);
	};
	for (size_t i = 0; i < rows; ++i)
	{
		if (auto bad = Check32(def.grid_rows, def, command.row_keys[i].i))
		{
			refuse({grid, "rows", IndexSegment(i)}, rowLine(i), std::move(*bad));
		}
	}
	for (size_t i = 0; i < columns; ++i)
	{
		if (auto bad = Check32(def.grid_columns, def, command.column_keys[i].i))
		{
			refuse({grid, "columns", IndexSegment(i)}, command.column_line, std::move(*bad));
		}
	}
	// Every command column is one list of commands, a grid's cells too,
	// whichever surface wrote them.
	if (def.grid_cells == column_type::Command)
	{
		for (size_t i = 0; i < command.strings.size(); ++i)
		{
			auto shaped = detail::CheckCommandList(command.strings[i].text);
			if (!shaped)
			{
				refuse({grid, "cells", IndexSegment(i)}, rowLine(i / columns),
					cc(std::string("grid '"), def.name, "': ", shaped.error().format()));
			}
		}
	}
	if (def.grid_cells == column_type::Hash || def.grid_cells == column_type::Flags)
	{
		column_def const cells{"cells", def.grid_cells};
		for (size_t i = 0; i < command.values.size(); ++i)
		{
			if (auto bad = Check32(cells, def, command.values[i].i))
			{
				refuse({grid, "cells", IndexSegment(i)}, rowLine(i / columns), std::move(*bad));
			}
		}
	}
	sorted_keys rowKeys = SortKeys(command.row_keys);
	for (auto const& [clash, earlier] : rowKeys.clashes)
	{
		refuse({grid, "rows", IndexSegment(clash)}, rowLine(clash), cc(std::string("grid '"), def.name, "' has ", def.grid_rows.name, " ",
			command.row_keys[clash].i, " twice; same key as ", rowName(earlier)));
	}
	sorted_keys columnKeys = SortKeys(command.column_keys);
	for (auto const& [clash, earlier] : columnKeys.clashes)
	{
		refuse({grid, "columns", IndexSegment(clash)}, command.column_line, cc(std::string("grid '"), def.name, "' has ", def.grid_columns.name, " ",
			command.column_keys[clash].i, " twice; same key as column ", earlier));
	}

	// A grid has one contributor: replacing another owner's would leave its
	// Retract with nothing to remove. A grid holding nothing has none.
	GridVersion::Data const& held = *_storage->grids[command.table]->_data;
	if (held.owner != command.owner && (held.rows != 0 || held.columns != 0))
	{
		refuse({grid}, 0, cc(std::string("grid '"), def.name, "' is owned by owner ", held.owner, ", and owner ", command.owner,
			" cannot replace it; a grid has one contributor"));
	}
	if (!whole)
	{
		return false;
	}

	GridVersion::Data next{def};
	next.owner      = command.owner;
	next.generation = _storage->grids[command.table]->_data->generation + 1;
	next.rows       = static_cast<uint32_t>(rows);
	next.columns    = static_cast<uint32_t>(columns);
	next.rowKeys    = std::move(rowKeys.keys);
	next.columnKeys = std::move(columnKeys.keys);
	if (text)
	{
		shared_array<counted_string> strings(given);
		for (size_t i = 0; i < given; ++i)
		{
			strings[i] = counted_string::MakeShared(command.strings[i].text);
		}
		next.strings = std::move(strings);
	}
	else
	{
		next.values = immutable_array<cell>::FromArray(command.values.data(), command.values.size());
	}
	_storage->grids[command.table] = Storage::NewGrid(std::move(next));
	return true;
}

counted_ptr<GridVersion const> relation_store::Grid(uint32_t table) const
{
	assert(table < _storage->definition.tables().size() && _storage->definition.tables()[table].is_grid);
	return counted_ptr<GridVersion const>(_storage->grids[table]); // owned: the slot is republished by the next write
}

}
