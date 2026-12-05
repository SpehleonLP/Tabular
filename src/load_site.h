#ifndef TABULAR_LOAD_SITE_H
#define TABULAR_LOAD_SITE_H

// How a problem in a load is placed: where a reader or a check stands in the caller's load_record and
// the three ways it records what it finds there (site), and, for rows brought without a source line
// (an Insert, an API load), how the store names them (fresh_row_names). Not a public header.

#include "Support/load_record.h"
#include "Support/strings.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tabular::detail
{

// Where a reader stands: the record it fills, and the path its entries start with, which is
// the bracket as the file wrote it ("table t", "machine m") and then what the reader is inside
// (a column, an input, a clause).
class site
{
public:
	site(load_record& record, std::string_view section) : _record(&record), _path{std::string(section)} {}

	site Under(std::string_view segment) const
	{
		site inner = *this;
		inner._path.emplace_back(segment);
		return inner;
	}

	load_record&                 record() const { return *_record; }
	std::span<std::string const> path() const { return _path; }

private:
	load_record*             _record;
	std::vector<std::string> _path;
};

// Records an Error whose text is the message, in record.reading (the bytes are not a document:
// a bracket, an s-expression, a header cell, a command list) or, from Refuse, in
// record.validation (the document does not fit: a declaration, a name, a table or machine).
// Both answer nothing, for a reader that returns an optional; Fail answers false.
template<typename... Args>
std::nullopt_t Unreadable(site const& at, uint32_t line, Args const&... message)
{
	PushEntry(at.record().reading, load_severity::Error, at.path(), int(line), 0, cc(std::string(), message...));
	return std::nullopt;
}

template<typename... Args>
std::nullopt_t Refuse(site const& at, uint32_t line, Args const&... message)
{
	PushEntry(at.record().validation, load_severity::Error, at.path(), int(line), 0, cc(std::string(), message...));
	return std::nullopt;
}

template<typename... Args>
bool Fail(site const& at, uint32_t line, Args const&... message)
{
	Refuse(at, line, message...);
	return false;
}

}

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

#endif // TABULAR_LOAD_SITE_H
