#ifndef TABULAR_CSV_CELLS_H
#define TABULAR_CSV_CELLS_H

// Cell readers shared by the CSV front ends. Not a public header.

#include "load_site.h"
#include "tabular/rows_csv.h"

#include <charconv>
#include <cmath>
#include <optional>
#include <span>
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
	if (r.ec != std::errc() || r.ptr != end)
	{
		return false;
	}
	if constexpr (std::is_floating_point_v<T>)
	{
		// from_chars reads "nan" and "inf"; nothing downstream is defined for them.
		return std::isfinite(out);
	}
	return true;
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
// its caller asks this instead of ReadCell and keeps the text. False, with
// what is wrong in why, when the cell is blank.
bool RequirePresent(column_def const& column, std::string_view text, std::string& why);

// A cell of column's type, refusing a blank one through RequirePresent. A command
// or string column holds no value, so it is refused here too. Nothing, with what
// is wrong in why, when the text is not a cell of the type. A flags cell may also be
// written with flags' names (flag_name).
std::optional<cell> ReadCell(column_def const& column, std::string_view text, std::string& why,
	std::span<flag_name const> flags = {});

// The names command gives column's cells; empty when it gives none.
std::span<flag_name const> FlagNames(csv_rows const& command, uint32_t column);

// Every text one CSV load hashed, in any column, so two names with one hash,
// or a name hashing to 0, are refused: a script looking either name up would
// get the other, or a "no hash".
class hash_names
{
public:
	// False, with what is wrong in why, when the text may not have this hash.
	bool Note(std::string_view text, int64_t hash, uint32_t line, std::string& why);

private:
	std::unordered_map<int64_t, std::pair<std::string, uint32_t>> _seen;
};

// ReadCell, recording a hash cell's text in names.
std::optional<cell> ReadCell(column_def const& column, std::string_view text, hash_names& names, uint32_t line,
	std::string& why, std::span<flag_name const> flags = {});

// A cell of def's column as ReadCell reads it, except that a blank cell in a
// fall-through key is the blank, hash 0: the one blank a value column takes
// and the one place a hash may be 0. Any text there is a value, and hashing
// to 0 is refused for it as for every name.
std::optional<cell> ReadCell(table_def const& def, uint32_t column, std::string_view text, hash_names& names,
	uint32_t line, std::string& why, std::span<flag_name const> flags = {});

// Where a cell's problem sits: under its column's name, or at the table itself for a row or a key.
inline site InColumn(site const& at, std::string_view column)
{
	return column.empty() ? at : at.Under(column);
}

// Whether row `row` has the cells the header names: at least `declared`, and no more than
// `header` unless `open` (a suffix column takes the rest). A spreadsheet pads every row to its
// widest with empty cells, so trailing empties say nothing. Records the refusal at `at` when not.
bool RowHasHeaderCells(site const& at, cell_rows const& file, size_t row, size_t header, size_t declared,
	bool open);

// A command column's cell as the one list the store keeps; nothing, with what is wrong in why,
// when the cell is blank or not a command list.
std::optional<std::string> ReadCommandCell(column_def const& column, std::string_view text, std::string& why);

// The pivoted front end of LoadCsv (the table has a pivot).
bool LoadPivotedCells(relation_store& store, csv_rows const& command, cell_rows const& file, load_record& record);

}

#endif // TABULAR_CSV_CELLS_H
