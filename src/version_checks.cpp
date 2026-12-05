#include "version_checks.h"

#include "float_text.h"
#include "layout.h"
#include "load_entries.h"
#include "relation_internal.h"

#include "Support/strings.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>

namespace tabular::detail
{

namespace
{

// Signed int64 order over tuples of width values, key 0 most significant: the
// order Publish sorts rows by.
bool TupleLess(int64_t const* a, int64_t const* b, size_t width)
{
	return std::lexicographical_compare(a, a + width, b, b + width);
}

// Sorts count tuples of width values laid end to end, and drops repeats when
// distinct is set; returns how many are left.
size_t SortTuples(std::vector<int64_t>& tuples, size_t width, size_t count, bool distinct)
{
	std::vector<size_t> order(count);
	for (size_t t = 0; t < count; ++t)
	{
		order[t] = t;
	}
	int64_t const* base = tuples.data();
	std::sort(order.begin(), order.end(),
		[&](size_t a, size_t b) { return TupleLess(base + a * width, base + b * width, width); });
	std::vector<int64_t> sorted;
	sorted.reserve(count * width);
	size_t kept = 0;
	for (size_t t : order)
	{
		int64_t const* tuple = base + t * width;
		if (distinct && kept > 0 && std::equal(tuple, tuple + width, sorted.end() - static_cast<std::ptrdiff_t>(width)))
		{
			continue;
		}
		sorted.insert(sorted.end(), tuple, tuple + width);
		++kept;
	}
	tuples.swap(sorted);
	return kept;
}

// Calls onRun(first, last, tuple, inDomain) for every key run, and with
// first == last for every tuple of the domain no run has, in key order, which
// is row order: the keys lead the order. A run that sorts before the next
// tuple matched none of the earlier ones, so it is outside the domain.
template<typename OnRun>
void WalkDomain(table_rows const& rows, uint32_t keys, key_domains const& domains, OnRun&& onRun)
{
	size_t const n = rows.RowCount();
	auto keyAt = [&](size_t r, uint32_t k) { return rows.cells[r * rows.valueCount + rows.orderSlots[k]].i; };
	auto runEnd = [&](size_t r)
	{
		size_t e = r + 1;
		while (e < n)
		{
			bool same = true;
			for (uint32_t k = 0; k < keys && same; ++k)
			{
				same = keyAt(e, k) == keyAt(r, k);
			}
			if (!same)
			{
				break;
			}
			++e;
		}
		return e;
	};
	auto compareRun = [&](size_t r, std::span<int64_t const> tuple)
	{
		for (uint32_t k = 0; k < keys; ++k)
		{
			if (keyAt(r, k) != tuple[k])
			{
				return keyAt(r, k) < tuple[k] ? -1 : 1;
			}
		}
		return 0;
	};
	std::vector<int64_t> runKey(keys);
	size_t               r = 0;
	auto orphan = [&]()
	{
		size_t const e = runEnd(r);
		for (uint32_t k = 0; k < keys; ++k)
		{
			runKey[k] = keyAt(r, k);
		}
		onRun(r, e, std::span<int64_t const>(runKey), false);
		r = e;
	};

	for (size_t t = 0; t < domains.count; ++t)
	{
		std::span<int64_t const> const tuple(domains.tuples.data() + t * keys, keys);
		while (r < n && compareRun(r, tuple) < 0)
		{
			orphan();
		}
		size_t const e = r < n && compareRun(r, tuple) == 0 ? runEnd(r) : r;
		onRun(r, e, tuple, true);
		r = e;
	}
	while (r < n)
	{
		orphan();
	}
}

std::string TupleText(std::span<int64_t const> tuple)
{
	std::string text;
	for (int64_t v : tuple)
	{
		text = cc(text, text.empty() ? "" : ", ", v);
	}
	return text;
}

// One best table's rows, read as the layout needs them: a box per row over
// the ranged inputs its bands read, its flags and whether it is conditional.
class run_reader
{
public:
	// Each run is laid into keep when given, after the runs before it, so a
	// machine keeps them all; otherwise into a layout of the reader's own that
	// holds one run at a time.
	run_reader(table_def const& def, table_rows const& rows, kept_runs* keep) : _def(&def), _rows(&rows), _keep(keep)
	{
		LayoutAxes(def, _axes);
		for (uint32_t i : _axes)
		{
			_domain.push_back({def.inputs[i].lo, def.inputs[i].hi});
		}
	}

