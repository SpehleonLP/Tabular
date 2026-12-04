#ifndef TABULAR_LOAD_ENTRIES_H
#define TABULAR_LOAD_ENTRIES_H

// How the store's validation entries name their place, and the join of their
// texts for a caller that still answers an ErrorContext. Not a public header.

#include "fresh_row_names.h"
#include "tabular/relation.h"

#include <span>
#include <string>

namespace tabular
{

// The first segment of an entry's path for a table, as the file writes it.
inline std::string SectionSegment(table_def const& def)
{
	return cc(std::string(def.is_grid ? "grid " : "table "), def.name);
}

// The same for a table as the document declares it.
inline std::string SectionSegment(create_table const& declared)
{
	return cc(std::string(declared.grid ? "grid " : "table "), declared.name);
}

// Every entry's text on one line, "; " between them.
inline ErrorContext EntriesError(std::span<load_entry const> entries)
{
	std::string text;
	for (load_entry const& entry : entries)
	{
		text += text.empty() ? "" : "; ";
		text += entry.text;
	}
	return ErrorContext(ErrorCode::InvalidArgument, text);
}

}

#endif // TABULAR_LOAD_ENTRIES_H
