#ifndef TABULAR_ROWS_CSV_H
#define TABULAR_ROWS_CSV_H

#include "tabular/cell_rows.h"
#include "tabular/relation.h"
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tabular
{

// The names a flags column's cells may use, and their bits. A cell is one name, or several joined
// with '|'. A number is still read as one.
struct flag_name
{
	std::string_view name;
	uint32_t         bits = 0;
};

struct column_flags
{
	uint32_t                   table  = 0;
	uint32_t                   column = 0;
	std::span<flag_name const> names;
};

// CSV text whose header row names the table's columns, in any order; every
// column appears exactly once. The rows replace the owner's rows in the table,
// all or none; a refusal names the offending line. The cell syntax (quoting,
// per-type reading, blank cells, command lists and the suffix, pivoted headers)
// is docs/definition.md, "First version", item 3. A condition cell's text goes
// to condition, which returns the compiled closure or says why not; a blank
// condition cell is no condition.
struct csv_rows
{
	uint32_t         table      = 0;
	uint64_t         owner      = 0;
	std::string_view text;
	uint32_t         first_line = 1;   // the source line text starts on
	// Compiles a condition cell's text: the closure, or nothing with what is wrong in
	// why, which the load records at the cell.
	std::function<std::optional<closure>(std::string_view text, std::string& why)> condition;
	bool                      pivoted    = false;     // the table's pivot: keys, then flag headers
	std::vector<std::string>* flag_names = nullptr;   // filled by a pivoted load: index = bit
	std::vector<run_note>*    report     = nullptr;   // the load's report (see relation_store); empty on a refusal
	// The names flags cells may use, per column. Entries for other tables are ignored, so one
	// list serves every table of a document. A pivot's headers name their own bits.
	std::span<column_flags const> flags = {};
};

// True when the rows were loaded. Otherwise the table is untouched and record has
// an Error for every problem found, at the line of its row and the column's name
// after the table: `reading` for the bytes (an unclosed quote), `validation` for
// a header, a row or a cell that is not what the table says, and what the store
// refuses of the rows (record.validation, at the rows' lines). The table must be
// a row table of the store.
bool LoadCsv(relation_store& store, csv_rows const& command, load_record& record);

// LoadCsv for rows already read: the typing half, with text not read. Each row
// of cells names its own line (cell_rows::line_of_row), so a document's table,
// compiled from the author's rows, reports the lines the author wrote;
// first_line is where the header's absence is reported. Entries as LoadCsv's.
bool LoadCells(relation_store& store, csv_rows const& command, cell_rows const& cells, load_record& record);

// A grid in CSV: the header row's cells after the first are the column keys,
// each line's first cell its row key, and every other cell one grid cell, none
// blank. Reading is as LoadCsv's.
struct csv_grid
{
	uint32_t         table      = 0;
	uint64_t         owner      = 0;
	std::string_view text;
	uint32_t         first_line = 1;
};

// As LoadCsv, for a grid table of the store: each cell, row key and header key
// that is not read is an entry at its line, and the store's refusals (a key
// repeated) name the lines of both.
bool LoadGridCsv(relation_store& store, csv_grid const& command, load_record& record);

}

#endif // TABULAR_ROWS_CSV_H
