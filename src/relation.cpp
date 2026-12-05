#include "tabular/relation.h"

#include "command_text.h"
#include "float_text.h"
#include "load_entries.h"
#include "relation_internal.h"
#include "version_checks.h"

#include "Support/strings.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <utility>

namespace tabular
{

namespace
{

// Keys and orders compare by equality, which only an integer value gives:
// doubles fail on NaN and -0.0, and conditions and commands are not values.
bool ComparesByEquality(column_type type)
{
	return type == column_type::Hash || type == column_type::Flags || type == column_type::Int;
}

// A key needs equality only. Interned strings have it, so a string can be a
// key; it has no order worth sorting by, so it cannot be in one.
bool CanBeKey(column_type type)
{
	return ComparesByEquality(type) || type == column_type::String;
}

// Where a schema problem is: the table, then the column, input or key it
// names. Counts what it records, so a phase that found a problem is told by the
// count moving; Block counts a table left unchecked because a table it depends
// on was refused, whose entry is that table's own.
struct schema_place
{
	detail::site at;   // the table's own place; an item is at.Under(item)
	size_t       refusals = 0;

	template<typename... Args>
	void Refuse(Args const&... args)
	{
		++refusals;
		detail::Refuse(at, 0, args...);
	}

	template<typename... Args>
	void RefuseAt(std::string_view item, Args const&... args)
	{
		++refusals;
		detail::Refuse(at.Under(item), 0, args...);
	}

