#include "document_internal.h"
#include "csv_cells.h"
#include "machine_internal.h"

#include <algorithm>

namespace tabular::detail
{

namespace
{

constexpr size_t           kClauseWidth = 7;
constexpr std::string_view kClauseHeader[kClauseWidth] = {"list", "from", "where", "given", "set", "emit", "overrides"};
constexpr std::string_view kListNames[kTriggerCount]   = {"create", "entry", "step", "exit", "bridge"};

// A clause's where or given target, as a cell type, for reading a literal: a
// key column's or a table input's. Unknown names read as an int; CheckMachine
// refuses them by name afterwards, so this never has to.
column_type TargetType(schema const& tables, std::string_view table, std::string_view target, bool isKey)
{
	auto t = tables.FindTable(table);
	if (!t)
	{
		return column_type::Int;
	}
	table_def const& def = tables.tables()[*t];
	if (isKey)
	{
		auto column = tables.FindColumn(*t, target);
		return column ? def.columns[*column].type : column_type::Int;
	}
	for (input_def const& input : def.inputs)
	{
		if (input.name == target)
		{
			return input.type;
		}
	}
	return column_type::Int;
}

struct name_value
{
	std::string_view name;
	std::string_view value;
};

// A cell of space-separated `name=value` pairs. A value may hold spaces inside
// parentheses or a string, as `(literal "a b")` does. A blank cell is no pairs. Every
// bad entry is an entry in the record, and the answer is then nothing.
std::optional<std::vector<name_value>> SplitPairs(std::string_view cell, std::string_view what, site const& at,
	uint32_t line)
{
	std::vector<name_value> pairs;
	bool                    ok = true;
	size_t                  place = 0;
	while (place < cell.size())
	{
		while (place < cell.size() && (cell[place] == ' ' || cell[place] == '\t' || cell[place] == '\n' || cell[place] == '\r'))
		{
			++place;
		}
		if (place == cell.size())
		{
			break;
		}
		size_t   end      = place;
		size_t   depth    = 0;
		bool     inString = false;
		while (end < cell.size())
		{
			char const c = cell[end];
			if (inString)
			{
				if (c == '\\')
				{
					++end;
				}
				else if (c == '"')
				{
					inString = false;
				}
			}
			else if (c == '"')
			{
				inString = true;
			}
			else if (c == '(')
			{
				++depth;
			}
			else if (c == ')' && depth > 0)
			{
				--depth;
			}
			else if (depth == 0 && (c == ' ' || c == '\t' || c == '\n' || c == '\r'))
			{
				break;
			}
			++end;
		}
		end = std::min(end, cell.size());
		std::string_view const token = cell.substr(place, end - place);
		place = end;
		size_t const equals = token.find('=');
		if (equals == std::string_view::npos || equals == 0 || equals + 1 == token.size())
		{
			ok = Fail(at, line, what, " has '", token, "'; each entry is name=source");
			continue;
		}
		name_value pair{token.substr(0, equals), token.substr(equals + 1)};
		bool       twice = false;
		for (name_value const& earlier : pairs)
		{
			twice = twice || earlier.name == pair.name;
		}
		if (twice)
		{
			ok = Fail(at, line, what, " names '", pair.name, "' twice");
			continue;
		}
		pairs.push_back(pair);
	}
	if (!ok)
	{
		return std::nullopt;
	}
	return pairs;
}

constexpr char kSourceShapes[] =
	"; a source is state.<column>, left.<column> (a bridge clause), input.<name>, clause.<n>.<column> or (literal <text>)";

std::optional<source> ReadSource(std::string_view value, std::string_view target, column_type type,
	hash_names& names, site const& at, uint32_t line)
{
	if (value.front() == '(')
	{
		auto list = ParseList(value, line, at.record().reading, at.path());
		if (!list)
		{
			return std::nullopt;
		}
		if (list->items.size() != 2 || list->items[0].what != sexpr::kind::Atom || list->items[0].text != "literal"
			|| list->items[1].what == sexpr::kind::List)
		{
			return Refuse(at, line, "'", target, "' has the source '", value, "'; a literal is (literal <text>)");
		}
		sexpr const&      item = list->items[1];
		std::string const text = item.what == sexpr::kind::String ? Unescape(item) : std::string(item.text);
		std::string       why;
		auto              cellValue = ReadCell(column_def{std::string(target), type}, text, names, line, why);
		if (!cellValue)
		{
			return Refuse(at, line, why, " (the literal for '", target, "')");
		}
		source out;
		out.literal = *cellValue;
		return out;
	}
	source out;
	if (value.starts_with("state."))
	{
		out.kind = source_kind::State;
		out.name = value.substr(6);
	}
	else if (value.starts_with("left."))
	{
		out.kind = source_kind::Left;
		out.name = value.substr(5);
	}
	else if (value.starts_with("input."))
	{
		out.kind = source_kind::Input;
		out.name = value.substr(6);
	}
	else if (value.starts_with("clause."))
	{
		std::string_view const rest  = value.substr(7);
		size_t const           dot   = rest.find('.');
		uint32_t               index = 0;
		if (dot == std::string_view::npos || !ParseWhole(rest.substr(0, dot), index))
		{
			return Refuse(at, line, "'", target, "' reads '", value,
				"'; an earlier clause is named clause.<n>.<column>, n its position in the list");
		}
		out.kind   = source_kind::Clause;
		out.clause = index;
		out.name   = rest.substr(dot + 1);
	}
	else
	{
		return Refuse(at, line, "'", target, "' reads '", value, "'", kSourceShapes);
	}
	if (out.name.empty())
	{
		return Refuse(at, line, "'", target, "' reads '", value, "', which names nothing");
	}
	return out;
}

bool ReadBinds(std::string_view cell, std::string_view key, schema const& tables, std::string_view table,
	hash_names& names, site const& at, uint32_t line, shared_array<clause_bind>& out)
{
	auto pairs = SplitPairs(cell, key, at, line);
	if (!pairs)
	{
		return false;
	}
	out = shared_array<clause_bind>(pairs->size());
	bool ok = true;
	for (size_t i = 0; i < pairs->size(); ++i)
	{
		name_value const& pair = (*pairs)[i];
		auto from = ReadSource(pair.value, pair.name, TargetType(tables, table, pair.name, key == "where"), names,
			at.Under(std::string(key)), line);
		if (!from)
		{
			ok = false;
			continue;
		}
		out[i] = clause_bind{pair.name, *from};
	}
	return ok;
}

bool ReadSets(std::string_view cell, site const& at, uint32_t line, shared_array<set_state>& out)
{
	auto pairs = SplitPairs(cell, "set", at, line);
	if (!pairs)
	{
		return false;
	}
	out = shared_array<set_state>(pairs->size());
	bool ok = true;
	for (size_t i = 0; i < pairs->size(); ++i)
	{
		name_value const& pair = (*pairs)[i];
		if (pair.value.front() == '(')
		{
			ok = Fail(at, line, "set writes '", pair.name, "' from something that is not a column name");
			continue;
		}
		out[i] = set_state{pair.name, pair.value};
	}
	return ok;
}

// `(state name type [(members ..)] (initial x))`
bool ReadState(sexpr const& option, size_t index, hash_names& names, site const& at, DocumentStorage& storage,
	machine_storage& store)
{
	if (option.items.size() < 3)
	{
		return Fail(at, option.line, "(state name type ..) needs a name and a type");
	}
	auto name = DeclaredName(option.items[1], storage, at, "a state column's name");
	if (!name)
	{
		return false;
	}
	site const here = at.Under(cc(std::string("state "), *name));
	auto       type = TypeOf(option.items[2], here);
	if (!type)
	{
		return false;
	}
	column_def const column{std::string(*name), *type};
	bool             hasMembers = false;
	bool             ok         = true;
	sexpr const*     initial    = nullptr;
	for (size_t i = 3; i < option.items.size(); ++i)
	{
		sexpr const& part = option.items[i];
		bool const   isMembers = part.what == sexpr::kind::List && !part.items.empty() && IsAtom(part.items[0], "members");
		bool const   isInitial = part.what == sexpr::kind::List && !part.items.empty() && IsAtom(part.items[0], "initial");
		if (!isMembers && !isInitial)
		{
			ok = Fail(here, part.line, "state column '", *name, "' has the unknown option '",
				part.what == sexpr::kind::List && !part.items.empty() ? part.items[0].text : part.text,
				"'; a state column takes (members ..) and (initial ..)");
			continue;
		}
		if ((isMembers && hasMembers) || (isInitial && initial != nullptr))
		{
			ok = Fail(here, part.line, "state column '", *name, "' repeats '", part.items[0].text, "'");
			continue;
		}
		if (isInitial)
		{
			initial = &part;
			continue;
		}
		hasMembers = true;
		store.members[index]      = shared_array<cell>(part.items.size() - 1);
		store.member_names[index] = shared_array<std::string_view>(part.items.size() - 1);
		for (size_t m = 1; m < part.items.size(); ++m)
		{
			auto text = NameOf(part.items[m], storage, here, "a member");
			if (!text)
			{
				ok = false;
				continue;
			}
			std::string why;
			auto        value = ReadCell(column, *text, names, part.items[m].line, why);
			if (!value)
			{
				ok = Fail(here, part.items[m].line, why, " (member ", m - 1, " of state column '", *name, "')");
				continue;
			}
			store.members[index][m - 1]      = *value;
			store.member_names[index][m - 1] = *text;
		}
	}
	if (initial == nullptr || initial->items.size() != 2)
	{
		return Fail(here, option.line, "state column '", *name, "' needs (initial <value>)");
	}
	auto text = NameOf(initial->items[1], storage, here, "an initial value");
	if (!text)
	{
		return false;
	}
	std::string why;
	auto        value = ReadCell(column, *text, names, initial->line, why);
	if (!value)
	{
		return Fail(here, initial->line, why, " (the initial value of state column '", *name, "')");
	}
	store.state[index] = add_state{*name, *type, store.members[index], *value, store.member_names[index]};
	return ok;
}

// A clause as an entry's path names it: "step clause 0 (table 'grazer_brain')".
std::string ClauseSegment(size_t list, size_t index, std::string_view table)
{
	return cc(std::string(kListNames[list]), " clause ", index, " (table '", table, "')");
}

// CheckMachine still answers an ErrorContext; this is the one place its answer becomes entries.
// It names the clause or the machine in a context layer of its own: those layers are matched, the
// message never, so the entry lands on the clause's line, or the bracket's.
void RecordCheck(site const& at, ErrorContext const& error, create_machine const& machine,
	std::span<shared_array<uint32_t> const> rowLines, uint32_t bracketLine)
{
	uint32_t     line = 0;
	site         where = at;
	std::string  whose = cc(std::string("machine '"), machine.name, "'");
	if (std::ranges::find(error.context, whose) != error.context.end())
	{
		line = bracketLine;
	}
	std::span<add_clause const> const lists[kTriggerCount] = {machine.create, machine.entry, machine.step, machine.exit, machine.bridge};
	for (size_t l = 0; l < kTriggerCount; ++l)
	{
		for (size_t c = 0; c < lists[l].size(); ++c)
		{
			if (std::ranges::find(error.context, ClausePlace(machine.name, l, c, lists[l][c].table)) != error.context.end())
			{
				line  = rowLines[l][c];
				where = at.Under(ClauseSegment(l, c, lists[l][c].table));
			}
		}
	}
	PushEntry(at.record().validation, load_severity::Error, where.path(), int(line), 0, std::string(error.message));
}

}

void ReadMachines(std::span<section const> sections, table_set const& tables, DocumentStorage& storage,
	load_record& record)
{
	size_t machineCount = 0;
	for (section const& s : sections)
	{
		if (s.header.items[0].text == "machine")
		{
			++machineCount;
		}
	}
	storage.machines = shared_array<machine_storage>(machineCount);
	storage.commands = shared_array<create_machine>(machineCount);
	storage.bodies   = shared_array<csv_text>(machineCount);

	size_t built = 0;
	for (section const& section : sections)
	{
		sexpr const& header = section.header;
		if (header.items[0].text != "machine")
		{
			continue;
		}
		machine_storage& store = storage.machines[built];
		create_machine&  out   = storage.commands[built];
		csv_text&        csv   = storage.bodies[built];
		++built;

		site const at(record, SectionName(header));
		if (header.items.size() < 2)
		{
			Refuse(at, header.line, "[machine] needs a name");
			continue;
		}
		auto machineName = DeclaredName(header.items[1], storage, at, "a machine's name");
		if (!machineName)
		{
			continue;
		}
		std::string const whose = cc(std::string("machine '"), *machineName, "'");

		size_t stateCount = 0;
		size_t inputCount = 0;
		for (size_t i = 2; i < header.items.size(); ++i)
		{
			sexpr const& opt = header.items[i];
			if (opt.what == sexpr::kind::List && !opt.items.empty() && IsAtom(opt.items[0], "state"))
			{
				++stateCount;
			}
			if (opt.what == sexpr::kind::List && !opt.items.empty() && IsAtom(opt.items[0], "input"))
			{
				++inputCount;
			}
		}
		store.members      = shared_array<shared_array<cell>>(stateCount);
		store.member_names = shared_array<shared_array<std::string_view>>(stateCount);
		store.state   = shared_array<add_state>(stateCount);
		store.inputs  = shared_array<add_input>(inputCount);

		bool       ok      = true;
		hash_names names;
		size_t     stateAt = 0;
		size_t     inputAt = 0;
		for (size_t i = 2; i < header.items.size(); ++i)
		{
			sexpr const& opt = header.items[i];
			if (opt.what != sexpr::kind::List || opt.items.empty() || opt.items[0].what != sexpr::kind::Atom)
			{
				ok = Fail(at, opt.line, whose, " has '", opt.what == sexpr::kind::List ? "a list" : opt.text,
					"' where an option in parentheses belongs, like (state mode hash (initial idle))");
				continue;
			}
			if (opt.items[0].text == "state")
			{
				ok = ReadState(opt, stateAt++, names, at, storage, store) && ok;
			}
			else if (opt.items[0].text == "input")
			{
				auto input = ReadInputOption(opt, storage, at, std::string());
				if (!input)
				{
					ok = false;
					continue;
				}
				store.inputs[inputAt++] = *input;
			}
			else
			{
				ok = Fail(at, opt.line, "unknown option '", opt.items[0].text, "' on ", whose,
					"; a machine takes (state ..) and (input ..)");
			}
		}

		auto body = ReadBody(section.body, section.body_line, at);
		if (!body)
		{
			continue;
		}
		csv = std::move(*body);

		std::array<size_t, kTriggerCount> counts{};
		if (csv.rows() > 0)
		{
			bool matches = csv.used_width(0) == kClauseWidth;
			for (size_t c = 0; matches && c < kClauseWidth; ++c)
			{
				matches = csv.cell(c, 0) == kClauseHeader[c];
			}
			if (!matches)
			{
				Fail(at, csv.line_of_row(0), whose, "'s body starts with the header 'list, from, where, given, set, emit, overrides'");
				continue;
			}
		}
		// A row that cannot be placed in a list is an entry and has no clause; the clauses that can
		// be placed are still read.
		std::vector<bool> placeable(csv.rows(), false);
		for (size_t r = 1; r < csv.rows(); ++r)
		{
			uint32_t const line = csv.line_of_row(r);
			if (csv.used_width(r) > kClauseWidth)
			{
				ok = Fail(at, line, whose, " has a clause row of ", csv.used_width(r), " cells; a clause has ", kClauseWidth);
				continue;
			}
			size_t list = kTriggerCount;
			for (size_t l = 0; l < kTriggerCount; ++l)
			{
				if (csv.cell(0, r) == kListNames[l])
				{
					list = l;
				}
			}
			if (list == kTriggerCount)
			{
				ok = Fail(at, line, whose, " has the clause list '", csv.cell(0, r),
					"'; a list is create, entry, step, exit or bridge");
				continue;
			}
			placeable[r] = true;
			++counts[list];
		}
		std::array<shared_array<uint32_t>, kTriggerCount> rowLines;
		for (size_t l = 0; l < kTriggerCount; ++l)
		{
			store.where[l]   = shared_array<shared_array<clause_bind>>(counts[l]);
			store.given[l]   = shared_array<shared_array<clause_bind>>(counts[l]);
			store.sets[l]    = shared_array<shared_array<set_state>>(counts[l]);
			store.clauses[l] = shared_array<add_clause>(counts[l]);
			rowLines[l]      = shared_array<uint32_t>(counts[l]);
		}
		std::array<size_t, kTriggerCount> placed{};
		bool                              namesRefused = false;
		for (size_t r = 1; r < csv.rows(); ++r)
		{
			if (!placeable[r])
			{
				continue;
			}
			uint32_t const line = csv.line_of_row(r);
			size_t         list = 0;
			while (csv.cell(0, r) != kListNames[list])
			{
				++list;
			}
			size_t const c = placed[list]++;
			rowLines[list][c] = line;
			std::string_view const from = csv.cell(1, r);
			site const             clause = at.Under(ClauseSegment(list, c, from));
			if (from.empty())
			{
				ok = Fail(clause, line, "the clause names no table");
				continue;
			}
			if (std::find(tables.refused.begin(), tables.refused.end(), from) != tables.refused.end())
			{
				namesRefused = true;   // the table's entry says why; this machine is not checked against it
				continue;
			}
			bool const clauseOk = ReadBinds(csv.cell(2, r), "where", tables.tables, from, names, clause, line, store.where[list][c])
				& ReadBinds(csv.cell(3, r), "given", tables.tables, from, names, clause, line, store.given[list][c])
				& ReadSets(csv.cell(4, r), clause, line, store.sets[list][c]);
			uint32_t overrides = UINT32_MAX;
			std::string_view const overridesCell = csv.cell(6, r);
			bool overridesOk = true;
			if (!overridesCell.empty() && !ParseWhole(overridesCell, overrides))
			{
				overridesOk = Fail(clause, line, "overrides is '", overridesCell, "'; it is the position of the clause overridden");
			}
			ok = clauseOk && overridesOk && ok;
			store.clauses[list][c] = add_clause{from, store.where[list][c], store.given[list][c],
				store.sets[list][c], csv.cell(5, r), overrides};
		}
		if (!ok || namesRefused || !tables.checkable)
		{
			continue;
		}

		out = create_machine{*machineName, store.state, store.inputs, store.clauses[0], store.clauses[1],
			store.clauses[2], store.clauses[3], store.clauses[4]};
		auto checked = CheckMachine(out, tables.tables);
		if (!checked)
		{
			RecordCheck(at, checked.error(), out, rowLines, header.line);
		}
	}
}

}