	std::span<interval const> Domain() const { return _domain; }
	size_t                    Dims() const { return _axes.size(); }
	bool                      Ranked() const { return _def->ranking != UINT32_MAX; }

	uint32_t FlagsOf(size_t r) const
	{
		return Ranked() ? static_cast<uint32_t>(Cells(r)[_rows->slot[_def->ranking]].i) : 0u;
	}

	// Whether a pick may fall past the row where its bands hold: it has a
	// script condition (at most one condition column, so its first), or an
	// edge, which holds only on a step that crossed into it. One predicate,
	// so the proof treats the two alike: neither closes a list, neither
	// shadows a later row.
	bool Conditional(size_t r) const
	{
		if (_rows->conditionCount != 0 && _rows->conditions[r * _rows->conditionCount]->get().function != nullptr)
		{
			return true;
		}
		return HasEdge(r);
	}

	// Whether the row holds an edge: a column marked edge whose cell is not
	// NoEdge.
	bool HasEdge(size_t r) const
	{
		if (!_def->edges)
		{
			return false;
		}
		for (uint32_t c = 0; c < _def->columns.size(); ++c)
		{
			if (EdgeBandAt(_def->columns[c], Cells(r).data(), _rows->slot[c]))
			{
				return true;
			}
		}
		return false;
	}

	// Where on axis an edge band can hold, as the current value sees it: a
	// crossing into [lo, hi) from below ends at lo or above, possible when some
	// clamped value lies below lo; one from above ends below hi, possible when
	// some lies at hi or above. Clamped values fill [L, H), so the box is the
	// union of [lo, H) and [L, hi) over the directions possible, and empty when
	// the band leaves no value outside it. On a cyclic input both directions
	// are possible from any value outside the band: a crossing up ends within
	// half a period above lo, one down within half a period below hi, and
	// together those cover the whole period, so the box is the whole range.
	static interval EdgeBox(interval axis, cell band, bool cyclic)
	{
		if (cyclic)
		{
			bool const outside = axis.lo < band.v[0] || band.v[1] < axis.hi;
			return outside ? axis : interval{axis.lo, axis.lo};
		}
		bool const up   = axis.lo < band.v[0] && band.v[0] < axis.hi;
		bool const down = axis.lo < band.v[1] && band.v[1] < axis.hi;
		if (up && down)
		{
			return axis;
		}
		if (up)
		{
			return {band.v[0], axis.hi};
		}
		if (down)
		{
			return {axis.lo, band.v[1]};
		}
		return {axis.lo, axis.lo};
	}

	// The row's box, where its bands can hold: each axis's range, cut down by
	// every band on that input, an edge by where a crossing into it can end.
	void BoxOf(size_t r, std::vector<interval>& out) const
	{
		std::span<cell const> cells = Cells(r);
		for (size_t a = 0; a < _axes.size(); ++a)
		{
			interval box = _domain[a];
			for (uint32_t c = 0; c < _def->columns.size(); ++c)
			{
				if (_def->columns[c].type != column_type::Band || _def->columns[c].input != _axes[a])
				{
					continue;
				}
				interval holds;
				if (_def->columns[c].edge)
				{
					std::optional<cell> const edge = EdgeBandAt(_def->columns[c], cells.data(), _rows->slot[c]);
					if (!edge)
					{
						continue;
					}
					holds = EdgeBox(_domain[a], *edge, _def->inputs[_axes[a]].cyclic);
				}
				else
				{
					cell const band = cells[_rows->slot[c]];
					holds = interval{band.v[0], band.v[1]};
				}
				box.lo = std::max(box.lo, holds.lo);
				box.hi = std::min(box.hi, holds.hi);
			}
			out.push_back(box);
		}
	}

