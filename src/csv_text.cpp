#include "tabular/cell_rows.h"
#include "Support/load_record.h"

#include <algorithm>
#include <cassert>

namespace tabular
{

namespace
{

bool IsBlank(char c)
{
	return c == ' ' || c == '\t' || c == '\r';
}

std::string_view Trim(std::string_view text)
{
	while (!text.empty() && IsBlank(text.front()))
	{
		text.remove_prefix(1);
	}
	while (!text.empty() && IsBlank(text.back()))
	{
		text.remove_suffix(1);
	}
	return text;
}

}

std::optional<cell_rows> ReadCells(std::string_view text, uint32_t first_line, load_record& record,
	std::span<std::string const> path)
{
	// A BOM is the editor's, not the first column's name. Unicode is left as
	// written: a Hash column must hash the bytes a script literal hashes.
	if (text.starts_with("\xEF\xBB\xBF"))
	{
		text.remove_prefix(3);
	}

	cell_rows::builder out(text.size());
	size_t   pos       = 0;
	size_t   lineStart = 0;   // where the line `line` begins in text, for a problem's column
	uint32_t line      = first_line;
	bool     whole     = true;
	// A problem at text[at], whose line starts at atLine.
	auto problem = [&](uint32_t where, size_t atLine, size_t at, char const* what)
	{
		whole = false;
		PushEntry(record.reading, load_severity::Error, path, static_cast<int>(where), static_cast<int>(at - atLine + 1), std::string(what));
	};
	while (pos < text.size())
	{
		uint32_t const rowLine  = line;
		out.BeginRow(rowLine);
		bool           comment  = false;
		bool           rowEnded = false;
		size_t         cellIndex = 0;
		while (!rowEnded)
		{
			while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t'))
			{
				++pos;
			}
			// A row is a comment when its first unquoted character is '#', so
			// a quoted "#3" is a cell and a spreadsheet's "# note,,," a comment.
			if (cellIndex == 0 && pos < text.size() && text[pos] == '#')
			{
				comment = true;
			}
			if (!comment && pos < text.size() && text[pos] == '"')
			{
				uint32_t const opened      = line;
				size_t const   openedAt    = pos;
				size_t const   openedStart = lineStart;
				++pos;
				for (;;)
				{
					if (pos >= text.size())
					{
						// The reader cannot tell where the cells after the lost quote begin.
						problem(opened, openedStart, openedAt, "a quoted cell is never closed; the text after its opening quote cannot be read in step, so nothing after it is read");
						return std::nullopt;
					}
					char const c = text[pos++];
					if (c == '"')
					{
						if (pos < text.size() && text[pos] == '"')
						{
							out.Append('"');
							++pos;
							continue;
						}
						break;
					}
					if (c == '\n')
					{
						++line;
						lineStart = pos;
					}
					out.Append(c);
				}
				while (pos < text.size() && IsBlank(text[pos]))
				{
					++pos;
				}
				if (pos < text.size() && text[pos] != ',' && text[pos] != '\n')
				{
					problem(line, lineStart, pos, "text follows the closing quote of a cell; a quote inside a quoted cell is written twice");
					// The cell ends at the next separator, so the cells after it are still read in step.
					while (pos < text.size() && text[pos] != ',' && text[pos] != '\n')
					{
						++pos;
					}
				}
			}
			else
			{
				size_t end = pos;
				while (end < text.size() && text[end] != '\n' && (comment || text[end] != ','))
				{
					++end;
				}
				std::string_view const raw = Trim(text.substr(pos, end - pos));
				if (!comment && raw.find('"') != std::string_view::npos)
				{
					problem(line, lineStart, static_cast<size_t>(raw.data() - text.data()) + raw.find('"'),
						"a cell that is not quoted holds '\"'; a cell holding quotes is quoted whole, each quote inside written twice");
				}
				pos = end;
				out.Append(raw);
			}
			out.EndCell();
			++cellIndex;
			if (pos < text.size() && text[pos] == ',')
			{
				++pos;
				continue;
			}
			// The end of the line, or of the text.
			if (pos < text.size())
			{
				++pos;
				++line;
				lineStart = pos;
			}
			rowEnded = true;
		}
		// A comment row, and a blank one (a spreadsheet writes an empty row as
		// its separators), are not rows.
		out.EndRow(!comment && out.RowHasText());
	}
	if (!whole)
	{
		return std::nullopt;
	}
	return std::move(out).Take();
}

cell_rows::builder::builder(size_t text_capacity)
{
	_out._text.reserve(text_capacity);
}

void cell_rows::builder::BeginRow(uint32_t line)
{
	assert(!_open);
	_open      = true;
	_rowLine   = line;
	_rowCells  = _out._cells.size();
	_rowText   = _out._text.size();
	_cellStart = _rowText;
	_anyText   = false;
}

void cell_rows::builder::Append(char c)
{
	_out._text.push_back(c);
}

void cell_rows::builder::Append(std::string_view text)
{
	_out._text.append(text);
}

void cell_rows::builder::EndCell()
{
	assert(_open);
	cell_span const span{static_cast<uint32_t>(_cellStart), static_cast<uint32_t>(_out._text.size() - _cellStart)};
	_anyText   = _anyText || span.size > 0;
	_cellStart = _out._text.size();
	_out._cells.push_back(span);
}

void cell_rows::builder::EndRow(bool keep)
{
	assert(_open);
	_open = false;
	if (!keep)
	{
		_out._text.resize(_rowText);
		_out._cells.resize(_rowCells);
		return;
	}
	_out._rows.push_back(row_span{static_cast<uint32_t>(_rowCells), static_cast<uint32_t>(_out._cells.size() - _rowCells), _rowLine});
}

cell_rows cell_rows::builder::Take() &&
{
	assert(!_open);
	return std::move(_out);
}

size_t cell_rows::used_width(size_t row) const
{
	size_t width = _rows[row].count;
	while (width > 0 && _cells[_rows[row].first + width - 1].size == 0)
	{
		--width;
	}
	return width;
}

std::string_view cell_rows::cell(size_t column, size_t row) const
{
	if (row >= _rows.size() || column >= _rows[row].count)
	{
		return {};
	}
	cell_span const& span = _cells[_rows[row].first + column];
	return std::string_view(_text).substr(span.offset, span.size);
}

}
