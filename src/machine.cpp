#include "tabular/machine.h"

#include "float_text.h"
#include "load_site.h"
#include "machine_internal.h"
#include "relation_internal.h"
#include "version_checks.h"

#include "Support/strings.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <string>
#include <utility>

namespace tabular
{

namespace
{

using detail::machine_def;
using detail::resolved_clause;
using detail::resolved_source;
using detail::state_column;

char const* const kListNames[kTriggerCount] = {"create", "entry", "step", "exit", "bridge"};

std::span<add_clause const> ListOf(create_machine const& m, size_t list)
{
	switch (static_cast<trigger>(list))
	{
	case trigger::Create: return m.create;
	case trigger::Entry:  return m.entry;
	case trigger::Step:   return m.step;
	case trigger::Exit:   return m.exit;
	case trigger::Bridge: return m.bridge;
	}
	return {};
}

// What a source can carry and a set can write: a value that is one integer or
// one double. Bands, vectors, strings, commands and conditions are not.
bool IsScalarValue(column_type type)
{
	return type == column_type::Hash || type == column_type::Flags || type == column_type::Int
		|| type == column_type::Double;
}

// Where a check records: the site of the machine or the clause, and the file line of what it
// examines (0 when the definition was built by hand).
struct place
{
	detail::site at;
	uint32_t     line = 0;

	template<typename... Args>
	std::nullopt_t Refuse(Args const&... message) const
	{
		return detail::Refuse(at, line, message...);
	}