	// Lays out rows [first, last), naming them by their row numbers in rows.
	void Lay(size_t first, size_t last)
	{
		_boxes.clear();
		_laid.clear();
		for (size_t r = first; r < last; ++r)
		{
			BoxOf(r, _boxes);
			_laid.push_back(layout_row{FlagsOf(r), Conditional(r)});
		}
		if (!_keep)
		{
			Clear(_layout);
		}
		_span = LayOut(_domain, _boxes, _laid, static_cast<uint32_t>(first), Target(), _scratch);
	}

	run_layout const&         Layout() const { return _keep ? _keep->layout : _layout; }
	run_span                  Span() const { return _span; }
	std::span<interval const> Boxes() const { return _boxes; }

	// The lowest input the default rows (flags 0, which an unranked table's
	// rows all have) leave without a row that always holds, if any.
	std::optional<std::vector<float>> Hole() const
	{
		return FirstOpen(Layout(), _domain, FindGroup(Layout(), _span, 0));
	}

	std::string WhereText(std::vector<float> const& point) const
	{
		std::string where;
		for (size_t a = 0; a < _axes.size(); ++a)
		{
			where = cc(where, a == 0 ? "" : ", ", _def->inputs[_axes[a]].name, " ", FloatText(point[a]));
		}
		return where;
	}

	std::string KeyText(size_t r) const
	{
		std::string key;
		for (uint32_t k = 0; k < _def->key_count; ++k)
		{
			key = cc(key, key.empty() ? "" : ", ", Cells(r)[_rows->orderSlots[k]].i);
		}
		return key;
	}

	// A kept row, described by what its author can find in the owner's file:
	// key values, ranking flags and band values.
	std::string SurvivorText(size_t r) const
	{
		std::vector<std::string> parts;
		if (_def->key_count > 0)
		{
			parts.push_back(cc(std::string("key ("), KeyText(r), ")"));
		}
		if (Ranked())
		{
			parts.push_back(cc(std::string("flags "), FlagsOf(r)));
		}
		for (uint32_t c = 0; c < _def->columns.size(); ++c)
		{
			if (_def->columns[c].type == column_type::Band)
			{
				cell const& band = Cells(r)[_rows->slot[c]];
				if (_def->columns[c].edge && IsNoEdge(band))
				{
					continue;
				}
				parts.push_back(cc(_def->columns[c].name, _def->columns[c].edge ? " edge " : " ", FloatText(band.v[0]), "..",
					FloatText(band.v[1])));
			}
		}
		std::string text = cc(std::string("owner "), _rows->owners[r], "'s row");
		for (size_t p = 0; p < parts.size(); ++p)
		{
			text = cc(text, p == 0 ? " with " : ", ", parts[p]);
		}
		return text;
	}

	char const* NoDefault() const
	{
		if (_def->edges)
		{
			return Ranked() ? "no row with no flags, no script condition and no edge"
			                : "no row with no script condition and no edge";
		}
		return Ranked() ? "no row with no flags and no script condition" : "no row with no script condition";
	}

	// A dependent's gap may be older than the change that found it, so its
	// refusal says the dependent is not total, not that the change broke it.
	std::string NotTotal(std::string const& key, std::optional<std::vector<float>> const& hole,
		std::string const& why, std::string_view source) const
	{
		std::string text = _axes.empty()
			? cc(std::string("table '"), _def->name, "' key (", key, ") has ", NoDefault(), why)
			: cc(std::string("table '"), _def->name, "' key (", key, "): ", WhereText(*hole), " has ", NoDefault(), why);
		if (source.empty())
		{
			return text;
		}
		return cc(std::string("table '"), _def->name, "' takes a key domain from table '", source, "', and is not total: ", text);
	}

private:
	run_layout& Target() { return _keep ? _keep->layout : _layout; }

