#ifndef TABULAR_DOCUMENT_SECTIONS_H
#define TABULAR_DOCUMENT_SECTIONS_H

// A .tabular file cut into its bracket lines and the CSV text under each. Not a
// public header.

#include "sexpr.h"

namespace tabular::detail
{

struct section
{
	sexpr            header;       // the bracket, parsed as a list: `[table t ...]` reads as `(table t ...)`
	std::string_view body;         // the CSV text up to the next bracket line; may be empty
	uint32_t         body_line = 0;
};

// A bracket line starts with '[' at column 0, outside an open CSV quote (a quoted
// cell may span lines, and a continuation line may start with '['). It ends at
// the ']' that closes it, outside strings and '#' comments (a ']' reached with a '(' still
// open is a fault), and may span lines;
// only a '#' comment may follow that ']' on its line. Before the first bracket
// only blank and '#' lines may appear. The head word is not checked here.
// Every sexpr and body views into text.
//
// A fault is an Error in record.reading on the line it is found, at the bracket's
// words as written ("table t") as its path. A bracket that cannot be read adds no
// section, and the lines beneath it are skipped to the next line starting with '[';
// every other bracket is still read.
// Fills sections with what read; answers false when any bracket or body could not be read.
bool SplitSections(std::string_view text, load_record& record, std::vector<section>& sections);

}

#endif // TABULAR_DOCUMENT_SECTIONS_H
