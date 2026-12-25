#include "tabular/instance.h"

#include "layout.h"
#include "load_site.h"
#include "machine_internal.h"
#include "pick_internal.h"
#include "relation_internal.h"

#include "Support/strings.h"
#include "cityhash/src/city.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace tabular
{

namespace
{

bool InScope(input_getter const& g, void const* self)
{
	return g.in_scope == nullptr || g.in_scope(g.data, self);
}

void ReleaseGetters(std::span<input_getter const> getters)
{
	for (input_getter const& g : getters)
	{
		if (g.release)
		{
			g.release(g.data);
		}
	}
}

// Whether any condition cell of row holds a script: only such a row can fail
// to answer, so only it has a report bit.
bool RowIsScripted(TableVersion const& version, uint32_t row)
{
	table_def const&  def  = version_access::Def(version);
	table_rows const& rows = version_access::Rows(version);
	for (uint32_t c = 0; c < def.columns.size(); ++c)
	{
		if (def.columns[c].type == column_type::Condition
			&& rows.conditions[size_t(row) * rows.conditionCount + rows.slot[c]]->get().function != nullptr)
		{
			return true;
		}
	}
	return false;
}

// The getters resolve has returned while Bind runs: released with it on a
// refusal, or handed whole to the binding, which releases them when dropped.
// Either way each is released exactly once.
struct staged_getters
{
	std::vector<input_getter> getters;

	staged_getters()                                 = default;
	staged_getters(staged_getters const&)            = delete;
	staged_getters& operator=(staged_getters const&) = delete;
	~staged_getters() { ReleaseGetters(getters); }

	immutable_array<input_getter> Adopt()
	{
		auto adopted = immutable_array<input_getter>::FromArray(getters.data(), getters.size());
		getters.clear();
		return adopted;
	}
};

}

struct Binding::Data
{
	counted_ptr<Machine const>                         machine;
	// Per machine input.
	immutable_array<input_getter>                      getters;
	std::function<void(uint64_t, uint32_t, size_t, ErrorContext const&)>  report;
	// Per list: where its clauses' answers start in an instance's answers,
	// then one end; and per clause, its weighted draw site.
	std::array<uint32_t, kTriggerCount + 1>            answerStart{};
	std::array<immutable_array<uint64_t>, kTriggerCount> sites;
	// An instance's report-once bits: one per machine input (its getter
	// failed), then per clause, from its start: no run, one per table input (refused), one per version row that
	// has a script condition (it could not answer). Only a scripted row can
	// fail, so a clause costs 1 + its table inputs + its scripted rows: a
	// 1000-row table with 3 scripted rows and 2 inputs takes 6 bits, not 1003;
	// a weighted table has no conditions and takes none for rows.
	std::array<immutable_array<uint32_t>, kTriggerCount> reportStart;
	// Per list, per clause, where its rows' ranks start in rowRank; rowRank is
	// each clause's version rows in order, a scripted row's rank among the
	// clause's scripted rows, UINT32_MAX for a row with no script condition.
	std::array<immutable_array<uint32_t>, kTriggerCount> rankStart;
	std::array<immutable_array<uint32_t>, kTriggerCount> rowRank;
	size_t                                             reportBits = 0;
	// The clauses that can emit, across every list: the most commands one run
	// returns, so an instance's result buffer is sized once.
	size_t                                             emitters   = 0;
	// The widest any clause needs: keys, table inputs, layout axes.
	size_t                                             maxKeys   = 0;
	size_t                                             maxInputs = 0;
	size_t                                             maxAxes   = 0;
	// The machine's repeat_plan says so and no getter is lazy: a lazy input has
	// no value to compare until a clause reaches it.
	bool                                               repeatable = false;

	Data() = default;
	Data(Data const&)            = delete;
	Data& operator=(Data const&) = delete;
	~Data() { ReleaseGetters(std::span<input_getter const>(getters.begin(), getters.size())); }
};

struct binding_access
{
	using Data = Binding::Data;

	static Data const& Of(Binding const& b) { return *b._data; }
	static counted_ptr<Binding const> Make(std::unique_ptr<Data>&& data)
	{
		return UncountedWrap(static_cast<Binding const*>(new Binding(std::move(data))));
	}
};

struct instance_access
{
	static instance Make() { return instance(); }

	static counted_ptr<Binding const>& BindingOf(instance& i) { return i._binding; }
	static uint64_t&                   Id(instance& i) { return i._id; }
	static shared_array<cell>&          Current(instance& i) { return i._current; }
	static shared_array<cell>&          Next(instance& i) { return i._next; }
	static shared_array<cell>&          Inputs(instance& i) { return i._inputs; }
	static shared_array<uint8_t>&       InputRead(instance& i) { return i._inputRead; }
	static shared_array<cell>&          Previous(instance& i) { return i._previous; }
	static shared_array<cell>&          GivenBefore(instance& i) { return i._givenBefore; }
	static shared_array<clause_answer>& Answers(instance& i) { return i._answers; }
	static shared_array<uint64_t>&      Reported(instance& i) { return i._reported; }
	static shared_array<cell>&          Keys(instance& i) { return i._keys; }
	static shared_array<cell>&          Given(instance& i) { return i._given; }
	static shared_array<float>&         Axes(instance& i) { return i._axes; }
	static shared_array<emitted>&       Emitted(instance& i) { return i._emitted; }
	static size_t&                     EmittedCount(instance& i) { return i._emittedCount.n; }
	static counted_ptr<Binding const>& Left(instance& i) { return i._left; }
	static bool&                       Settled(instance& i) { return i._settled; }
	// Whether a Step now would repeat the settled one: the one comparison
	// WouldRepeat and SkipIfRepeats share. seen(i, answered, value) receives each
	// input as it is read.
	template<typename Seen>
	static bool Repeats(instance const& i, void const* self, Seen const& seen);
#if TABULAR_PROVENANCE
	static shared_array<provenance_entry>& Ring(instance& i) { return i._provenance; }
	static size_t&                        RingNext(instance& i) { return i._provenanceNext; }
	static size_t&                        RingCount(instance& i) { return i._provenanceCount; }
	static uint64_t&                      Pass(instance& i) { return i._pass; }
	static provenance_run&                Run(instance& i) { return i._run; }
#endif
};

Binding::Binding(std::unique_ptr<Data>&& data) : _data(std::move(data)) {}

Binding::~Binding() = default;

void Binding::Release() const
{
	if (_refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
	{
		delete this;
	}
}

Machine const& Binding::machine() const
{
	return *_data->machine;
}

uint64_t DrawSite(std::string_view machine, trigger list, uint32_t clause)
{
	uint64_t const name = CityHash32(machine.data(), machine.size());
	return (name << 32) | (uint64_t(list) << 24) | (clause & 0xFFFFFFu);
}

counted_ptr<Binding const> Bind(counted_ptr<Machine const> const& machine, host_binding&& host, load_record& record)
{
	// The host builds the binding it hands in, and the machine is the one Prepare answered.
	assert(machine);
	machine_access::Data const& prepared = machine_access::Of(*machine);
	detail::machine_def const&  def      = prepared.def;
	assert(def.inputs.empty() || host.resolve);
	auto data     = std::make_unique<binding_access::Data>();
	data->machine = machine;
	// Every getter resolve returns is staged at once, so a refusal below
	// releases it with the rest when staged is dropped.
	staged_getters staged;
	staged.getters.reserve(def.inputs.size());
	detail::site const at(record, "machine " + def.name);
	bool               bound = true;
	for (size_t i = 0; i < def.inputs.size(); ++i)
	{
		input_def const& in = def.inputs[i];
		std::string      why;
		auto             getter = host.resolve(in.name, why);
		if (!getter)
		{
			// The host says what; this says where. Every input is asked, so each that fails is an entry.
			bound = detail::Fail(at.Under(cc(std::string("input "), in.name)), def.line, why);
			continue;
		}
		assert(getter->read != nullptr);
		staged.getters.push_back(*getter);
	}
	if (!bound)
	{
		return nullptr;
	}

	uint32_t              answers = 0;
	size_t                bits    = def.inputs.size();   // the getters
	std::vector<uint64_t> sites;
	std::vector<uint32_t> starts;
	std::vector<uint32_t> rankStarts;
	std::vector<uint32_t> ranks;
	for (size_t list = 0; list < kTriggerCount; ++list)
	{
		data->answerStart[list] = answers;
		immutable_array<detail::resolved_clause> const& clauses = def.lists[list];
		sites.clear();
		starts.clear();
		rankStarts.clear();
		ranks.clear();
		for (uint32_t i = 0; i < clauses.size(); ++i)
		{
			detail::prepared_clause const& pc = prepared.lists[list][i];
			sites.push_back(DrawSite(def.name, static_cast<trigger>(list), i));
			starts.push_back(static_cast<uint32_t>(bits));
			rankStarts.push_back(static_cast<uint32_t>(ranks.size()));
			uint32_t scripted = 0;
			for (uint32_t r = 0; r < pc.version->RowCount(); ++r)
			{
				ranks.push_back(RowIsScripted(*pc.version, r) ? scripted++ : UINT32_MAX);
			}
			bits += 1 + clauses[i].inputs.size() + scripted;
			data->emitters += clauses[i].emit != UINT32_MAX ? 1 : 0;
			data->maxKeys   = std::max(data->maxKeys, size_t(clauses[i].keys.size()));
			data->maxInputs = std::max(data->maxInputs, size_t(clauses[i].inputs.size()));
			data->maxAxes   = std::max(data->maxAxes, pc.runs.layout.dims);
		}
		data->sites[list]       = immutable_array<uint64_t>::FromArray(sites.data(), sites.size());
		data->reportStart[list] = immutable_array<uint32_t>::FromArray(starts.data(), starts.size());
		data->rankStart[list]   = immutable_array<uint32_t>::FromArray(rankStarts.data(), rankStarts.size());
		data->rowRank[list]     = immutable_array<uint32_t>::FromArray(ranks.data(), ranks.size());
		answers += static_cast<uint32_t>(clauses.size());
	}
	data->answerStart[kTriggerCount] = answers;
	data->reportBits                 = bits;
	data->report                     = std::move(host.report);
	data->repeatable                 = prepared.repeat.repeatable
		&& std::none_of(staged.getters.begin(), staged.getters.end(), [](input_getter const& g) { return g.lazy; });
	data->getters                    = staged.Adopt();
	return binding_access::Make(std::move(data));
}

namespace
{

using detail::prepared_clause;
using detail::resolved_clause;
using detail::resolved_source;

// An input's InputRead state. A failed read is 0 so the fast path stays one
// byte test; a lazy input is kUnread until a clause first uses it.
constexpr uint8_t kInputFailed = 0;
constexpr uint8_t kInputRead   = 1;
constexpr uint8_t kInputUnread = 2;

// One run of a list over an instance: the buffers it reads and writes, laid
// out by CreateInstance so nothing here allocates.
struct list_run
{
	binding_access::Data const&        binding;
	machine_access::Data const&        machine;
	shared_array<cell>&                 next;
	shared_array<cell> const&           state;     // what a State source reads: next, or current for exit
	shared_array<cell> const&           left;      // what a Left source reads (a bridge): the state the step began from
	shared_array<cell>&                 inputs;
	shared_array<uint8_t>&              inputRead;
	shared_array<cell> const&           previous;   // per machine input, for edges
	std::span<clause_answer>           answers;   // this list's
	shared_array<uint64_t>&             reported;
	shared_array<cell>&                 keys;
	shared_array<cell>&                 given;
	shared_array<cell>&                 givenBefore;
	shared_array<float>&                axes;
	uint64_t                           id;
	void const*                        self;
	uint64_t                           seed;
	size_t                             list;
};

cell CellAt(TableVersion const& version, uint32_t row, uint32_t column)
{
	table_rows const& rows = version_access::Rows(version);
	return rows.cells[size_t(row) * rows.valueCount + rows.slot[column]];
}

// The value a clause's answer gives one of its value columns: an or clause's
// only answer is its OR, every other clause's is its row's cell.
cell AnswerValue(prepared_clause const& clause, clause_answer const& answer, uint32_t column)
{
	if (version_access::Def(*clause.version).pick == pick_policy::Or)
	{
		return cell::Integer(answer.bits);
	}
	return CellAt(*clause.version, answer.row, column);
}

// The report-once memory: whether failure bit has been reported by this
// instance, marking it if not. Only the first occurrence reaches the host, so
// only it builds an error.
bool FirstReport(shared_array<uint64_t>& reported, size_t bit)
{
	uint64_t&      word = reported[bit / 64];
	uint64_t const mask = uint64_t(1) << (bit % 64);
	if ((word & mask) != 0)
	{
		return false;
	}
	word |= mask;
	return true;
}

// Reads input i with its getter, records whether it answered, and reports a
// failure once per instance. The one place a getter is called, so a step's
// eager read and a lazy input's first use report alike.
bool ReadInput(binding_access::Data const& binding, detail::machine_def const& def, shared_array<cell>& inputs,
	shared_array<uint8_t>& read, shared_array<uint64_t>& reported, uint64_t id, void const* self, size_t i)
{
	input_getter const& g = binding.getters[i];
	ErrorContext        error;
	bool const          inScope = InScope(g, self);
	inputs[i]           = inScope ? g.read(g.data, self, &error) : cell::Integer(0);
	bool const answered = inScope && error.empty();
	read[i]             = answered ? kInputRead : kInputFailed;
	if (inScope && !answered && FirstReport(reported, i) && binding.report)
	{
		binding.report(id, kNoTable, kNoRow, std::move(error).with("machine '", def.name, "' input '", def.inputs[i].name, "'"));
	}
	return answered;
}

// Reads one source into out; false when it has no value this step (an input
// whose getter failed, or an earlier clause that did not answer).
bool ReadSource(list_run const& run, resolved_source const& from, cell& out)
{
	switch (from.kind)
	{
	case source_kind::State:
		out = run.state[from.index];
		break;
	case source_kind::Left:
		out = run.left[from.index];
		break;
	case source_kind::Input:
		// An eager input is already read; a lazy one is read the first time a clause
		// whose run needs it reaches it, and then answers from its state like any other.
		if (run.inputRead[from.index] != kInputRead
			&& !(run.inputRead[from.index] == kInputUnread
				&& ReadInput(run.binding, run.machine.def, run.inputs, run.inputRead, run.reported, run.id, run.self,
					from.index)))
		{
			return false;
		}
		out = run.inputs[from.index];
		if (from.intToReal)
		{
			// A band compares in float (ClampedInput), which holds every integer up to
			// 2^24: a count past that would land in a band it is not in, so it has no
			// value rather than a rounded one. Compared without abs, which overflows
			// at INT64_MIN.
			constexpr int64_t kExactInFloat = int64_t(1) << 24;
			int64_t const     whole         = run.inputs[from.index].i;
			if (whole > kExactInFloat || whole < -kExactInFloat)
			{
				if (FirstReport(run.reported, from.index) && run.binding.report)
				{
					run.binding.report(run.id, kNoTable, kNoRow, ErrorContext(ErrorCode::InvalidArgument, "machine '", run.machine.def.name, "' input '",
						run.machine.def.inputs[from.index].name, "' is ", whole,
						", which a band cannot compare exactly; a band compares in float, exact for |v| <= 16777216"));
				}
				return false;
			}
			out = cell::Real(double(whole));
		}
		break;
	case source_kind::Clause:
	{
		clause_answer const& earlier = run.answers[from.index];
		if (earlier.outcome != clause_outcome::Answered)
		{
			return false;
		}
		// The coalesced answer (Part 4): the override's row where it hit.
		if (from.overrideColumn != UINT32_MAX && run.answers[from.index + 1].outcome == clause_outcome::Answered)
		{
			out = AnswerValue(run.machine.lists[run.list][from.index + 1], run.answers[from.index + 1],
				from.overrideColumn);
			break;
		}
		out = AnswerValue(run.machine.lists[run.list][from.index], earlier, from.column);
		break;
	}
	case source_kind::Literal:
		out = from.literal;
		break;
	}
	return true;
}

// Reads sources into out; false when one has no value this step. With defer, a
// lazy input is left for the run the keys find (a read one answers from its
// state then, a failed one holds only a run that needs it): its bit
// is set in *defer and out[s] is untouched, until the clause reads it or not
// (only sources below 64 are deferred).
bool ReadSources(list_run const& run, std::span<resolved_source const> sources, shared_array<cell>& out,
	uint64_t* defer = nullptr)
{
	for (size_t s = 0; s < sources.size(); ++s)
	{
		resolved_source const& from = sources[s];
		// Read or not, failed or not: whether it holds this clause is the run's to say.
		if (defer && s < 64 && from.kind == source_kind::Input && run.binding.getters[from.index].lazy)
		{
			*defer |= uint64_t(1) << s;
			continue;
		}
		if (!ReadSource(run, from, out[s]))
		{
			return false;
		}
	}
	return true;
}

// The tuple of the clause's domain equal to keys, by binary search over its
// sorted tuples (signed int64, key 0 most significant, as Prepare sorted
// them); SIZE_MAX when the domain has none.
size_t FindTuple(prepared_clause const& clause, std::span<cell const> keys)
{
	size_t const   width = keys.size();
	int64_t const* base  = clause.tuples.begin();
	auto compare = [&](size_t t)
	{
		for (size_t k = 0; k < width; ++k)
		{
			int64_t const v = base[t * width + k];
			if (v != keys[k].i)
			{
				return v < keys[k].i ? -1 : 1;
			}
		}
		return 0;
	};
	size_t lo = 0;
	size_t hi = clause.tupleCount;
	while (lo < hi)
	{
		size_t const mid = lo + (hi - lo) / 2;
		if (compare(mid) < 0)
		{
			lo = mid + 1;
		}
		else
		{
			hi = mid;
		}
	}
	return lo < clause.tupleCount && compare(lo) == 0 ? lo : SIZE_MAX;
}

// What a best clause's laid-out pick found: Answered with its row, NoRun when
// every row tried is conditional and none holds, Failed with the row whose script
// condition could not answer.
struct laid_pick
{
	clause_outcome outcome = clause_outcome::NoRun;
	uint32_t       row     = UINT32_MAX;
};

// The first row of group g's list for the input point that holds. The point's
// cell is found per axis by binary search over the group's cuts. The cell
// lies inside every plain band of its rows; an edge row's crossing is tested
// here, from the table inputs given and their previous values, before its
// script, as a pick tests bands before scripts.
template<typename Layout>
laid_pick TryGroup(TableVersion const& version, Layout const& layout, size_t g,
	std::span<float const> point, std::span<cell const> given, std::span<cell const> before, void const* self,
	ErrorContext& error)
{
	bool const edges = version_access::Def(version).edges;
	size_t const dims = layout.dims;
	size_t       cell = 0;
	for (size_t a = 0; a < dims; ++a)
	{
		float const* begin = layout.cuts.data() + layout.cutStart[g * dims + a];
		float const* end   = layout.cuts.data() + layout.cutStart[g * dims + a + 1];
		size_t const spans = static_cast<size_t>(end - begin) - 1;
		// The clamped point lies in [first cut, last cut), so upper_bound lands
		// in 1..spans; the min is a guard that keeps a point on the last cut
		// (which the clamp should never produce) in the top span instead of
		// past the group's cells.
		size_t const at = std::min(static_cast<size_t>(std::upper_bound(begin, end, point[a]) - begin), spans) - 1;
		cell = cell * spans + at;
	}
	cell += layout.cellStart[g];
	for (uint32_t k = layout.listStart[cell]; k < layout.listStart[cell + 1]; ++k)
	{
		uint32_t const row = layout.lists[k];
		if (edges && !detail::EdgesHold(version, row, given, before))
		{
			continue;
		}
		detail::row_test test = detail::ScriptHolds(version, row, self, error);
		if (test == detail::row_test::Failed)
		{
			return laid_pick{clause_outcome::Failed, row};
		}
		if (test == detail::row_test::Holds)
		{
			return laid_pick{clause_outcome::Answered, row};
		}
	}
	return laid_pick{};
}

// A best clause's pick from its laid-out run: the run's flag groups ranked
// against the input flags with PickBest's own rank (detail::RankOf; a group
// matching nothing skipped; the R == 0 group last), and within a group the
// cell's list in row order. Groups of one run have distinct flags, so the
// rank alone orders them. An unranked table has one group, flags 0, so it is
// the last-tried group and nothing else.
laid_pick PickLaid(prepared_clause const& clause, size_t tuple, std::span<cell const> given,
	std::span<cell const> before, shared_array<float>& axes, void const* self, ErrorContext& error)
{
	TableVersion const&        version = *clause.version;
	table_def const&           def     = version_access::Def(version);
	detail::frozen_layout const& layout = clause.runs.layout;
	detail::run_span const     run     = clause.runs.runs[tuple];
	for (size_t a = 0; a < layout.dims; ++a)
	{
		uint32_t const in = clause.axisInputs[a];
		axes[a]           = detail::ClampedInput(def.inputs[in], given[in].d);
	}
	std::span<float const> const point(axes.data(), layout.dims);
	uint32_t const F = clause.rankingInput == UINT32_MAX ? 0u : static_cast<uint32_t>(given[clause.rankingInput].i);

	std::optional<detail::flag_rank> below;
	while (true)
	{
		auto const best = detail::BestBelow(run.first, size_t(run.first) + run.count, below,
			[&](size_t g) -> std::optional<detail::flag_rank>
			{
				uint32_t const R = layout.groupFlags[g];
				if (!detail::Ranked(R, F))
				{
					return std::nullopt;   // the default group, or one matching nothing in the input
				}
				return detail::RankOf(R, F);
			});
		if (best.index == SIZE_MAX)
		{
			break;
		}
		laid_pick const picked = TryGroup(version, layout, best.index, point, given, before, self, error);
		if (picked.outcome != clause_outcome::NoRun)
		{
			return picked;
		}
		below = best.rank;
	}
	size_t const fallback = detail::FindGroup(layout, run, 0);
	if (fallback == SIZE_MAX)
	{
		return laid_pick{};
	}
	return TryGroup(version, layout, fallback, point, given, before, self, error);
}

// The one place a clause's hold reaches the host: once per bit, the error
// built only then, naming the clause after what failed.
template<typename Build>
void ReportHold(list_run const& run, size_t index, size_t bit, size_t row, Build const& build)
{
	if (!FirstReport(run.reported, bit) || !run.binding.report)
	{
		return;
	}
	resolved_clause const& rc    = run.machine.def.lists[run.list][index];
	std::string_view const table = version_access::Def(*run.machine.lists[run.list][index].version).name;
	run.binding.report(run.id, rc.table, row,
		build().with(detail::ClausePlace(run.machine.def.name, run.list, index, table)));
}

std::string KeyText(std::span<cell const> keys)
{
	std::string text;
	for (cell const& k : keys)
	{
		text = cc(text, text.empty() ? "" : ", ", k.i);
	}
	return text;
}

// The report of a row whose script condition could not answer: the host's
// error from the step's one asking, naming the table and row. Built only the
// first time the row is reported.
ErrorContext ConditionError(TableVersion const& version, size_t row, ErrorContext&& error)
{
	return std::move(error).with("table '", version_access::Def(version).name, "' row ", row);
}

// Runs one clause: its sources, its run, its pick, then its sets into next.
// A clause that cannot answer writes nothing, says why in its answer, and
// reports it once (a source held by an earlier hold or a failed getter was
// reported where that hold began). level is the retry count its run was found
// at (0 for the keys as read); an override's hit counts only at a level no
// higher than baseLevel, the one the clause it overrides answered at.
clause_answer RunClause(list_run const& run, size_t index, uint32_t& level, uint32_t baseLevel)
{
	resolved_clause const& rc = run.machine.def.lists[run.list][index];
	prepared_clause const& pc = run.machine.lists[run.list][index];
	TableVersion const&    version = *pc.version;
	table_def const&       def     = version_access::Def(version);
	std::span<cell const>  keys(run.keys.data(), rc.keys.size());
	std::span<cell const>  given(run.given.data(), rc.inputs.size());
	size_t const           bits = run.binding.reportStart[run.list][index];
	// A scripted row's report bit, past the no-run and table-input bits.
	auto rowBit = [&](size_t row)
	{
		uint32_t const rank = run.binding.rowRank[run.list][run.binding.rankStart[run.list][index] + row];
		assert(rank != UINT32_MAX && "only a scripted row fails to answer");
		return bits + 1 + rc.inputs.size() + rank;
	};
	// The host's error, from the one asking of the failing row's condition.
	ErrorContext           error;

	clause_answer answer;
	// A lazy input waits for the run the keys find, which may not need it
	// (prepared_clause::runNeeds). Until then, and after when the run does not
	// need it, it is NaN: no value read, as a trace shows it.
	uint64_t deferred = 0;
	if (!ReadSources(run, rc.keys, run.keys)
		|| !ReadSources(run, rc.inputs, run.given, pc.runNeeds.empty() ? nullptr : &deferred))
	{
		answer.outcome = clause_outcome::SourceHeld;
		return answer;
	}
	for (uint64_t b = deferred; b != 0; b &= b - 1)
	{
		run.given[std::countr_zero(b)] = cell::Real(std::numeric_limits<double>::quiet_NaN());
	}
	// Inputs before the run, as a pick checks its query before finding its run;
	// a deferred one is checked if and when the run reads it.
	detail::bad_input bad;
	for (uint32_t i = 0; i < def.inputs.size() && bad.index == UINT32_MAX; ++i)
	{
		if (i >= 64 || ((deferred >> i) & 1) == 0)
		{
			bad = detail::BadInputAt(def, given, i);
		}
	}
	if (bad.index != UINT32_MAX)
	{
		answer.outcome = clause_outcome::Failed;
		answer.input   = bad.index;
		ReportHold(run, index, bits + 1 + bad.index, kNoRow, [&]() { return detail::BadInputError(def, bad, given); });
		return answer;
	}
	// What each edge crosses from: its machine input's previous value (an edge
	// reads only a getter's input). Other table inputs keep this step's value,
	// which no edge reads.
	std::span<cell const> before;
	if (def.edges)
	{
		std::copy(given.begin(), given.end(), run.givenBefore.begin());
		for (column_def const& col : def.columns)
		{
			if (col.edge)
			{
				run.givenBefore[col.input] = run.previous[rc.inputs[col.input].index];
			}
		}
		before = std::span<cell const>(run.givenBefore.data(), rc.inputs.size());
	}
	// Keys with no run fall through to blanks in the fall-through keys, in
	// the order they give way: key order, as every lookup of the table, except
	// an override's, whose own keys go first and then its base's. The retries
	// write run.keys itself and put the values read back, so a report and
	// provenance name the keys as they came.
	uint32_t blanked = 0;
	size_t   tuple   = detail::FindFallingThrough(keys, std::span<cell>(run.keys.data(), rc.keys.size()),
		rc.fallThrough, [&](std::span<cell const> k) { return FindTuple(pc, k); }, [](size_t t) { return t == SIZE_MAX; },
		&blanked);
	level = blanked;
	// An override's run found less specifically than its base's (more of the
	// base's fall-through keys blanked) loses to the base's.
	if (tuple != SIZE_MAX && rc.overrides != UINT32_MAX && (blanked >> rc.ownFallThrough) > baseLevel)
	{
		tuple   = SIZE_MAX;
		blanked = 0;
	}
	answer.fellThrough = blanked != 0;
	// An override's table need not be total: no run is NULL, and the clause it
	// overrides answers alone. Nor need a bridge's: no run is no bridge, and the
	// column's exit and entry give its transition.
	if (tuple == SIZE_MAX && (rc.overrides != UINT32_MAX || rc.bridges != UINT32_MAX))
	{
		answer.outcome = clause_outcome::Missed;
		return answer;
	}
	if (tuple == SIZE_MAX)
	{
		answer.outcome = clause_outcome::NoRun;
		ReportHold(run, index, bits, kNoRow, [&]()
		{
			// Reached by a host's input value no run of the table covers, which the
			// proof (over the key's declared domain) cannot rule out.
			return ErrorContext(ErrorCode::NotFound, "table '", def.name, "' key (", KeyText(keys),
				") has no run; the value is outside the domain Prepare proved the clause over");
		});
		return answer;
	}
	uint64_t const wanted = deferred == 0 ? 0 : deferred & pc.runNeeds[tuple];
	for (uint64_t toRead = wanted; toRead != 0; toRead &= toRead - 1)
	{
		uint32_t const s = static_cast<uint32_t>(std::countr_zero(toRead));
		if (!ReadSource(run, rc.inputs[s], run.given[s]))
		{
			answer.outcome = clause_outcome::SourceHeld;
			return answer;
		}
		// A non-edge input's before is this step's value, as an eager one's; an
		// edge's stays the previous value it crosses from.
		if (def.edges && std::none_of(def.columns.begin(), def.columns.end(),
				[s](column_def const& col) { return col.edge && col.input == s; }))
		{
			run.givenBefore[s] = run.given[s];
		}
		detail::bad_input const late = detail::BadInputAt(def, given, s);
		if (late.index != UINT32_MAX)
		{
			answer.outcome = clause_outcome::Failed;
			answer.input   = late.index;
			ReportHold(run, index, bits + 1 + late.index, kNoRow, [&]() { return detail::BadInputError(def, late, given); });
			return answer;
		}
	}

	// The pick reads every input; one the run leaves unread holds its range's low
	// end, which every row of the run takes (a blank band is the whole range),
	// and is NaN again after, whatever the pick answered.
	struct unread_for_pick
	{
		list_run const&  run;
		table_def const& def;
		uint64_t         mask;
		unread_for_pick(list_run const& r, table_def const& d, uint64_t m) : run(r), def(d), mask(m)
		{
			for (uint64_t b = mask; b != 0; b &= b - 1)
			{
				uint32_t const s = static_cast<uint32_t>(std::countr_zero(b));
				run.given[s]     = cell::Real(def.inputs[s].lo);
			}
		}
		~unread_for_pick()
		{
			for (uint64_t b = mask; b != 0; b &= b - 1)
			{
				run.given[std::countr_zero(b)] = cell::Real(std::numeric_limits<double>::quiet_NaN());
			}
		}
	} const unread(run, def, deferred & ~wanted);

	switch (def.pick)
	{
	case pick_policy::Best:
	{
		laid_pick const picked = PickLaid(pc, tuple, given, before, run.axes, run.self, error);
		if (picked.outcome == clause_outcome::Failed)
		{
			answer.outcome = clause_outcome::Failed;
			answer.row     = picked.row;
			ReportHold(run, index, rowBit(picked.row), picked.row,
				[&]() { return ConditionError(version, picked.row, std::move(error)); });
			return answer;
		}
		// Prepare's totality proof (CheckBest, run by ProveClause over the very
		// version this clause holds) makes every cell of a run's default group
		// end in a row with no script condition and no edge, which always holds;
		// a failing script is Failed above.
		assert(picked.outcome == clause_outcome::Answered);
		answer.row = picked.row;
		break;
	}
	case pick_policy::Or:
	{
		detail::row_span const rows = pc.rowRuns[tuple];
		size_t                 failed = SIZE_MAX;
		auto ored = detail::OrOfRows(version, rows.first, size_t(rows.first) + rows.count,
			pick_query{keys, given, run.self, before}, error, failed);
		if (!ored)
		{
			answer.outcome = clause_outcome::Failed;
			answer.row     = static_cast<uint32_t>(failed);
			ReportHold(run, index, rowBit(failed), failed,
				[&]() { return ConditionError(version, failed, std::move(error)); });
			return answer;
		}
		answer.bits = *ored;
		break;
	}
	case pick_policy::Weighted:
	{
		detail::row_span const rows = pc.rowRuns[tuple];
		answer.row = static_cast<uint32_t>(
			detail::DrawRow(version, rows.first, size_t(rows.first) + rows.count, run.seed, run.binding.sites[run.list][index]));
		break;
	}
	case pick_policy::None:
	case pick_policy::All:
	case pick_policy::Bridge:
		// ResolveClause refuses a clause on a table with these picks, and only
		// resolved clauses are proved and run.
		assert(false);
		break;
	}

	answer.outcome = clause_outcome::Answered;
	// An overridden clause's sets wait for its override, which keys on the
	// state as this clause read it (see WriteOverridden).
	if (rc.overriddenBy == UINT32_MAX)
	{
		for (auto const& [column, state] : rc.sets)
		{
			run.next[state] = AnswerValue(pc, answer, column);
		}
	}
	return answer;
}

// The coalesce (Part 4), once the override over has run or been skipped: the
// overridden clause base, when it answered, writes each of its sets the
// override did not just write. The override read state from next before
// base's writes, as base did, so both clauses key on the same state.
void WriteOverridden(list_run const& run, size_t base, size_t over)
{
	clause_answer const& answer = run.answers[base];
	if (answer.outcome != clause_outcome::Answered)
	{
		return;
	}
	resolved_clause const& baseClause = run.machine.def.lists[run.list][base];
	resolved_clause const& overClause = run.machine.def.lists[run.list][over];
	bool const             hit        = run.answers[over].outcome == clause_outcome::Answered;
	for (auto const& [column, state] : baseClause.sets)
	{
		bool replaced = false;
		for (auto const& written : overClause.sets)
		{
			replaced = replaced || (hit && written.second == state);
		}
		if (!replaced)
		{
			run.next[state] = AnswerValue(run.machine.lists[run.list][base], answer, column);
		}
	}
}

list_run RunOver(instance& subject, size_t list, shared_array<cell> const& state, shared_array<cell> const& left,
	void const* self, uint64_t seed)
{
	binding_access::Data const& binding = binding_access::Of(*instance_access::BindingOf(subject));
	shared_array<clause_answer>& answers = instance_access::Answers(subject);
	std::span<clause_answer> const own(answers.data() + binding.answerStart[list],
		binding.answerStart[list + 1] - binding.answerStart[list]);
	return list_run{binding, machine_access::Of(*binding.machine), instance_access::Next(subject), state, left,
		instance_access::Inputs(subject), instance_access::InputRead(subject), instance_access::Previous(subject), own,
		instance_access::Reported(subject), instance_access::Keys(subject), instance_access::Given(subject),
		instance_access::GivenBefore(subject), instance_access::Axes(subject),
		subject.id(), self, seed, list};
}

#if TABULAR_PROVENANCE
// Writes what clause index of run read and answered into the next slot of the
// ring, overwriting the oldest once it is full. Reads the scratch buffers the
// clause left: its keys (as read, also where one fell through to the blank
// run), its inputs and, with edges, their previous values. Copies into the ring sized at creation, so it allocates nothing.
void Record(instance& subject, list_run const& run, size_t index, clause_answer const& answer)
{
	resolved_clause const& rc  = run.machine.def.lists[run.list][index];
	table_def const&       def = version_access::Def(*run.machine.lists[run.list][index].version);
	shared_array<provenance_entry>& ring = instance_access::Ring(subject);
	size_t& next = instance_access::RingNext(subject);
	provenance_entry& entry = ring[next];
	next = (next + 1) % ring.size();
	instance_access::RingCount(subject) = std::min(instance_access::RingCount(subject) + 1, size_t(ring.size()));

	entry        = provenance_entry{};
	entry.pass   = instance_access::Pass(subject);
	entry.run    = instance_access::Run(subject);
	entry.list   = static_cast<trigger>(run.list);
	entry.clause = static_cast<uint32_t>(index);
	entry.table  = rc.table;
	entry.answer = answer;
	if (answer.outcome == clause_outcome::SourceHeld)
	{
		return;
	}
	size_t stored = 0;
	auto keep = [&](cell value)
	{
		if (stored < kProvenanceValues)
		{
			entry.values[stored] = value;
		}
		++stored;
	};
	entry.fellThrough = answer.fellThrough;
	for (size_t k = 0; k < rc.keys.size(); ++k)
	{
		keep(run.keys[k]);
	}
	for (size_t g = 0; g < rc.inputs.size(); ++g)
	{
		keep(run.given[g]);
	}
	entry.keyCount   = static_cast<uint8_t>(rc.keys.size());
	entry.inputCount = static_cast<uint8_t>(rc.inputs.size());
	// A clause refused on an input stopped before taking previous values.
	if (def.edges && answer.input == UINT32_MAX)
	{
		for (size_t g = 0; g < rc.inputs.size(); ++g)
		{
			keep(run.givenBefore[g]);
		}
		entry.previousCount = static_cast<uint8_t>(rc.inputs.size());
	}
}
#endif

// Whether a bridge clause hit on column this step: the column's transition is the
// bridge's, so its exit and entry clauses do not run.
bool Bridged(instance& subject, uint32_t column)
{
	binding_access::Data const&        binding = binding_access::Of(*instance_access::BindingOf(subject));
	immutable_array<resolved_clause> const& bridges = machine_access::Of(*binding.machine).def.lists[size_t(trigger::Bridge)];
	clause_answer const* const answers = instance_access::Answers(subject).data() + binding.answerStart[size_t(trigger::Bridge)];
	for (size_t i = 0; i < bridges.size(); ++i)
	{
		if (bridges[i].bridges == column && answers[i].outcome == clause_outcome::Answered)
		{
			return true;
		}
	}
	return false;
}

// Runs a list in order; each clause sees what the ones before it wrote. state
// is the vector its State sources read. With left (a step's bridge, exit and
// entry: the state being left), a bridge clause runs only when its column
// differs between left and next, and an entry or exit clause only when one of
// the hash columns it is entered on differs and no bridge hit on it; each
// answers NotRun otherwise (Part 4: transitions run per column).
void RunList(instance& subject, trigger list, shared_array<cell> const& state, void const* self, uint64_t seed,
	shared_array<cell> const* left = nullptr)
{
	list_run const run = RunOver(subject, size_t(list), state, left ? *left : state, self, seed);
	// The level the clause before answered at, which its override is bounded by.
	uint32_t baseLevel = 0;
	for (size_t i = 0; i < run.answers.size(); ++i)
	{
		resolved_clause const& rc = run.machine.def.lists[run.list][i];
		bool runs = true;
		if (left && list == trigger::Bridge)
		{
			runs = (*left)[rc.bridges].i != run.next[rc.bridges].i;
		}
		else if (left)
		{
			bool changed = false;
			for (uint32_t column : rc.enteredOn)
			{
				changed = changed || ((*left)[column].i != run.next[column].i && !Bridged(subject, column));
			}
			runs = changed;
		}
		// An override joins onto its clause's answer: with none (a hold) there
		// is nothing to coalesce, and the hold stands.
		if (rc.overrides != UINT32_MAX && run.answers[rc.overrides].outcome != clause_outcome::Answered)
		{
			runs = false;
		}
		if (runs)
		{
			uint32_t level = 0;
			run.answers[i] = RunClause(run, i, level, baseLevel);
			baseLevel      = level;
#if TABULAR_PROVENANCE
			Record(subject, run, i, run.answers[i]);
#endif
		}
		else
		{
			run.answers[i] = clause_answer{};
		}
		if (rc.overrides != UINT32_MAX)
		{
			WriteOverridden(run, rc.overrides, i);
		}
	}
}

void MarkNotRun(instance& subject, trigger list)
{
	binding_access::Data const& binding = binding_access::Of(*instance_access::BindingOf(subject));
	shared_array<clause_answer>& answers = instance_access::Answers(subject);
	std::fill(answers.begin() + binding.answerStart[size_t(list)], answers.begin() + binding.answerStart[size_t(list) + 1],
		clause_answer{});
}

// Every eager input once per step, so every clause of the step reads one value
// of it, from its getter. A lazy input is left kUnread for the clause that
// first uses it. A getter that fails is reported once; the clauses reading it
// then hold without reporting again.
void ReadInputs(instance& subject, void const* self)
{
	binding_access::Data const&  binding = binding_access::Of(*instance_access::BindingOf(subject));
	detail::machine_def const&   def     = machine_access::Of(*binding.machine).def;
	shared_array<cell>&    inputs  = instance_access::Inputs(subject);
	shared_array<uint8_t>& read    = instance_access::InputRead(subject);
	for (size_t i = 0; i < binding.getters.size(); ++i)
	{
		if (binding.getters[i].lazy)
		{
			read[i] = kInputUnread;
			continue;
		}
		ReadInput(binding, def, inputs, read, instance_access::Reported(subject), subject.id(), self, i);
	}
}

// The values this step read become the previous values the next step's edges
// cross from. A getter that failed, a NaN, or a lazy input no clause reached is
// no value read: the previous value stays the last one that was, so a crossing
// is not lost across it.
bool IsValueRead(input_def const& in, cell value)
{
	return !(in.type == column_type::Double && std::isnan(value.d));
}

void AdvancePrevious(instance& subject)
{
	shared_array<cell> const&    inputs   = instance_access::Inputs(subject);
	shared_array<uint8_t> const& read     = instance_access::InputRead(subject);
	shared_array<cell>&          previous = instance_access::Previous(subject);
	detail::machine_def const&  def      = machine_access::Of(*binding_access::Of(subject.binding()).machine).def;
	for (size_t i = 0; i < inputs.size(); ++i)
	{
		if (read[i] == kInputRead && IsValueRead(def.inputs[i], inputs[i]))
		{
			previous[i] = inputs[i];
		}
	}
}

// A state is entered when a hash state column of next differs from current
// at the end of the step list (so A -> B -> A enters nothing): the hash
// columns are the machine's states, an int or a double is data it keeps.
bool Entered(machine_access::Data const& machine, shared_array<cell> const& current, shared_array<cell> const& next)
{
	for (size_t s = 0; s < machine.def.state.size(); ++s)
	{
		if (machine.def.state[s].type == column_type::Hash && current[s].i != next[s].i)
		{
			return true;
		}
	}
	return false;
}

// Whether a step clause's command stays unreturned: a hash column the clause
// sets changed this step (a step clause's command is for staying, owner
// 2026-11-20), so the column's transition tables give the step's list. An
// override's emit stands in for its base's, so the pair's columns are the base's,
// which include the override's. Called after the swap: current is the state
// entered, next the state the step began from.
bool MovedAColumnItSets(instance& subject, immutable_array<resolved_clause> const& clauses, size_t i)
{
	machine_access::Data const& machine = machine_access::Of(*binding_access::Of(subject.binding()).machine);
	shared_array<cell> const&   now     = instance_access::Current(subject);
	shared_array<cell> const&   before  = instance_access::Next(subject);
	resolved_clause const&      owner   = clauses[clauses[i].overrides != UINT32_MAX ? clauses[i].overrides : i];
	for (auto const& [column, state] : owner.sets)
	{
		if (machine.def.state[state].type == column_type::Hash && now[state].i != before[state].i)
		{
			return true;
		}
	}
	return false;
}

// Adds to the run's results the command of each clause of list that answered
// and emits, in clause order: a view into the version the binding holds, so
// nothing is copied, into room SizeFor made. A step's own list (staying) leaves
// out a clause whose set column moved.
void Emit(instance& subject, trigger list, bool staying = false)
{
	binding_access::Data const& binding = binding_access::Of(*instance_access::BindingOf(subject));
	shared_array<emitted>&       results = instance_access::Emitted(subject);
	size_t&                     count   = instance_access::EmittedCount(subject);
	machine_access::Data const&       machine = machine_access::Of(*binding.machine);
	shared_array<clause_answer> const& answers = instance_access::Answers(subject);
	immutable_array<resolved_clause> const& clauses = machine.def.lists[size_t(list)];
	for (size_t i = 0; i < clauses.size(); ++i)
	{
		clause_answer const& answer = answers[binding.answerStart[size_t(list)] + i];
		if (clauses[i].emit == UINT32_MAX || answer.outcome != clause_outcome::Answered)
		{
			continue;
		}
		// An override that hit and emits replaces this clause's command.
		uint32_t const by = clauses[i].overriddenBy;
		if (by != UINT32_MAX && clauses[by].emit != UINT32_MAX
			&& answers[binding.answerStart[size_t(list)] + by].outcome == clause_outcome::Answered)
		{
			continue;
		}
		if (staying && MovedAColumnItSets(subject, clauses, i))
		{
			continue;
		}
		table_rows const& rows = version_access::Rows(*machine.lists[size_t(list)][i].version);
		std::string const& command = rows.commands[size_t(answer.row) * rows.commandCount + rows.slot[clauses[i].emit]];
		assert(count < results.size() && "more clauses emitted than Bind counted");
		results[count++] = emitted{list, clauses[i].table, clauses[i].emit, size_t(answer.row), command, uint32_t(i)};
	}
}

// A run's results start empty. The binding a rebind left is let go here, at
// the next run, since its exit's commands were views into its versions. Only a
// step that ends settled is a no-op to repeat, so every run starts unsettled.
void BeginResults(instance& subject)
{
	instance_access::EmittedCount(subject) = 0;
	instance_access::Left(subject)         = nullptr;
	instance_access::Settled(subject)      = false;
}

// Every buffer a step uses, sized for binding, so a step allocates nothing;
// the report-once memory cleared and every clause NotRun. The state vectors are
// the caller's: creation fills them with initial values, a rebind migrates.
void SizeFor(instance& subject, binding_access::Data const& data)
{
	instance_access::Inputs(subject)      = shared_array<cell>(data.getters.size(), cell::Integer(0));
	instance_access::InputRead(subject)   = shared_array<uint8_t>(data.getters.size());
	instance_access::Answers(subject)     = shared_array<clause_answer>(data.answerStart[kTriggerCount], clause_answer{});
	instance_access::Reported(subject)    = shared_array<uint64_t>((data.reportBits + 63) / 64);
	instance_access::Keys(subject)        = shared_array<cell>(data.maxKeys, cell::Integer(0));
	// Scratch between runs too: SkipIfRepeats stages a machine input per getter here.
	instance_access::Given(subject)       = shared_array<cell>(
		data.repeatable ? std::max(data.maxInputs, size_t(data.getters.size())) : data.maxInputs, cell::Integer(0));
	instance_access::GivenBefore(subject) = shared_array<cell>(data.maxInputs, cell::Integer(0));
	instance_access::Previous(subject)    = shared_array<cell>(data.getters.size(), cell::Real(std::numeric_limits<double>::quiet_NaN()));
	instance_access::Axes(subject)        = shared_array<float>(data.maxAxes, 0.f);
	// Results already returned by this run (a rebind's exit) are kept, in a new
	// array sized for the new binding.
	shared_array<emitted>& results = instance_access::Emitted(subject);
	shared_array<emitted>  resized(instance_access::EmittedCount(subject) + data.emitters);
	std::copy(results.begin(), results.begin() + instance_access::EmittedCount(subject), resized.begin());
	results = std::move(resized);
}

// Reads every eager input once (a lazy one is read only when a clause reaches it) and
// makes the values read the previous ones, so the lists run next cross no edge, as at creation. An
// input whose read failed, or a NaN, has no previous value.
void ReadStill(instance& subject, void const* self)
{
	ReadInputs(subject, self);
	shared_array<cell>& previous = instance_access::Previous(subject);
	std::fill(previous.begin(), previous.end(), cell::Real(std::numeric_limits<double>::quiet_NaN()));
	AdvancePrevious(subject);
}

// The old column whose value a new state column keeps: the old column of its
// name, while that has the same type and, for a hash, its value is still a
// member; SIZE_MAX when it takes its initial value instead. Converting an int to
// a double, or the reverse, would be arithmetic the machine never wrote, so a
// type change resets.
size_t MigratedFrom(detail::state_column const& to, std::span<detail::state_column const> from, std::span<cell const> values)
{
	for (size_t s = 0; s < from.size(); ++s)
	{
		if (from[s].name != to.name)
		{
			continue;
		}
		if (from[s].type != to.type)
		{
			return SIZE_MAX;
		}
		if (to.type == column_type::Hash && !std::binary_search(to.members.begin(), to.members.end(), values[s].i))
		{
			return SIZE_MAX;
		}
		return s;
	}
	return SIZE_MAX;
}

// Leaves the current state for good, as a rebind's first half and Close do:
// every eager input read once, crossing no edge, the exit list run against current
// (the state being left) writing next, which becomes current, and its
// commands added to the run's results.
void Leave(instance& subject, void const* self, uint64_t seed)
{
	shared_array<cell>& current = instance_access::Current(subject);
	shared_array<cell>& next    = instance_access::Next(subject);
	ReadStill(subject, self);
	std::copy(current.begin(), current.end(), next.begin());
	RunList(subject, trigger::Exit, current, self, seed);
	current.swap(next);
	Emit(subject, trigger::Exit);
}

// The previous value the old input of the new input's name and type had
// (raw: a changed range is the clamp's business where it is used); none for an
// input the old machine did not have, or a double it never read a value for
// (NaN). Only a double's previous value is ever read, since an edge reads
// only a band's input.
std::optional<cell> CarriedPrevious(detail::machine_def const& to, size_t input, detail::machine_def const& from, std::span<cell const> previous)
{
	input_def const& wanted = to.inputs[input];
	for (size_t i = 0; i < from.inputs.size(); ++i)
	{
		if (from.inputs[i].name != wanted.name || from.inputs[i].type != wanted.type)
		{
			continue;
		}
		if (wanted.type == column_type::Double && std::isnan(previous[i].d))
		{
			return std::nullopt;
		}
		return previous[i];
	}
	return std::nullopt;
}

// Whether two reads of input land alike in every band it feeds. A step compares
// floats, so the cell is the float's: a double just under an edge rounds onto it.
// Not ClampedInput's value, since one input may feed tables of different ranges:
// a clamp is monotone, so two values between the same band edges clamp between
// them too, and the unclamped cell is at least as fine as every table's. NaN
// lies in no band and is refused by a range, so it is a cell of its own.
bool SameCell(detail::repeat_plan const& plan, detail::input_watch const& watch, cell before, cell now)
{
	if (watch.exact)
	{
		return before.i == now.i;
	}
	if (std::isnan(before.d) || std::isnan(now.d))
	{
		return std::isnan(before.d) && std::isnan(now.d);
	}
	float const* const first = plan.edges.begin() + watch.first;
	float const* const last  = first + watch.count;
	return std::upper_bound(first, last, static_cast<float>(before.d))
		== std::upper_bound(first, last, static_cast<float>(now.d));
}

}

instance::instance(instance&&) noexcept            = default;
instance& instance::operator=(instance&&) noexcept = default;
instance::~instance()                              = default;

Binding const& instance::binding() const
{
	assert(_binding && "a moved-from instance is used: caller misuse");
	return *_binding;
}

std::span<emitted const> instance::Emitted() const
{
	assert(_binding && "a moved-from instance is used: caller misuse");
	return std::span<emitted const>(_emitted.data(), _emittedCount.n);
}

#if TABULAR_PROVENANCE
provenance_view instance::Provenance() const
{
	assert(_binding && "a moved-from instance is used: caller misuse");
	size_t const first = _provenance.empty() ? 0 : (_provenanceNext + _provenance.size() - _provenanceCount) % _provenance.size();
	return provenance_view(std::span<provenance_entry const>(_provenance.data(), _provenance.size()), first, _provenanceCount);
}
#endif

clause_answer instance::Answer(trigger list, size_t clause) const
{
	assert(_binding && "a moved-from instance is used: caller misuse");
	binding_access::Data const& binding = binding_access::Of(*_binding);
	return _answers[binding.answerStart[size_t(list)] + clause];
}

instance CreateInstance(Binding const& binding, uint64_t id, uint64_t seed, void const* self)
{
	binding_access::Data const& data    = binding_access::Of(binding);
	machine_access::Data const& machine = machine_access::Of(*data.machine);
	instance                    out     = instance_access::Make();
	instance_access::BindingOf(out)     = CountedWrap(&binding);
	instance_access::Id(out)            = id;
	shared_array<cell>& current         = instance_access::Current(out);
	current                             = shared_array<cell>(machine.def.state.size());
	for (uint32_t s = 0; s < machine.def.state.size(); ++s)
	{
		current[s] = machine.def.state[s].initial;
	}
	instance_access::Next(out) = current.clone();
	SizeFor(out, data);
#if TABULAR_PROVENANCE
	// Sized here only, so a rebind keeps the history it would otherwise lose.
	instance_access::Ring(out) = shared_array<provenance_entry>(kProvenanceDepth, provenance_entry{});
#endif

	// Creation enters the initial state; nothing is left, so no exit runs. The
	// values read are their own previous values, so creation crosses no edge.
	ReadStill(out, self);
	shared_array<cell> const& next = instance_access::Next(out);
	RunList(out, trigger::Create, next, self, seed);
	RunList(out, trigger::Entry, next, self, seed);
	// A lazy input these lists reached is a value read, as an eager one is.
	AdvancePrevious(out);
	instance_access::Current(out).swap(instance_access::Next(out));
	Emit(out, trigger::Create);
	Emit(out, trigger::Entry);
	return out;
}

std::span<emitted const> Step(instance& subject, void const* self, uint64_t seed)
{
	// A moved-from instance has no binding, and stepping one is caller misuse.
	assert(instance_access::BindingOf(subject) && "a moved-from instance is stepped: caller misuse");
	machine_access::Data const& machine = machine_access::Of(*binding_access::Of(subject.binding()).machine);
	shared_array<cell>&          current = instance_access::Current(subject);
	shared_array<cell>&          next    = instance_access::Next(subject);
	BeginResults(subject);
#if TABULAR_PROVENANCE
	++instance_access::Pass(subject);
	instance_access::Run(subject) = provenance_run::Step;
#endif
	ReadInputs(subject, self);
	// Unwritten columns hold because next starts as current.
	std::copy(current.begin(), current.end(), next.begin());
	RunList(subject, trigger::Step, next, self, seed);
	// Bridge, exit and entry run on one test. A bridge reads both the state left
	// (left.<col>, current) and the state entered (state.<col>, next), and runs
	// first, so a column it hit is left out of exit and entry. Exit reads the
	// state being left (current), entry the state entered (next), and entry's
	// writes land last.
	if (Entered(machine, current, next))
	{
		RunList(subject, trigger::Bridge, next, self, seed, &current);
		RunList(subject, trigger::Exit, current, self, seed, &current);
		RunList(subject, trigger::Entry, next, self, seed, &current);
	}
	else
	{
		MarkNotRun(subject, trigger::Bridge);
		MarkNotRun(subject, trigger::Exit);
		MarkNotRun(subject, trigger::Entry);
	}
	// Whatever the clauses did with them: the inputs were read.
	AdvancePrevious(subject);
	// Swapping two handles trades their buffers, so nothing is allocated.
	current.swap(next);
	// Leaving, then the step, then entering (decision 11, ruling FW-1): one step emits one
	// list, these its pieces in order, so the exit's aborts come before the step's own
	// commands and the entry's starts. A bridge is its column's exit and entry at once,
	// and comes in the exits' place, after the exits of columns it did not bridge.
	Emit(subject, trigger::Exit);
	Emit(subject, trigger::Bridge);
	Emit(subject, trigger::Step, true);
	Emit(subject, trigger::Entry);
	instance_access::Settled(subject) = binding_access::Of(subject.binding()).repeatable && !Changed(subject);
	return subject.Emitted();
}

template<typename Seen>
bool instance_access::Repeats(instance const& subject, void const* self, Seen const& seen)
{
	assert(subject._binding && "a moved-from instance is asked: caller misuse");
	binding_access::Data const& binding = binding_access::Of(*subject._binding);
	if (!subject._settled)
	{
		return false;
	}
	// Settled is set only for a repeatable binding, and a rebind clears it, so
	// the settled step ran under this one, and Inputs and InputRead are its.
	detail::repeat_plan const& plan = machine_access::Of(*binding.machine).repeat;
	for (size_t i = 0; i < binding.getters.size(); ++i)
	{
		input_getter const& g = binding.getters[i];
		// Never reported: a failure that matters is one the last step did not
		// have, and then the step that follows reads it again and reports it.
		ErrorContext error;
		bool const   inScope  = InScope(g, self);
		cell const   now      = inScope ? g.read(g.data, self, &error) : cell::Integer(0);
		bool const   answered = inScope && error.empty();
		if (answered != (subject._inputRead[i] == kInputRead))
		{
			return false;
		}
		if (answered && !SameCell(plan, plan.inputs[i], subject._inputs[i], now))
		{
			return false;
		}
		seen(i, answered, now);
	}
	return true;
}

bool WouldRepeat(instance const& subject, void const* self)
{
	return instance_access::Repeats(subject, self, [](size_t, bool, cell) {});
}

bool SkipIfRepeats(instance& subject, void const* self)
{
	// A later input can still say no, and a getter is read only once, so what a
	// step would leave is staged until every input has been compared.
	shared_array<cell>&         staged   = instance_access::Given(subject);
	shared_array<cell> const&   previous = instance_access::Previous(subject);
	detail::machine_def const&  def      = machine_access::Of(*binding_access::Of(subject.binding()).machine).def;
	bool const repeats = instance_access::Repeats(subject, self, [&](size_t i, bool answered, cell value)
	{
		staged[i] = answered && IsValueRead(def.inputs[i], value) ? value : previous[i];
	});
	if (repeats)
	{
		// Inputs stay: they are what the next ask compares with. No edge reads
		// these in a repeatable machine; a Rebind carries them into one that has.
		std::copy(staged.begin(), staged.begin() + previous.size(), instance_access::Previous(subject).begin());
	}
	return repeats;
}

bool Changed(instance const& subject)
{
	assert(subject._binding && "a moved-from instance is asked: caller misuse");
	if (subject._emittedCount.n != 0)
	{
		return true;
	}
	// A step swaps current with next, so next holds the state the run began
	// from. Every column compared by its bits: a hash, an int and a double are
	// all state, and an unwritten column is the same bits on both sides. The two
	// are always the same size: creation clones one into the other, and Rebind
	// resizes both from one migrated array.
	assert(subject._current.size() == subject._next.size());
	for (size_t s = 0; s < subject._current.size(); ++s)
	{
		if (subject._current[s].i != subject._next[s].i)
		{
			return true;
		}
	}
	return false;
}

std::span<emitted const> Rebind(instance& subject, Binding const& binding, void const* self, uint64_t seed,
	migration const& out)
{
	assert(instance_access::BindingOf(subject) && "a moved-from instance is rebound: caller misuse");
	// Both bindings live to the end: holding fresh keeps a rebind onto the
	// binding subject already holds safe when the assignment below drops its
	// reference; old is what the exit and migration read until then.
	counted_ptr<Binding const> old(instance_access::BindingOf(subject)); // owned: the assignment below drops the subject's reference
	counted_ptr<Binding const> fresh = CountedWrap(&binding);
	detail::machine_def const&       from  = machine_access::Of(old->machine()).def;
	detail::machine_def const&       to    = machine_access::Of(fresh->machine()).def;
	shared_array<cell>&             current = instance_access::Current(subject);
	shared_array<cell>&             next    = instance_access::Next(subject);
	BeginResults(subject);
#if TABULAR_PROVENANCE
	++instance_access::Pass(subject);
	instance_access::Run(subject) = provenance_run::Rebind;
#endif

	// Leaving, under the old binding, as a step leaves a state: the abort comes
	// from the code that started what the state runs (R6). The edge history is
	// kept aside, since a reload neither crosses an edge nor spends one.
	// A copy of the values, not a second handle on the buffer SizeFor replaces.
	std::vector<cell> const history(instance_access::Previous(subject).begin(), instance_access::Previous(subject).end());
	Leave(subject, self, seed);

	// Migration by name, from the state exit left. Which columns were kept is
	// the migration's own decision, so it is reported from here, never inferred
	// from values: an exit may write an int column and still have it kept.
	assert((out.kept.empty() || out.kept.size() == to.state.size()) && "migration::kept is sized as the new state");
	assert((out.carried.empty() || out.carried.size() == from.state.size()) && "migration::carried is sized as the old state");
	std::fill(out.carried.begin(), out.carried.end(), uint8_t(0));
	shared_array<cell> migrated(to.state.size());
	for (uint32_t s = 0; s < to.state.size(); ++s)
	{
		size_t const kept = MigratedFrom(to.state[s], std::span<detail::state_column const>(from.state.begin(), from.state.size()),
			std::span<cell const>(current.begin(), current.size()));
		migrated[s] = kept == SIZE_MAX ? to.state[s].initial : current[kept];
		if (!out.kept.empty())
		{
			out.kept[s] = kept != SIZE_MAX;
		}
		if (kept != SIZE_MAX && !out.carried.empty())
		{
			out.carried[kept] = 1;
		}
	}
	std::vector<std::optional<cell>> carried;
	carried.reserve(to.inputs.size());
	for (size_t i = 0; i < to.inputs.size(); ++i)
	{
		carried.push_back(CarriedPrevious(to, i, from, history));
	}
	// Exit's commands view the old binding's versions, so it is kept until the
	// next run, when the caller is done with them.
	instance_access::Left(subject)      = std::move(old);
	instance_access::BindingOf(subject) = std::move(fresh);
	SizeFor(subject, binding_access::Of(binding));
	current = migrated.clone();
	next    = std::move(migrated);

	// Entering again, under the new binding.
	ReadStill(subject, self);
	RunList(subject, trigger::Entry, next, self, seed);
	AdvancePrevious(subject);
	current.swap(next);
	shared_array<cell>& previous = instance_access::Previous(subject);
	for (size_t i = 0; i < carried.size(); ++i)
	{
		if (carried[i])
		{
			previous[i] = *carried[i];
		}
	}
	Emit(subject, trigger::Entry);
	return subject.Emitted();
}

std::span<emitted const> Close(instance& subject, void const* self, uint64_t seed)
{
	assert(instance_access::BindingOf(subject) && "a moved-from instance is closed: caller misuse");
	BeginResults(subject);
#if TABULAR_PROVENANCE
	++instance_access::Pass(subject);
	instance_access::Run(subject) = provenance_run::Close;
#endif
	Leave(subject, self, seed);
	return subject.Emitted();
}

}
