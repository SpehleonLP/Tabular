#include "document_header.h"

#include "Support/strings.h"

namespace tabular::detail
{

namespace
{

// In column_type's order: the index is the enumerator.
constexpr std::string_view kTypeNames[] = {"hash", "flags", "int", "double", "condition", "command", "vec2", "string",
	"band"};

bool IsSpace(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// What ends a name or a type: the grammar's punctuation, or a space.
bool EndsWord(char c)
{
	return IsSpace(c) || c == '?' || c == ':' || c == '=' || c == '>' || c == '^';
}

std::string_view Trim(std::string_view text)
{
	while (!text.empty() && IsSpace(text.front()))
	{
		text.remove_prefix(1);
	}
	while (!text.empty() && IsSpace(text.back()))
	{
		text.remove_suffix(1);
	}
	return text;
}

std::string_view TakeWord(std::string_view& rest)
{
	size_t end = 0;
	while (end < rest.size() && !EndsWord(rest[end]))
	{
		++end;
	}
	std::string_view const word = rest.substr(0, end);
	rest.remove_prefix(end);
	return word;
}

void SkipSpace(std::string_view& rest)
{
	while (!rest.empty() && IsSpace(rest.front()))
	{
		rest.remove_prefix(1);
	}
}

constexpr char const* kGrammar = "; a header cell is [>|^] name [?] [: type] [= default]";

std::nullopt_t Malformed(std::string_view cell, std::string_view what, std::string& why)
{
	why = cc(std::string("header cell '"), cell, "' ", what, kGrammar);
	return std::nullopt;
}

}

std::optional<column_type> TypeNamed(std::string_view name)
{
	for (size_t t = 0; t < std::size(kTypeNames); ++t)
	{
		if (name == kTypeNames[t])
		{
			return static_cast<column_type>(t);
		}
	}
	return std::nullopt;
}

std::optional<header_cell> ParseHeaderCell(std::string_view cell, std::string& why)
{
	header_cell out;
	out.text = Trim(cell);
	if (out.text.empty())
	{
		why = cc(std::string("an empty header cell names no column"), kGrammar);
		return std::nullopt;
	}
	std::string_view rest = out.text;
	if (rest.front() == '>' || rest.front() == '^')
	{
		out.what = rest.front() == '>' ? header_cell::mark::Key : header_cell::mark::Edge;
		rest.remove_prefix(1);
	}
	out.name = TakeWord(rest);
	if (out.name.empty())
	{
		return Malformed(out.text, "has no name", why);
	}
	if (!rest.empty() && rest.front() == '?')
	{
		if (out.what != header_cell::mark::Key)
		{
			return Malformed(out.text, "has '?', which only a key ('>name?') takes", why);
		}
		out.fallthrough = true;
		rest.remove_prefix(1);
	}
	SkipSpace(rest);
	if (!rest.empty() && rest.front() == ':')
	{
		rest.remove_prefix(1);
		SkipSpace(rest);
		std::string_view const type = TakeWord(rest);
		if (type.empty())
		{
			return Malformed(out.text, "has ':' and no type after it", why);
		}
		out.type = TypeNamed(type);
		if (!out.type)
		{
			out.unknown_type = type;
		}
		SkipSpace(rest);
	}
	if (!rest.empty() && rest.front() == '=')
	{
		if (out.what == header_cell::mark::Key)
		{
			return Malformed(out.text, "gives a key a default; a key's cell is what the row is for", why);
		}
		rest.remove_prefix(1);
		std::string_view const fallback = Trim(rest);
		if (fallback.empty())
		{
			return Malformed(out.text, "has '=' and no default after it", why);
		}
		if (fallback.find('=') != std::string_view::npos)
		{
			return Malformed(out.text, "has a second '='", why);
		}
		out.fallback = fallback;
		rest         = {};
	}
	if (!rest.empty())
	{
		return Malformed(out.text, "has '" + std::string(rest) + "' after its name, type and default", why);
	}
	return out;
}

std::optional<column_type> TypeOfCell(header_cell const& cell, std::string& why)
{
	if (!cell.unknown_type.empty())
	{
		Malformed(cell.text, "has the unknown type '" + std::string(cell.unknown_type) +
			"'; a type is hash, flags, int, double, condition, command, vec2, string or band", why);
		return std::nullopt;
	}
	struct known
	{
		std::string_view name;
		column_type      type;
	};
	constexpr known kKnown[] = {
		{"when", column_type::Condition}, {"weight", column_type::Double}, {"command", column_type::Command}};
	for (known const& k : kKnown)
	{
		if (cell.name != k.name)
		{
			continue;
		}
		if (cell.type && *cell.type != k.type)
		{
			why = cc(std::string("header cell '"), cell.text, "': a column named '", k.name, "' is a ",
				kTypeNames[static_cast<size_t>(k.type)]);
			return std::nullopt;
		}
		return k.type;
	}
	if (cell.what == header_cell::mark::Edge)
	{
		if (cell.type && *cell.type != column_type::Band)
		{
			why = cc(std::string("header cell '"), cell.text, "': an edge ('^') is a band");
			return std::nullopt;
		}
		return column_type::Band;
	}
	return cell.type.value_or(column_type::Hash);
}

}
