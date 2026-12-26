#ifndef TABULAR_TEST_RECORD_MATCHERS_H
#define TABULAR_TEST_RECORD_MATCHERS_H

// What a test asks of a load_record: the entries, not the text a formatter makes of them.

#include <gtest/gtest.h>
#include "Support/load_record.h"
#include "tabular/document.h"
#include "tabular/instance.h"
#include "tabular/machine.h"
#include "tabular/relation.h"
#include "tabular/rows_csv.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace tabular_test
{

// A record's section by name: "reading" or "validation", nothing else.
inline std::vector<load_entry> const& Section(load_record const& record, std::string_view section)
{
	if (section != "reading" && section != "validation")
	{
		ADD_FAILURE() << "a load_record has the sections \"reading\" and \"validation\", not \"" << section << "\"";
	}
	return section == "reading" ? record.reading : record.validation;
}

// An Error in section ("reading" or "validation") whose text contains `contains`.
inline bool HasError(load_record const& record, std::string_view section, std::string_view contains)
{
	for (load_entry const& entry : Section(record, section))
	{
		if (entry.severity == load_severity::Error && entry.text.find(contains) != std::string::npos)
		{
			return true;
		}
	}
	return false;
}

// An Error in either section whose text contains `contains`.
inline bool HasText(load_record const& record, std::string_view contains)
{
	return HasError(record, "reading", contains) || HasError(record, "validation", contains);
}

// An Error in either section at `line` (1-based).
inline bool HasEntryAtLine(load_record const& record, uint32_t line)
{
	for (std::vector<load_entry> const* section : {&record.reading, &record.validation})
	{
		for (load_entry const& entry : *section)
		{
			if (entry.severity == load_severity::Error && entry.line == line)
			{
				return true;
			}
		}
	}
	return false;
}

// The same, at `line` (1-based).
inline bool HasErrorAtLine(load_record const& record, std::string_view section, std::string_view contains, uint32_t line)
{
	for (load_entry const& entry : Section(record, section))
	{
		if (entry.severity == load_severity::Error && entry.line == line && entry.text.find(contains) != std::string::npos)
		{
			return true;
		}
	}
	return false;
}

// The same, with `segment` among the entry's path segments ("table t", "[3]", a column's name).
inline bool HasErrorAtSegment(load_record const& record, std::string_view section, std::string_view contains,
	std::string_view segment)
{
	for (load_entry const& entry : Section(record, section))
	{
		if (entry.severity != load_severity::Error || entry.text.find(contains) == std::string::npos)
		{
			continue;
		}
		for (std::string const& part : entry.path)
		{
			if (part == segment)
			{
				return true;
			}
		}
	}
	return false;
}

// One Error in section (and with `segment` among its path segments, when one is named) whose text
// holds every one of `words`: the words are asked of a single entry, never of the record as a whole.
inline bool HasErrorWith(load_record const& record, std::string_view section,
	std::initializer_list<std::string_view> words, std::string_view segment = {})
{
	for (load_entry const& entry : Section(record, section))
	{
		if (entry.severity != load_severity::Error)
		{
			continue;
		}
		bool all = true;
		for (std::string_view word : words)
		{
			all = all && entry.text.find(word) != std::string::npos;
		}
		if (!all)
		{
			continue;
		}
		if (segment.empty())
		{
			return true;
		}
		for (std::string const& part : entry.path)
		{
			if (part == segment)
			{
				return true;
			}
		}
	}
	return false;
}

// The same, and the entry is at `line` (1-based): position, section and words of one entry.
inline bool HasErrorWithAtLine(load_record const& record, std::string_view section,
	std::initializer_list<std::string_view> words, uint32_t line, std::string_view segment = {})
{
	for (load_entry const& entry : Section(record, section))
	{
		if (entry.severity != load_severity::Error || entry.line != line)
		{
			continue;
		}
		bool all = true;
		for (std::string_view word : words)
		{
			all = all && entry.text.find(word) != std::string::npos;
		}
		if (!all)
		{
			continue;
		}
		if (segment.empty())
		{
			return true;
		}
		for (std::string const& part : entry.path)
		{
			if (part == segment)
			{
				return true;
			}
		}
	}
	return false;
}

// What a build or a load answered, kept with the record it filled: a test asks
// has_value() whether it was accepted and HasError() what the entries say.
template<typename T>
struct outcome
{
	std::optional<T> value;
	load_record      record;

	bool has_value() const { return value.has_value(); }
	explicit operator bool() const { return value.has_value(); }
	T&       operator*() { return *value; }
	T const& operator*() const { return *value; }
	T*       operator->() { return &*value; }
	T const* operator->() const { return &*value; }
	// The entries as the loader's caller would print them, for a failure message.
	std::string text() const { return FormatLoadRecord(record); }
};

using load_outcome = outcome<std::monostate>;

// "(accepted)" or the entries printed, for a test that compares the whole answer.
template<typename T>
std::string RefusalOf(outcome<T> const& answer)
{
	return answer ? std::string("(accepted)") : answer.text();
}

inline outcome<tabular::schema> BuildSchema(std::span<tabular::create_table const> tables)
{
	outcome<tabular::schema> out;
	out.value = tabular::BuildSchema(tables, out.record);
	return out;
}

inline load_outcome LoadRows(tabular::relation_store& store, tabular::load_rows const& command)
{
	load_outcome out;
	if (store.Load(command, out.record))
	{
		out.value = std::monostate{};
	}
	return out;
}

inline load_outcome LoadGrid(tabular::relation_store& store, tabular::load_grid const& command)
{
	load_outcome out;
	if (store.LoadGrid(command, out.record))
	{
		out.value = std::monostate{};
	}
	return out;
}

inline load_outcome LoadCsv(tabular::relation_store& store, tabular::csv_rows const& command)
{
	load_outcome out;
	if (tabular::LoadCsv(store, command, out.record))
	{
		out.value = std::monostate{};
	}
	return out;
}

inline load_outcome LoadCells(tabular::relation_store& store, tabular::csv_rows const& command, tabular::cell_rows const& cells)
{
	load_outcome out;
	if (tabular::LoadCells(store, command, cells, out.record))
	{
		out.value = std::monostate{};
	}
	return out;
}

// text's rows, each moved to the source line lines[row]: what a host that compiled its rows from a
// file hands the loader.
inline tabular::cell_rows CellsOnLines(std::string_view text, std::span<uint32_t const> lines)
{
	load_record read;
	auto const  cells = tabular::ReadCells(text, 1, read);
	assert(cells && cells->rows() == lines.size());
	tabular::cell_rows::builder out;
	for (size_t r = 0; r < cells->rows(); ++r)
	{
		out.BeginRow(lines[r]);
		for (size_t c = 0; c < cells->width(r); ++c)
		{
			out.Append(cells->cell(c, r));
			out.EndCell();
		}
		out.EndRow(true);
	}
	return std::move(out).Take();
}

inline load_outcome LoadGridCsv(tabular::relation_store& store, tabular::csv_grid const& command)
{
	load_outcome out;
	if (tabular::LoadGridCsv(store, command, out.record))
	{
		out.value = std::monostate{};
	}
	return out;
}

// ReadDocument and ReadSchema with the label a test names its source by as the record's `where`,
// so a failure message prints it.
inline outcome<tabular::schema_document> ReadDocument(std::string_view text, std::string_view label,
	std::span<std::string_view const> host_heads = {})
{
	outcome<tabular::schema_document> out;
	out.record.where = std::string(label);
	out.value        = tabular::ReadDocument(text, out.record, host_heads);
	return out;
}

inline outcome<tabular::schema> ReadSchema(std::string_view text, std::string_view label)
{
	outcome<tabular::schema> out;
	out.record.where = std::string(label);
	out.value        = tabular::ReadSchema(text, out.record);
	return out;
}

using condition_factory = std::function<std::optional<tabular::closure>(std::string_view text, std::string& why)>;

inline load_outcome LoadDocumentRows(tabular::relation_store& store, tabular::schema_document const& document,
	uint64_t owner, condition_factory const& condition, std::span<tabular::column_flags const> flags = {})
{
	load_outcome out;
	if (tabular::LoadDocumentRows(store, document, owner, condition, out.record, flags))
	{
		out.value = std::monostate{};
	}
	return out;
}

// CheckMachine, Prepare and Bind with the record they fill kept beside the answer.
inline load_outcome CheckMachine(tabular::create_machine const& definition, tabular::schema const& tables)
{
	load_outcome out;
	if (tabular::CheckMachine(definition, tables, out.record))
	{
		out.value = std::monostate{};
	}
	return out;
}

inline outcome<counted_ptr<tabular::Machine const>> Prepare(tabular::create_machine const& definition,
	tabular::relation_store const& store, std::vector<tabular::run_note>* report = nullptr)
{
	outcome<counted_ptr<tabular::Machine const>> out;
	if (auto machine = tabular::Prepare(definition, store, report, out.record))
	{
		out.value = std::move(machine);
	}
	return out;
}

inline outcome<counted_ptr<tabular::Binding const>> Bind(counted_ptr<tabular::Machine const> const& machine,
	tabular::host_binding&& host)
{
	outcome<counted_ptr<tabular::Binding const>> out;
	if (auto binding = tabular::Bind(machine, std::move(host), out.record))
	{
		out.value = std::move(binding);
	}
	return out;
}

inline size_t ErrorCount(load_record const& record, std::string_view section)
{
	size_t count = 0;
	for (load_entry const& entry : Section(record, section))
	{
		count += entry.severity == load_severity::Error ? 1 : 0;
	}
	return count;
}

}

#endif // TABULAR_TEST_RECORD_MATCHERS_H