	template<typename... Args>
	bool Fail(Args const&... message) const
	{
		return detail::Fail(at, line, message...);
	}
};

// Every input that does not hold is an entry; the answer is then nothing. A name is the reader's:
// a declared name is a bare word, never empty.
std::optional<shared_array<input_def>> ResolveInputs(create_machine const& m, place const& machine)
{
	shared_array<input_def> out(m.inputs.size());
	bool                    ok = true;
	for (uint32_t i = 0; i < m.inputs.size(); ++i)
	{
		add_input const& in = m.inputs[i];
		assert(!in.name.empty());
		place const here{machine.at.Under(cc(std::string("input "), in.name)), machine.line};
		bool        twice = false;
		for (uint32_t e = 0; e < i; ++e)
		{
			twice = twice || m.inputs[e].name == in.name;
		}
		if (twice)
		{
			ok = here.Fail("is declared twice");
			continue;
		}
		if (!IsScalarValue(in.type))
		{
			ok = here.Fail("is a ", TypeName(in.type),
				"; a machine input is a hash, a flag set, an int or a double");
			continue;
		}
		if (in.ranged && in.type != column_type::Double)
		{
			ok = here.Fail("is a ", TypeName(in.type), "; only a double has a range");
			continue;
		}
		if (in.ranged && !(std::isfinite(in.lo) && std::isfinite(in.hi) && in.lo < in.hi))
		{
			ok = here.Fail("has range ", FloatText(in.lo), "..", FloatText(in.hi),
				"; a range is lo < hi, both finite");
			continue;
		}
		// The crossing and the wrap are a band's, so the table input whose bands
		// read this one declares them; here it would be accepted and ignored.
		if (in.cyclic)
		{
			ok = here.Fail("is cyclic; a table input whose bands read it declares that");
			continue;
		}
		out[i] = input_def{std::string(in.name), in.type, in.ranged, in.lo, in.hi};
	}
	if (!ok)
	{
		return std::nullopt;
	}
	return out;
}

// As ResolveInputs: every state column that does not hold is an entry.
std::optional<shared_array<state_column>> ResolveState(create_machine const& m, place const& machine)
{
	shared_array<state_column> out(m.state.size());
	bool                       ok = true;
	for (uint32_t i = 0; i < m.state.size(); ++i)
	{
		add_state const& in = m.state[i];
		assert(!in.name.empty());
		place const here{machine.at.Under(cc(std::string("state "), in.name)), machine.line};
		bool        twice = false;
		for (uint32_t e = 0; e < i; ++e)
		{
			twice = twice || m.state[e].name == in.name;
		}
		if (twice)
		{
			ok = here.Fail("is declared twice");
			continue;
		}
		state_column& column = out[i];
		column.name    = std::string(in.name);
		column.type    = in.type;
		column.initial = in.initial;
		if (in.type == column_type::Int || in.type == column_type::Double)
		{
			if (!in.members.empty())
			{
				ok = here.Fail("is an ", TypeName(in.type),
					" and lists members; only a hash state column has members");
			}
			continue;
		}
		if (in.type != column_type::Hash)
		{
			ok = here.Fail("is a ", TypeName(in.type),
				"; a state column is a hash, an int or a double");
			continue;
		}
		if (in.members.empty())
		{
			ok = here.Fail("lists no members; its value is always one of them");
			continue;
		}
		shared_array<int64_t> members(in.members.size());
		bool wide = false;
		for (size_t member = 0; member < in.members.size(); ++member)
		{
			if (!Fits32(in.members[member].i))
			{
				wide = true;
				ok   = here.Fail("lists a member that is not a 32-bit hash: ",
					in.members[member].i);
				continue;
			}
			members[member] = in.members[member].i;
		}
		if (wide)
		{
			continue;
		}
		std::sort(members.begin(), members.end());
		auto repeated = std::adjacent_find(members.begin(), members.end());
		if (repeated != members.end())
		{
			ok = here.Fail("lists member ", *repeated, " twice");
			continue;
		}
		if (!std::binary_search(members.begin(), members.end(), in.initial.i))
		{
			ok = here.Fail("starts at ", in.initial.i,
				", which is not one of its members");
		}
		column.members = std::move(members);
	}
	if (!ok)
	{
		return std::nullopt;
	}
	return out;
}

// what names the target in messages: "key 'mode'", "input 'energy'";
// targetInput is the table input a given binds, null for a key.
// Nothing, after an entry, when the source does not hold; nothing without one when it reads a
// clause already refused, whose entry says why.
std::optional<resolved_source> ResolveSource(source const& from, column_type targetType,
	input_def const* targetInput, std::string const& what, uint32_t self, machine_def const& def,
	std::span<resolved_clause const> earlier, schema const& tables, place const& here)
{
	resolved_source out;
	out.kind = from.kind;
	column_type     fromType = targetType;
	std::string     fromText;
	switch (from.kind)
	{
	case source_kind::State:
	case source_kind::Left:
	{
		for (uint32_t s = 0; s < def.state.size() && out.index == UINT32_MAX; ++s)
		{
			if (def.state[s].name == from.name)
			{
				out.index = s;
			}
		}
		if (out.index == UINT32_MAX)
		{
			return here.Refuse(what, " reads state column '", from.name,
				"', which the machine does not declare");
		}
		fromType = def.state[out.index].type;
		fromText = cc(std::string(from.kind == source_kind::Left ? "left state column '" : "state column '"), from.name, "'");
		break;
	}
	case source_kind::Input:
	{
		for (uint32_t i = 0; i < def.inputs.size() && out.index == UINT32_MAX; ++i)
		{
			if (def.inputs[i].name == from.name)
			{
				out.index = i;
			}
		}
		if (out.index == UINT32_MAX)
		{
			return here.Refuse(what, " reads input '", from.name,
				"', which the machine does not declare");
		}
		fromType = def.inputs[out.index].type;
		fromText = cc(std::string("input '"), from.name, "'");
		break;
	}
	case source_kind::Clause:
	{
		// Only an earlier clause: the DAG holds by how the list is written, so
		// nothing has to look for a cycle.
		if (from.clause >= earlier.size())
		{
			return here.Refuse(what, " reads clause ", from.clause,
				from.clause == self ? ", which is this clause" : ", which comes later",
				"; a clause reads only the clauses before it in its list");
		}
		if (earlier[from.clause].table == UINT32_MAX)
		{
			return std::nullopt;
		}
		table_def const& source = tables.tables()[earlier[from.clause].table];
		auto column = tables.FindColumn(earlier[from.clause].table, from.name);
		if (!column)
		{
			return here.Refuse(what, " reads column '", from.name, "' of clause ", from.clause,
				", and its table '", source.name, "' has no such column");
		}
		fromType = source.columns[*column].type;
		if (!IsScalarValue(fromType))
		{
			return here.Refuse(what, " reads column '", from.name, "' of clause ", from.clause,
				", a ", TypeName(fromType), "; a clause answers with a value column");
		}
		// An or clause answers one value, the OR of its holding rows' flags;
		// any other column differs between those rows.
		if (source.pick == pick_policy::Or && *column != source.output)
		{
			return here.Refuse(what, " reads column '", from.name, "' of clause ", from.clause,
				", and or table '", source.name, "' answers only its output '", source.columns[source.output].name, "'");
		}
		// An override's answer is read through the clause it overrides, which
		// gives the coalesced answer; read alone it would be NULL on a miss.
		if (earlier[from.clause].overrides != UINT32_MAX)
		{
			return here.Refuse(what, " reads clause ", from.clause, ", which overrides clause ",
				earlier[from.clause].overrides, "; read clause ", earlier[from.clause].overrides,
				", which gives the coalesced answer");
		}
		out.index  = from.clause;
		out.column = *column;
		fromText   = cc(std::string("column '"), from.name, "' of clause ", from.clause);
		// The clause read is overridden: the coalesced answer is the
		// override's column of the same name where the override hit, so that
		// column must carry the same type.
		if (from.clause + 1 < earlier.size() && earlier[from.clause + 1].overrides == from.clause)
		{
			uint32_t const   overrideTable = earlier[from.clause + 1].table;
			table_def const& over          = tables.tables()[overrideTable];
			auto             same          = tables.FindColumn(overrideTable, from.name);
			if (same)
			{
				if (over.columns[*same].type != fromType)
				{
					return here.Refuse(what, " reads column '", from.name, "' of clause ", from.clause,
						", a ", TypeName(fromType), ", and clause ", from.clause + 1, ", which overrides it, answers that column "
						"from table '", over.name, "' as a ", TypeName(over.columns[*same].type));
				}
				out.overrideColumn = *same;
			}
		}
		break;
	}
	case source_kind::Literal:
		if (Is32BitColumn(targetType) && !Fits32(from.literal.i))
		{
			return here.Refuse(what, " is a ", TypeName(targetType),
				" and its literal is not a 32-bit value: ", from.literal.i);
		}
		// R12: a pick clamps a ranged input, and a clamp has no place for NaN; a
		// constant outside the range is a mistake, not a value to clamp.
		if (targetInput && targetInput->ranged
			&& !(std::isfinite(from.literal.d) && from.literal.d >= targetInput->lo && from.literal.d <= targetInput->hi))
		{
			return here.Refuse(what, " has range ", FloatText(targetInput->lo), "..",
				FloatText(targetInput->hi), ", and its literal is ", FloatText(from.literal.d),
				"; a literal for a ranged input is finite and inside its range");
		}
		out.literal = from.literal;
		return out;
	}
	// A count feeds a band: a machine int read by a double table input. Only a
	// machine input converts, since only its value is read fresh each step.
	if (from.kind == source_kind::Input && fromType == column_type::Int && targetType == column_type::Double
		&& targetInput != nullptr)
	{
		out.intToReal = true;
		return out;
	}
	if (fromType != targetType)
	{
		return here.Refuse(what, " is a ", TypeName(targetType), ", and the ", fromText,
			" it reads is a ", TypeName(fromType));
	}
	return out;
}

// What a source says about a key's run at run time: whether every value it
// can hold is one Prepare proves a run for. A hash state column, a literal
// and a best or weighted clause close their key; a machine input, an int or
// a double state column and an or clause's flags close nothing, and a value
// outside the declared domain holds the clause for want of a run.
bool ClosesItsKey(resolved_source const& from, machine_def const& def, std::span<resolved_clause const> earlier,
	schema const& tables)
{
	switch (from.kind)
	{
	case source_kind::State:
	case source_kind::Left:    return def.state[from.index].type == column_type::Hash;
	case source_kind::Literal: return true;
	case source_kind::Input:   return false;
	case source_kind::Clause:  return tables.tables()[earlier[from.index].table].pick != pick_policy::Or;
	}
	return false;
}

// The column of the table's k-th key, keys counted in column order.
uint32_t KeyColumn(table_def const& def, size_t k)
{
	for (uint32_t col = 0, seen = 0; col < def.columns.size(); ++col)
	{
		if (def.columns[col].key && seen++ == k)
		{
			return col;
		}
	}
	return 0;
}

// An override (Part 4) is a left outer join with a coalesce onto the clause
// before it: it must directly follow that clause, write only what that clause
// writes (state columns, and an emit only where it emits), and that clause
// must itself always answer for a reachable key, so the machine stays total
// with the override's table partial. An or table answers every key (its OR
// is 0 for none), so it has no miss to override with, nor a row to replace.
bool OverridesPrecedingClause(add_clause const& c, uint32_t self, place const& here)
{
	if (c.overrides >= self)
	{
		return here.Fail("the clause overrides clause ", c.overrides,
			"; an override names the clause directly before it");
	}
	if (c.overrides + 1 != self)
	{
		return here.Fail("the clause overrides clause ", c.overrides,
			", which does not directly precede it; an override follows the clause it overrides");
	}
	return true;
}

// Run once the clause itself resolved and OverridesPrecedingClause held: what it writes and reads
// against the clause it overrides.
bool CheckOverride(add_clause const& c, resolved_clause const& over, machine_def const& def,
	std::span<resolved_clause const> earlier, schema const& tables, place const& here)
{
	resolved_clause const& base     = earlier[c.overrides];
	if (base.table == UINT32_MAX)
	{
		return false;   // the clause it overrides was refused, and its entry says why
	}
	table_def const&       baseDef  = tables.tables()[base.table];
	table_def const&       overDef  = tables.tables()[over.table];
	if (overDef.pick == pick_policy::Or || baseDef.pick == pick_policy::Or)
	{
		// An or table has no row to replace and no miss to fall back from: the sets, the emit and the
		// keys below are all moot for it.
		here.Fail("the clause overrides clause ", c.overrides, ", and table '",
			(overDef.pick == pick_policy::Or ? overDef : baseDef).name,
			"' is an or table, which answers every key (0 for none) and has no row to replace or miss to fall back from");
		return false;
	}
	bool ok = true;
	if (base.overrides != UINT32_MAX)
	{
		ok = here.Fail("the clause overrides clause ", c.overrides,
			", which is itself an override; an override names a clause that always answers");
	}
	for (auto const& [column, state] : over.sets)
	{
		bool shared = false;
		for (auto const& baseSet : base.sets)
		{
			shared = shared || baseSet.second == state;
		}
		if (!shared)
		{
			ok = here.Fail("the clause sets state column '", def.state[state].name,
				"', which clause ", c.overrides, " it overrides does not; an override replaces that clause's answer, "
				"so it sets a subset of its columns");
		}
	}
	if (over.emit != UINT32_MAX && base.emit == UINT32_MAX)
	{
		ok = here.Fail("the clause emits, and clause ", c.overrides,
			" it overrides does not; an override's emit replaces that clause's");
	}
	for (size_t k = 0; k < base.keys.size(); ++k)
	{
		uint32_t const column = KeyColumn(baseDef, k);
		if (IsFallThroughKey(baseDef, column) || ClosesItsKey(base.keys[k], def, earlier, tables))
		{
			continue;
		}
		ok = here.Fail("the clause overrides clause ", c.overrides, ", whose key '",
			baseDef.columns[column].name, "' of table '", baseDef.name, "' is read from a source that closes nothing, so "
			"it may hold for want of a run; an override names a clause that always answers");
	}
	return ok;
}

bool SameSource(resolved_source const& a, resolved_source const& b)
{
	if (a.kind != b.kind)
	{
		return false;
	}
	switch (a.kind)
	{
	case source_kind::State:
	case source_kind::Left:
	case source_kind::Input:   return a.index == b.index;
	case source_kind::Clause:  return a.index == b.index && a.column == b.column;
	case source_kind::Literal: return a.literal.i == b.literal.i;
	}
	return false;
}

// An override gives way level by level with the clause it overrides (owner,
// 2026-10-20): at each blanking of the base's fall-through keys the override
// is tried first, then the base, so the more specific row wins and the
// override wins a tie. Asleep, `wake` finds the superstate's (rest, wake)
// before the substate's (rest, sleep, blank). The levels line up only when
// the override falls through on each of the base's fall-through keys, read
// from the same source; its own fall-through keys give way first, inside each
// level, as a substate key below the event in one table does.
bool LevelOverride(resolved_clause& over, resolved_clause const& base, table_def const& baseDef, uint32_t baseIndex,
	place const& here)
{
	std::array<bool, kMaxFallThroughKeys>     shared{};
	std::array<uint32_t, kMaxFallThroughKeys> twin{};
	bool                                      aligned = true;
	for (uint32_t b = 0; b < base.fallThrough.count; ++b)
	{
		resolved_source const& from  = base.keys[base.fallThrough.key[b]];
		uint32_t               found = UINT32_MAX;
		for (uint32_t o = 0; o < over.fallThrough.count && found == UINT32_MAX; ++o)
		{
			if (!shared[o] && SameSource(over.keys[over.fallThrough.key[o]], from))
			{
				found = o;
			}
		}
		if (found == UINT32_MAX)
		{
			uint32_t const column = KeyColumn(baseDef, base.fallThrough.key[b]);
			aligned = here.Fail("the clause overrides clause ", baseIndex, ", whose fall-through key '",
				baseDef.columns[column].name, "' of table '", baseDef.name, "' it does not fall through on from the same "
				"source; an override gives way level by level with the clause it overrides, so it falls through on "
				"each of its fall-through keys");
			continue;
		}
		shared[found] = true;
		twin[b]       = over.fallThrough.key[found];
	}
	if (!aligned)
	{
		return false;
	}
	fall_through_keys ordered;
	for (uint32_t o = 0; o < over.fallThrough.count; ++o)
	{
		if (!shared[o])
		{
			ordered.key[ordered.count++] = over.fallThrough.key[o];
		}
	}
	over.ownFallThrough = ordered.count;
	for (uint32_t b = 0; b < base.fallThrough.count; ++b)
	{
		ordered.key[ordered.count++] = twin[b];
	}
	over.fallThrough = ordered;
	return true;
}

// Nothing, after an entry, when the clause does not hold; nothing without one when it reads or overrides a
// clause already refused.
std::optional<resolved_clause> ResolveClause(add_clause const& c, uint32_t self, machine_def const& def,
	std::span<resolved_clause const> earlier, schema const& tables, place const& here)
{
	resolved_clause out;
	auto table = tables.FindTable(c.table);
	if (!table)
	{
		return here.Refuse("the schema has no such table");
	}
	out.table = *table;
	table_def const& t = tables.tables()[out.table];
	// A clause answers one value per column: a best pick's row, a weighted
	// draw's row, or an or pick's OR of flags. An all pick answers a list.
	bool ok = true;
	if (t.pick == pick_policy::None)
	{
		ok = here.Fail("the table has no pick; a clause reads a picked table");
	}
	else if (t.pick == pick_policy::Bridge)
	{
		ok = here.Fail("a machine clause cannot read a bridge table yet; its rows are transitions, which only PickBridge reads");
	}
	else if (t.pick == pick_policy::All)
	{
		ok = here.Fail("the table is an all table; a clause answers one value per column, and an all pick answers with every row that holds");
	}

	out.fallThrough = FallThroughKeysOf(t);

	// where: exactly one source per key column, in column order. A bind that names no key leaves
	// some key looking unbound, which would only repeat it, so the unbound check waits on them.
	std::vector<uint32_t> keyColumns;
	for (uint32_t col = 0; col < t.columns.size(); ++col)
	{
		if (t.columns[col].key)
		{
			keyColumns.push_back(col);
		}
	}
	out.keys = shared_array<resolved_source>(keyColumns.size());
	std::vector<uint8_t> bound(keyColumns.size(), 0);
	bool                 whereLost = false;
	for (clause_bind const& b : c.where)
	{
		auto column = tables.FindColumn(out.table, b.target);
		if (!column)
		{
			ok        = here.Fail("where names column '", b.target, "', which the table does not have");
			whereLost = true;
			continue;
		}
		auto k = std::find(keyColumns.begin(), keyColumns.end(), *column);
		if (k == keyColumns.end())
		{
			ok        = here.Fail("where binds column '", b.target, "', which is not a key; where binds keys, given binds inputs");
			whereLost = true;
			continue;
		}
		size_t const at = static_cast<size_t>(k - keyColumns.begin());
		if (bound[at])
		{
			ok = here.Fail("where binds key '", b.target, "' twice");
			continue;
		}
		bound[at] = 1;
		auto resolved = ResolveSource(b.from, t.columns[*column].type, nullptr, cc(std::string("key '"), b.target, "'"),
			self, def, earlier, tables, here);
		if (!resolved)
		{
			ok = false;
			continue;
		}
		// An earlier clause keyed on a fall-through key can answer from its
		// blank run, whose key holds 0: a value only a fall-through key holds,
		// so an ordinary key reading it would look up a run no row can name (a
		// hash 0 is refused) instead of a value.
		if (resolved->kind == source_kind::Clause && !(!t.domains.empty() && t.domains[at].kind == domain_kind::FallThrough))
		{
			// The coalesced answer may come from the override's table, whose
			// same-named column is as much a source.
			std::pair<uint32_t, uint32_t> const read[] = {{earlier[resolved->index].table, resolved->column},
				{resolved->overrideColumn == UINT32_MAX ? UINT32_MAX : earlier[resolved->index + 1].table, resolved->overrideColumn}};
			for (auto const& [table, column] : read)
			{
				if (table == UINT32_MAX)
				{
					continue;
				}
				table_def const& source = tables.tables()[table];
				if (IsFallThroughKey(source, column))
				{
					ok = here.Fail("key '", b.target, "' reads column '",
						source.columns[column].name, "' of clause ", resolved->index, ", the fall-through key of table '",
						source.name, "'; that clause can answer from its blank run, with 0, which only a fall-through key "
						"holds");
					break;
				}
			}
		}
		out.keys[at] = *resolved;
	}
	for (size_t k = 0; k < keyColumns.size() && !whereLost; ++k)
	{
		if (!bound[k])
		{
			ok = here.Fail("key '", t.columns[keyColumns[k]].name, "' is not bound; where gives every key a source");
		}
	}

	// given: exactly one source per table input, in input order.
	out.inputs = shared_array<resolved_source>(t.inputs.size());
	bound.assign(t.inputs.size(), 0);
	std::vector<uint8_t> usable(t.inputs.size(), 0);
	bool                 givenLost = false;
	for (clause_bind const& b : c.given)
	{
		uint32_t input = UINT32_MAX;
		for (uint32_t i = 0; i < t.inputs.size() && input == UINT32_MAX; ++i)
		{
			if (t.inputs[i].name == b.target)
			{
				input = i;
			}
		}
		if (input == UINT32_MAX)
		{
			ok        = here.Fail("given names input '", b.target, "', which the table does not declare; given binds the table's inputs");
			givenLost = true;
			continue;
		}
		if (bound[input])
		{
			ok = here.Fail("given binds input '", b.target, "' twice");
			continue;
		}
		bound[input] = 1;
		auto resolved = ResolveSource(b.from, t.inputs[input].type, &t.inputs[input],
			cc(std::string("input '"), b.target, "'"), self, def, earlier, tables, here);
		if (!resolved)
		{
			ok = false;
			continue;
		}
		out.inputs[input] = *resolved;
		usable[input]     = 1;
	}
	for (uint32_t i = 0; i < t.inputs.size() && !givenLost; ++i)
	{
		if (!bound[i])
		{
			ok = here.Fail("input '", t.inputs[i].name, "' is not bound; given gives every input of the table a source");
		}
	}
	// P13: the instance keeps the previous value of every machine input, read
	// once per step through its getter, and an edge crosses from it. A literal
	// never moves, so its edge never holds. A state column or an earlier
	// clause is a value of this step's own making, with no previous value kept.
	// An input whose binding was refused has no source to judge.
	for (column_def const& col : t.columns)
	{
		if (!col.edge || !usable[col.input])
		{
			continue;
		}
		resolved_source const& from = out.inputs[col.input];
		if (from.kind == source_kind::Input)
		{
			// The previous value kept is the getter's own cell; an int's is not a double.
			if (from.intToReal)
			{
				ok = here.Fail("input '", t.inputs[col.input].name, "' is read by edge '", col.name,
					"', which compares it with its value on the previous step; an int machine input has no previous double");
			}
			continue;
		}
		std::string origin;
		switch (from.kind)
		{
		case source_kind::State:   origin = cc(std::string("state column '"), def.state[from.index].name, "'"); break;
		case source_kind::Left:    origin = cc(std::string("left state column '"), def.state[from.index].name, "'"); break;
		case source_kind::Clause:
			origin = cc(std::string("column '"), tables.tables()[earlier[from.index].table].columns[from.column].name,
				"' of clause ", from.index);
			break;
		case source_kind::Literal: origin = "a literal"; break;
		case source_kind::Input:   break;   // continued above
		}
		ok = here.Fail("input '", t.inputs[col.input].name, "' is read by edge '", col.name,
			"', which compares it with its value on the previous step; it comes from a machine input's getter, and here from ",
			origin);
	}

	// set: each a value column into a state column of its type. Two clauses
	// writing one column are ordered by position; one clause writing a column
	// twice has no order, so it is refused.
	out.sets = shared_array<std::pair<uint32_t, uint32_t>>(c.set.size());
	uint32_t written = 0;
	for (set_state const& s : c.set)
	{
		uint32_t state = UINT32_MAX;
		for (uint32_t i = 0; i < def.state.size() && state == UINT32_MAX; ++i)
		{
			if (def.state[i].name == s.state)
			{
				state = i;
			}
		}
		if (state == UINT32_MAX)
		{
			ok = here.Fail("set writes state column '", s.state,
				"', which the machine does not declare");
			continue;
		}
		bool twice = false;
		for (uint32_t e = 0; e < written; ++e)
		{
			twice = twice || out.sets[e].second == state;
		}
		if (twice)
		{
			ok = here.Fail("set writes state column '", s.state, "' twice");
			continue;
		}
		auto column = tables.FindColumn(out.table, s.column);
		if (!column)
		{
			ok = here.Fail("set reads column '", s.column, "', which the table does not have");
			continue;
		}
		if (t.pick == pick_policy::Or && *column != t.output)
		{
			ok = here.Fail("set reads column '", s.column, "', which answers only its output '", t.columns[t.output].name, "'");
			continue;
		}
		column_type const type = t.columns[*column].type;
		if (!IsScalarValue(type))
		{
			ok = here.Fail("set reads column '", s.column, "', a ",
				TypeName(type), "; a state column is written from a value column");
			continue;
		}
		if (type != def.state[state].type)
		{
			ok = here.Fail("set writes ", TypeName(def.state[state].type), " state column '",
				s.state, "' from column '", s.column, "', a ", TypeName(type));
			continue;
		}
		out.sets[written++] = {*column, state};
	}

	if (!c.emit.empty())
	{
		auto column = tables.FindColumn(out.table, c.emit);
		bool hasCommand = false;
		for (column_def const& col : t.columns)
		{
			hasCommand = hasCommand || col.type == column_type::Command;
		}
		if (t.pick == pick_policy::Or)
		{
			ok = here.Fail("the clause emits '", c.emit, "', and an or table answers the OR of every row that holds, which may be several rows; it has no one row to emit");
		}
		else if (!hasCommand)
		{
			ok = here.Fail("the clause emits '", c.emit, "', and the table has no command column or suffix to emit");
		}
		else if (!column || t.columns[*column].type != column_type::Command)
		{
			ok = here.Fail("the clause emits '", c.emit, "', which is not a command column of the table");
		}
		else
		{
			out.emit = *column;
		}
	}

	if (c.overrides != UINT32_MAX)
	{
		// What the clause writes and reads is compared with the clause it overrides only once it
		// resolved: a refused set or key has nothing to compare.
		bool const follows = OverridesPrecedingClause(c, self, here);
		if (follows && ok && CheckOverride(c, out, def, earlier, tables, here)
			&& LevelOverride(out, earlier[c.overrides], tables.tables()[earlier[c.overrides].table], c.overrides, here))
		{
			out.overrides = c.overrides;
		}
		else
		{
			ok = false;
		}
	}
	if (!ok)
	{
		return std::nullopt;
	}
	return out;
}

// Whether the clause reads left.<col> anywhere: legal in a bridge clause only.
bool ReadsLeft(resolved_clause const& clause)
{
	for (auto const* sources : {&clause.keys, &clause.inputs})
	{
		for (resolved_source const& from : *sources)
		{
			if (from.kind == source_kind::Left)
			{
				return true;
			}
		}
	}
	return false;
}

// A bridge clause names its column by its keys (owner, 2026-11-20): it binds one
// key to left.<c> and one to state.<c>, c a hash state column, and that exact
// pair is what it answers. Neither key falls through, since a blank from or to
// would be an exit or an entry, which have tables of their own. It bridges one
// column, so every left source names c. It overrides nothing: a bridge may miss,
// and an override's base always answers.
bool ResolveBridge(resolved_clause& clause, add_clause const& c, machine_def const& def, schema const& tables,
	place const& here)
{
	if (c.overrides != UINT32_MAX)
	{
		return here.Fail("a bridge clause overrides clause ", c.overrides,
			"; a bridge may miss, so it is no base, and it overrides nothing");
	}
	table_def const& t = tables.tables()[clause.table];
	uint32_t left = UINT32_MAX;
	for (size_t k = 0; k < clause.keys.size(); ++k)
	{
		resolved_source const& from = clause.keys[k];
		if (from.kind != source_kind::Left)
		{
			continue;
		}
		if (left != UINT32_MAX && left != from.index)
		{
			return here.Fail("a bridge clause keys on left state columns '", def.state[left].name,
				"' and '", def.state[from.index].name, "'; a bridge bridges one column");
		}
		left = from.index;
	}
	if (left == UINT32_MAX || def.state[left].type != column_type::Hash)
	{
		return here.Fail("a bridge clause binds no key to left.<col> of a hash state column; a "
			"bridge keys on the state left (left.<col>) and the state entered (state.<col>)");
	}
	for (resolved_source const& from : clause.inputs)
	{
		if (from.kind == source_kind::Left && from.index != left)
		{
			return here.Fail("a bridge clause on column '", def.state[left].name,
				"' reads left state column '", def.state[from.index].name, "'; a bridge reads only its own column's left");
		}
	}
	bool entered = false;
	for (size_t k = 0; k < clause.keys.size(); ++k)
	{
		resolved_source const& from = clause.keys[k];
		bool const pair = (from.kind == source_kind::Left || from.kind == source_kind::State) && from.index == left;
		if (!pair)
		{
			continue;
		}
		entered = entered || from.kind == source_kind::State;
		uint32_t const column = KeyColumn(t, k);
		if (IsFallThroughKey(t, column))
		{
			return here.Fail("a bridge clause binds fall-through key '", t.columns[column].name,
				"' to ", from.kind == source_kind::Left ? "left." : "state.", def.state[left].name,
				"; a bridge's from and to keys never fall through (a blank one is an exit or an entry)");
		}
	}
	if (!entered)
	{
		return here.Fail("a bridge clause keys on left.", def.state[left].name, " and binds no key to state.",
			def.state[left].name, "; a bridge keys on the state left and the state entered");
	}
	clause.bridges = left;
	return true;
}

// Which hash state columns' change runs each entry or exit clause on a step
// (Part 4, owner 2026-10-19): the columns it keys on as state.<col>, read off
// its where. Clauses that read one another (a clause source, either way), and
// an override with the clause it overrides, run as one group on the union of
// their columns, so a step never runs a reader whose source it skipped; a
// group keying on no state column runs on any change of state, as every
// clause did before.
void EnteredOn(machine_def const& def, shared_array<resolved_clause>& clauses)
{
	std::vector<uint32_t> group(clauses.size());
	for (uint32_t i = 0; i < clauses.size(); ++i)
	{
		group[i] = i;
	}
	auto root = [&](uint32_t i)
	{
		while (group[i] != i)
		{
			i = group[i];
		}
		return i;
	};
	for (uint32_t i = 0; i < clauses.size(); ++i)
	{
		// An override runs only when the clause it overrides answered, so the
		// two run on one test.
		if (clauses[i].overrides != UINT32_MAX)
		{
			group[root(i)] = root(clauses[i].overrides);
		}
		for (auto const* sources : {&clauses[i].keys, &clauses[i].inputs})
		{
			for (resolved_source const& from : *sources)
			{
				if (from.kind == source_kind::Clause)
				{
					group[root(i)] = root(from.index);
				}
			}
		}
	}
	std::vector<std::vector<uint32_t>> columns(clauses.size());
	for (uint32_t i = 0; i < clauses.size(); ++i)
	{
		for (resolved_source const& from : clauses[i].keys)
		{
			if (from.kind == source_kind::State && def.state[from.index].type == column_type::Hash)
			{
				columns[root(i)].push_back(from.index);
			}
		}
	}
	std::vector<uint32_t> hashed;
	for (uint32_t s = 0; s < def.state.size(); ++s)
	{
		if (def.state[s].type == column_type::Hash)
		{
			hashed.push_back(s);
		}
	}
	// One buffer for every clause that runs on any change.
	immutable_array<uint32_t> const every = immutable_array<uint32_t>::FromArray(hashed.data(), hashed.size());
	for (uint32_t i = 0; i < clauses.size(); ++i)
	{
		std::vector<uint32_t> on = columns[root(i)];
		std::sort(on.begin(), on.end());
		on.erase(std::unique(on.begin(), on.end()), on.end());
		clauses[i].enteredOn = on.empty() ? every : immutable_array<uint32_t>::FromArray(on.data(), on.size());
	}
}

}

namespace detail
{

std::string ClauseSegment(size_t list, size_t index, std::string_view table)
{
	return cc(std::string(kListNames[list]), " clause ", index, " (table '", table, "')");
}

std::string ClausePlace(std::string_view machine, size_t list, size_t index, std::string_view table)
{
	return cc(std::string("machine '"), machine, "' ", ClauseSegment(list, index, table));
}

std::optional<machine_def> ResolveMachine(create_machine const& definition, schema const& tables, load_record& record)
{
	// The reader declares a machine by a bare word, never an empty one.
	assert(!definition.name.empty());
	machine_def def;
	def.name = std::string(definition.name);
	def.line = definition.line;
	place const machine{site(record, "machine " + def.name), definition.line};
	// Inputs and state are independent of each other; a clause reads both, so none is checked
	// while either is refused.
	auto       inputs = ResolveInputs(definition, machine);
	auto       state  = ResolveState(definition, machine);
	if (!inputs || !state)
	{
		return std::nullopt;
	}
	def.inputs = std::move(*inputs);
	def.state  = std::move(*state);
	bool ok    = true;
	// Built here and frozen into def at the end: clauses are written by position while they resolve.
	std::array<shared_array<resolved_clause>, kTriggerCount> lists;
	for (size_t list = 0; list < kTriggerCount; ++list)
	{
		std::span<add_clause const> clauses = ListOf(definition, list);
		lists[list] = shared_array<resolved_clause>(clauses.size());
		for (uint32_t i = 0; i < clauses.size(); ++i)
		{
			place const here{machine.at.Under(ClauseSegment(list, i, clauses[i].table)), clauses[i].line};
			// Only the clauses before this one are resolved; a clause reads no later one. A clause
			// that is refused stays unresolved, and the clauses that read it are skipped.
			auto clause = ResolveClause(clauses[i], i, def, std::span<resolved_clause const>(lists[list].begin(), i),
				tables, here);
			if (!clause)
			{
				ok = false;
				continue;
			}
			// A state is entered when a hash column of next differs from current
			// at the end of the step, and entry runs once, after the step list: a
			// hash an entry clause wrote would be a transition that never gets an
			// entry of its own (R6's state function would never start). Exit runs
			// on that same test, keyed on the state being left: a hash it wrote
			// would overrule the step list's transition with a choice made from
			// the old state. Int and double columns are data, and both may write
			// them.
			if (list == size_t(trigger::Bridge))
			{
				if (!ResolveBridge(*clause, clauses[i], def, tables, here))
				{
					ok = false;
					continue;
				}
			}
			else if (ReadsLeft(*clause))
			{
				ok = here.Fail("the clause reads a left.<col> source, the state a bridge leaves; only a bridge clause "
					"reads one");
				continue;
			}
			bool writesHash = false;
			for (auto const& [column, stateColumn] : clause->sets)
			{
				if (def.state[stateColumn].type != column_type::Hash || writesHash)
				{
					continue;
				}
				if (list == size_t(trigger::Entry))
				{
					writesHash = true;
					ok         = here.Fail("an entry clause sets hash state column '", def.state[stateColumn].name,
						"': entry runs once per step, after the step list, so a state it moved to would get no entry of "
						"its own; a transition belongs in the step list");
				}
				else if (list == size_t(trigger::Exit))
				{
					writesHash = true;
					ok         = here.Fail("an exit clause sets hash state column '", def.state[stateColumn].name,
						"': exit runs when the step list has chosen a state, keyed on the one being left, so its write "
						"would overrule that choice; a transition belongs in the step list");
				}
				else if (list == size_t(trigger::Bridge))
				{
					writesHash = true;
					ok         = here.Fail("a bridge clause sets hash state column '", def.state[stateColumn].name,
						"': a bridge runs when the step list has chosen a state, so its write would overrule that "
						"choice; a transition belongs in the step list");
				}
			}
			if (writesHash)
			{
				continue;
			}
			if (clause->overrides != UINT32_MAX)
			{
				lists[list][clause->overrides].overriddenBy = i;
			}
			lists[list][i] = std::move(*clause);
		}
	}
	if (!ok)
	{
		return std::nullopt;
	}
	EnteredOn(def, lists[size_t(trigger::Entry)]);
	EnteredOn(def, lists[size_t(trigger::Exit)]);
	for (size_t list = 0; list < kTriggerCount; ++list)
	{
		def.lists[list] = std::move(lists[list]);
	}
	return def;
}

}

namespace
{

// Which tables the proof read, so a change to any of them makes the machine
// stale: the tables its clauses pick from, and the tables their domains read.
// Each generation is the one of the version the proof read, taken with it.
struct watch_list
{
	std::vector<detail::watched_table> tables;   // distinct

