#ifndef TABULAR_CSV_TEXT_H
#define TABULAR_CSV_TEXT_H

// The CSV reader every Tabular front end shares (rows, pivoted, grid). Not a
// public header.
//
// Tables are authored in a spreadsheet, and a spreadsheet's CSV export quotes
// any cell holding a comma, a double quote or a line break, doubling the quotes
// inside (RFC 4180). So `(message food "eat")` is saved as
// `"(message food ""eat"")"`, and a reader without quoting would keep both sets
// of quotes. Spehleon/lib's CSV::File is the plain reader: it keeps quotes as
// written, which its callers rely on (the animation pipeline's bridge tables
// mark a message step "LandComplete" with them), so quoted text is read here.
// A host reading CSV beside these tables uses ReadCells (tabular/cell_rows.h).

#include "tabular/cell_rows.h"

#include <optional>
#include <span>
#include <string>

namespace tabular::detail
{

// The reader behind ReadCells; cell_rows holds what it reads. Kept as its own
// name so every Tabular front end says csv_text::Read.
class csv_text : public cell_rows
{
public:
	// Every syntax problem is an Error in record.reading, at `path` (the section
	// that holds the text), the line and the column: a '"' inside an unquoted cell
	// (a spreadsheet never writes one) and text after a cell's closing quote end
	// that cell and the reading goes on to the next; an unterminated quote loses
	// the cells after it, so the entry says so and the reading stops. Nothing when
	// there was one. first_line is the source line text starts on, so a CSV body
	// inside a larger file reports lines the author can find.
	//
	// When record_lines is not empty, record i (blank and comment rows are not
	// records) starts on source line record_lines[i], and first_line is not read:
	// text compiled from a file names the lines the author wrote. The text has
	// as many records as lines (asserted), and a syntax problem names the line of
	// the record in progress.
	static std::optional<csv_text> Read(std::string_view text, uint32_t first_line,
		std::span<uint32_t const> record_lines, load_record& record, std::span<std::string const> path);
};

}

#endif // TABULAR_CSV_TEXT_H
