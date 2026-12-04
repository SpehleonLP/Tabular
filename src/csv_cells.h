#ifndef TABULAR_CSV_CELLS_H
#define TABULAR_CSV_CELLS_H

// Cell readers shared by the CSV front ends. Not a public header.

#include "load_entries.h"
#include "tabular/rows_csv.h"

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace tabular::detail
{

// The whole of text as T, or nothing: "12abc" is not 12.
template<typename T>
bool ParseWhole(std::string_view text, T& out, int base = 10)
{
	char const* end = text.data() + text.size();
	std::from_chars_result r;
	if constexpr (std::is_floating_point_v<T>)
	{
		r = std::from_chars(text.data(), end, out);
	}
	else
	{
		r = std::from_chars(text.data(), end, out, base);
	}
	return r.ec == std::errc() && r.ptr == end;
}

// The two floats of `a..b`, the whole text. Three dots in a row would let
// "1...2" read as 1 and .2; which pair separates is ambiguous, so it is
// refused rather than guessed.
bool ParseRange(std::string_view text, float& start, float& end);

// The one rule for an empty cell, whatever the column's type: it is refused.
// Exceptions are the callers' own: a condition column's blank cell is "no
// condition", a pivoted table's blank cell is no row, and a fall-through
// key's blank cell is the blank run's (see the table_def ReadCell); all are accepted
// before asking. A command or string column holds text and no cell value, so
// its caller asks this instead of ReadCell and keeps the text.
tl::expected<void, ErrorContext> RefuseBlank(column_def const& column, std::string_view text);

// A cell of column's type, refusing a blank one through RefuseBlank. A command
// or string column holds no value, so it is refused here too.
tl::expected<cell, ErrorContext> ReadCell(column_def const& column, std::string_view text);

// Every text one CSV load hashed, in any column, so two names with one hash,
// or a name hashing to 0, are refused: a script looking either name up would
// get the other, or a "no hash".
class hash_names
{
public:
	tl::expected<void, ErrorContext> Note(std::string_view text, int64_t hash, uint32_t line);

private:
	std::unordered_map<int64_t, std::pair<std::string, uint32_t>> _seen;
};

// ReadCell, recording a hash cell's text in names.
tl::expected<cell, ErrorContext> ReadCell(column_def const& column, std::string_view text, hash_names& names,
	uint32_t line);

// A cell of def's column as ReadCell reads it, except that a blank cell in a
// fall-through key is the blank, hash 0: the one blank a value column takes
// and the one place a hash may be 0. Any text there is a value, and hashing
// to 0 is refused for it as for every name.
tl::expected<cell, ErrorContext> ReadCell(table_def const& def, uint32_t column, std::string_view text,
	hash_names& names, uint32_t line);

// The row a refused load's entry or its text names after marker (kCoveredBy,
// kSameKeyAs), or SIZE_MAX when it names none.
inline size_t RowAfter(std::string const& text, char const* marker)
{
	size_t const at = text.rfind(marker);
	return at == std::string::npos ? SIZE_MAX : std::strtoull(text.c_str() + at + std::strlen(marker), nullptr, 10);
}

// A refused Load, told in the file's terms: each entry's text after the label
// and line of the row it names (the path's second segment), the rows it names
// in its text as the lines lineOf(row) gives them, and the label alone when it
// names none. The rows and pivoted front ends both map Load's row indexes back
// this way.
template<typename LineOf>
ErrorContext LocateRefusal(load_record const& record, size_t count, std::string_view label, LineOf const& lineOf)
{
	std::string text;
	for (load_entry const& entry : record.validation)
	{
		std::string what = entry.text;
		for (char const* marker : {kCoveredBy, kSameKeyAs})
		{
			size_t const other = RowAfter(what, marker);
			if (other < count)
			{
				what = cc(what.substr(0, what.rfind(marker)), std::string(marker).replace(std::string(marker).rfind("row"), 3, "line"), lineOf(other));
			}
		}
		std::string where(label);
		if (entry.path.size() > 1 && entry.path[1].size() > 2 && entry.path[1].front() == '[')
		{
			size_t const row = std::strtoull(entry.path[1].c_str() + 1, nullptr, 10);
			if (row < count)
			{
				where = cc(where, ":", lineOf(row));
			}
		}
		text = cc(text, text.empty() ? "" : "; ", where, ": ", what);
	}
	return ErrorContext(ErrorCode::InvalidArgument, text);
}

tl::expected<void, ErrorContext> LoadPivotedCsv(relation_store& store, csv_rows const& command);

}

#endif // TABULAR_CSV_CELLS_H