	void Add(uint32_t table, TableVersion const& version)
	{
		for (detail::watched_table const& w : tables)
		{
			if (w.table == table)
			{
				return;
			}
		}
		tables.push_back(detail::watched_table{table, version.Generation()});
	}
};

// Calls visit(row) for each version row a proved clause can answer from, until
// it returns false: the rows a best clause's layout reaches (a row no pick
// reaches answers nothing), or every row of a weighted or an or clause's runs.
// Returns whether every row was visited.
template<typename Visit>
bool EachAnswerRow(detail::prepared_clause const& clause, Visit&& visit)
{
	for (uint32_t row : clause.runs.layout.lists)
	{
		if (!visit(row))
		{
			return false;
		}
	}
	for (detail::row_span const& run : clause.rowRuns)
	{
		for (uint32_t row = run.first; row < run.first + run.count; ++row)
		{
			if (!visit(row))
			{
				return false;
			}
		}
	}
	return true;
}

int64_t ValueAt(table_rows const& rows, uint32_t row, uint32_t column)
{
	return rows.cells[size_t(row) * rows.valueCount + rows.slot[column]].i;
}

// The clause's key domain, read from its sources. A source that closes its key
// gives the values it can hold: a hash state column its members, a best or
// weighted earlier clause the values of the column read in the rows it can
// answer from, a literal its value. Any other source closes nothing (a machine
// input, an int or double state column, an or clause's flags, since the OR of
// any subset of its rows may come out), and the key keeps the table's declared
// domain; an or or a weighted table declares none, so its key is over its rows.
// Rows-declared keys then contribute the sub-tuples the rows name, crossed
// with the rest, as a load's domain does.
void ClauseDomain(machine_def const& def, resolved_clause const& clause,
	std::span<detail::prepared_clause const> earlier, relation_store const& store, watch_list& watch,
	detail::key_domains& out)
{
	table_def const& t    = store.definition().tables()[clause.table];
	size_t const     keys = clause.keys.size();
	out.Reset(keys);
	for (uint32_t k = 0; k < keys; ++k)
	{
		resolved_source const& from   = clause.keys[k];
		std::vector<int64_t>&  values = out.values[k];
		bool                   closed = true;
		switch (from.kind)
		{
		case source_kind::State:
		case source_kind::Left:
			closed = def.state[from.index].type == column_type::Hash;
			if (closed)
			{
				values.assign(def.state[from.index].members.begin(), def.state[from.index].members.end());
			}
			break;
		case source_kind::Literal:
			values.assign(1, from.literal.i);
			break;
		case source_kind::Clause:
		{
			detail::prepared_clause const& source = earlier[from.index];
			table_rows const&              rows   = version_access::Rows(*source.version);
			closed = version_access::Def(*source.version).pick != pick_policy::Or;
			if (closed)
			{
				EachAnswerRow(source, [&](uint32_t row)
				{
					values.push_back(ValueAt(rows, row, from.column));
					return true;
				});
				// The coalesced answer: where the override hits, its row's
				// column of the same name is what the key reads.
				if (from.overrideColumn != UINT32_MAX)
				{
					detail::prepared_clause const& over     = earlier[from.index + 1];
					table_rows const&              overRows = version_access::Rows(*over.version);
					EachAnswerRow(over, [&](uint32_t row)
					{
						values.push_back(ValueAt(overRows, row, from.overrideColumn));
						return true;
					});
				}
				std::sort(values.begin(), values.end());
				values.erase(std::unique(values.begin(), values.end()), values.end());
			}
			break;
		}
		case source_kind::Input:
			closed = false;
			break;
		}
		// A fall-through key is open whatever feeds it: a value with no run
		// falls through to the blank run, so a source's values need no run of
		// their own.
		bool const fallThrough = !t.domains.empty() && t.domains[k].kind == domain_kind::FallThrough;
		if (closed && !fallThrough)
		{
			continue;
		}
		values.clear();
		if (t.domains.empty())
		{
			out.overRows[k] = 1;
			continue;
		}
		domain_def const&               declared = t.domains[k];
		counted_ptr<TableVersion const> foreign;
		if (declared.kind == domain_kind::Column)
		{
			foreign = store.Version(declared.table);
			watch.Add(declared.table, *foreign);
		}
		detail::DeclaredDomain(declared, foreign ? &version_access::Def(*foreign) : nullptr,
			foreign ? &version_access::Rows(*foreign) : nullptr, k, out);
	}
}

// Whether clause reads, or overrides, a clause of its list that was refused, which has no proof
// (a refused clause's version is null): proving it would read what is not there.
bool ReadsRefused(resolved_clause const& clause, std::span<detail::prepared_clause const> earlier)
{
	if (clause.overrides != UINT32_MAX && !earlier[clause.overrides].version)
	{
		return true;
	}
	for (resolved_source const& from : clause.keys)
	{
		if (from.kind != source_kind::Clause)
		{
			continue;
		}
		if (!earlier[from.index].version || (from.overrideColumn != UINT32_MAX && !earlier[from.index + 1].version))
		{
			return true;
		}
	}
	return false;
}

// Per tuple of domains, the table inputs its run needs read: bit i when a row
// of the run gives input i a band narrower than its whole range. A blank band
// is the whole range (only a ranged input takes one), so a run of blanks
// answers alike whatever the input holds. An input a use other than a plain
// band reads (an edge, a ranking flags or bridge column), or an unranged one,
// is needed by every run. Empty past 64 inputs: a step then reads them all.
immutable_array<uint64_t> RunNeeds(table_def const& t, TableVersion const& version, detail::key_domains const& domains)
{
	if (t.inputs.size() > 64)
	{
		return {};
	}
	uint64_t always = 0;
	uint64_t banded = 0;   // the inputs some plain band column reads
	for (size_t i = 0; i < t.inputs.size(); ++i)
	{
		always |= t.inputs[i].ranged ? 0 : uint64_t(1) << i;
	}
	for (column_def const& col : t.columns)
	{
		if (col.input == UINT32_MAX)
		{
			continue;
		}
		uint64_t const bit = uint64_t(1) << col.input;
		if (col.type == column_type::Band && !col.edge)
		{
			banded |= bit;
		}
		else
		{
			always |= bit;
		}
	}
	table_rows const&  rows = version_access::Rows(version);
	size_t const       keys = domains.overRows.size();
	std::vector<cell>  key(keys);
	shared_array<uint64_t> needs(domains.count);
	for (size_t tuple = 0; tuple < domains.count; ++tuple)
	{
		int64_t const* values = domains.tuples.data() + tuple * keys;
		for (size_t k = 0; k < keys; ++k)
		{
			key[k] = cell::Integer(values[k]);
		}
		uint64_t        need = always;
		// A table with no keys is one run, of every row.
		row_range const run  = keys == 0 ? row_range{0, rows.RowCount()} : version.FindOrdered(key);
		for (size_t row = run.first; row < run.last; ++row)
		{
			for (uint32_t c = 0; c < t.columns.size(); ++c)
			{
				column_def const& col = t.columns[c];
				if (col.input == UINT32_MAX || (banded & (uint64_t(1) << col.input)) == 0 || col.type != column_type::Band)
				{
					continue;
				}
				input_def const& in   = t.inputs[col.input];
				cell const       band = rows.cells[row * rows.valueCount + rows.slot[c]];
				if (band.v[0] > in.lo || band.v[1] < in.hi)
				{
					need |= uint64_t(1) << col.input;
				}
			}
		}
		needs[tuple] = need;
	}
	return needs;
}

// The checks' own entries, one per run that does not hold, at the clause: the clause says where,
// each entry says which run.
std::nullopt_t RecordRuns(std::vector<load_entry> const& refused, place const& here)
{
	for (load_entry const& entry : refused)
	{
		here.Fail(entry.text);
	}
	return std::nullopt;
}

// Cuts domains to the tuples version has rows for, in order.
void KeepTuplesWithRuns(TableVersion const& version, detail::key_domains& domains)
{
	size_t const      keys = domains.overRows.size();
	std::vector<cell> key(keys);
	size_t            kept = 0;
	for (size_t t = 0; t < domains.count; ++t)
	{
		int64_t const* tuple = domains.tuples.data() + t * keys;
		for (size_t k = 0; k < keys; ++k)
		{
			key[k] = cell::Integer(tuple[k]);
		}
		row_range const run = version.FindOrdered(key);
		if (run.first == run.last)
		{
			continue;
		}
		std::copy(tuple, tuple + keys, domains.tuples.data() + kept * keys);
		++kept;
	}
	domains.count = kept;
	domains.tuples.resize(kept * keys);
}

// Nothing, after an entry for each run that is not proved, when the clause does not hold.
std::optional<detail::prepared_clause> ProveClause(machine_def const& def, resolved_clause const& clause,
	std::span<detail::prepared_clause const> earlier, relation_store const& store, watch_list& watch,
	std::vector<run_note>* report, place const& here)
{
	table_def const& t = store.definition().tables()[clause.table];
	detail::prepared_clause out;
	out.version = store.Version(clause.table);
	watch.Add(clause.table, *out.version);
	table_rows const& rows = version_access::Rows(*out.version);

	detail::key_domains domains;
	ClauseDomain(def, clause, earlier, store, watch, domains);
	std::string tooLarge;
	if (!detail::ResolveDomain(rows, domains, tooLarge))
	{
		here.Fail(tooLarge);
		return std::nullopt;
	}
	// An override's or a bridge's table need not be total (Part 4, and owner
	// 2026-11-20 for a bridge): a tuple its rows have no run for is a miss at run
	// time, so only the runs present are proved.
	if (clause.overrides != UINT32_MAX || clause.bridges != UINT32_MAX)
	{
		KeepTuplesWithRuns(*out.version, domains);
	}

	// The load's own check, over the clause's domain: no row is fresh, and
	// nothing is changing, so a gap names the run's first row.
	std::vector<size_t> standing(rows.RowCount(), SIZE_MAX);
	detail::check_subject const subject{clause.table, &t, &rows, standing, {"row"}, "", "", false, "the clause's domain"};
	if (t.pick == pick_policy::Best)
	{
		detail::kept_runs kept;
		std::vector<load_entry> refused;
		if (!detail::CheckBest(subject, domains, refused, report, &kept))
		{
			return RecordRuns(refused, here);
		}
		// Proof only: a step reads cuts, groups and lists, never closed or
		// listed, and the vectors grew by appending, so they hold up to twice
		// what they use. A prepared clause keeps exact-size copies for the
		// machine's life.
		out.runs = detail::Freeze(kept);
		std::vector<uint32_t> axes;
		detail::LayoutAxes(t, axes);
		out.axisInputs = immutable_array<uint32_t>::FromArray(axes.data(), axes.size());
		if (t.ranking != UINT32_MAX)
		{
			out.rankingInput = t.columns[t.ranking].input;
		}
	}
	else
	{
		// An or pick always answers one value, the OR of its holding rows' flags
		// and 0 when none hold, so a tuple with no run is an empty run. A
		// weighted draw needs a row; Load proved every run's weights draw.
		std::vector<detail::row_span> runs;
		std::vector<load_entry> refused;
		if (!detail::CheckRuns(subject, domains, t.pick == pick_policy::Weighted, refused, report, runs))
		{
			return RecordRuns(refused, here);
		}
		out.rowRuns = immutable_array<detail::row_span>::FromArray(runs.data(), runs.size());
	}
	out.tupleCount = domains.count;
	out.tuples     = immutable_array<int64_t>::FromArray(domains.tuples.data(), domains.tuples.size());
	out.runNeeds   = RunNeeds(t, *out.version, domains);

	// A hash a set can write must name a member of its state column, since the
	// next state is always one. Read off the rows the clause can answer from; each set column is
	// its own fault, and the first row that breaks one stands for the rest of that column.
	bool members = true;
	for (auto const& [column, state] : clause.sets)
	{
		state_column const& target = def.state[state];
		if (target.type != column_type::Hash)
		{
			continue;
		}
		uint32_t bad = UINT32_MAX;
		EachAnswerRow(out, [&](uint32_t row)
		{
			if (std::binary_search(target.members.begin(), target.members.end(), ValueAt(rows, row, column)))
			{
				return true;
			}
			bad = row;
			return false;
		});
		if (bad != UINT32_MAX)
		{
			members = here.Fail("row ", bad, " (owner ", rows.owners[bad],
				") sets state column '", target.name, "' from column '", t.columns[column].name, "' to ",
				ValueAt(rows, bad, column), ", which is not one of its members");
		}
	}
	if (!members)
	{
		return std::nullopt;
	}

	return out;
}

// Whether a command cell is the empty list `()`, which is nothing to run.
bool IsEmptyCommand(std::string_view command)
{
	size_t opens = 0;
	size_t closes = 0;
	for (char c : command)
	{
		if (c == '(')
		{
			++opens;
		}
		else if (c == ')')
		{
			++closes;
		}
		else if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
		{
			return false;
		}
	}
	return opens == 1 && closes == 1;
}

// A step clause's command is for staying (owner, 2026-11-20): a step that changes a
// hash column the clause sets returns none of its command, since the column's
// transition tables give that step's list. A row that changes the column every time it
// answers (its key for the column, bound to state.<col>, and its set cell both
// non-blank and different) would carry a command that can never run, so it is
// refused. A blank key changes the column only sometimes, and its command runs on
// the steps where the column stays. A state.<col> key reads next as written so far, so
// where an earlier step clause (not the base an override is keyed with) sets the column,
// the key is not where the step began and a differing row may be a net stay: such a
// column is not checked here, and the run-time rule alone applies (review m11).
bool CheckStayingCommands(machine_def const& def, std::span<resolved_clause const> earlier,
	resolved_clause const& clause, detail::prepared_clause const& proved, place const& here)
{
	if (clause.emit == UINT32_MAX)
	{
		return true;
	}
	TableVersion const& version = *proved.version;
	table_def const&    t       = version_access::Def(version);
	table_rows const&   rows    = version_access::Rows(version);
	bool                ok      = true;
	for (auto const& [column, state] : clause.sets)
	{
		if (def.state[state].type != column_type::Hash)
		{
			continue;
		}
		bool movedBefore = false;
		for (uint32_t e = 0; e < earlier.size(); ++e)
		{
			if (e == clause.overrides)
			{
				continue;
			}
			for (auto const& [earlierColumn, earlierState] : earlier[e].sets)
			{
				movedBefore = movedBefore || earlierState == state;
			}
		}
		if (movedBefore)
		{
			continue;
		}
		for (size_t k = 0; k < clause.keys.size(); ++k)
		{
			if (clause.keys[k].kind != source_kind::State || clause.keys[k].index != state)
			{
				continue;
			}
			uint32_t const key = KeyColumn(t, k);
			uint32_t       bad = UINT32_MAX;
			EachAnswerRow(proved, [&](uint32_t row)
			{
				int64_t const from = ValueAt(rows, row, key);
				int64_t const to   = ValueAt(rows, row, column);
				std::string const& command = rows.commands[size_t(row) * rows.commandCount + rows.slot[clause.emit]];
				if (from != 0 && to != 0 && from != to && !IsEmptyCommand(command))
				{
					bad = row;
					return false;
				}
				return true;
			});
			if (bad != UINT32_MAX)
			{
				ok = here.Fail("row ", bad, " (owner ", rows.owners[bad],
					") always changes state column '", def.state[state].name, "' (its key '", t.columns[key].name,
					"' and its set from '", t.columns[column].name, "' differ) and carries the command '",
					rows.commands[size_t(bad) * rows.commandCount + rows.slot[clause.emit]],
					"'; a step row's command runs only while its columns stay, so move the command to an entry, exit or "
					"bridge table");
			}
		}
	}
	return ok;
}

// A bridge runs only on a step that changed its column, so a row keyed from a value to
// that same value can never answer: the load refuses it as a dead row (review m9).
bool CheckBridgeRows(machine_def const& def, resolved_clause const& clause, detail::prepared_clause const& proved,
	place const& here)
{
	uint32_t from = UINT32_MAX;
	uint32_t to   = UINT32_MAX;
	for (size_t k = 0; k < clause.keys.size(); ++k)
	{
		if (clause.keys[k].index != clause.bridges)
		{
			continue;
		}
		if (clause.keys[k].kind == source_kind::Left)
		{
			from = uint32_t(k);
		}
		else if (clause.keys[k].kind == source_kind::State)
		{
			to = uint32_t(k);
		}
	}
	// ResolveBridge sets clause.bridges only after finding a key on left.<c> and one
	// on state.<c> (it refuses "binds no key to left" and "binds no key to state").
	assert(from != UINT32_MAX && to != UINT32_MAX);
	TableVersion const& version = *proved.version;
	table_def const&    t       = version_access::Def(version);
	table_rows const&   rows    = version_access::Rows(version);
	uint32_t const      fromKey = KeyColumn(t, from);
	uint32_t const      toKey   = KeyColumn(t, to);
	uint32_t            bad     = UINT32_MAX;
	EachAnswerRow(proved, [&](uint32_t row)
	{
		if (ValueAt(rows, row, fromKey) == ValueAt(rows, row, toKey))
		{
			bad = row;
			return false;
		}
		return true;
	});
	if (bad != UINT32_MAX)
	{
		return here.Fail("row ", bad, " (owner ", rows.owners[bad],
			") bridges state column '", def.state[clause.bridges].name, "' from a value to itself (keys '",
			t.columns[fromKey].name, "' and '", t.columns[toKey].name, "' are equal); a bridge runs only when its "
			"column changes, so the row can never answer");
	}
	return true;
}

// What a step depends on beyond state, inputs and proved rows, or a value that
// differs on a repeat: a draw (the seed), a crossing (the previous value), a
// script (the host, unwatched), or rows a store can change. Every list counts,
// so an exclusion needs no argument about which lists a repeat runs.
bool RepeatsItsNoOp(table_def const& table)
{
	if (table.pick == pick_policy::Weighted || table.edges || !table.read_only)
	{
		return false;
	}
	return std::none_of(table.columns.begin(), table.columns.end(),
		[](column_def const& column) { return column.type == column_type::Condition; });
}

detail::repeat_plan PlanRepeat(machine_access::Data const& machine, schema const& tables)
{
	detail::repeat_plan      plan;
	detail::machine_def const& def = machine.def;
	// Watched is wider than the clauses' tables: a domain read from a mutable table.
	for (detail::watched_table const& watched : machine.watched)
	{
		if (!RepeatsItsNoOp(tables.tables()[watched.table]))
		{
			return plan;
		}
	}

	shared_array<std::vector<float>> edges(def.inputs.size());
	shared_array<uint8_t>            exact(def.inputs.size(), uint8_t(0));
	for (size_t i = 0; i < def.inputs.size(); ++i)
	{
		exact[i] = def.inputs[i].type != column_type::Double;
	}
	for (size_t list = 0; list < kTriggerCount; ++list)
	{
		for (uint32_t c = 0; c < def.lists[list].size(); ++c)
		{
			resolved_clause const& clause  = def.lists[list][c];
			TableVersion const&    version = *machine.lists[list][c].version;
			table_def const&       table   = version_access::Def(version);
			table_rows const&      rows    = version_access::Rows(version);
			for (resolved_source const& key : clause.keys)
			{
				if (key.kind == source_kind::Input)
				{
					exact[key.index] = 1;
				}
			}
			for (uint32_t in = 0; in < clause.inputs.size(); ++in)
			{
				resolved_source const& from = clause.inputs[in];
				// A state, an earlier clause's answer or a literal moves only with
				// what is already compared.
				if (from.kind != source_kind::Input)
				{
					continue;
				}
				if (table.inputs[in].type != column_type::Double || table.inputs[in].cyclic)
				{
					exact[from.index] = 1;
					continue;
				}
				for (uint32_t col = 0; col < table.columns.size(); ++col)
				{
					if (table.columns[col].type != column_type::Band || table.columns[col].input != in)
					{
						continue;
					}
					for (size_t r = 0; r < rows.RowCount(); ++r)
					{
						cell const band = rows.cells[r * rows.valueCount + rows.slot[col]];
						edges[from.index].push_back(band.v[0]);
						edges[from.index].push_back(band.v[1]);
					}
				}
			}
		}
	}

	shared_array<detail::input_watch> watches(def.inputs.size());
	std::vector<float>                flat;
	for (size_t i = 0; i < def.inputs.size(); ++i)
	{
		std::vector<float>& own = edges[i];
		std::sort(own.begin(), own.end());
		own.erase(std::unique(own.begin(), own.end()), own.end());
		watches[i].exact = exact[i] != 0;
		watches[i].first = static_cast<uint32_t>(flat.size());
		if (exact[i] == 0)
		{
			watches[i].count = static_cast<uint32_t>(own.size());
			flat.insert(flat.end(), own.begin(), own.end());
		}
	}
	plan.repeatable = true;
	plan.inputs     = immutable_array<detail::input_watch>::FromArray(watches.data(), watches.size());
	plan.edges      = immutable_array<float>::FromArray(flat.data(), flat.size());
	return plan;
}

}

bool CheckMachine(create_machine const& definition, schema const& tables, load_record& record)
{
	return detail::ResolveMachine(definition, tables, record).has_value();
}

Machine::Machine(std::unique_ptr<Data>&& data) : _data(std::move(data)) {}

counted_ptr<Machine const> machine_access::Make(std::unique_ptr<Data>&& data)
{
	return UncountedWrap(static_cast<Machine const*>(new Machine(std::move(data))));
}

Machine::~Machine() = default;

void Machine::Release() const
{
	if (_refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
	{
		delete this;
	}
}

std::string_view Machine::name() const
{
	return _data->def.name;
}

bool Machine::Stale(relation_store const& store) const
{
	// A store of another schema may have fewer tables; it cannot be the one
	// proved against, and indexing it would read past its tables.
	size_t const tableCount = store.definition().tables().size();
	for (detail::watched_table const& w : _data->watched)
	{
		if (w.table >= tableCount || store.Generation(w.table) != w.generation)
		{
			return true;
		}
	}
	return false;
}

std::span<uint32_t const> Machine::EnteredOn(trigger list, uint32_t clause) const
{
	if (list != trigger::Entry && list != trigger::Exit)
	{
		return {};
	}
	// The caller's own emitted piece names the clause, so one out of range is the caller's defect.
	auto const& clauses = _data->def.lists[size_t(list)];
	assert(clause < clauses.size());
	immutable_array<uint32_t> const& columns = clauses[clause].enteredOn;
	return std::span<uint32_t const>(columns.begin(), columns.size());
}

counted_ptr<Machine const> Prepare(create_machine const& definition, relation_store const& store,
	std::vector<run_note>* report, load_record& record)
{
	// As a load's: cleared, and left empty by a refusal, which says why.
	if (report)
	{
		report->clear();
	}
	schema const& tables   = store.definition();
	auto          resolved = detail::ResolveMachine(definition, tables, record);
	if (!resolved)
	{
		return nullptr;
	}
	auto data = std::make_unique<machine_access::Data>();
	data->def = std::move(*resolved);
	place const machine{detail::site(record, "machine " + data->def.name), definition.line};
	watch_list  watch;
	bool        ok = true;
	// Built here and frozen into data once every clause is proved.
	std::array<shared_array<detail::prepared_clause>, kTriggerCount> prepared;
	for (size_t list = 0; list < kTriggerCount; ++list)
	{
		immutable_array<resolved_clause> const& clauses = data->def.lists[list];
		std::span<add_clause const> const    written = ListOf(definition, list);
		prepared[list] = shared_array<detail::prepared_clause>(clauses.size());
		for (uint32_t i = 0; i < clauses.size(); ++i)
		{
			std::span<detail::prepared_clause const> const earlier(prepared[list].begin(), i);
			// A clause that reads or overrides a clause refused here has nothing to read: its entry is
			// the reader's.
			if (ReadsRefused(clauses[i], earlier))
			{
				ok = false;
				continue;
			}
			place const here{machine.at.Under(detail::ClauseSegment(list, i, tables.tables()[clauses[i].table].name)),
				written[i].line};
			auto proved = ProveClause(data->def, clauses[i], earlier, store, watch, report, here);
			if (!proved)
			{
				ok = false;
				continue;
			}
			if (list == size_t(trigger::Step)
				&& !CheckStayingCommands(data->def, std::span<resolved_clause const>(clauses.begin(), i), clauses[i], *proved,
					here))
			{
				ok = false;
				continue;
			}
			if (list == size_t(trigger::Bridge) && !CheckBridgeRows(data->def, clauses[i], *proved, here))
			{
				ok = false;
				continue;
			}
			prepared[list][i] = std::move(*proved);
		}
	}
	if (!ok)
	{
		if (report)
		{
			report->clear();
		}
		return nullptr;
	}
	for (size_t list = 0; list < kTriggerCount; ++list)
	{
		data->lists[list] = std::move(prepared[list]);
	}
	data->watched = immutable_array<detail::watched_table>::FromArray(watch.tables.data(), watch.tables.size());
	data->repeat  = PlanRepeat(*data, tables);
	return machine_access::Make(std::move(data));
}

}
