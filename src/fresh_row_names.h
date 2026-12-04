#ifndef TABULAR_FRESH_ROW_NAMES_H
#define TABULAR_FRESH_ROW_NAMES_H

// How a refusal names the rows a change brought. Not a public header.

#include "Support/load_record.h"
#include "Support/strings.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tabular
{

// A front end that read the rows from a file hands the source line of each
// (`lines`, one per row of the load): an entry about a row then sits at that
// line, and a partner row is named by its line in a text. With no lines a row is
// named by its index in the load: the entry's second path segment, and
// "<noun> <index>" in a text.
struct fresh_row_names
{
	std::string_view          noun;    // one fresh row, for messages: "loaded row"
	std::span<uint32_t const> lines;   // empty, or one source line per fresh row

	std::string Number(size_t row) const
	{
		return std::to_string(lines.empty() ? row : lines[row]);
	}
	// "loaded row 3", or "line 12".
	std::string Name(size_t row) const
	{
		return lines.empty() ? cc(std::string(noun), " ", row) : cc(std::string("line "), lines[row]);
	}
	// What a list of rows is called: "loaded row" or "loaded rows", "line" or "lines".
	std::string Noun(bool one) const
	{
		return lines.empty() ? cc(std::string(noun), one ? "" : "s") : std::string(one ? "line" : "lines");
	}

	// An Error about fresh row `row` (SIZE_MAX: the table itself), at column
	// `column` when it is not empty.
	void Push(std::vector<load_entry>& errors, std::string const& section, size_t row, std::string_view column,
		std::string&& text) const
	{
		std::vector<std::string> path{section};
		int                      line = 0;
		if (row != SIZE_MAX)
		{
			if (lines.empty())
			{
				path.push_back(IndexSegment(row));
			}
			else
			{
				line = static_cast<int>(lines[row]);
			}
		}
		if (!column.empty())
		{
			path.emplace_back(column);
		}
		PushEntry(errors, load_severity::Error, path, line, 0, std::move(text));
	}
};

}

#endif // TABULAR_FRESH_ROW_NAMES_H
