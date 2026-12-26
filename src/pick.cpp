#include "tabular/pick.h"

#include "float_text.h"
#include "pick_internal.h"
#include "relation_internal.h"
#include "tabular/draw.h"

#include <algorithm>
#include <cassert>
#include <array>
#include <cmath>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace tabular
{

namespace
{

// The query matches the table's shape: the policy the table was declared with,
// one key per key column, one input per declared input, and previous values
// for an edge. The caller holds the table's definition and builds the query
// from it, so a mismatch is its own bug.
void CheckShape(table_def const& def, pick_query const& query, pick_policy wanted)
{
	assert(def.pick == wanted);
	assert(query.keys.size() == def.key_count);
	assert(query.inputs.size() == def.inputs.size());
	// An edge cannot be told without where its input came from, and reading
	// "no previous values" as "no crossing" would answer as if the input sat still.
	assert(!def.edges || query.previous.size() == def.inputs.size());
}

// A Hash or Flags key is a 32-bit value widened without sign. A host may build
// one from a script's signed field, so a sign-extended copy is refused here,
// before the lookup, as a wide flags input is; FindOrdered asserts it.
tl::expected<void, ErrorContext> CheckKeys(table_def const& def, pick_query const& query)
{
	for (size_t k = 0; k < query.keys.size(); ++k)
	{
		column_def const& column = def.columns[def.order[static_cast<uint32_t>(k)]];
		if (Is32BitColumn(column.type) && !Fits32(query.keys[k].i))
		{
			return tl::make_unexpected(ErrorContext(ErrorCode::InvalidArgument, "key '", column.name, "' of '", def.name, "' is a ",
				column.type == column_type::Hash ? "hash" : "flag set",
				", a 32-bit value widened without sign; got ", query.keys[k].i));
		}
	}
	return {};
}

// The inputs are values a host read from a running script or entity, so a bad
// one (a flag set wider than 32 bits, NaN for a clamp or a period) is refused
// by the pick, not asserted.
tl::expected<void, ErrorContext> CheckInputs(table_def const& def, pick_query const& query)
{
	auto keys = CheckKeys(def, query);
	if (!keys)
	{
		return keys;
	}
	detail::bad_input const bad = detail::FirstBadInput(def, query.inputs);
	if (bad.index != UINT32_MAX)
	{
		return tl::make_unexpected(detail::BadInputError(def, bad, query.inputs));
	}
	if (def.edges)
	{
		// Only an input an edge reads is crossed from its previous value; the
		// others' previous values are never looked at, so they are not judged.
		for (column_def const& col : def.columns)
		{
			if (!col.edge)
			{
				continue;
			}
			detail::bad_input const badPrevious = detail::BadInputAt(def, query.previous, col.input);
			if (badPrevious.index != UINT32_MAX)
			{
				return tl::make_unexpected(detail::BadInputError(def, badPrevious, query.previous)
					.with("the previous value of input '", def.inputs[badPrevious.index].name, "'"));
			}
		}
	}
	return {};
}

// The key run the query selects, once the query matches the table's shape.
row_range KeyRun(TableVersion const& version, pick_query const& query)
{
	table_def const& def = version_access::Def(version);
	if (def.key_count == 0)
	{
		return row_range{0, version.RowCount()};
	}
	fall_through_keys const fall = FallThroughKeysOf(def);
	// The retry's keys, on the stack for any table of up to kMaxInlineKeys keys:
	// a pick allocates nothing for the fall-through, as a step does not.
	std::array<cell, kMaxInlineKeys> inlineKeys;
	std::vector<cell>                wideKeys;
	std::span<cell>                  scratch(inlineKeys.data(), std::min(query.keys.size(), kMaxInlineKeys));
	if (fall.count != 0 && query.keys.size() > kMaxInlineKeys)
	{
		wideKeys.resize(query.keys.size());
		scratch = wideKeys;
	}
	return detail::FindFallingThrough(query.keys, scratch, fall,
		[&](std::span<cell const> keys) { return version.FindOrdered(keys); },
		[](row_range const& run) { return run.first == run.last; });
}

tl::expected<row_range, ErrorContext> RunOf(TableVersion const& version, pick_query const& query, pick_policy wanted)
{
	table_def const& def = version_access::Def(version);
	CheckShape(def, query, wanted);
	auto inputs = CheckInputs(def, query);
	if (!inputs)
	{
		return tl::make_unexpected(std::move(inputs.error()));
	}
	return KeyRun(version, query);
}

// Bands first, so a script runs only for a row whose native conditions hold.
// Floats, as animation's phase bands compare. error as ScriptHolds.
detail::row_test RowHolds(TableVersion const& version, size_t row, pick_query const& query, ErrorContext& error)
{
	table_def const&  def  = version_access::Def(version);
	table_rows const& rows = version_access::Rows(version);
	for (uint32_t c = 0; c < def.columns.size(); ++c)
	{
		if (def.columns[c].type != column_type::Band || def.columns[c].edge)
		{
			continue;
		}
		cell const  band = rows.cells[row * rows.valueCount + rows.slot[c]];
		float const x    = detail::ClampedInput(def.inputs[def.columns[c].input], query.inputs[def.columns[c].input].d);
		if (!(x >= band.v[0] && x < band.v[1]))
		{
			return detail::row_test::Misses;
		}
	}
	if (def.edges && !detail::EdgesHold(version, row, query.inputs, query.previous))
	{
		return detail::row_test::Misses;
	}
	return detail::ScriptHolds(version, row, query.this_in, error);
}

// A row's failure, as the interpreted picks refuse with it: the host's error,
// naming the table and row.
ErrorContext RowError(TableVersion const& version, size_t row, ErrorContext&& error)
{
	return std::move(error).with("table '", version_access::Def(version).name, "' row ", row);
}

// The interpreted picks' test of a row: a failure is an error naming the
// table and row.
tl::expected<bool, ErrorContext> CheckRow(TableVersion const& version, size_t row, pick_query const& query)
{
	ErrorContext           error;
	detail::row_test const test = RowHolds(version, row, query, error);
	if (test == detail::row_test::Failed)
	{
		return tl::make_unexpected(RowError(version, row, std::move(error)));
	}
	return test == detail::row_test::Holds;
}

struct best_of_run { size_t row = SIZE_MAX; bool failed = false; };   // failed: row is the row whose condition failed

// The best row of the run that holds (row SIZE_MAX for none), shared by the
// checked and plain PickBest so the two cannot answer differently. error as
// ScriptHolds, for the failed row. Each candidate tried is a script call at
// most; nothing here allocates, since picks run per frame on a tight budget.
best_of_run BestOfRun(TableVersion const& version, row_range run, pick_query const& query, ErrorContext& error)
{
	table_def const&  def  = version_access::Def(version);
	table_rows const& rows = version_access::Rows(version);

	// The answer for row r, or nothing to keep looking.
	auto tryRow = [&](size_t r) -> std::optional<best_of_run>
	{
		detail::row_test const test = RowHolds(version, r, query, error);
		if (test == detail::row_test::Misses)
		{
			return std::nullopt;
		}
		return best_of_run{r, test == detail::row_test::Failed};
	};

	if (def.ranking == UINT32_MAX)
	{
		for (size_t r = run.first; r < run.last; ++r)
		{
			if (auto answer = tryRow(r))
			{
				return *answer;
			}
		}
		return {};
	}

	uint32_t const F        = static_cast<uint32_t>(query.inputs[def.columns[def.ranking].input].i);
	uint32_t const rankSlot = rows.slot[def.ranking];
	// Larger is better: the shared flag rank, then the earlier row. The last
	// makes it a total order, so rows are tried best first by scanning for the
	// best below the last one tried; the first try usually holds.
	using rank = std::pair<detail::flag_rank, size_t>;
	auto rankOf = [&](size_t r) -> std::optional<rank>
	{
		uint32_t const R = static_cast<uint32_t>(rows.cells[r * rows.valueCount + rankSlot].i);
		if (!detail::Ranked(R, F))
		{
			return std::nullopt;   // the default, or a row matching nothing in the input
		}
		return rank{detail::RankOf(R, F), SIZE_MAX - r};
	};
	std::optional<rank> below;
	while (true)
	{
		auto const best = detail::BestBelow(run.first, run.last, below, rankOf);
		if (best.index == SIZE_MAX)
		{
			break;
		}
		if (auto answer = tryRow(best.index))
		{
			return *answer;
		}
		below = best.rank;
	}
	// The R == 0 rows, in row order.
	for (size_t r = run.first; r < run.last; ++r)
	{
		if (rows.cells[r * rows.valueCount + rankSlot].i != 0)
		{
			continue;
		}
		if (auto answer = tryRow(r))
		{
			return *answer;
		}
	}
	return {};
}

}

namespace detail
{

float ClampedInput(input_def const& in, double value)
{
	if (!in.ranged)
	{
		return static_cast<float>(value);
	}
	if (in.cyclic)
	{
		if (!std::isfinite(value))
		{
			return NAN;
		}
		double const period = double(in.hi) - in.lo;
		double       offset = std::fmod(value - in.lo, period);
		if (offset < 0)
		{
			offset += period;
		}
		// Rounding to float can land on hi, which is lo again on the period.
		float const wrapped = static_cast<float>(in.lo + offset);
		return wrapped < in.hi ? wrapped : in.lo;
	}
	double const top = std::nextafter(in.hi, -INFINITY);
	return static_cast<float>(std::clamp(value, double(in.lo), top));
}

bool CrossedOnPeriod(input_def const& in, cell band, float previous, float now)
{
	// A band over the whole period leaves no value outside it to cross from, as
	// EdgeBox (version_checks.cpp) proves; the seam is not the band's edge.
	if (band.v[0] <= in.lo && band.v[1] >= in.hi)
	{
		return false;
	}
	double const period = double(in.hi) - in.lo;
	double       moved  = double(now) - previous;
	if (moved > period / 2)
	{
		moved -= period;
	}
	else if (moved <= -period / 2)
	{
		moved += period;
	}
	if (moved > 0)
	{
		// How far up previous must go to reach lo, in (0, period].
		double toLo = double(band.v[0]) - previous;
		if (toLo <= 0)
		{
			toLo += period;
		}
		return toLo <= moved;
	}
	if (moved < 0)
	{
		// How far down previous must go to pass below hi, in [0, period).
		double toHi = double(previous) - band.v[1];
		if (toHi < 0)
		{
			toHi += period;
		}
		return toHi < -moved;
	}
	return false;
}

bad_input BadInputAt(table_def const& def, std::span<cell const> inputs, uint32_t i)
{
	if (def.inputs[i].type == column_type::Flags && !Fits32(inputs[i].i))
	{
		return bad_input{i, false};
	}
	// A clamp has no place for NaN, in any policy: the range declaration
	// is what refuses it, not the pick.
	if (def.inputs[i].ranged && std::isnan(inputs[i].d))
	{
		return bad_input{i, true};
	}
	// Nor has a period a place for an infinity: wrapping it has no answer.
	if (def.inputs[i].cyclic && !std::isfinite(inputs[i].d))
	{
		return bad_input{i, true};
	}
	return {};
}

bad_input FirstBadInput(table_def const& def, std::span<cell const> inputs)
{
	for (uint32_t i = 0; i < def.inputs.size(); ++i)
	{
		bad_input const bad = BadInputAt(def, inputs, i);
		if (bad.index != UINT32_MAX)
		{
			return bad;
		}
	}
	return {};
}

ErrorContext BadInputError(table_def const& def, bad_input bad, std::span<cell const> inputs)
{
	if (bad.nan && def.inputs[bad.index].cyclic)
	{
		return ErrorContext(ErrorCode::InvalidArgument, "input '", def.inputs[bad.index].name, "' of '", def.name, "' is ",
			FloatText(inputs[bad.index].d), "; a cyclic input is wrapped into its period, which has no place for it");
	}
	if (bad.nan)
	{
		return ErrorContext(ErrorCode::InvalidArgument, "input '", def.inputs[bad.index].name, "' of '", def.name,
			"' is NaN; a ranged input is clamped into its range, which has no place for it");
	}
	return ErrorContext(ErrorCode::InvalidArgument, "input '", def.inputs[bad.index].name, "' of '", def.name,
		"' is a flag set, a 32-bit value widened without sign; got ", inputs[bad.index].i);
}

bool EdgesHold(TableVersion const& version, size_t row, std::span<cell const> inputs, std::span<cell const> previous)
{
	table_def const&  def  = version_access::Def(version);
	table_rows const& rows = version_access::Rows(version);
	for (uint32_t c = 0; c < def.columns.size(); ++c)
	{
		std::optional<cell> const edge = EdgeBandAt(def.columns[c], rows.cells.data() + row * rows.valueCount, rows.slot[c]);
		if (!edge)
		{
			continue;
		}
		cell const band = *edge;
		input_def const& in = def.inputs[def.columns[c].input];
		uint32_t const   i  = def.columns[c].input;
		if (!Crossed(in, band, ClampedInput(in, previous[i].d), ClampedInput(in, inputs[i].d)))
		{
			return false;
		}
	}
	return true;
}

row_test ScriptHolds(TableVersion const& version, size_t row, void const* this_in, ErrorContext& error)
{
	table_def const&  def  = version_access::Def(version);
	table_rows const& rows = version_access::Rows(version);
	for (uint32_t c = 0; c < def.columns.size(); ++c)
	{
		if (def.columns[c].type != column_type::Condition)
		{
			continue;
		}
		bool const holds = CallCondition(rows, row, c, this_in, error);
		// An error may arrive as context alone, from a closure wrapping another's.
		if (!error.empty())
		{
			return row_test::Failed;
		}
		if (!holds)
		{
			return row_test::Misses;
		}
	}
	return row_test::Holds;
}

std::optional<uint32_t> OrOfRows(TableVersion const& version, size_t first, size_t last, pick_query const& query,
	ErrorContext& error, size_t& failed_row)
{
	table_def const&  def  = version_access::Def(version);
	table_rows const& rows = version_access::Rows(version);
	uint32_t const    slot = rows.slot[def.output];
	uint32_t          bits = 0;
	for (size_t r = first; r < last; ++r)
	{
		row_test const test = RowHolds(version, r, query, error);
		if (test == row_test::Failed)
		{
			failed_row = r;
			return std::nullopt;
		}
		if (test == row_test::Holds)
		{
			bits |= static_cast<uint32_t>(rows.cells[r * rows.valueCount + slot].i);
		}
	}
	return bits;
}

size_t DrawRow(TableVersion const& version, size_t first, size_t last, uint64_t seed, uint64_t site)
{
	table_def const&  def  = version_access::Def(version);
	table_rows const& rows = version_access::Rows(version);
	uint32_t const    slot = rows.slot[def.weight];
	auto weightOf = [&](size_t r) { return rows.cells[r * rows.valueCount + slot].d; };

	// Summed in row order, as Load summed it to prove the total finite.
	double total = 0;
	for (size_t r = first; r < last; ++r)
	{
		total += weightOf(r);
	}
	double const target = DrawUnit(Draw(seed, site)) * total;
	double       edge   = 0;
	for (size_t r = first; r < last; ++r)
	{
		edge += weightOf(r);
		if (target < edge)
		{
			return r;
		}
	}
	// Not reached: Load admits only normal positive weights, so total is a normal
	// double, and the unit is at most 1 - 2^-53, which puts the exact product at
	// least half an ulp below total and rounds it below total. The loop above
	// sums in the order that built total, so its last edge is total and some
	// row takes the target. A subnormal total could round the product up to
	// total, which is why Load refuses subnormal weights. The return keeps a
	// corrupt version from running off the run.
	return last - 1;
}

}

tl::expected<std::optional<size_t>, ErrorContext> PickBest(TableVersion const& version, pick_query const& query)
{
	auto run = RunOf(version, query, pick_policy::Best);
	if (!run)
	{
		return tl::make_unexpected(std::move(run.error()));
	}
	ErrorContext      error;
	best_of_run const best = BestOfRun(version, *run, query, error);
	if (best.failed)
	{
		return tl::make_unexpected(RowError(version, best.row, std::move(error)));
	}
	return best.row == SIZE_MAX ? std::optional<size_t>() : std::optional<size_t>(best.row);
}

tl::expected<std::vector<size_t>, ErrorContext> PickAll(TableVersion const& version, pick_query const& query)
{
	auto run = RunOf(version, query, pick_policy::All);
	if (!run)
	{
		return tl::make_unexpected(std::move(run.error()));
	}
	std::vector<size_t> out;
	for (size_t r = run->first; r < run->last; ++r)
	{
		auto holds = CheckRow(version, r, query);
		if (!holds)
		{
			return tl::make_unexpected(std::move(holds.error()));
		}
		if (*holds)
		{
			out.push_back(r);
		}
	}
	return out;
}

tl::expected<uint32_t, ErrorContext> PickOr(TableVersion const& version, pick_query const& query)
{
	auto run = RunOf(version, query, pick_policy::Or);
	if (!run)
	{
		return tl::make_unexpected(std::move(run.error()));
	}
	ErrorContext error;
	size_t       failed = SIZE_MAX;
	auto         bits   = detail::OrOfRows(version, run->first, run->last, query, error, failed);
	if (!bits)
	{
		return tl::make_unexpected(RowError(version, failed, std::move(error)));
	}
	return *bits;
}

tl::expected<std::optional<size_t>, ErrorContext> PickWeighted(TableVersion const& version, pick_query const& query,
	uint64_t seed, uint64_t site)
{
	// A weighted table declares no inputs; its keys are all a pick can refuse.
	table_def const& def = version_access::Def(version);
	CheckShape(def, query, pick_policy::Weighted);
	auto keys = CheckKeys(def, query);
	if (!keys)
	{
		return tl::make_unexpected(std::move(keys.error()));
	}
	row_range const run = KeyRun(version, query);
	if (run.first == run.last)
	{
		return std::optional<size_t>();
	}
	return std::optional<size_t>(detail::DrawRow(version, run.first, run.last, seed, site));
}

// The plain picks assert what the checked ones refuse, as PickBridge does: a
// host reads the query off a table whose shape it holds and its values off its
// own state. A plain table has no condition column (PlainTable), so ScriptHolds
// never answers Failed and no row fails.
std::optional<size_t> PickBest(plain_table const& table, pick_query const& query)
{
	TableVersion const& version = table.version();
	table_def const&    def     = version_access::Def(version);
	CheckShape(def, query, pick_policy::Best);
	assert(CheckInputs(def, query).has_value());
	ErrorContext      error;
	best_of_run const best = BestOfRun(version, KeyRun(version, query), query, error);
	assert(!best.failed);
	return best.row == SIZE_MAX ? std::optional<size_t>() : std::optional<size_t>(best.row);
}

uint32_t PickOr(plain_table const& table, pick_query const& query)
{
	TableVersion const& version = table.version();
	table_def const&    def     = version_access::Def(version);
	CheckShape(def, query, pick_policy::Or);
	assert(CheckInputs(def, query).has_value());
	row_range const run = KeyRun(version, query);
	ErrorContext    error;
	size_t          failed = SIZE_MAX;
	auto const      bits   = detail::OrOfRows(version, run.first, run.last, query, error, failed);
	assert(bits.has_value());
	return *bits;
}

std::optional<size_t> PickWeighted(plain_table const& table, pick_query const& query, uint64_t seed, uint64_t site)
{
	TableVersion const& version = table.version();
	table_def const&    def     = version_access::Def(version);
	CheckShape(def, query, pick_policy::Weighted);
	assert(CheckKeys(def, query).has_value());
	row_range const run = KeyRun(version, query);
	if (run.first == run.last)
	{
		return std::nullopt;
	}
	return detail::DrawRow(version, run.first, run.last, seed, site);
}

bridge_answer PickBridge(TableVersion const& version, pick_query const& query)
{
	table_def const&  def  = version_access::Def(version);
	table_rows const& rows = version_access::Rows(version);
	CheckShape(def, query, pick_policy::Bridge);
	// A host reads a bridge's inputs off the table it declared, so a flag set
	// wider than 32 bits or a key that is not a 32-bit value is its own bug.
	assert(CheckInputs(def, query).has_value());

	row_range const run = KeyRun(version, query);

	// The row's value of a column; a row's bits and the input's, as 32-bit sets.
	auto valueOf = [&](size_t row, uint32_t column) { return rows.cells[row * rows.valueCount + rows.slot[column]].i; };
	auto inputOf = [&](uint32_t column) { return query.inputs[def.columns[column].input].i; };

	bridge_answer answer;
	for (size_t r = run.first; r < run.last; ++r)
	{
		// The from condition: 0 holds for any input.
		if (def.from_column != UINT32_MAX)
		{
			int64_t const from = valueOf(r, def.from_column);
			if (from != 0 && from != inputOf(def.from_column))
			{
				continue;
			}
		}
		// A gate holds when it is 0 or shares a bit with its input. A row that
		// fails any gate but the wait gate is no candidate at all.
		bool waitHolds = true;
		bool others    = true;
		for (uint32_t gate : def.gates)
		{
			if (gate == UINT32_MAX)
			{
				continue;
			}
			int64_t const bits  = valueOf(r, gate);
			bool const    holds = bits == 0 || (bits & inputOf(gate)) != 0;
			if (gate == def.wait)
			{
				waitHolds = holds;
			}
			else
			{
				others = others && holds;
			}
		}
		if (!others)
		{
			continue;
		}
		if (waitHolds)
		{
			return bridge_answer{bridge_outcome::Hit, r, 0};
		}
		// Any such row's phase ends the wait, so the bits add up; the last row is
		// the one named, and a later hit still wins.
		answer = bridge_answer{bridge_outcome::Pending, r, answer.wait_bits | static_cast<uint32_t>(valueOf(r, def.wait))};
	}
	return answer;
}

plain_table::plain_table(counted_ptr<TableVersion const>&& version) :
	_version(std::move(version))
{
}

TableVersion const& plain_table::version() const
{
	return *_version;
}

std::optional<plain_table> PlainTable(counted_ptr<TableVersion const>&& version, load_record& record)
{
	// By column, not by cell: a condition column whose cells are all blank today
	// is refused too, since the next load may fill it and a holder keeps the schema.
	// relation.cpp refuses a second condition column, so this records at most one.
	table_def const& def     = version->definition();
	bool             refused = false;
	for (column_def const& column : def.columns)
	{
		if (column.type == column_type::Condition)
		{
			refused = !Refuse(record.validation, {def.name, column.name},
				"is a script condition; evaluating a plain table never runs script");
		}
	}
	// A plain pick allocates nothing, and KeyRun retries a fall-through on the
	// stack only up to kMaxInlineKeys keys.
	if (FallThroughKeysOf(def).count != 0 && def.key_count > kMaxInlineKeys)
	{
		refused = !Refuse(record.validation, {def.name}, "has " + std::to_string(def.key_count)
			+ " keys and a fall-through key; a plain pick retries a fall-through on the stack, which holds "
			+ std::to_string(kMaxInlineKeys) + " keys");
	}
	if (refused)
	{
		return std::nullopt;
	}
	return plain_table(std::move(version));
}

tl::expected<std::optional<size_t>, ErrorContext> PickWeighted(relation_store const& store, uint32_t table,
	pick_query const& query, uint64_t seed, uint64_t site)
{
	return PickWeighted(*store.Version(table), query, seed, site);
}

tl::expected<std::optional<size_t>, ErrorContext> PickBest(relation_store const& store, uint32_t table, pick_query const& query)
{
	return PickBest(*store.Version(table), query);
}

tl::expected<std::vector<size_t>, ErrorContext> PickAll(relation_store const& store, uint32_t table, pick_query const& query)
{
	return PickAll(*store.Version(table), query);
}

tl::expected<uint32_t, ErrorContext> PickOr(relation_store const& store, uint32_t table, pick_query const& query)
{
	return PickOr(*store.Version(table), query);
}

}
