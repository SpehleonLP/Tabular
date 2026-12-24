#ifndef TABULAR_INSTANCE_H
#define TABULAR_INSTANCE_H

// A prepared machine bound to a host, and the instances that run it. The
// instance trades in the store's cells, so this includes relation.h; the
// Machine itself is only named.

#include "tabular/relation.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace tabular
{

class Machine;
enum class trigger : uint8_t;

// How a step reads one machine input: one indirect call, no name and no
// allocation. read gets the host's data and self (the host object, as the host
// passes it to CreateInstance and Step); a getter that cannot answer fills
// error_out and its clauses hold. The answer is cell::i for a hash, flag set or
// int, cell::d for a double. release frees data once, when the binding is
// dropped or refused. lazy: read at most once per step, when a clause first
// needs the input (the run its keys found bands it). in_scope (optional): false means the input has no value for
// self this step, and nothing is reported. Rules: docs/definition.md, "Lazy
// and scoped getters" and "Reports".
struct input_getter
{
	cell (*read)(void* data, void const* self, ErrorContext* error_out) = nullptr;
	void* data                                                          = nullptr;
	void (*release)(void* data)                                         = nullptr;
	bool lazy                                                           = false;
	bool (*in_scope)(void* data, void const* self)                      = nullptr;
};

// What the host supplies to bind a machine. resolve is called once per machine
// input, at Bind, and answers its getter, or nothing with `why` set. report
// (optional) receives each failure that held a clause, once per instance;
// table is kNoTable for a getter, row kNoRow when no row is at fault. Both are
// called from Step, CreateInstance and Rebind on the thread running them, and
// may not step or rebind the instance they are told about. Commands are not
// handed to the host: each run returns them (see emitted). Rules:
// docs/definition.md, "Bind" and "Reports".
inline constexpr uint32_t kNoTable = UINT32_MAX;
inline constexpr size_t   kNoRow   = SIZE_MAX;

struct host_binding
{
	std::function<std::optional<input_getter>(std::string_view name, std::string& why)> resolve;
	std::function<void(uint64_t instance, uint32_t table, size_t row, ErrorContext const& error)> report;
};

// One command a run emitted: the list the clause is in, its table, its emit
// column, the picked row (as LoadIndexOf takes it), the row's command, a view
// into the version the binding that ran the clause holds, and the clause's
// place in its list (as Machine::EnteredOn takes it). Tabular does not
// interpret it.
struct emitted
{
	trigger          list   = {};
	uint32_t         table  = 0;
	uint32_t         column = 0;   // the clause's emit column
	size_t           row    = 0;   // the picked row of the version, as LoadIndexOf takes it
	std::string_view command;
	uint32_t         clause = 0;   // its place in list, of the machine of the binding that ran it
};

struct binding_access;

// A machine bound to one host: a getter per input, resolved once. Immutable,
// shared by every instance of the object type, held by counted_ptr. It keeps
// its Machine, and so the table versions that Machine was proved against, for
// as long as it lives: a store change never reaches a running binding. The
// host asks machine().Stale(store) when the store has changed; a stale machine
// is prepared again, bound, and its instances moved over with Rebind.
class Binding
{
public:
	~Binding();
	Binding(Binding const&)            = delete;
	Binding& operator=(Binding const&) = delete;

	Machine const& machine() const;

	void AddRef() const { _refs.fetch_add(1, std::memory_order_relaxed); }
	void Release() const;

private:
	friend struct binding_access;
	struct Data;
	explicit Binding(std::unique_ptr<Data>&& data);

	std::unique_ptr<Data const> _data;
	mutable std::atomic<int>    _refs{1};
};

// Binds machine to host: calls host.resolve once per machine input, in declaration
// order. Null when resolve refuses any input: each refusal is an entry in
// record.validation at {"machine <name>", "input <name>"}, at the machine's line.
// The machine and a resolve that supplies its inputs are the caller's. Bind
// adopts every getter resolve returns, succeed or fail: on a refusal those
// already returned are released.
counted_ptr<Binding const> Bind(counted_ptr<Machine const> const& machine, host_binding&& host, load_record& record);

// The draw site of a weighted clause: machine name, list and clause place packed
// so a reload that keeps them keeps the site (docs/definition.md, "Machines").
uint64_t DrawSite(std::string_view machine, trigger list, uint32_t clause);

// What one clause did the last time its list ran.
enum class clause_outcome : uint8_t
{
	NotRun,       // its list has not run (exit or entry on a step that entered no state), it is an entry or exit clause none of whose columns changed, or it is an override whose clause did not answer
	Answered,     // it picked: row (best, weighted) or bits (or), and its sets wrote next
	NoRun,        // its key tuple has no run: a key value outside the domain Prepare proved (a fall-through key's value with none falls through to the blank run first)
	Failed,       // the pick failed: a script condition could not answer, or a ranged input was NaN, or a flag set was wider than 32 bits
	SourceHeld,   // a source had no value: an earlier clause that did not answer, or an input whose getter failed
	Missed,       // an override found no run for its key tuple, or only one less specific than the clause it overrides answered from (more of that clause's fall-through keys blanked): NULL, so that clause answers alone; not a hold, never reported
};

// A clause that did not answer wrote nothing and emitted nothing: its table
// holds for the step.
struct clause_answer
{
	clause_outcome outcome = clause_outcome::NotRun;
	// Its key tuple had no run, and a retry with fall-through keys blanked
	// (in key order, the first the lowest bit) answered, or none did and this
	// is the NoRun.
	bool           fellThrough = false;
	// Answered (best, weighted): the version row picked. Failed: the row whose
	// script condition could not answer, or UINT32_MAX when an input was.
	uint32_t       row     = UINT32_MAX;
	uint32_t       bits    = 0;            // or, Answered: the OR of the holding rows' flags
	uint32_t       input   = UINT32_MAX;   // Failed on an input: the table input the pick refused
};

// Provenance (P16), a debug-build aid: each instance keeps its last
// kProvenanceDepth picks. Tabular's CMakeLists.txt generates
// <tabular/build_config.h> (1 in the Debug config, 0 in the release
// family), read only here so the switch reaches the units that use instances
// and no other command line; a build that defines TABULAR_PROVENANCE itself
// (the budget gate sets 0) keeps its own, and one with neither (a standalone
// build) gets none. In a build without it, the ring and Provenance() do not
// exist, so release instances carry no bytes for them and no caller can read
// an empty ring as "no picks". Every translation unit must agree: the instance
// type carries an ABI tag when provenance is on (and MSVC records the setting
// in each object), so a unit compiled the other way fails to link instead of
// reading another layout.
#ifndef TABULAR_PROVENANCE
#if __has_include(<tabular/build_config.h>)
#include <tabular/build_config.h>
#else
#define TABULAR_PROVENANCE 0
#endif
#endif

#if TABULAR_PROVENANCE && defined(__GNUC__)
#define TABULAR_PROVENANCE_ABI [[gnu::abi_tag("tabular_provenance")]]
#else
#define TABULAR_PROVENANCE_ABI
#endif

#if defined(_MSC_VER)
#if TABULAR_PROVENANCE
#pragma detect_mismatch("tabular_provenance", "1")
#else
#pragma detect_mismatch("tabular_provenance", "0")
#endif
#endif

#if TABULAR_PROVENANCE

inline constexpr size_t kProvenanceDepth  = 16;
// The values one entry keeps: enough for every clause the worked machines and
// the budget brain have (two keys, two inputs and their previous values); a
// wider clause keeps the first ones and says it was cut (Truncated).
inline constexpr size_t kProvenanceValues = 8;

// Which run of the instance a pick belongs to.
enum class provenance_run : uint8_t
{
	Create,
	Step,
	Rebind,   // the old binding's exit, then the new binding's entry
	Close,    // the exit list, as the host ends the instance
};

// One clause's pick, as the instance ran it. values holds what the clause read,
// in order: its keys, then its table inputs, then, for a table with edges, the
// previous value each table input crossed from (a non-edge input's is its own
// value). A clause held by a source (SourceHeld) read nothing whole, so it
// keeps no values; one refused on an input keeps keys and inputs, and no
// previous values, which were never taken.
struct provenance_entry
{
	uint64_t       pass  = 0;                       // 0 for creation, then one more per Step, Rebind or Close
	provenance_run run   = provenance_run::Create;
	trigger        list  = {};
	// The key tuple had no run and the fall-through retries were tried
	// (answer.fellThrough); keys still hold the values as read.
	bool           fellThrough   = false;
	uint8_t        keyCount      = 0;
	uint8_t        inputCount    = 0;
	uint8_t        previousCount = 0;
	uint32_t       clause = 0;                      // its place in list
	uint32_t       table  = 0;
	clause_answer  answer;
	std::array<cell, kProvenanceValues> values{};

	bool Truncated() const { return size_t(keyCount) + inputCount + previousCount > kProvenanceValues; }
	std::span<cell const> Keys() const { return Slice(0, keyCount); }
	std::span<cell const> Inputs() const { return Slice(keyCount, inputCount); }
	std::span<cell const> Previous() const { return Slice(size_t(keyCount) + inputCount, previousCount); }

private:
	std::span<cell const> Slice(size_t first, size_t count) const
	{
		size_t const begin = first < kProvenanceValues ? first : kProvenanceValues;
		size_t const end   = first + count < kProvenanceValues ? first + count : kProvenanceValues;
		return std::span<cell const>(values.data() + begin, end - begin);
	}
};

// The ring read oldest first: entry 0 is the oldest pick kept, size() - 1 the
// last. A view into the instance, valid until it next runs.
class provenance_view
{
public:
	provenance_view(std::span<provenance_entry const> ring, size_t first, size_t count)
		: _ring(ring), _first(first), _count(count) {}

	size_t size() const { return _count; }
	bool   empty() const { return _count == 0; }
	provenance_entry const& operator[](size_t i) const { return _ring[(_first + i) % _ring.size()]; }

	class iterator
	{
	public:
		iterator(provenance_view const* view, size_t at) : _view(view), _at(at) {}
		provenance_entry const& operator*() const { return (*_view)[_at]; }
		iterator& operator++() { ++_at; return *this; }
		bool operator==(iterator const& other) const { return _at == other._at; }

	private:
		provenance_view const* _view;
		size_t                 _at;
	};
	iterator begin() const { return iterator(this, 0); }
	iterator end() const { return iterator(this, _count); }

private:
	std::span<provenance_entry const> _ring;
	size_t                            _first = 0;
	size_t                            _count = 0;
};

#endif

struct instance_access;

// One object's run of a bound machine: the current state vector, the next one
// a step writes, what each clause answered, and which failures it has
// reported. Composited into the host's object, never new'ed. Every buffer is
// sized when the instance is created, so a step allocates nothing (a report's
// first occurrence builds its error). Move-only: a copy would be a second
// object that shares the first's history.
class TABULAR_PROVENANCE_ABI instance
{
public:
	instance(instance&&) noexcept;
	instance& operator=(instance&&) noexcept;
	instance(instance const&)            = delete;
	instance& operator=(instance const&) = delete;
	~instance();

	// binding, Answer and Step assert that the instance was not moved from:
	// using one that was is caller misuse.
	uint64_t       id() const { return _id; }
	Binding const& binding() const;

	// The current state, in the machine's state column order.
	size_t StateCount() const { return _current.size(); }
	cell   State(size_t column) const { return _current[column]; }

	// What clause did the last time list ran (creation, for create and entry
	// until a step).
	clause_answer Answer(trigger list, size_t clause) const;

	// What the last run (creation, a step or a rebind) emitted, in the order
	// its lists ran: the span Step and Rebind return, and creation's, which
	// CreateInstance cannot. Valid until the instance next runs, is moved or
	// destroyed: a rebind's exit commands view the old binding's versions, so
	// the instance keeps that binding until then. That run may so drop the
	// last reference to the old binding: its getters' release functions (and
	// whatever the Binding's Machine and versions free) then run inside that
	// Step, on the thread stepping the instance. A host that wants them freed
	// elsewhere keeps its own reference to the old binding and drops it there.
	std::span<emitted const> Emitted() const;

#if TABULAR_PROVENANCE
	// The last kProvenanceDepth clauses that ran, oldest first, across
	// creation, steps and rebinds (a rebind keeps the history: its entries name
	// the old machine's clauses, then the new one's). A clause whose list did
	// not run is not recorded. The ring is sized at creation, so recording
	// allocates nothing.
	provenance_view Provenance() const;
#endif

private:
	friend struct instance_access;
	friend bool Changed(instance const&);
	instance() = default;

	counted_ptr<Binding const> _binding;
	uint64_t                   _id = 0;
	// Each buffer is sized once per binding (creation, a rebind) and written in
	// place by steps. A shared_array copy would alias, which is why the instance
	// is move-only. current and next trade places by swapping handles.
	shared_array<cell>          _current;
	shared_array<cell>          _next;
	shared_array<cell>          _inputs;      // this step's input values, read once per step
	shared_array<uint8_t>       _inputRead;   // per input: its getter answered
	// Per input: what an edge reading it crosses from this step, the last
	// value read (a getter that answered, not NaN) on an earlier step or at
	// creation; NaN, which crosses nothing, until one is read (see Step).
	shared_array<cell>          _previous;
	shared_array<clause_answer> _answers;     // every list's clauses, end to end
	shared_array<uint64_t>      _reported;    // one bit per failure that is reported once (see host_binding)
	shared_array<cell>          _keys;        // scratch: one clause's key values
	shared_array<cell>          _given;       // scratch: one clause's table inputs
	shared_array<cell>          _givenBefore; // scratch: one clause's table inputs' previous values, for its edges
	shared_array<float>         _axes;        // scratch: one best clause's clamped band inputs
	// The last run's commands: room for every clause that can emit, so a step
	// that emits allocates nothing.
	shared_array<emitted>       _emitted;
	// How many of _emitted the last run filled. Zeroed when moved from, as the
	// array is, so a moved-from instance never claims slots it no longer has.
	struct emitted_count
	{
		size_t n = 0;
		emitted_count() = default;
		emitted_count(emitted_count&& other) noexcept : n(other.n) { other.n = 0; }
		emitted_count& operator=(emitted_count&& other) noexcept
		{
			n       = other.n;
			other.n = 0;
			return *this;
		}
	};
	emitted_count              _emittedCount;
	counted_ptr<Binding const> _left;        // the binding a rebind left, while its exit's commands are returned
	// The last run was a step of a repeatable machine that changed no state and
	// emitted nothing. Only a real Step sets it: Changed goes stale across a
	// skipped step and means little after creation or a rebind.
	bool                       _settled = false;
#if TABULAR_PROVENANCE
	shared_array<provenance_entry> _provenance;          // the ring, kProvenanceDepth entries
	size_t                        _provenanceNext  = 0;  // where the next pick goes
	size_t                        _provenanceCount = 0;
	uint64_t                      _pass            = 0;
	provenance_run                _run             = provenance_run::Create;
#endif
};

// A new instance of binding with the given id, its state at each column's
// initial value, after the create and entry lists have run (creation enters the
// initial state). The commands they emitted are in Emitted(). seed draws for
// weighted clauses; self is the host object, handed to getters and script
// conditions. Cannot be refused. Rules: docs/definition.md, "Machines".
instance CreateInstance(Binding const& binding, uint64_t id, uint64_t seed, void const* self);

// One step: reads the inputs, runs the step list, then bridge, exit and entry
// when a hash state column changed, and returns what the clauses that answered
// emitted, in the order exit, bridge, step, entry (the same span as Emitted()).
// Allocates nothing except a report's first occurrence. Rules and the edge
// history: docs/definition.md, "Step".
std::span<emitted const> Step(instance& subject, void const* self, uint64_t seed);

// Whether subject's last run emitted a command or changed a state column. Reads
// nothing of the host and allocates nothing.
bool Changed(instance const& subject);

// True when a Step now would change nothing and emit nothing: conservative, and
// reports and writes nothing. Rules: docs/definition.md, "WouldRepeat".
bool WouldRepeat(instance const& subject, void const* self);

// WouldRepeat, and on true takes the step's place: the previous values advance as
// a Step would have left them. On false changes nothing.
bool SkipIfRepeats(instance& subject, void const* self);

// What a Rebind's migration did with each state column, for a host that must
// know which states were left and entered. Either span may be empty, and is then
// not written; otherwise it is sized as its machine's state. kept[s] is 1 when
// the new machine's column s kept an old column's value and 0 when it took its
// initial value; carried[s] is 1 when the old machine's column s was kept by a
// new column and 0 when it was dropped or reset. Rules: docs/definition.md,
// "Reload".
struct migration
{
	std::span<uint8_t> kept;      // per new state column
	std::span<uint8_t> carried;   // per old state column
};

// Moves subject onto binding (a reload): runs the old exit, migrates state by
// name, runs the new entry, and returns exit's commands then entry's. Cannot be
// refused; allocates. The exit commands view the old binding's versions, so
// subject holds the old binding until its next run (see Emitted()). self and
// seed are as for Step; out, when given, says which columns were kept. Rules:
// docs/definition.md, "Reload".
std::span<emitted const> Rebind(instance& subject, Binding const& binding, void const* self, uint64_t seed,
	migration const& out = {});

// Ends subject's run: runs the exit list under subject's own binding, crossing no
// edge, and returns its commands (the same span as Emitted()). Cannot be
// refused. Rules: docs/definition.md, "Close".
std::span<emitted const> Close(instance& subject, void const* self, uint64_t seed);

}

#endif // TABULAR_INSTANCE_H
