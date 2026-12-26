#include "tabular/document.h"
#include "document_internal.h"
#include "tabular/rows_csv.h"

#include <algorithm>

namespace tabular
{

schema_document::schema_document() = default;
schema_document::~schema_document() = default;
schema_document::schema_document(schema_document&&) noexcept = default;
schema_document& schema_document::operator=(schema_document&&) noexcept = default;

std::span<create_machine const> schema_document::machines() const
{
	if (!storage)
	{
		return {};
	}
	return storage->commands;
}

std::span<section_rows const> schema_document::rows() const
{
	if (!storage)
	{
		return {};
	}
	return storage->rows;
}

std::span<uint32_t const> schema_document::table_lines() const
{
	if (!storage)
	{
		return {};
	}
	return storage->table_lines;
}

std::span<host_section const> schema_document::host_sections() const
{
	if (!storage)
	{
		return {};
	}
	return storage->hosts;
}

std::optional<script_section> schema_document::script() const
{
	if (!storage)
	{
		return std::nullopt;
	}
	return storage->script;
}

namespace
{

bool Claimed(detail::section const& section, std::span<std::string_view const> host_heads)
{
	detail::sexpr const& head = section.header.items[0];
	if (head.what != detail::sexpr::kind::Atom)
	{
		return false;
	}
	return std::find(host_heads.begin(), host_heads.end(), head.text) != host_heads.end();
}

// Takes the claimed sections out of sections into storage, unread, and leaves
// the rest for the table and machine readers. A claimed section whose words are not atoms is an
// entry and is left out; the others are kept.
bool TakeHostSections(std::vector<detail::section>& sections, std::span<std::string_view const> host_heads,
	DocumentStorage& storage, load_record& record)
{
	size_t hostCount = 0;
	size_t wordCount = 0;
	for (detail::section const& section : sections)
	{
		if (Claimed(section, host_heads))
		{
			++hostCount;
			wordCount += section.header.items.size() - 1;
		}
	}
	if (hostCount == 0)
	{
		return true;
	}
	storage.hosts      = shared_array<host_section>(hostCount);
	storage.host_words = shared_array<std::string_view>(wordCount);

	bool                         ok = true;
	std::vector<detail::section> unclaimed;
	unclaimed.reserve(sections.size() - hostCount);
	uint32_t host = 0;
	uint32_t word = 0;
	for (detail::section& section : sections)
	{
		if (!Claimed(section, host_heads))
		{
			unclaimed.push_back(std::move(section));
			continue;
		}
		std::span<detail::sexpr const> const items = section.header.items;
		detail::site const                   at(record, detail::SectionName(section.header));
		uint32_t const first = word;
		bool           atoms = true;
		for (detail::sexpr const& item : items.subspan(1))
		{
			// A host reads a word as one name; a list or a quoted string would
			// need Tabular to say how it reads, which it does not.
			if (item.what != detail::sexpr::kind::Atom)
			{
				atoms = detail::Fail(at, item.line, "[", items[0].text, "] takes bare words after its head, not ",
					item.what == detail::sexpr::kind::List ? "a list" : "a quoted string");
				continue;
			}
			storage.host_words[word++] = item.text;
		}
		if (!atoms)
		{
			ok = false;
			continue;
		}
		host_section& out = storage.hosts[host++];
		out.head      = items[0].text;
		out.words     = std::span<std::string_view const>(storage.host_words.begin() + first, word - first);
		out.body      = section.body;
		out.line      = section.header.line;
		out.body_line = section.body_line;
	}
	sections = std::move(unclaimed);
	return ok;
}

}

std::optional<schema_document> ReadDocument(std::string_view text, load_record& record,
	std::span<std::string_view const> host_heads)
{
	auto held = std::make_unique<DocumentStorage>();
	// Every view the document hands out points into this copy, so the caller's
	// buffer need not outlive the read.
	held->text = std::string(text);

	std::vector<detail::section> sections;
	std::optional<detail::script_cut> script;
	bool ok = detail::SplitSections(held->text, record, sections, script);
	if (script)
	{
		held->script = script_section{script->text, script->first_line};
	}
	ok = TakeHostSections(sections, host_heads, *held, record) && ok;
	detail::table_set tables;
	ok = detail::ReadTables(sections, *held, record, tables) && ok;
	ok = detail::ReadMachines(sections, tables, *held, record) && ok;
	if (!ok)
	{
		return std::nullopt;
	}

	schema_document document;
	document.tables  = std::move(tables.tables);
	document.storage = std::move(held);
	return document;
}

std::optional<schema> ReadSchema(std::string_view text, load_record& record)
{
	auto document = ReadDocument(text, record);
	if (!document)
	{
		return std::nullopt;
	}
	// Machines and rows are each something a schema alone would drop; both are named.
	bool whole = true;
	if (!document->machines().empty())
	{
		whole = Refuse(record.validation, std::initializer_list<std::string>{},
			"the file declares machines, which a schema alone would drop; read it with ReadDocument");
	}
	if (!document->rows().empty())
	{
		whole = Refuse(record.validation, std::initializer_list<std::string>{},
			"the file has rows, which a schema alone would drop; read it with ReadDocument");
	}
	if (document->script())
	{
		whole = Refuse(record.validation, std::initializer_list<std::string>{},
			"the file has a script section, which a schema alone would drop; read it with ReadDocument");
	}
	if (!whole)
	{
		return std::nullopt;
	}
	return std::move(document->tables);
}

bool LoadDocumentRows(relation_store& store, schema_document const& document, uint64_t owner,
	std::function<std::optional<closure>(std::string_view text, std::string& why)> const& condition, load_record& record,
	std::span<column_flags const> flags)
{
	if (!document.storage)
	{
		return true;
	}
	// The store's schema, not the document's: the tables move into a store.
	std::span<table_def const> const tables = store.definition().tables();
	bool                             loaded = true;
	for (section_rows const& body : document.storage->rows)
	{
		// The rows were read for the document's own schema; a store built from
		// another would take them into the wrong table, or past its end.
		std::string const& declared = document.storage->table_names[body.table];
		if (body.table >= tables.size() || tables[body.table].name != declared)
		{
			loaded = Refuse(record.validation, std::initializer_list<std::string>{},
				cc(std::string("the document's table '"), declared, "' (number ", body.table,
				") is not table ", body.table, " of the store; the rows were read for another schema"));
			continue;
		}
		table_def const& def = tables[body.table];
		bool             read = false;
		if (def.is_grid)
		{
			read = LoadGridCsv(store, csv_grid{body.table, owner, body.text, body.first_line}, record);
		}
		else
		{
			csv_rows command{body.table, owner, {}, body.first_line, condition};
			command.flags   = flags;
			command.pivoted = def.pivot_headers != UINT32_MAX;
			read            = LoadCells(store, command, *body.cells, record);
		}
		loaded = read && loaded;
	}
	return loaded;
}

}
