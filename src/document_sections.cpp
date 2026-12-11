#include "document_sections.h"

#include "Support/strings.h"

namespace tabular::detail
{

namespace
{

bool IsBlank(char c)
{
	return c == ' ' || c == '\t' || c == '\r';
}

bool IsScriptMarker(std::string_view row)
{
	constexpr std::string_view kMarker = "--- script ---";
	if (!row.starts_with(kMarker))
	{
		return false;
	}
	for (char const c : row.substr(kMarker.size()))
	{
		if (!IsBlank(c))
		{
			return false;
		}
	}
	return true;
}

// The offset of the first marker line in text from 'from' on, and its line; npos when none.
struct marker_at
{
	size_t   offset = std::string_view::npos;
	size_t   next   = std::string_view::npos;   // where the line after it starts
	uint32_t line   = 0;
};

marker_at FindScriptMarker(std::string_view text, size_t from, uint32_t line)
{
	while (from < text.size())
	{
		size_t const eol  = text.find('\n', from);
		size_t const end  = eol == std::string_view::npos ? text.size() : eol;
		size_t const next = eol == std::string_view::npos ? text.size() : eol + 1;
		if (IsScriptMarker(text.substr(from, end - from)))
		{
			return {from, next, line};
		}
		from = next;
		++line;
	}
	return {};
}

// Where a bracket line ends: the ']' that closes it, outside strings and '#' comments.
struct bracket_end
{
	size_t   close = std::string_view::npos;
	uint32_t line  = 0;   // the line the ']' is on
};

// What a bracket is called in an entry's path before it is parsed: the words after its '[' up to
// the first '(' or ']', as the file wrote them ("table t").
std::string BracketLabel(std::string_view text, size_t open)
{
	size_t end = open + 1;
	while (end < text.size() && text[end] != '(' && text[end] != ']' && text[end] != '#' && text[end] != '\n')
	{
		++end;
	}
	std::string_view label = text.substr(open + 1, end - open - 1);
	while (!label.empty() && (IsBlank(label.front())))
	{
		label.remove_prefix(1);
	}
	while (!label.empty() && IsBlank(label.back()))
	{
		label.remove_suffix(1);
	}
	return label.empty() ? std::string("bracket") : std::string(label);
}

constexpr char kResumes[] = "; the rest of the bracket cannot be read in step, so reading resumes at the next line that starts with '['";

// Nothing, with the fault recorded, when no ']' closes the bracket: a '(' or a string that never closes,
// or the file ending first (end.close is npos then).
std::optional<bracket_end> FindClose(std::string_view text, size_t open, uint32_t openLine, load_record& record,
	std::span<std::string const> path)
{
	bracket_end           end;
	std::vector<uint32_t> parens;   // the line each open '(' is on
	bool     inString    = false;
	uint32_t stringLine  = 0;
	bool     tokenStart  = true;    // a '#' only comments at a token's start, as the sexpr reader reads it
	uint32_t line        = openLine;
	for (size_t i = open + 1; i < text.size(); ++i)
	{
		char const c = text[i];
		if (c == '\n')
		{
			++line;
		}
		if (inString)
		{
			if (c == '\\')
			{
				++i;
				if (i < text.size() && text[i] == '\n')
				{
					++line;
				}
			}
			else if (c == '"')
			{
				inString   = false;
				tokenStart = true;
			}
			continue;
		}
		if (c == '#' && tokenStart)
		{
			while (i + 1 < text.size() && text[i + 1] != '\n')
			{
				++i;
			}
			continue;
		}
		tokenStart = IsBlank(c) || c == '\n' || c == '(' || c == ')';
		if (c == '"')
		{
			inString   = true;
			stringLine = line;
		}
		else if (c == '(')
		{
			parens.push_back(line);
		}
		else if (c == ')')
		{
			if (!parens.empty())
			{
				parens.pop_back();
			}
		}
		else if (c == ']')
		{
			if (!parens.empty())
			{
				PushEntry(record.reading, load_severity::Error, path, int(parens.back()), 0,
					cc(std::string("the '(' is never closed before the bracket's ']'"), kResumes));
				return std::nullopt;
			}
			end.close = i;
			end.line  = line;
			return end;
		}
	}
	if (inString)
	{
		PushEntry(record.reading, load_severity::Error, path, int(stringLine), 0,
			cc(std::string("the string is never closed"), kResumes));
		return std::nullopt;
	}
	return end;
}

// The cell reader's quoting rule (ReadCells): a '"' opens a quoted cell only at a cell's start, and
// inside one a doubled quote is a quote. Returns the quote state at the line's end;
// opened says a quote opened on this line and is the one still open, if any.
bool ScanCsvLine(std::string_view line, bool inQuote, bool& opened)
{
	opened = false;
	bool atCellStart = !inQuote;
	for (size_t i = 0; i < line.size(); ++i)
	{
		char const c = line[i];
		if (inQuote)
		{
			if (c == '"')
			{
				if (i + 1 < line.size() && line[i + 1] == '"')
				{
					++i;
				}
				else
				{
					inQuote = false;
				}
			}
		}
		else if (c == ',')
		{
			atCellStart = true;
		}
		else if (c == '"' && atCellStart)
		{
			inQuote     = true;
			opened      = true;
			atCellStart = false;
		}
		else if (!IsBlank(c))
		{
			atCellStart = false;
		}
	}
	return inQuote;
}

}

bool SplitSections(std::string_view text, load_record& record, std::vector<section>& sections,
	std::optional<script_cut>& script)
{
	bool ok = true;
	size_t   pos      = 0;
	uint32_t line     = 1;
	size_t   bodyFrom = 0;
	bool     inQuote  = false;
	uint32_t quoteLine = 0;
	// Whether the bracket just above produced a section, which the rows beneath belong to. After a
	// bracket that could not be read, its rows are skipped up to the next bracket line.
	bool     bodyOpen = false;
	bool     skipping = false;
	std::vector<std::string> openPath;   // the open section's bracket label, for an entry about its body
	if (text.starts_with("\xEF\xBB\xBF"))
	{
		pos      = 3;
		bodyFrom = 3;
	}

	// A mode change, not a nested format: the cut is made before any bracket is read, so a
	// quote or a bracket left open above the marker is a fault of the file's own part.
	script.reset();
	if (marker_at const marker = FindScriptMarker(text, pos, line); marker.offset != std::string_view::npos)
	{
		script = script_cut{text.substr(marker.next), marker.line + 1};
		for (marker_at again = FindScriptMarker(text, marker.next, marker.line + 1);
			again.offset != std::string_view::npos;
			again = FindScriptMarker(text, again.next, again.line + 1))
		{
			// The script ends at the first of them, so it is never blamed for the marker
			if (ok)
			{
				script->text = text.substr(marker.next, again.offset - marker.next);
			}
			PushEntry(record.reading, load_severity::Error, {}, int(again.line), 0,
				cc("a second '--- script ---' line; the first, on line ", marker.line,
					", began the file's only script section"));
			ok = false;
		}
		text = text.substr(0, marker.offset);
	}

	auto closeBody = [&](size_t end)
	{
		if (bodyOpen)
		{
			sections.back().body = text.substr(bodyFrom, end - bodyFrom);
		}
		bodyOpen = false;
	};

	while (pos < text.size())
	{
		size_t const eol = text.find('\n', pos);
		size_t const end = eol == std::string_view::npos ? text.size() : eol;
		std::string_view const row = text.substr(pos, end - pos);
		size_t const next = eol == std::string_view::npos ? text.size() : eol + 1;

		if ((skipping || !inQuote) && !row.empty() && row[0] == '[')
		{
			closeBody(pos);
			inQuote  = false;
			skipping = true;   // until the bracket reads
			std::vector<std::string> const path{BracketLabel(text, pos)};
			auto closed = FindClose(text, pos, line, record, path);
			if (!closed)
			{
				ok = false;
				// Past the bracket's own line: the next '[' line is where reading resumes.
				pos = next;
				++line;
				continue;
			}
			if (closed->close == std::string_view::npos)
			{
				PushEntry(record.reading, load_severity::Error, path, int(line), 0,
					"the '[' is never closed; a bracket runs to its ']', and no ']' follows");
				return false;
			}
			size_t const lineEnd = text.find('\n', closed->close);
			size_t const after   = lineEnd == std::string_view::npos ? text.size() : lineEnd;
			std::string_view rest = text.substr(closed->close + 1, after - closed->close - 1);
			while (!rest.empty() && IsBlank(rest.front()))
			{
				rest.remove_prefix(1);
			}
			uint32_t const bracketLine = line;
			size_t const   bracketAt   = pos;
			line     = closed->line + 1;
			pos      = lineEnd == std::string_view::npos ? text.size() : lineEnd + 1;
			bodyFrom = pos;
			if (!rest.empty() && rest.front() != '#')
			{
				PushEntry(record.reading, load_severity::Error, path, int(closed->line), 0,
					"text after the bracket's ']'; only a # comment may follow it");
				ok = false;
				continue;
			}
			auto header = ParseItems(text.substr(bracketAt + 1, closed->close - bracketAt - 1), bracketLine, record.reading, path);
			if (!header)
			{
				ok = false;
				continue;
			}
			if (header->items.empty())
			{
				PushEntry(record.reading, load_severity::Error, path, int(bracketLine), 0, "the bracket is empty");
				ok = false;
				continue;
			}
			section made;
			made.header    = std::move(*header);
			made.body_line = closed->line + 1;
			sections.push_back(std::move(made));
			openPath = path;
			bodyOpen = true;
			skipping = false;
			continue;
		}

		if (skipping)
		{
			pos = next;
			++line;
			continue;
		}
		if (!inQuote)
		{
			size_t first = 0;
			while (first < row.size() && IsBlank(row[first]))
			{
				++first;
			}
			bool const skippable = first == row.size() || row[first] == '#';
			if (!skippable && !bodyOpen)
			{
				PushEntry(record.reading, load_severity::Error, {}, int(line), 0,
					"rows before any bracket line; a file starts with a [table], [grid] or [machine]");
				ok       = false;
				skipping = true;
				pos      = next;
				++line;
				continue;
			}
			if (skippable)
			{
				pos = next;
				++line;
				continue;
			}
		}
		bool opened = false;
		inQuote     = ScanCsvLine(row, inQuote, opened);
		if (opened)
		{
			quoteLine = line;
		}
		pos = next;
		++line;
	}
	if (inQuote && bodyOpen)
	{
		// The section is dropped: its body cannot be read, and reading it would say so a second time.
		PushEntry(record.reading, load_severity::Error, openPath, int(quoteLine), 0,
			"a quoted cell is never closed; the file ends inside it");
		sections.pop_back();
		return false;
	}
	closeBody(text.size());
	return ok;
}

}
