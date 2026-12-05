#ifndef TABULAR_CELL_ROWS_H
#define TABULAR_CELL_ROWS_H

#include "Support/load_record.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tabular
{

// A CSV text as rows of cells, quotes undone, as Tabular reads every body. It is
// public so a host reading the body of a section it claimed (ReadDocument's
// host_heads) reads the same dialect as the tables beside it, not a second one.
// Blank rows (nothing but separators and spaces, as a spreadsheet writes an
// empty row) and comment rows (first unquoted character '#') are skipped.
class cell_rows
{
public:
	size_t rows() const { return _rows.size(); }
	// The cells row has, padding included.
	size_t width(size_t row) const { return _rows[row].count; }
	// The cells row has up to its last non-empty one: a spreadsheet pads every
	// row to its widest with empty cells, so trailing empties carry nothing.
	size_t used_width(size_t row) const;
	// Empty past the row's end. An unquoted cell is trimmed; a quoted one is
	// its text between the quotes, exactly.
	std::string_view cell(size_t column, size_t row) const;
	// The line a row starts on: a quoted cell may run over several.
	uint32_t line_of_row(size_t row) const { return _rows[row].line; }

	// Fills a cell_rows (below the class); the only way to build one.
	class builder;

private:
	struct cell_span
	{
		uint32_t offset = 0;
		uint32_t size   = 0;
	};
	struct row_span
	{
		uint32_t first = 0;
		uint32_t count = 0;
		uint32_t line  = 0;
	};

	std::string            _text;    // every cell's text, end to end
	std::vector<cell_span> _cells;
	std::vector<row_span>  _rows;
};

// The one way to fill a cell_rows: the reader below builds it from text, and
// a host that already holds cells (a document's compiled table) builds it row
// by row. A row is begun, given its cells' text and ended; a row ended with
// keep == false leaves nothing behind.
class cell_rows::builder
{
public:
	explicit builder(size_t text_capacity = 0);
	void BeginRow(uint32_t line);
	// Text of the cell in progress.
	void Append(char c);
	void Append(std::string_view text);
	void EndCell();
	// Whether any cell of the row in progress has text.
	bool RowHasText() const { return _anyText; }
	void EndRow(bool keep);
	cell_rows Take() &&;

private:
	cell_rows _out;
	bool      _open      = false;
	bool      _anyText   = false;
	uint32_t  _rowLine   = 0;
	size_t    _rowCells  = 0;
	size_t    _rowText   = 0;
	size_t    _cellStart = 0;
};

// Every syntax problem is an Error in record.reading at `path` (the section the
// text came from, as the caller names it), with its line and column: a '"'
// inside an unquoted cell (a spreadsheet never writes one) or text after a
// cell's closing quote ends that cell and the reading goes on; an unterminated
// quote loses the cells after it, so the entry says so and the reading stops.
// Nothing when there was one. first_line is the file line text starts on, so a
// body inside a larger file reports lines the author can find. A leading BOM is
// dropped.
std::optional<cell_rows> ReadCells(std::string_view text, uint32_t first_line, load_record& record,
	std::span<std::string const> path = {});

}

#endif // TABULAR_CELL_ROWS_H