	std::span<cell const> Cells(size_t r) const
	{
		return std::span<cell const>(_rows->cells).subspan(r * _rows->valueCount, _rows->valueCount);
	}

	table_def const*       _def;    // never null: the constructor takes references
	table_rows const*       _rows;
	std::vector<uint32_t>   _axes;
	std::vector<interval>   _domain;
	std::vector<interval>   _boxes;
	std::vector<layout_row> _laid;
	kept_runs*              _keep = nullptr;
	run_layout              _layout;
	run_span                _span;
	layout_scratch          _scratch;
};

bool Meets(interval const* a, interval const* b, size_t dims)
{
	bool meets = true;
	for (size_t x = 0; x < dims; ++x)
	{
		meets = meets && std::max(a[x].lo, b[x].lo) < std::min(a[x].hi, b[x].hi);
	}
	return meets;
}


immutable_array<cell> KeyCells(std::span<int64_t const> tuple)
{
	shared_array<cell> key(tuple.size());
	for (size_t i = 0; i < tuple.size(); ++i)
	{
		key[i] = cell::Integer(tuple[i]);
	}
	return key;
}

}

void ColumnValues(table_rows const& rows, uint32_t column, std::vector<int64_t>& out)
{
	out.clear();
	for (size_t r = 0; r < rows.RowCount(); ++r)
	{
		out.push_back(rows.cells[r * rows.valueCount + rows.slot[column]].i);
	}
	std::sort(out.begin(), out.end());
	out.erase(std::unique(out.begin(), out.end()), out.end());
}

void DeclaredDomain(domain_def const& declared, table_def const* foreignDef, table_rows const* foreign, uint32_t k,
	key_domains& domains)
{
	std::vector<int64_t>& values = domains.values[k];
	values.clear();
	domains.overRows[k] = 0;
	switch (declared.kind)
	{
	case domain_kind::Members:
		values.assign(declared.members.begin(), declared.members.end());
		break;
	case domain_kind::Rows:
		domains.overRows[k] = 1;
		break;
	case domain_kind::Column:
		ColumnValues(*foreign, declared.column, values);
		if (IsFallThroughKey(*foreignDef, declared.column))
		{
			auto blank = std::lower_bound(values.begin(), values.end(), int64_t(0));
			if (blank != values.end() && *blank == 0)
			{
				values.erase(blank);
			}
		}
		break;
	case domain_kind::FallThrough:
		values.assign(1, 0);
		domains.fallThroughKeys.push_back(k);
		break;
	case domain_kind::None:
		break;   // the schema refuses a best table's key with no domain
	}
}

void LayoutAxes(table_def const& def, std::vector<uint32_t>& out)
{
	out.clear();
	for (uint32_t i = 0; i < def.inputs.size(); ++i)
	{
		for (column_def const& col : def.columns)
		{
			if (col.type == column_type::Band && col.input == i)
			{
				out.push_back(i);
				break;
			}
		}
	}
}

bool ResolveDomain(table_rows const& rows, key_domains& domains, std::string& refusal)
{
	size_t const keys = domains.overRows.size();
	std::vector<size_t> rowKeys;     // the key columns over their rows
	std::vector<size_t> otherKeys;   // the rest, each with its declared values
	for (size_t k = 0; k < keys; ++k)
	{
		(domains.overRows[k] ? rowKeys : otherKeys).push_back(k);
	}

	// The rows' joint sub-tuples in the columns over their rows. Rows sort by
	// every key, so these are sorted only when those columns lead the keys.
	std::vector<int64_t> joint;
	size_t               jointCount = 1;   // no column over its rows: the one empty sub-tuple
	if (!rowKeys.empty())
	{
		joint.reserve(rows.RowCount() * rowKeys.size());
		for (size_t r = 0; r < rows.RowCount(); ++r)
		{
			for (size_t k : rowKeys)
			{
				joint.push_back(rows.cells[r * rows.valueCount + rows.orderSlots[k]].i);
			}
		}
		jointCount = SortTuples(joint, rowKeys.size(), rows.RowCount(), true);
	}

	// Checked before each multiply, so the product never wraps (and the
	// division below never meets a wrapped zero).
	size_t const maxTuples = kMaxDomainValues / std::max<size_t>(keys, 1);
	auto tooLarge = [&]
	{
		domains.count = 0;
		domains.tuples.clear();
		refusal = cc(std::string("the key domain is too large to check: its keys' values cross to more than "), maxTuples,
			" tuples; declare fewer members or split the table");
		return false;
	};
	size_t count = jointCount;
	for (size_t k : otherKeys)
	{
		size_t const size = domains.values[k].size();
		if (size != 0 && count > maxTuples / size)
		{
			return tooLarge();
		}
		count *= size;
	}
	if (count > maxTuples)
	{
		return tooLarge();
	}
	domains.count = count;
	domains.tuples.assign(count * keys, 0);
	// Each joint sub-tuple crossed with the other columns' values, as an
	// odometer over those columns, the last one fastest.
	std::vector<size_t> digit(otherKeys.size(), 0);
	for (size_t t = 0; t < count; ++t)
	{
		int64_t* tuple = domains.tuples.data() + t * keys;
		size_t const p = t / (count / jointCount);
		for (size_t j = 0; j < rowKeys.size(); ++j)
		{
			tuple[rowKeys[j]] = joint[p * rowKeys.size() + j];
		}
		for (size_t o = 0; o < otherKeys.size(); ++o)
		{
			tuple[otherKeys[o]] = domains.values[otherKeys[o]][digit[o]];
		}
		for (size_t o = otherKeys.size(); o > 0; --o)
		{
			if (++digit[o - 1] < domains.values[otherKeys[o - 1]].size())
			{
				break;
			}
			digit[o - 1] = 0;
		}
	}
	// In key order only when the columns over their rows lead the keys, and
	// the walk needs key order.
	SortTuples(domains.tuples, keys, count, false);
	if (domains.fallThroughKeys.empty())
	{
		return true;
	}

	// Fall-through keys: so far every tuple has them all blank. A run keyed on
	// a value in any of them is in the domain when its twin with every
	// fall-through key blank is, so it is checked because it is there; a value
	// no run names falls through, at the latest to that twin, which is total.
	std::vector<int64_t> tuple(keys);
	std::vector<int64_t> twin(keys);
	size_t               added = 0;
	for (size_t r = 0; r < rows.RowCount(); ++r)
	{
		for (size_t k = 0; k < keys; ++k)
		{
			tuple[k] = rows.cells[r * rows.valueCount + rows.orderSlots[k]].i;
		}
		twin = tuple;
		bool valued = false;
		for (uint32_t m : domains.fallThroughKeys)
		{
			valued  = valued || tuple[m] != 0;
			twin[m] = 0;
		}
		if (!valued)
		{
			continue;
		}
		// Binary search over the first count tuples, the sorted blank ones.
		int64_t const* base = domains.tuples.data();
		size_t         lo   = 0;
		size_t         hi   = count;
		while (lo < hi)
		{
			size_t const mid = lo + (hi - lo) / 2;
			if (TupleLess(base + mid * keys, twin.data(), keys))
			{
				lo = mid + 1;
			}
			else
			{
				hi = mid;
			}
		}
		if (lo < count && std::equal(twin.begin(), twin.end(), base + lo * keys))
		{
			domains.tuples.insert(domains.tuples.end(), tuple.begin(), tuple.end());
			++added;
		}
	}
	domains.count = SortTuples(domains.tuples, keys, count + added, true);
	return true;
}

bool CheckBest(check_subject const& subject, key_domains const& domains, std::vector<load_entry>& errors,
	std::vector<run_note>* report, kept_runs* keep)
{
	table_def const&  def  = *subject.def;
	table_rows const& rows = *subject.rows;
	run_reader        reader(def, rows, keep);
	size_t const      dims = reader.Dims();
	bool              ok   = true;

	auto isFresh = [&](size_t r) { return subject.fresh[r] != SIZE_MAX; };
	auto label = [&](size_t r)
	{
		return isFresh(r) ? subject.names.Name(subject.fresh[r]) : reader.SurvivorText(r);
	};
	// A refusal names the load's row at fault when the change brought one; a run
	// it brings no row to is the table's.
	auto refuse = [&](size_t freshRow, std::string&& text)
	{
		ok = false;
		subject.names.Push(errors, SectionSegment(def), freshRow, {}, std::move(text));
	};

	// An in-domain tuple no run has is a run of no rows: its layout has no
	// groups, so its hole is the low corner of the band inputs.
	auto onRun = [&](size_t start, size_t end, std::span<int64_t const> key, bool inDomain)
	{
		if (!inDomain)
		{
			if (report)
			{
				report->push_back(run_note{subject.table, run_status::Orphan, KeyCells(key), start});
			}
			return;
		}
		reader.Lay(start, end);
		if (subject.survey)
		{
			if (report && reader.Hole())
			{
				report->push_back(run_note{subject.table, run_status::NotTotal, KeyCells(key), start < end ? start : SIZE_MAX});
			}
			return;
		}
		size_t firstFresh = SIZE_MAX;
		for (size_t i = start; i < end && firstFresh == SIZE_MAX; ++i)
		{
			firstFresh = subject.fresh[i];
		}
		std::span<interval const> boxes = reader.Boxes();

		// Two owners' rows with equal flags may not overlap: that is two
		// contributors claiming the same inputs, decided only by an order
		// among owners. Checked before the dead rows, which would report the
		// same pair as a shadowed row. One owner's rows overlapping is
		// priority by row order. Every row counts, conditional or not, and every
		// pair: a run that just entered the domain was never checked before. The
		// run's first overlap is the one named; its other rows are not read
		// further, since a run that overlaps is not a layout to total.
		for (size_t b = start + 1; b < end; ++b)
		{
			for (size_t a = start; a < b; ++a)
			{
				if (rows.owners[a] == rows.owners[b] || reader.FlagsOf(a) != reader.FlagsOf(b)
					|| !Meets(&boxes[(a - start) * dims], &boxes[(b - start) * dims], dims))
				{
					continue;
				}
				auto claimant = [&](size_t s)
				{
					return isFresh(s) ? cc(std::string("owner "), rows.owners[s], "'s ", subject.names.Name(subject.fresh[s]))
					                  : reader.SurvivorText(s);
				};
				refuse(isFresh(b) ? subject.fresh[b] : subject.fresh[a],
					cc(std::string("table '"), def.name, "' key (", reader.KeyText(start), "): ",
						claimant(a), " and ", claimant(b), reader.Ranked() ? " have equal flags and overlap" : " overlap",
						"; two owners may not claim the same inputs",
						reader.HasEdge(a) || reader.HasEdge(b) ? "; an edge holds wherever a crossing into it can end" : ""));
				return;
			}
		}

		// Totality: every list of the default group ends in a row with no
		// script. A ranked row never closes one: an input with no flags skips
		// every ranked group.
		auto hole = reader.Hole();
		if (hole)
		{
			// A run the change brings no rows to was stranded by an earlier bare
			// retract, or by this change vacating the owner's own rows from it,
			// or it has just entered the domain; name a survivor so the author
			// can find it.
			std::string why;
			if (start == end)
			{
				why = cc(std::string("; no row has this key, and the key is in "), subject.domain);
			}
			else if (!subject.source.empty() || subject.change.empty())
			{
				why = cc(std::string("; its first row is "), reader.SurvivorText(start));
			}
			else if (firstFresh == SIZE_MAX)
			{
				why = cc(std::string("; "), subject.change,
					" brings the key no row, and the version it would publish is not total (its first row is ",
					reader.SurvivorText(start), ")");
			}
			refuse(firstFresh, reader.NotTotal(TupleText(key), hole, why, subject.source));
			return;
		}

		// Dead rows: a row in no list of its group is never tried before a row
		// that always holds, for any input. Within a group rows are tried in
		// row order (owner id, then index within the owner's change); across
		// groups the input flags decide, but a row's own flags make it a full
		// match outranking every other group, so only its own group can
		// shadow it. Every dead row of the run is named.
		run_layout const& layout = reader.Layout();
		bool              dead   = false;
		for (size_t b = start; b < end; ++b)
		{
			if (layout.listed[b - start])
			{
				continue;
			}
			dead = true;
			interval const* own = &boxes[(b - start) * dims];
			bool emptyBox = false;
			for (size_t a = 0; a < dims; ++a)
			{
				emptyBox = emptyBox || !(own[a].lo < own[a].hi);
			}
			if (emptyBox)
			{
				refuse(subject.fresh[b], cc(std::string("table '"), def.name, "' key (", reader.KeyText(b), "): ",
					label(b), " is never picked; its bands hold for no input"));
				continue;
			}
			// The rows that take its place: those tried before it, with no script
			// and the same flags, whose box meets its own. A row tried earlier on
			// other inputs only does not.
			std::vector<size_t> covering;
			for (size_t a = start; a < b; ++a)
			{
				if (!reader.Conditional(a) && reader.FlagsOf(a) == reader.FlagsOf(b)
					&& Meets(&boxes[(a - start) * dims], own, dims))
				{
					covering.push_back(a);
				}
			}
			bool const one      = covering.size() == 1;
			bool       allFresh = true;
			std::string names;
			for (size_t a : covering)
			{
				allFresh = allFresh && isFresh(a);
			}
			for (size_t a : covering)
			{
				names = cc(names, names.empty() ? "" : ", ", allFresh ? subject.names.Number(subject.fresh[a]) : label(a));
			}
			std::string const by = allFresh
				? cc(subject.names.Noun(one), " ", names, one ? " covers it" : " cover it")
				: cc(names, one ? " covers it" : " cover it");
			refuse(subject.fresh[b], cc(std::string("table '"), def.name, "' key (", reader.KeyText(b), "): ",
				label(b), " is never picked; ", by));
		}
		if (keep && !dead)
		{
			keep->runs.push_back(reader.Span());
		}
	};

	WalkDomain(rows, def.key_count, domains, onRun);
	return ok;
}

bool CheckBridge(check_subject const& subject, std::vector<load_entry>& errors)
{
	table_def const&  def  = *subject.def;
	table_rows const& rows = *subject.rows;
	bool              ok   = true;

	auto value = [&](size_t r, uint32_t column) -> int64_t
	{
		return column == UINT32_MAX ? 0 : rows.cells[r * rows.valueCount + rows.slot[column]].i;
	};
	auto from  = [&](size_t r) { return value(r, def.from_column); };
	auto gate  = [&](size_t r, size_t g) { return value(r, def.gates[g]); };
	auto isFresh = [&](size_t r) { return subject.fresh[r] != SIZE_MAX; };
	auto label = [&](size_t r)
	{
		if (isFresh(r))
		{
			return subject.names.Name(subject.fresh[r]);
		}
		std::string text = cc(std::string("owner "), rows.owners[r], "'s row (from ", from(r), ", gates");
		for (size_t g = 0; g < def.gates.size(); ++g)
		{
			// A one-gate table leaves its second slot unused.
			if (def.gates[g] != UINT32_MAX)
			{
				text = cc(text, " ", gate(r, g));
			}
		}
		return cc(text, ")");
	};
	auto claimant = [&](size_t r)
	{
		return isFresh(r) ? cc(std::string("owner "), rows.owners[r], "'s ", label(r)) : label(r);
	};
	// Whether b can never be the row that answers once a is tried: a's from is
	// any or b's, and per non-wait gate a's bits are any, or b's are set and
	// all among a's. a's wait gate must be any: a row failing only on the wait
	// gate is Pending, and the last such row names the wait bits, so a covered
	// row with equal non-blank wait bits could still be that last row when a
	// row with other wait bits lies between. With a's wait any, a holds
	// whenever b holds or fails only on the wait gate, so b is never the Hit
	// or the Pending row.
	auto covers = [&](size_t a, size_t b)
	{
		if (from(a) != 0 && from(a) != from(b))
		{
			return false;
		}
		for (size_t g = 0; g < def.gates.size(); ++g)
		{
			if (def.gates[g] == UINT32_MAX)
			{
				continue;
			}
			int64_t const mine = gate(a, g);
			int64_t const its  = gate(b, g);
			if (def.gates[g] == def.wait)
			{
				if (mine != 0)
				{
					return false;
				}
			}
			else if (mine != 0 && (its == 0 || (its & ~mine) != 0))
			{
				return false;
			}
		}
		return true;
	};
	auto equal = [&](size_t a, size_t b)
	{
		bool same = from(a) == from(b);
		for (size_t g = 0; g < def.gates.size(); ++g)
		{
			same = same && gate(a, g) == gate(b, g);
		}
		return same;
	};
	auto refuse = [&](size_t freshRow, std::string&& text)
	{
		ok = false;
		subject.names.Push(errors, SectionSegment(def), freshRow, {}, std::move(text));
	};

	// Rows are sorted by target, so a run is the rows that share one. Union
	// coverage is not checked: whether two rows together shadow a third is not
	// what the row order says, and the pick would still answer.
	uint32_t const toSlot = rows.orderSlots[0];
	size_t         end    = 0;
	for (size_t start = 0; start < rows.RowCount(); start = end)
	{
		int64_t const to = rows.cells[start * rows.valueCount + toSlot].i;
		for (end = start + 1; end < rows.RowCount() && rows.cells[end * rows.valueCount + toSlot].i == to; ++end)
		{
		}
		for (size_t b = start + 1; b < end; ++b)
		{
			for (size_t a = start; a < b; ++a)
			{
				// Two owners' equal rows are a claim on the same inputs, decided
				// only by an order among owners; named before the covering, which
				// would report the same pair as a shadowed row.
				if (rows.owners[a] != rows.owners[b] && equal(a, b))
				{
					refuse(isFresh(b) ? subject.fresh[b] : subject.fresh[a],
						cc(std::string("table '"), def.name, "' key (", to, "): ", claimant(a), " and ", claimant(b),
							" have equal from and gates; two owners may not claim the same inputs"));
					break;
				}
				if (covers(a, b))
				{
					refuse(isFresh(b) ? subject.fresh[b] : subject.fresh[a], cc(std::string("table '"), def.name, "' key (", to, "): ", label(b),
						" is never picked; ", label(a), " covers it"));
					break;
				}
			}
		}
	}
	return ok;
}

bool CheckRuns(check_subject const& subject, key_domains const& domains, bool everyTuple,
	std::vector<load_entry>& errors, std::vector<run_note>* report, std::vector<row_span>& runs)
{
	table_def const& def = *subject.def;
	bool             ok  = true;
	runs.clear();
	auto onRun = [&](size_t start, size_t end, std::span<int64_t const> key, bool inDomain)
	{
		if (!inDomain)
		{
			if (report)
			{
				report->push_back(run_note{subject.table, run_status::Orphan, KeyCells(key), start});
			}
			return;
		}
		if (start == end && everyTuple)
		{
			ok = false;
			Refuse(errors, {SectionSegment(def)}, cc(std::string("table '"), def.name, "' key (", TupleText(key),
				") has no row to draw; no row has this key, and the key is in ", subject.domain));
			return;
		}
		runs.push_back(row_span{static_cast<uint32_t>(start), static_cast<uint32_t>(end - start)});
	};
	WalkDomain(*subject.rows, def.key_count, domains, onRun);
	return ok;
}

}