	void Block() { ++refusals; }
};

// A column's or input's segment: its name, or its position when it has none.
std::string ItemSegment(std::string_view name, size_t index)
{
	return name.empty() ? IndexSegment(index) : std::string(name);
}

std::string TableSegment(create_table const& c, uint32_t index)
{
	return c.name.empty() ? cc(std::string(c.grid ? "grid " : "table "), IndexSegment(index)) : SectionSegment(c);
}

std::optional<immutable_array<input_def>> BuildInputs(create_table const& c, schema_place& place)
{
	size_t const            before = place.refusals;
	shared_array<input_def> inputs(c.inputs.size());
	for (uint32_t i = 0; i < c.inputs.size(); ++i)
	{
		add_input const&  in   = c.inputs[i];
		std::string const item = ItemSegment(in.name, i);
		if (in.name.empty())
		{
			place.RefuseAt(item, "needs a name");
			continue;
		}
		bool twice = false;
		for (uint32_t earlier = 0; earlier < i && !twice; ++earlier)
		{
			twice = inputs[earlier].name == in.name;
		}
		if (twice)
		{
			place.RefuseAt(item, "is declared twice");
			continue;
		}
		if (in.type == column_type::Hash && c.pick == pick_policy::Bridge)
		{
			// A bridge table's from condition reads it.
		}
		else if (in.type != column_type::Double && in.type != column_type::Flags)
		{
			place.RefuseAt(item, "is a ", TypeName(in.type),
				in.type == column_type::Hash ? "; an input is a double or a flag set, and only a bridge table's input may be a hash"
				                             : "; an input is a double or a flag set");
			continue;
		}
		if (in.ranged && in.type != column_type::Double)
		{
			place.RefuseAt(item, "is a ", TypeName(in.type),
				"; only a double has a range");
			continue;
		}
		if (in.ranged && !(std::isfinite(in.lo) && std::isfinite(in.hi) && in.lo < in.hi))
		{
			place.RefuseAt(item, "has range ", FloatText(in.lo), "..",
				FloatText(in.hi), "; a range is lo < hi, both finite");
			continue;
		}
		if (in.cyclic && !in.ranged)
		{
			place.RefuseAt(item, "is cyclic and has no range; a cyclic input's range is its period");
			continue;
		}
		inputs[i] = input_def{std::string(in.name), in.type, in.ranged, in.lo, in.hi, in.cyclic};
	}
	if (place.refusals != before)
	{
		return std::nullopt;
	}
	return immutable_array<input_def>(std::move(inputs));
}

// A band tests a double; a ranking flags column compares a flag set. Nothing
// else reads an input. inputs is null when the table's inputs were refused: what
// only they could decide is left unchecked.
void CheckInput(create_table const& c, add_column const& in, immutable_array<input_def> const* inputs,
	std::string const& item, schema_place& place)
{
	if (in.input == UINT32_MAX)
	{
		if (in.type == column_type::Band)
		{
			place.RefuseAt(item, "names the double input it tests");
		}
		return;
	}
	bool const bridgeFrom = in.type == column_type::Hash && c.pick == pick_policy::Bridge;
	if (in.type != column_type::Band && in.type != column_type::Flags && !bridgeFrom)
	{
		place.RefuseAt(item, "is a ", TypeName(in.type),
			"; only a band or a flags column reads an input");
		return;
	}
	if (inputs == nullptr)
	{
		return;
	}
	if (in.input >= inputs->size())
	{
		place.RefuseAt(item, "reads input ", in.input, ", but the table has ",
			inputs->size());
		return;
	}
	column_type const wanted = in.type == column_type::Band ? column_type::Double : in.type;
	if ((*inputs)[in.input].type != wanted)
	{
		place.RefuseAt(item, "reads input '", (*inputs)[in.input].name, "', a ",
			TypeName((*inputs)[in.input].type), "; a ", TypeName(in.type), " reads a ", TypeName(wanted));
	}
}

std::optional<immutable_array<column_def>> BuildColumns(create_table const& c, immutable_array<input_def> const* inputs,
	schema_place& place)
{
	if (c.columns.empty())
	{
		place.Refuse("has no columns");
		return std::nullopt;
	}
	size_t const             before = place.refusals;
	shared_array<column_def> columns(c.columns.size());
	for (uint32_t i = 0; i < c.columns.size(); ++i)
	{
		add_column const& in   = c.columns[i];
		std::string const item = ItemSegment(in.name, i);
		if (in.name.empty())
		{
			place.RefuseAt(item, "needs a name");
			continue;
		}
		bool twice = false;
		for (uint32_t earlier = 0; earlier < i && !twice; ++earlier)
		{
			twice = columns[earlier].name == in.name;
		}
		if (twice)
		{
			place.RefuseAt(item, "is declared twice");
			continue;
		}
		if (in.key && !CanBeKey(in.type))
		{
			place.RefuseAt(item, "is a ", TypeName(in.type),
				" and cannot be a key");
		}
		CheckInput(c, in, inputs, item, place);
		// An edge is a way a band holds. A band reads an input only in a
		// picked table, so this one rule refuses an edge wherever no pick reads
		// it (a weighted table has no inputs, so no band and no edge).
		if (in.edge && in.type != column_type::Band)
		{
			place.RefuseAt(item, "is ", in.type == column_type::Int ? "an " : "a ",
				TypeName(in.type), " marked edge; only a band is an edge");
		}
		columns[i] = column_def{std::string(in.name), in.type, in.key, in.input, in.edge};
	}
	if (place.refusals != before)
	{
		return std::nullopt;
	}
	return immutable_array<column_def>(std::move(columns));
}

std::optional<immutable_array<uint32_t>> BuildOrder(create_table const& c, immutable_array<column_def> const& columns,
	schema_place& place)
{
	order_by const& order = *c.ordering;
	if (order.columns.empty())
	{
		place.Refuse("the order names no columns");
		return std::nullopt;
	}
	size_t const before = place.refusals;
	for (size_t k = 0; k < order.columns.size(); ++k)
	{
		uint32_t column = order.columns[k];
		if (column >= columns.size())
		{
			place.Refuse("the order names column ", column, ", but the table has ", columns.size());
			continue;
		}
		bool twice = false;
		for (size_t earlier = 0; earlier < k && !twice; ++earlier)
		{
			twice = order.columns[earlier] == column;
		}
		if (twice)
		{
			place.RefuseAt(columns[column].name, "the order names it twice");
		}
		else if (!ComparesByEquality(columns[column].type))
		{
			place.RefuseAt(columns[column].name, "is a ",
				TypeName(columns[column].type), " and cannot be in an order");
		}
	}
	if (place.refusals != before)
	{
		return std::nullopt;
	}
	return immutable_array<uint32_t>::FromArray(order.columns.data(), order.columns.size());
}

// The pick shape: one ranking column, one script condition, the key prefix,
// and the output of an or table. Every table gets ranking and key_count, so a
// later front end reads them without re-deriving. Records what is wrong; the
// caller reads the table's count.
void BuildPick(create_table const& c, table_def& out, bool orderKnown, schema_place& place)
{
	uint32_t conditions = 0;
	uint32_t gates      = 0;
	for (uint32_t i = 0; i < out.columns.size(); ++i)
	{
		column_def const& col = out.columns[i];
		if (col.key)
		{
			++out.key_count;
		}
		out.edges = out.edges || col.edge;
		if (col.type == column_type::Condition && ++conditions == 2)
		{
			place.RefuseAt(col.name, "has two condition columns; a row carries at most one script condition");
		}
		if (col.type == column_type::Condition && c.pick == pick_policy::Bridge)
		{
			place.RefuseAt(col.name, "is a condition; a bridge table has no conditions");
		}
		if (c.pick == pick_policy::Bridge)
		{
			// A bridge table's flags inputs are gates and its hash input is the from
			// condition, so none of them ranks.
			if (col.key && col.input != UINT32_MAX)
			{
				place.RefuseAt(col.name, "is the key, the target, and reads input '", out.inputs[col.input].name,
					"'; a gate or a from condition is never the key");
			}
			else if (col.type == column_type::Flags && col.input != UINT32_MAX)
			{
				if (gates == out.gates.size())
				{
					place.RefuseAt(col.name, "is a third gate; a bridge table has one or two gates");
				}
				else
				{
					out.gates[gates++] = i;
				}
			}
			else if (col.type == column_type::Hash && col.input != UINT32_MAX)
			{
				if (out.from_column != UINT32_MAX)
				{
					place.RefuseAt(col.name, "is a second from column, after '", out.columns[out.from_column].name,
						"'; a bridge table has at most one");
				}
				else
				{
					out.from_column = i;
				}
			}
			// A band edge is one fault, so it is reported as the edge only.
			if (col.edge)
			{
				place.RefuseAt(col.name, "is an edge; a bridge table has no edges");
			}
			else if (col.type == column_type::Band)
			{
				place.RefuseAt(col.name, "is a band; a bridge table has no bands");
			}
		}
		else if (col.type == column_type::Flags && col.input != UINT32_MAX)
		{
			if (out.ranking != UINT32_MAX)
			{
				place.RefuseAt(col.name, "ranks by two flags columns, '", out.columns[out.ranking].name, "' and '",
					col.name, "'");
				continue;
			}
			out.ranking = i;
		}
	}
	out.pick = c.pick;
	if (c.pick != pick_policy::Or && c.output != UINT32_MAX)
	{
		place.Refuse("names an output; only an or table has one");
	}
	// Before the no-pick return: a weight on a table nothing draws from is
	// written and never read, which is the mistake this refuses.
	if (c.pick != pick_policy::Weighted && c.weight != UINT32_MAX)
	{
		place.Refuse("names a weight; only a weighted table has one");
	}
	if (c.pick != pick_policy::Bridge && c.wait != UINT32_MAX)
	{
		place.Refuse("names a wait; only a bridge table has one");
	}
	if (c.pick == pick_policy::Bridge)
	{
		if (gates == 0)
		{
			place.Refuse("has no gate; a bridge table has one or two flags columns that read a flags input");
		}
		if (!out.suffix)
		{
			place.Refuse("has no steps; a bridge table's last column is a command, the suffix that holds them");
		}
		if (out.key_count != 1)
		{
			// The first key past the target is the one a reader has to remove.
			uint32_t extra = UINT32_MAX;
			for (uint32_t i = 0, seen = 0; i < out.columns.size() && extra == UINT32_MAX; ++i)
			{
				extra = out.columns[i].key && ++seen == 2 ? i : extra;
			}
			if (extra == UINT32_MAX)
			{
				place.Refuse("has no key column; a bridge table has one, its target");
			}
			else
			{
				place.RefuseAt(out.columns[extra].name, "has ", out.key_count, " key columns; a bridge table has one, its target");
			}
		}
		else if (orderKnown && out.order.size() != 1)
		{
			place.Refuse("its order has ", out.order.size(), " columns; a bridge table's order is its one key");
		}
		else if (orderKnown && out.columns[out.order[0]].type != column_type::Hash)
		{
			// The key is what a row's from is compared with, and from is a hash.
			place.RefuseAt(out.columns[out.order[0]].name, "is the key of a bridge table, so it is a hash column like from");
		}
		if (c.wait != UINT32_MAX)
		{
			if (c.wait >= out.columns.size())
			{
				place.Refuse("names its wait column ", c.wait, ", but the table has ", out.columns.size());
			}
			else if (c.wait != out.gates[0] && c.wait != out.gates[1])
			{
				place.RefuseAt(out.columns[c.wait].name, "the wait '", out.columns[c.wait].name,
					"' is not a gate; a gate is a flags column that reads a flags input");
			}
			else
			{
				out.wait = c.wait;
			}
		}
	}
	if (c.pick == pick_policy::None)
	{
		// Only a pick reads an input, so a declared input is written and never
		// read. A band or ranking column here has no input it could name, and
		// CheckInput has already refused it for that.
		if (!out.inputs.empty())
		{
			place.Refuse("has no pick, so nothing reads its ", out.inputs.size(),
				" declared inputs; give the table a pick or drop them");
		}
		return;
	}
	if (c.pick == pick_policy::Weighted)
	{
		// A weighted table is a transform with a probability: nothing is tested
		// before the draw. A band or a ranking flags column can only read a
		// declared input (CheckInput), so refusing every input refuses them
		// without a rule of their own; a condition column needs none, so it is
		// refused here.
		for (column_def const& col : out.columns)
		{
			if (col.type == column_type::Condition)
			{
				place.RefuseAt(col.name, "is a condition; a weighted table has no conditions");
			}
		}
		if (!out.inputs.empty())
		{
			place.Refuse("declares inputs, which only a band or a ranking flags column reads, and a weighted table has no conditions");
		}
		// An unnamed weight is an index past the columns, so one check covers
		// both "no weight" and "a weight that is not a double".
		if (c.weight >= out.columns.size() || out.columns[c.weight].type != column_type::Double)
		{
			place.Refuse("names its weight, one of its double columns", c.weight < out.columns.size()
				? cc(std::string("; '"), out.columns[c.weight].name, "' is a ", TypeName(out.columns[c.weight].type)) : std::string());
		}
		else
		{
			out.weight = c.weight;
		}
	}
	// A weighted table's ranking column is already refused above, with its inputs.
	if (c.pick != pick_policy::Best && c.pick != pick_policy::Weighted && out.ranking != UINT32_MAX)
	{
		place.Refuse("is ", c.pick == pick_policy::All ? "an all" : "an or",
			" table, and its flags column '", out.columns[out.ranking].name, "' ranks by an input; only a best table ranks");
	}
	// A best table may be mutable: the display relations are engine data that
	// contributors insert into and that a pick must always answer (R2). The
	// other picks keep the narrower rule; no case for a mutable one is known,
	// and lifting it later breaks no file.
	if (!out.read_only && c.pick != pick_policy::Best)
	{
		place.Refuse("is picked, and only a best table may be mutable; an all, or, weighted or bridge table is read-only");
	}
	// Totality covers a best table's band inputs, so each needs a finite domain.
	if (c.pick == pick_policy::Best)
	{
		for (column_def const& col : out.columns)
		{
			if (col.type == column_type::Band && !out.inputs[col.input].ranged)
			{
				place.RefuseAt(col.name, "reads input '",
					out.inputs[col.input].name, "', which declares no range");
			}
		}
	}
	// A pick's keys are the order's leading columns, found by binary search.
	uint32_t k = 0;
	for (uint32_t i = 0; i < out.columns.size() && orderKnown; ++i)
	{
		if (!out.columns[i].key)
		{
			continue;
		}
		if (k >= out.order.size() || out.order[k] != i)
		{
			place.RefuseAt(out.columns[i].name, "is picked, so its order starts with its keys, in column order");
			break;
		}
		++k;
	}
	if (c.pick == pick_policy::Or)
	{
		if (c.output == UINT32_MAX)
		{
			place.Refuse("an or table names its output, a flags column");
		}
		else if (c.output >= out.columns.size() || out.columns[c.output].type != column_type::Flags)
		{
			place.Refuse("the output '", c.output < out.columns.size() ? out.columns[c.output].name : std::string("?"),
				"' is not a flag set");
		}
		else
		{
			out.output = c.output;
		}
	}
}

void BuildPivot(create_table const& c, table_def& out, schema_place& place)
{
	if (!c.pivot)
	{
		return;
	}
	pivot_by const& p = *c.pivot;
	if (out.pick != pick_policy::Best && out.pick != pick_policy::Or)
	{
		place.Refuse("is pivoted; only a best or an or table is");
		return;
	}
	// The headers and the cells are each their own fault; the columns left over are named against
	// both, so they wait for both.
	uint32_t const headersWanted = out.pick == pick_policy::Best ? out.ranking : out.output;
	bool const     headersOk     = p.headers != UINT32_MAX && p.headers == headersWanted;
	if (!headersOk)
	{
		place.Refuse("the pivot headers are its ",
			out.pick == pick_policy::Best ? "ranking column" : "output column");
	}
	bool cellsOk = !(p.cells >= out.columns.size() || p.cells == p.headers || out.columns[p.cells].key);
	if (!cellsOk)
	{
		place.Refuse("the pivot cells are a column that is neither a key nor the headers");
	}
	else
	{
		column_type const cellType = out.columns[p.cells].type;
		if (cellType == column_type::Condition || cellType == column_type::Command)
		{
			cellsOk = false;
			place.Refuse("the pivot cells are a ", TypeName(cellType), "; they are a value, a band or a string");
		}
	}
	if (!headersOk || !cellsOk)
	{
		return;
	}
	size_t const before = place.refusals;
	for (uint32_t i = 0; i < out.columns.size(); ++i)
	{
		if (!out.columns[i].key && i != p.headers && i != p.cells)
		{
			place.RefuseAt(out.columns[i].name, "is pivoted, so it holds only its keys, '",
				out.columns[p.headers].name, "' and '", out.columns[p.cells].name, "'; it also has '", out.columns[i].name, "'");
		}
	}
	if (place.refusals != before)
	{
		return;
	}
	out.pivot_headers = p.headers;
	out.pivot_cells   = p.cells;
}

// A grid is read-only, has two integer axes and one cell type, and none of a
// row table's shape.
std::optional<table_def> BuildGrid(create_table const& c, schema_place& place)
{
	size_t const      before = place.refusals;
	grid_shape const& g      = *c.grid;
	if (!c.columns.empty() || c.ordering || !c.inputs.empty() || c.pick != pick_policy::None
		|| c.output != UINT32_MAX || c.pivot || c.weight != UINT32_MAX || c.wait != UINT32_MAX || !c.suffix.empty())
	{
		place.Refuse("has axes and cells; it has no columns, order, inputs, pick, output, pivot, weight or suffix");
	}
	for (grid_axis const* axis : {&g.rows, &g.columns})
	{
		if (axis->name.empty())
		{
			place.Refuse("an axis needs a name");
		}
		else if (axis->type != column_type::Hash && axis->type != column_type::Int)
		{
			place.RefuseAt(axis->name, "is a ", TypeName(axis->type),
				"; an axis is a hash or an int");
		}
	}
	if (g.cells == column_type::Condition || g.cells == column_type::Band)
	{
		place.Refuse("the cells are ", TypeName(g.cells), "s; a grid holds values, strings or commands");
	}
	// A grid is replaced whole by its one contributor, so it is never a table
	// that rows are inserted into.
	if (!c.read_only)
	{
		place.Refuse("is read-only; it cannot be declared writable");
	}
	if (place.refusals != before)
	{
		return std::nullopt;
	}
	table_def out{std::string(c.name), {}, {}, false, true};
	out.is_grid      = true;
	out.grid_rows    = column_def{std::string(g.rows.name), g.rows.type};
	out.grid_columns = column_def{std::string(g.columns.name), g.columns.type};
	out.grid_cells   = g.cells;
	return out;
}

// declared[index] as a table_def. Every table before it, refused or not, counts
// for a name defined twice.
std::optional<table_def> BuildTable(std::span<create_table const> all, uint32_t index, schema_place& place)
{
	create_table const& declared = all[index];
	if (declared.name.empty())
	{
		place.Refuse("a table needs a name");
		return std::nullopt;
	}
	for (create_table const& t : all.first(index))
	{
		if (t.name == declared.name)
		{
			place.Refuse("is defined twice");
			return std::nullopt;
		}
	}

	if (declared.grid)
	{
		return BuildGrid(declared, place);
	}

	// A suffix is one more Command column after the declared ones, so the store,
	// the picks and every front end see an ordinary column; only the CSV reader
	// treats it differently (it joins every cell from the suffix on into one list).
	std::vector<add_column> widened;
	create_table            withSuffix;
	create_table const*     source = &declared;
	// A suffix on a pivot is its own fault; the rest of the table is read as if it were not there.
	bool                    suffixed = true;
	if (!declared.suffix.empty())
	{
		if (declared.pivot)
		{
			place.Refuse("is pivoted and has a suffix; a pivot cell cannot carry a command's trailing text");
			suffixed = false;
		}
		widened.assign(declared.columns.begin(), declared.columns.end());
		widened.push_back(add_column{declared.suffix, column_type::Command});
		withSuffix         = declared;
		withSuffix.columns = widened;
		source             = &withSuffix;
	}
	create_table const& c = *source;

	// Inputs and columns are independent, so both are checked; what reads an
	// input is left to the inputs' own entries when they were refused.
	auto inputs  = BuildInputs(c, place);
	auto columns = BuildColumns(c, inputs ? &*inputs : nullptr, place);
	if (!inputs || !columns)
	{
		return std::nullopt;
	}

	table_def out{std::string(c.name), std::move(*columns), {}, false, c.read_only};
	out.inputs = std::move(*inputs);
	out.suffix = !declared.suffix.empty();
	// A refused order leaves only the pick's key-prefix check unmade; the rest of the pick reads
	// the columns.
	bool orderOk = true;
	if (c.ordering)
	{
		auto order = BuildOrder(c, out.columns, place);
		orderOk    = order.has_value();
		if (order)
		{
			out.order  = std::move(*order);
			out.unique = c.ordering->unique;
		}
	}
	size_t const before = place.refusals;
	BuildPick(c, out, orderOk, place);
	// The pivot reads the ranking and output the pick settled, so a refused pick leaves it unchecked.
	if (place.refusals == before && suffixed)
	{
		BuildPivot(c, out, place);
	}
	if (!orderOk || place.refusals != before || !suffixed)
	{
		return std::nullopt;
	}
	return out;
}

}

std::optional<uint32_t> schema::FindTable(std::string_view name) const
{
	for (uint32_t i = 0; i < _tables.size(); ++i)
	{
		if (_tables[i].name == name)
		{
			return i;
		}
	}
	return std::nullopt;
}

std::optional<uint32_t> schema::FindColumn(uint32_t table, std::string_view name) const
{
	assert(table < _tables.size());
	auto const& columns = _tables[table].columns;
	for (uint32_t i = 0; i < columns.size(); ++i)
	{
		if (columns[i].name == name)
		{
			return i;
		}
	}
	return std::nullopt;
}

namespace
{

// A best table's key domains, resolved against every table of the schema: a
// foreign column may name a table later in the list. Only a best table's keys
// have one, and every one of them must say which: nothing is inferred, and a
// declaration nothing reads is refused like any other. Every key is checked; a
// key that takes its domain from a refused table (refused[t], by position in
// declared) is left unchecked, for that table's own entries explain it.
std::optional<immutable_array<domain_def>> BuildDomains(create_table const& c, table_def const& def,
	std::span<table_def const> all, std::span<create_table const> declared, std::span<uint8_t const> refused,
	schema_place& place)
{
	size_t const            before = place.refusals;
	std::vector<domain_def> out;
	for (uint32_t i = 0; i < c.columns.size(); ++i)
	{
		add_column const& in     = c.columns[i];
		key_domain const& domain = in.domain;
		// A fall-through is declared in place of a domain, so the refusals
		// name it as the author wrote it.
		bool const fallThrough = domain.kind == domain_kind::FallThrough;
		if (domain.kind != domain_kind::None && !in.key)
		{
			place.RefuseAt(in.name,
				fallThrough ? "falls through, and only a key does" : "declares a domain, and only a key has one");
			continue;
		}
		if (!in.key || def.pick != pick_policy::Best)
		{
			if (domain.kind != domain_kind::None)
			{
				place.RefuseAt(in.name,
					fallThrough ? "falls through, and only a best table's key falls through to a blank run"
								: "declares a domain, and only a best table's keys are checked over one");
			}
			continue;
		}
		domain_def resolved{domain.kind};
		switch (domain.kind)
		{
		case domain_kind::None:
			place.RefuseAt(in.name, "declares no domain; a key's domain is its members, another table's column, its rows, or open (fallthrough)");
			continue;
		case domain_kind::Members:
		{
			if (in.type != column_type::Hash && in.type != column_type::Int)
			{
				place.RefuseAt(in.name, "is a ", TypeName(in.type),
					"; only a hash or an int key lists its members");
				continue;
			}
			if (domain.members.empty())
			{
				place.RefuseAt(in.name, "lists no members");
				continue;
			}
			std::vector<int64_t> members;
			bool                 fits = true;
			for (cell const& m : domain.members)
			{
				if (auto bad = Check32(def.columns[i], m.i))
				{
					place.RefuseAt(in.name, std::move(*bad));
					fits = false;
					continue;
				}
				members.push_back(m.i);
			}
			if (!fits)
			{
				continue;
			}
			std::sort(members.begin(), members.end());
			// Each member listed more than once is one entry, however many times it repeats.
			bool repeated = false;
			for (auto twice = std::adjacent_find(members.begin(), members.end()); twice != members.end();
				twice = std::adjacent_find(std::upper_bound(twice, members.end(), *twice), members.end()))
			{
				place.RefuseAt(in.name, "lists member ", *twice, " twice");
				repeated = true;
			}
			if (repeated)
			{
				continue;
			}
			resolved.members = immutable_array<int64_t>::FromArray(members.data(), members.size());
			break;
		}
		case domain_kind::Column:
		{
			for (uint32_t t = 0; t < all.size() && resolved.table == UINT32_MAX; ++t)
			{
				if (declared[t].name == domain.table)
				{
					resolved.table = t;
				}
			}
			if (resolved.table == UINT32_MAX)
			{
				place.RefuseAt(in.name, "takes its domain from table '", domain.table,
					"', which the schema does not have");
				continue;
			}
			if (refused[resolved.table])
			{
				place.Block();
				continue;
			}
			table_def const& source = all[resolved.table];
			for (uint32_t col = 0; col < source.columns.size() && resolved.column == UINT32_MAX; ++col)
			{
				if (source.columns[col].name == domain.column)
				{
					resolved.column = col;
				}
			}
			if (resolved.column == UINT32_MAX)
			{
				place.RefuseAt(in.name, "takes its domain from column '", domain.column,
					"' of table '", source.name, "', which has no such column");
				continue;
			}
			column_type const sourceType = source.columns[resolved.column].type;
			if (sourceType != in.type)
			{
				place.RefuseAt(in.name, "is a ", TypeName(in.type), ", and the column '",
					domain.column, "' of table '", source.name, "' its domain comes from is a ", TypeName(sourceType));
				continue;
			}
			break;
		}
		case domain_kind::Rows:
			break;
		case domain_kind::FallThrough:
		{
			if (in.type != column_type::Hash)
			{
				place.RefuseAt(in.name, "is a ", TypeName(in.type),
					"; a fall-through key is a hash");
				continue;
			}
			// Several give way in key order (commands-and-messages spec,
			// Part 4); a miss may try every combination of blanks, so their
			// number is capped.
			size_t earlier = 0;
			for (domain_def const& d : out)
			{
				earlier += d.kind == domain_kind::FallThrough ? 1 : 0;
			}
			if (earlier >= kMaxFallThroughKeys)
			{
				place.RefuseAt(in.name, "is fall-through key ", earlier + 1,
					"; a table has at most ", kMaxFallThroughKeys, ", since a lookup that misses may try every combination of blanks");
				// Counted, so the next one is numbered after it.
				out.push_back(std::move(resolved));
				continue;
			}
			break;
		}
		}
		out.push_back(std::move(resolved));
	}
	if (place.refusals != before)
	{
		return std::nullopt;
	}
	return immutable_array<domain_def>(shared_array<domain_def>::FromArray(out.data(), out.size()));
}

// Tables whose key domains come from other tables form a DAG, so a table's
// domain is decided by tables whose own domains never wait on it: a change
// re-checks its dependents one step deep, and a machine's proof has an order
// to read domains in. Every loop found is an Error at the first table of it;
// declared names the tables, which a refused one has no definition to.
bool CheckDomainCycles(std::span<table_def const> tables, std::span<create_table const> declared,
	std::vector<load_entry>& errors)
{
	enum : uint8_t { Unseen, Open, Done };
	std::vector<uint8_t>  state(tables.size(), Unseen);
	std::vector<uint32_t> path;
	bool                  acyclic = true;
	// Depth first; a table met again while still open closes a cycle.
	auto visit = [&](auto& self, uint32_t t) -> void
	{
		state[t] = Open;
		path.push_back(t);
		for (domain_def const& d : tables[t].domains)
		{
			if (d.kind != domain_kind::Column)
			{
				continue;
			}
			if (state[d.table] == Open)
			{
				std::string cycle;
				auto from = std::find(path.begin(), path.end(), d.table);
				for (auto it = from; it != path.end(); ++it)
				{
					cycle = cc(cycle, "'", declared[*it].name, "' -> ");
				}
				cycle = cc(cycle, "'", declared[d.table].name, "'");
				acyclic = Refuse(errors, {TableSegment(declared[d.table], d.table)}, cc(std::string("key domains form a cycle: "), cycle,
					"; a key over its own table's rows says rows")) && acyclic;
			}
			else if (state[d.table] == Unseen)
			{
				self(self, d.table);
			}
		}
		path.pop_back();
		state[t] = Done;
	};
	for (uint32_t t = 0; t < tables.size(); ++t)
	{
		if (state[t] == Unseen)
		{
			visit(visit, t);
		}
	}
	return acyclic;
}

}

std::optional<schema> BuildSchema(std::span<create_table const> tables, load_record& record)
{
	shared_array<table_def> out(tables.size());
	std::vector<uint8_t>    refused(tables.size(), 0);
	bool                    whole = true;
	for (uint32_t t = 0; t < tables.size(); ++t)
	{
		schema_place place{detail::site(record, TableSegment(tables[t], t))};
		auto         built = BuildTable(tables, t, place);
		if (!built)
		{
			refused[t] = 1;
			whole      = false;
			continue;
		}
		out[t] = std::move(*built);
	}
	// After every table is built, since a domain may name a later one. A refused
	// table has no domains to check.
	for (uint32_t t = 0; t < tables.size(); ++t)
	{
		if (refused[t])
		{
			continue;
		}
		schema_place place{detail::site(record, TableSegment(tables[t], t))};
		auto         domains = BuildDomains(tables[t], out[t], std::span<table_def const>(out.begin(), out.size()), tables, refused, place);
		if (!domains)
		{
			whole = false;
			continue;
		}
		out[t].domains = std::move(*domains);
	}
	if (!CheckDomainCycles(std::span<table_def const>(out.begin(), out.size()), tables, record.validation))
	{
		whole = false;
	}
	if (!whole)
	{
		return std::nullopt;
	}
	return schema(immutable_array<table_def>(std::move(out)));
}

}

namespace tabular
{

namespace
{

using detail::held_condition;
using detail::Hold;

bool IsValueColumn(column_type type)
{
	return type != column_type::Condition && type != column_type::Command && type != column_type::String
		&& type != column_type::Band;
}

// A null function is "no script condition"; with data or a release it is a
// closure the host half-built, whose data would leak.
bool IsMalformed(closure const& c)
{
	return c.function == nullptr && (c.data != nullptr || c.release != nullptr);
}

std::string MalformedBand(cell band)
{
	return cc(std::string("the band is "), FloatText(band.v[0]), "..",
		FloatText(band.v[1]), "; a band runs low to high, both ends finite");
}

counted_string Intern(string_in s)
{
	return counted_string::MakeShared(s.text);
}

// Rows at or after row moved down one.
template<typename Map>
void ShiftRows(Map& index, uint32_t row)
{
	for (auto& entry : index)
	{
		for (uint32_t& r : entry.second)
		{
			if (r >= row)
			{
				++r;
			}
		}
	}
}

// Negative, zero or positive as the row sorts before, with or after key, over
// the first key.size() order slots. Order columns are integers, so every
// compared cell is one.
int CompareOrder(std::span<cell const> row, std::span<uint32_t const> orderSlots, std::span<cell const> key)
{
	for (size_t k = 0; k < key.size(); ++k)
	{
		int64_t a = row[orderSlots[k]].i;
		int64_t b = key[k].i;
		if (a != b)
		{
			return a < b ? -1 : 1;
		}
	}
	return 0;
}

// The first row that does not sort before key (lower), or the first that
// sorts after it (upper), by binary search over rows already in order.
size_t OrderBound(std::span<cell const> cells, size_t rowCount, size_t stride,
	std::span<uint32_t const> orderSlots, std::span<cell const> key, bool upper)
{
	size_t first = 0;
	size_t count = rowCount;
	while (count > 0)
	{
		size_t half = count / 2;
		size_t mid  = first + half;
		int    cmp  = CompareOrder(cells.subspan(mid * stride, stride), orderSlots, key);
		if (upper ? cmp <= 0 : cmp < 0)
		{
			first  = mid + 1;
			count -= half + 1;
		}
		else
		{
			count = half;
		}
	}
	return first;
}

}

TableVersion::TableVersion(std::unique_ptr<Data>&& data)
	: _data(std::move(data))
{
}

TableVersion::~TableVersion() = default;

void TableVersion::Release() const
{
	if (_refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
	{
		delete this;
	}
}

relation_store::relation_store(schema&& definition)
	: _storage(std::make_unique<Storage>())
{
	_storage->definition = std::move(definition);
	auto defs = _storage->definition.tables();
	_storage->tables.reserve(defs.size());
	_storage->versions.resize(defs.size());
	_storage->grids.resize(defs.size());
	_storage->dependents.resize(defs.size());
	for (size_t t = 0; t < defs.size(); ++t)
	{
		_storage->tables.emplace_back(defs[t]);
	}
	for (size_t t = 0; t < defs.size(); ++t)
	{
		for (domain_def const& d : defs[t].domains)
		{
			if (d.kind != domain_kind::Column)
			{
				continue;
			}
			auto& list = _storage->dependents[d.table];
			if (std::find(list.begin(), list.end(), t) == list.end())
			{
				list.push_back(static_cast<uint32_t>(t));
			}
		}
	}
	for (size_t t = 0; t < defs.size(); ++t)
	{
		if (defs[t].is_grid)
		{
			_storage->grids[t] = Storage::NewGrid(GridVersion::Data{defs[t]});
		}
		// A mutable best table is versioned too, so a pick holds one version of
		// it while contributors insert, and its insert is checked like a load.
		// So is a mutable table some best table's domain comes from: an insert
		// into it is refused when a dependent would not stay total, and only a
		// version built beside the current one is refused without undoing
		// anything.
		else if (defs[t].read_only || defs[t].pick == pick_policy::Best || !_storage->dependents[t].empty())
		{
			_storage->versions[t] = Storage::NewVersion(defs[t], table_rows(defs[t]));
		}
	}
}

relation_store::~relation_store() = default;
relation_store::relation_store(relation_store&&) noexcept = default;
relation_store& relation_store::operator=(relation_store&&) noexcept = default;

schema const& relation_store::definition() const
{
	return _storage->definition;
}

// A grid's rows live in its GridVersion; the empty row layout beside it would
// answer 0 forever, or be indexed past its end.
size_t relation_store::RowCount(uint32_t table) const
{
	assert(table < _storage->definition.tables().size());
	if (GridVersion const* grid = _storage->GridOf(table))
	{
		return grid->Rows();
	}
	return _storage->RowsOf(table).RowCount();
}

uint64_t relation_store::OwnerOf(uint32_t table, size_t row) const
{
	assert(table < _storage->definition.tables().size());
	// A grid has one contributor, so every row of it is that owner's.
	if (GridVersion const* grid = _storage->GridOf(table))
	{
		return grid->Owner();
	}
	assert(row < _storage->RowsOf(table).RowCount());
	return _storage->RowsOf(table).owners[row];
}

size_t relation_store::LoadIndexOf(uint32_t table, size_t row) const
{
	assert(table < _storage->definition.tables().size());
	assert(_storage->definition.tables()[table].read_only && !_storage->definition.tables()[table].is_grid);
	assert(row < _storage->RowsOf(table).RowCount());
	// A load replaces every row its owner had, so the index within the owner's
	// rows is the index within the one load that brought them.
	return _storage->RowsOf(table).ownerRows[row];
}

uint64_t relation_store::Generation(uint32_t table) const
{
	assert(table < _storage->definition.tables().size());
	if (GridVersion const* grid = _storage->GridOf(table))
	{
		return grid->Generation();
	}
	return _storage->RowsOf(table).generation;
}

namespace
{

// What one row must be, whichever change brings it: a value fits its type, a
// command does something, a weight can be drawn, and a band is well formed and
// inside its input's range. A property of the row alone, so Load and Insert
// ask the same question. Every column at fault is an Error in errors, at the
// row (names says how) and the column; false when there is one.
bool CheckRow(table_def const& def, slot_layout const& slots, std::span<cell const> values,
	std::span<std::string_view const> commands, size_t row, fresh_row_names const& names, std::vector<load_entry>& errors)
{
	bool ok = true;
	auto refuse = [&](column_def const& column, std::string&& text)
	{
		ok = false;
		names.Push(errors, SectionSegment(def), row, column.name, std::move(text));
	};
	for (uint32_t c = 0; c < def.columns.size(); ++c)
	{
		column_def const& column = def.columns[c];
		// A command's shape is a property of the row, like a band's; a row
		// that does nothing says so with `()`, so empty text is a slip.
		if (column.type == column_type::Command)
		{
			std::string_view const command = commands[slots.slot[c]];
			if (command.empty())
			{
				refuse(column, std::string("got an empty command; a row that does nothing holds ()"));
				continue;
			}
			std::string shape;
			if (!detail::CheckCommandList(command, shape))
			{
				refuse(column, std::move(shape));
				continue;
			}
		}
		if (IsValueColumn(column.type))
		{
			if (auto bad = Check32(column, values[slots.slot[c]].i))
			{
				refuse(column, std::move(*bad));
				continue;
			}
		}
		if (c == def.weight)
		{
			// Every key run then has a positive total by construction (R7),
			// and a zero would be a row that can never be drawn. A subnormal
			// weight is refused too: a subnormal total lets the draw's product
			// round up to the total, and PickWeighted's fallback would run.
			double const weight = values[slots.slot[c]].d;
			if (!(std::isnormal(weight) && weight > 0))
			{
				refuse(column, cc(std::string("the weight is "), FloatText(weight),
					"; a weight is a normal positive number"));
				continue;
			}
		}
		if (column.type == column_type::Band)
		{
			cell const band = values[slots.slot[c]];
			if (column.edge && IsNoEdge(band))
			{
				continue;
			}
			if (!IsWellFormedBand(band))
			{
				refuse(column, MalformedBand(band));
				continue;
			}
			input_def const& in = def.inputs[column.input];
			// Clamped inputs never reach past the range, so a band that does
			// is partly dead.
			if (in.ranged && !(in.lo <= band.v[0] && band.v[1] <= in.hi))
			{
				refuse(column, cc(std::string("the band is "), FloatText(band.v[0]), "..",
					FloatText(band.v[1]), "; it lies inside the range ", FloatText(in.lo), "..", FloatText(in.hi), " of input '",
					in.name, "'"));
			}
		}
	}
	// A bridge row from a value to itself is no bridge; a blank from is 0 and
	// never equals a target, which hashes to something.
	if (def.pick == pick_policy::Bridge && def.from_column != UINT32_MAX
		&& values[slots.slot[def.from_column]].i != 0
		&& values[slots.slot[def.from_column]].i == values[slots.slot[def.order[0]]].i)
	{
		refuse(def.columns[def.order[0]], std::string("the row goes from a value to itself; a bridge to the state it leaves is no bridge"));
	}
	return ok;
}

std::vector<held_condition> HoldAll(std::span<closure const> closures)
{
	std::vector<held_condition> held;
	held.reserve(closures.size());
	for (closure const& c : closures)
	{
		held.push_back(Hold(c));
	}
	return held;
}

}

bool relation_store::Insert(insert_row const& command)
{
	if (command.report)
	{
		command.report->clear();
	}
	// The row's closures are ours from here on: a refusal releases them when
	// held goes out of scope, and a success moves them into the rows.
	std::vector<held_condition> held = HoldAll(command.conditions);

	// The caller holds the schema and the table's layout, so the shape of the
	// call is its own to get right.
	auto defs = _storage->definition.tables();
	assert(command.table < defs.size());
	table_def const& def  = defs[command.table];
	auto&            rows = _storage->tables[command.table];
	assert(!_storage->GridOf(command.table) && !def.read_only);
	assert(command.values.size() == rows.valueCount && command.conditions.size() == rows.conditionCount
		&& command.commands.size() == rows.commandCount && command.strings.size() == rows.stringCount);
	for (uint32_t c = 0; c < def.columns.size(); ++c)
	{
		assert(def.columns[c].type != column_type::Condition || !IsMalformed(command.conditions[rows.slot[c]]));
	}

	// The caller is engine code that built the row for these columns, so the row's
	// own content is its to get right: CheckRow's verdict is a precondition.
	// CheckRow pushes entries, so it gets a scratch vector the asserts discard.
	std::vector<load_entry> errors;
	[[maybe_unused]] bool   shaped = CheckRow(def, rows, command.values, command.commands, 0, fresh_row_names{"inserted row"}, errors);
	assert(shaped);

	// A versioned table: an insert is the owner's rows so far plus this one,
	// merged and checked exactly as a load is.
	if (_storage->versions[command.table])
	{
		incoming_rows const in{command.owner, 1, command.values, command.commands, held, command.strings, true};
		if (_storage->Publish(command.table, in, errors, command.report, fresh_row_names{"inserted row"}, "this insert") == publish_result::Refused)
		{
			if (command.report)
			{
				command.report->clear();
			}
			return false;
		}
		return true;
	}

	size_t count = rows.owners.size();
	size_t pos   = count;
	if (!rows.orderSlots.empty())
	{
		std::vector<cell> key;
		key.reserve(rows.orderSlots.size());
		for (uint32_t s : rows.orderSlots)
		{
			key.push_back(command.values[s]);
		}
		size_t lower = OrderBound(rows.cells, count, rows.valueCount, rows.orderSlots, key, false);
		pos          = OrderBound(rows.cells, count, rows.valueCount, rows.orderSlots, key, true);
		if (def.unique && lower != pos)
		{
			Refuse(errors, {SectionSegment(def)}, cc(std::string("has a unique order, and owner "),
				rows.owners[lower], " already has a row with this key"));
			return false;
		}
	}

	rows.cells.insert(rows.cells.begin() + pos * rows.valueCount, command.values.begin(), command.values.end());
	rows.conditions.insert(rows.conditions.begin() + pos * rows.conditionCount,
		std::make_move_iterator(held.begin()), std::make_move_iterator(held.end()));
	rows.commands.insert(rows.commands.begin() + pos * rows.commandCount,
		command.commands.begin(), command.commands.end());
	std::vector<counted_string> interned;
	interned.reserve(command.strings.size());
	for (string_in s : command.strings)
	{
		interned.push_back(Intern(s));
	}
	rows.strings.insert(rows.strings.begin() + pos * rows.stringCount,
		std::make_move_iterator(interned.begin()), std::make_move_iterator(interned.end()));
	rows.owners.insert(rows.owners.begin() + pos, command.owner);

	auto row = static_cast<uint32_t>(pos);
	for (uint32_t c = 0; c < def.columns.size(); ++c)
	{
		if (!def.columns[c].key)
		{
			continue;
		}
		// Rows after the insertion point moved down one. An append moves
		// nothing, and is the common case: every unordered insert.
		if (pos != count)
		{
			ShiftRows(rows.index[c], row);
			ShiftRows(rows.stringIndex[c], row);
		}
		// Each list stays in row order, which is the order Find returns.
		auto& list = def.columns[c].type == column_type::String
			? rows.stringIndex[c][std::string_view(rows.strings[pos * rows.stringCount + rows.slot[c]])]
			: rows.index[c][command.values[rows.slot[c]].i];
		list.insert(std::lower_bound(list.begin(), list.end(), row), row);
	}

	++rows.generation;
	return true;
}

void relation_store::Retract(retract_owner const& command)
{
	if (command.report)
	{
		command.report->clear();
	}
	auto defs = _storage->definition.tables();
	// Which tables lost rows: their dependents' domains changed with them.
	std::vector<uint8_t> touched(defs.size(), 0);
	for (uint32_t t = 0; t < defs.size(); ++t)
	{
		if (_storage->GridOf(t))
		{
			GridVersion::Data const& data = *_storage->grids[t]->_data;
			// A grid of zero rows still holds its owner's column keys.
			if (data.owner == command.owner && (data.rows != 0 || data.columns != 0))
			{
				GridVersion::Data empty{defs[t]};
				empty.generation = data.generation + 1;
				_storage->grids[t] = Storage::NewGrid(std::move(empty));
			}
			continue;
		}
		if (_storage->versions[t])
		{
			// The version without the owner's rows, put in place like any load.
			// A change that brings no rows is never checked, so this is never
			// refused: crash recovery cannot fail.
			std::vector<load_entry> none;
			touched[t] = _storage->Publish(t, incoming_rows{command.owner}, none, nullptr, fresh_row_names{}, "") == publish_result::Published ? 1 : 0;
			continue;
		}
		auto&  rows = _storage->tables[t];
		size_t kept = 0;
		for (size_t r = 0; r < rows.owners.size(); ++r)
		{
			if (rows.owners[r] == command.owner)
			{
				continue;
			}
			if (kept != r)
			{
				std::copy_n(rows.cells.begin() + r * rows.valueCount, rows.valueCount,
					rows.cells.begin() + kept * rows.valueCount);
				std::move(rows.conditions.begin() + r * rows.conditionCount,
					rows.conditions.begin() + (r + 1) * rows.conditionCount,
					rows.conditions.begin() + kept * rows.conditionCount);
				std::move(rows.commands.begin() + r * rows.commandCount,
					rows.commands.begin() + (r + 1) * rows.commandCount,
					rows.commands.begin() + kept * rows.commandCount);
				std::move(rows.strings.begin() + r * rows.stringCount,
					rows.strings.begin() + (r + 1) * rows.stringCount,
					rows.strings.begin() + kept * rows.stringCount);
				rows.owners[kept] = rows.owners[r];
			}
			++kept;
		}
		if (kept == rows.owners.size())
		{
			// None of this owner's rows are here: nothing changed, so the
			// generation must not either.
			continue;
		}
		rows.owners.resize(kept);
		rows.cells.resize(kept * rows.valueCount);
		rows.conditions.resize(kept * rows.conditionCount);
		rows.commands.resize(kept * rows.commandCount);
		rows.strings.resize(kept * rows.stringCount);
		// A retract happens on reload, not per frame, so rebuilding the key
		// indexes is cheaper to get right than patching shifted row numbers.
		rows.RebuildIndex(defs[t]);
		++rows.generation;
		touched[t] = 1;
	}
	// Surveyed once every table is retracted, so a dependent reads the domain
	// the whole retract leaves.
	if (command.report)
	{
		_storage->Survey(touched, *command.report);
	}
}

bool relation_store::Load(load_rows const& command, load_record& record)
{
	if (command.report)
	{
		command.report->clear();
	}
	// Every closure the load carries is ours from here on: a refusal releases
	// them when held goes out of scope, and a success moves them into rows.
	std::vector<held_condition> held = HoldAll(command.conditions);

	// The caller holds the schema and the table's layout, so the shape of the
	// call is its own to get right.
	auto defs = _storage->definition.tables();
	assert(command.table < defs.size());
	table_def const& def = defs[command.table];
	assert(!_storage->GridOf(command.table) && def.read_only);
	table_rows const& current = _storage->versions[command.table]->_data->rows;
	// Divided, not multiplied: a count large enough to wrap the product would
	// pass a size check against empty spans and read past them.
	[[maybe_unused]] auto spans = [&](size_t size, uint32_t width)
	{
		return width == 0 ? size == 0 : size % width == 0 && size / width == command.count;
	};
	assert(spans(command.values.size(), current.valueCount) && spans(command.commands.size(), current.commandCount)
		&& spans(command.conditions.size(), current.conditionCount) && spans(command.strings.size(), current.stringCount));
	for (closure const& condition : command.conditions)
	{
		assert(!IsMalformed(condition));
	}

	// A front end that read rows from a file hands the line of each.
	assert(command.lines.empty() || command.lines.size() == command.count);
	fresh_row_names const names{"loaded row", command.lines};
	// Every row is checked, so a file's author sees each bad one at once.
	bool shaped = true;
	for (size_t r = 0; r < command.count; ++r)
	{
		shaped = CheckRow(def, current, command.values.subspan(r * current.valueCount, current.valueCount),
			command.commands.subspan(r * current.commandCount, current.commandCount), r, names, record.validation) && shaped;
	}
	if (!shaped)
	{
		return false;
	}

	incoming_rows const in{command.owner, command.count, command.values, command.commands, held, command.strings, false};
	publish_result const published = _storage->Publish(command.table, in, record.validation, command.report, names, "this load");
	if (published == publish_result::Refused)
	{
		if (command.report)
		{
			command.report->clear();
		}
		return false;
	}
	// A load of no rows is a bare retract from this table: never refused, and
	// what it leaves is reported instead.
	if (command.count == 0 && published == publish_result::Published && command.report)
	{
		std::vector<uint8_t> touched(defs.size(), 0);
		touched[command.table] = 1;
		_storage->Survey(touched, *command.report);
	}
	return true;
}

table_rows const& relation_store::Storage::RowsDuring(uint32_t table, uint32_t changed, table_rows const* candidate) const
{
	return table == changed && candidate ? *candidate : RowsOf(table);
}

bool relation_store::Storage::DomainOf(uint32_t table, table_rows const& rows, uint32_t changed,
	table_rows const* candidate, detail::key_domains& out, std::string& why) const
{
	table_def const& def = definition.tables()[table];
	out.Reset(def.domains.size());
	uint32_t k = 0;
	for (uint32_t c = 0; c < def.columns.size() && k < def.domains.size(); ++c)
	{
		if (!def.columns[c].key)
		{
			continue;
		}
		domain_def const& d = def.domains[k];
		bool const foreign = d.kind == domain_kind::Column;
		detail::DeclaredDomain(d, foreign ? &definition.tables()[d.table] : nullptr,
			foreign ? &RowsDuring(d.table, changed, candidate) : nullptr, k, out);
		++k;
	}
	return detail::ResolveDomain(rows, out, why);
}

bool relation_store::Storage::CheckDependents(uint32_t changed, table_rows const& candidate, std::vector<load_entry>& errors,
	std::vector<run_note>* report, char const* change) const
{
	auto defs = definition.tables();
	detail::key_domains domains;
	bool                whole = true;
	for (uint32_t dependent : dependents[changed])
	{
		table_rows const&   rows = RowsOf(dependent);
		std::string why;
		if (!DomainOf(dependent, rows, changed, &candidate, domains, why))
		{
			Refuse(errors, {SectionSegment(defs[dependent])}, cc(std::string("changes with table '"),
				defs[changed].name, "': ", why));
			whole = false;
			continue;
		}
		std::vector<size_t> kept(rows.RowCount(), SIZE_MAX);
		size_t const        first = errors.size();
		if (!detail::CheckBest(detail::check_subject{dependent, &defs[dependent], &rows, kept, {"row"}, change, defs[changed].name},
				domains, errors, report))
		{
			whole = false;
			// Which change found it: the dependent may have been left so by an
			// earlier bare retract, which nothing refused.
			for (size_t e = first; e < errors.size(); ++e)
			{
				errors[e].text = cc(std::string(change), " changes table '", defs[changed].name, "': ", errors[e].text);
			}
		}
	}
	return whole;
}

void relation_store::Storage::Survey(std::vector<uint8_t> const& touched, std::vector<run_note>& report) const
{
	auto defs = definition.tables();
	std::vector<uint8_t> surveyed(defs.size(), 0);
	for (uint32_t t = 0; t < defs.size(); ++t)
	{
		if (!touched[t])
		{
			continue;
		}
		surveyed[t] = defs[t].pick == pick_policy::Best ? 1 : 0;
		for (uint32_t dependent : dependents[t])
		{
			surveyed[dependent] = 1;
		}
	}
	detail::key_domains domains;
	for (uint32_t t = 0; t < defs.size(); ++t)
	{
		if (!surveyed[t])
		{
			continue;
		}
		// Every domain surveyed was resolved when its rows were published (the
		// publish that touched t or its source refuses one past the bound), and
		// a retract only shrinks them.
		std::string why;
		[[maybe_unused]] bool const resolved = DomainOf(t, RowsOf(t), UINT32_MAX, nullptr, domains, why);
		assert(resolved);
		detail::check_subject survey{t, &defs[t], &RowsOf(t), {}, {}, "", "", true};
		std::vector<load_entry> none;
		[[maybe_unused]] bool const whole = detail::CheckBest(survey, domains, none, &report);
		assert(whole);   // a survey refuses nothing
	}
}

publish_result relation_store::Storage::Publish(uint32_t table, incoming_rows const& in, std::vector<load_entry>& errors,
	std::vector<run_note>* report, fresh_row_names const& names, char const* change)
{
	table_def const&  def     = definition.tables()[table];
	table_rows const& current = version_access::Rows(*versions[table]);

	// Every row the next version holds, as (from the change?, row). The version
	// is a function of the owners' rows, not of the order they arrived in, so
	// rows sort by the order columns, then owner id, then index within the
	// owner's rows: an owner reloading identical rows leaves every row where it
	// was, and an insert lands after the owner's rows with an equal order key.
	struct source
	{
		bool   loaded;
		size_t row;
	};
	std::vector<source> order;
	order.reserve(current.RowCount() + in.count);
	uint32_t firstNew = 0;
	for (size_t r = 0; r < current.RowCount(); ++r)
	{
		if (current.owners[r] != in.owner)
		{
			order.push_back({false, r});
		}
		else if (in.keepOwner)
		{
			order.push_back({false, r});
			firstNew = std::max(firstNew, current.ownerRows[r] + 1);
		}
	}
	if (order.size() == current.RowCount() && in.count == 0)
	{
		return publish_result::Unchanged;   // nothing of this owner's here and nothing new: no change
	}
	for (size_t r = 0; r < in.count; ++r)
	{
		order.push_back({true, r});
	}
	auto cellsOf = [&](source s) -> std::span<cell const>
	{
		return s.loaded ? in.values.subspan(s.row * current.valueCount, current.valueCount)
		                : std::span<cell const>(current.cells).subspan(s.row * current.valueCount, current.valueCount);
	};
	auto ownerOf = [&](source s) { return s.loaded ? in.owner : current.owners[s.row]; };
	auto ownerRowOf = [&](source s) -> size_t { return s.loaded ? firstNew + s.row : current.ownerRows[s.row]; };
	auto keyCompare = [&](source a, source b) -> int
	{
		std::span<cell const> ac = cellsOf(a);
		std::span<cell const> bc = cellsOf(b);
		for (uint32_t s : current.orderSlots)
		{
			if (ac[s].i != bc[s].i)
			{
				return ac[s].i < bc[s].i ? -1 : 1;
			}
		}
		return 0;
	};
	// (owner, index) is unique per row, so the order is total and the sort
	// needs no stability.
	std::sort(order.begin(), order.end(), [&](source a, source b)
	{
		int const byKey = keyCompare(a, b);
		if (byKey != 0)
		{
			return byKey < 0;
		}
		if (ownerOf(a) != ownerOf(b))
		{
			return ownerOf(a) < ownerOf(b);
		}
		return ownerRowOf(a) < ownerRowOf(b);
	});
	// Every clash and every overflowing run is named, then nothing is published.
	bool whole = true;
	if (!current.orderSlots.empty() && def.unique)
	{
		for (size_t i = 1; i < order.size(); ++i)
		{
			if (keyCompare(order[i - 1], order[i]) == 0)
			{
				// Survivors are unique among themselves, so at least one of a
				// clashing pair is a new row; name the new one, and the other as
				// the row it clashes with.
				source const earlier = order[i - 1];
				source const later   = order[i];
				source const mine    = later.loaded ? later : earlier;
				source const other   = later.loaded ? earlier : later;
				std::string  key;
				for (uint32_t s : current.orderSlots)
				{
					key = cc(key, key.empty() ? "" : ", ", cellsOf(mine)[s].i);
				}
				std::string text = cc(std::string("has a unique order, and owner "), ownerOf(other),
					" already has a row with key (", key, ")");
				if (other.loaded)
				{
					text = cc(text, "; same key as ", names.Name(other.row));
				}
				whole = false;
				names.Push(errors, SectionSegment(def), mine.row, {}, std::move(text));
			}
		}
	}

	// A weighted run is drawn from by laying its weights end to end, so its total
	// must be a number. Each weight is normal and positive (checked per row),
	// so the total can only fail by overflowing; a run no new row joins was
	// summed when it was published.
	if (def.pick == pick_policy::Weighted && in.count > 0)
	{
		uint32_t const weightSlot = current.slot[def.weight];
		auto sameKey = [&](source a, source b)
		{
			for (uint32_t k = 0; k < def.key_count; ++k)
			{
				uint32_t const s = current.orderSlots[k];
				if (cellsOf(a)[s].i != cellsOf(b)[s].i)
				{
					return false;
				}
			}
			return true;
		};
		size_t start = 0;
		while (start < order.size())
		{
			size_t end        = start;
			double total      = 0;
			size_t lastLoaded = SIZE_MAX;
			while (end < order.size() && sameKey(order[start], order[end]))
			{
				total += cellsOf(order[end])[weightSlot].d;
				if (order[end].loaded)
				{
					lastLoaded = order[end].row;
				}
				++end;
			}
			if (!std::isfinite(total))
			{
				std::string key;
				for (uint32_t k = 0; k < def.key_count; ++k)
				{
					key = cc(key, key.empty() ? "" : ", ", cellsOf(order[start])[current.orderSlots[k]].i);
				}
				whole = false;
				names.Push(errors, SectionSegment(def), lastLoaded, {},
					cc(std::string("key ("), key, "): the weights total more than a double holds"));
			}
			start = end;
		}
	}
	if (!whole)
	{
		return publish_result::Refused;
	}

	// The current version may be held, so survivors are copied, never moved.
	// Built before the checks, which read the version it would publish.
	table_rows next(def);
	next.cells.reserve(order.size() * next.valueCount);
	next.commands.reserve(order.size() * next.commandCount);
	next.conditions.reserve(order.size() * next.conditionCount);
	next.strings.reserve(order.size() * next.stringCount);
	next.owners.reserve(order.size());
	next.ownerRows.reserve(order.size());
	std::vector<size_t> fresh;
	fresh.reserve(order.size());
	for (source s : order)
	{
		std::span<cell const> from = cellsOf(s);
		next.cells.insert(next.cells.end(), from.begin(), from.end());
		for (uint32_t k = 0; k < next.conditionCount; ++k)
		{
			next.conditions.push_back(s.loaded ? in.conditions[s.row * next.conditionCount + k]
			                                   : current.conditions[s.row * next.conditionCount + k]);
		}
		for (uint32_t k = 0; k < next.commandCount; ++k)
		{
			if (s.loaded)
			{
				next.commands.emplace_back(in.commands[s.row * next.commandCount + k]);
			}
			else
			{
				next.commands.push_back(current.commands[s.row * next.commandCount + k]);
			}
		}
		for (uint32_t k = 0; k < next.stringCount; ++k)
		{
			next.strings.push_back(s.loaded ? Intern(in.strings[s.row * next.stringCount + k])
			                                : current.strings[s.row * next.stringCount + k]);
		}
		next.owners.push_back(ownerOf(s));
		next.ownerRows.push_back(static_cast<uint32_t>(ownerRowOf(s)));
		fresh.push_back(s.loaded ? s.row : SIZE_MAX);
	}
	next.RebuildIndex(def);

	// A published version is total, so a change that brings rows checks every
	// key tuple of the domain of the version it would publish: a run it never
	// touches may have been stranded by a bare Retract, and a reload can take a
	// run's only default away. A change of no rows is never refused (Retract
	// relies on it, so crash recovery cannot fail).
	if (in.count > 0)
	{
		bool total = true;
		if (def.pick == pick_policy::Best)
		{
			detail::key_domains domains;
			std::string why;
			if (DomainOf(table, next, table, &next, domains, why))
			{
				total = detail::CheckBest(detail::check_subject{table, &def, &next, fresh, names, change}, domains, errors, report);
			}
			else
			{
				Refuse(errors, {SectionSegment(def)}, std::string(why));
				total = false;
			}
		}
		if (def.pick == pick_policy::Bridge)
		{
			total = detail::CheckBridge(detail::check_subject{table, &def, &next, fresh, names, change}, errors);
		}
		total = CheckDependents(table, next, errors, report, change) && total;
		if (!total)
		{
			return publish_result::Refused;
		}
		// The changed table was checked before its dependents; a report reads
		// by table index, as a survey's does.
		if (report)
		{
			std::stable_sort(report->begin(), report->end(),
				[](run_note const& a, run_note const& b) { return a.table < b.table; });
		}
	}

	next.generation = current.generation + 1;
	versions[table] = NewVersion(def, std::move(next));
	return publish_result::Published;
}

counted_ptr<TableVersion const> relation_store::Version(uint32_t table) const
{
	// A table's version exists for a read-only table, a best table and a table a
	// best table's domain reads: the caller asks for one it has seen in the schema.
	assert(table < _storage->definition.tables().size() && !_storage->GridOf(table) && _storage->versions[table]);
	return counted_ptr<TableVersion const>(_storage->versions[table]); // owned: the slot is republished by the next write
}

namespace
{

// Asserts a (row, column) address and the column's kind. The caller holds the
// definition and the row count, so a bad one is its own bug.
void CheckAddress(table_def const& def, size_t rowCount, size_t row, uint32_t column, column_type const* wanted)
{
	assert(row < rowCount && column < def.columns.size());
	assert(wanted ? def.columns[column].type == *wanted : IsValueColumn(def.columns[column].type));
}

cell ReadValue(table_def const& def, table_rows const& rows, size_t row, uint32_t column)
{
	CheckAddress(def, rows.RowCount(), row, column, nullptr);
	return rows.cells[row * rows.valueCount + rows.slot[column]];
}

std::string_view ReadCommand(table_def const& def, table_rows const& rows, size_t row, uint32_t column)
{
	column_type const wanted = column_type::Command;
	CheckAddress(def, rows.RowCount(), row, column, &wanted);
	return std::string_view(rows.commands[row * rows.commandCount + rows.slot[column]]);
}

tl::expected<bool, ErrorContext> ReadHolds(table_def const& def, table_rows const& rows, size_t row, uint32_t column,
	void const* this_in)
{
	column_type const wanted = column_type::Condition;
	CheckAddress(def, rows.RowCount(), row, column, &wanted);
	ErrorContext error;
	bool const   holds = detail::CallCondition(rows, row, column, this_in, error);
	// An error may arrive as context alone, from a closure wrapping another's.
	if (!error.empty())
	{
		return tl::make_unexpected(std::move(error));
	}
	return holds;
}

counted_string ReadString(table_def const& def, table_rows const& rows, size_t row, uint32_t column)
{
	column_type const wanted = column_type::String;
	CheckAddress(def, rows.RowCount(), row, column, &wanted);
	return rows.strings[row * rows.stringCount + rows.slot[column]];
}

// A 32-bit column's key is a CityHash32 or a flag set widened without sign; a
// sign-extended copy would be a different key that never matches. Picks refuse
// a key that does not fit before they look the run up (CheckKeys in pick.cpp),
// and every other caller builds keys from hashes and domain values.
bool KeyFits(column_def const& column, int64_t v)
{
	return !Is32BitColumn(column.type) || Fits32(v);
}

std::vector<size_t> FindText(table_def const& def, table_rows const& rows, uint32_t column, std::string_view text)
{
	assert(column < def.columns.size() && def.columns[column].type == column_type::String && def.columns[column].key);
	std::vector<size_t> out;
	auto const& index = rows.stringIndex[column];
	auto        found = index.find(text);
	if (found != index.end())
	{
		out.assign(found->second.begin(), found->second.end());
	}
	return out;
}

std::vector<size_t> FindKey(table_def const& def, table_rows const& rows, uint32_t column, cell value)
{
	assert(column < def.columns.size() && def.columns[column].key && def.columns[column].type != column_type::String);
	assert(KeyFits(def.columns[column], value.i));
	std::vector<size_t> out;
	auto const& index = rows.index[column];
	auto        found = index.find(value.i);
	if (found != index.end())
	{
		out.assign(found->second.begin(), found->second.end());
	}
	return out;
}

row_range FindPrefix(table_def const& def, table_rows const& rows, std::span<cell const> prefix)
{
	assert(!rows.orderSlots.empty() && prefix.size() <= rows.orderSlots.size());
	for (size_t k = 0; k < prefix.size(); ++k)
	{
		assert(KeyFits(def.columns[def.order[static_cast<uint32_t>(k)]], prefix[k].i));
	}
	size_t count = rows.RowCount();
	return row_range{
		OrderBound(rows.cells, count, rows.valueCount, rows.orderSlots, prefix, false),
		OrderBound(rows.cells, count, rows.valueCount, rows.orderSlots, prefix, true),
	};
}

}

table_def const& TableVersion::definition() const { return _data->def; }
size_t   TableVersion::RowCount() const           { return _data->rows.RowCount(); }
uint64_t TableVersion::OwnerOf(size_t row) const
{
	assert(row < _data->rows.RowCount());
	return _data->rows.owners[row];
}
uint64_t TableVersion::Generation() const         { return _data->rows.generation; }

cell TableVersion::Value(size_t row, uint32_t column) const
{
	return ReadValue(_data->def, _data->rows, row, column);
}

std::string_view TableVersion::CommandAt(size_t row, uint32_t column) const
{
	return ReadCommand(_data->def, _data->rows, row, column);
}

std::vector<size_t> TableVersion::Find(uint32_t column, cell value) const
{
	return FindKey(_data->def, _data->rows, column, value);
}

row_range TableVersion::FindOrdered(std::span<cell const> prefix) const
{
	return FindPrefix(_data->def, _data->rows, prefix);
}

cell relation_store::Value(uint32_t table, size_t row, uint32_t column) const
{
	return ReadValue(_storage->definition.tables()[table], _storage->RowTable(table), row, column);
}

counted_string TableVersion::StringAt(size_t row, uint32_t column) const
{
	return ReadString(_data->def, _data->rows, row, column);
}

std::vector<size_t> TableVersion::Find(uint32_t column, std::string_view text) const
{
	return FindText(_data->def, _data->rows, column, text);
}

counted_string relation_store::StringAt(uint32_t table, size_t row, uint32_t column) const
{
	return ReadString(_storage->definition.tables()[table], _storage->RowTable(table), row, column);
}

std::vector<size_t> relation_store::Find(uint32_t table, uint32_t column, std::string_view text) const
{
	return FindText(_storage->definition.tables()[table], _storage->RowTable(table), column, text);
}

tl::expected<bool, ErrorContext> relation_store::Holds(uint32_t table, size_t row, uint32_t column, void const* this_in) const
{
	return ReadHolds(_storage->definition.tables()[table], _storage->RowTable(table), row, column, this_in);
}

tl::expected<bool, ErrorContext> TableVersion::Holds(size_t row, uint32_t column, void const* this_in) const
{
	return ReadHolds(_data->def, _data->rows, row, column, this_in);
}

std::string_view relation_store::CommandAt(uint32_t table, size_t row, uint32_t column) const
{
	return ReadCommand(_storage->definition.tables()[table], _storage->RowTable(table), row, column);
}

std::vector<size_t> relation_store::Find(uint32_t table, uint32_t column, cell value) const
{
	return FindKey(_storage->definition.tables()[table], _storage->RowTable(table), column, value);
}

row_range relation_store::FindOrdered(uint32_t table, std::span<cell const> prefix) const
{
	return FindPrefix(_storage->definition.tables()[table], _storage->RowTable(table), prefix);
}

}
