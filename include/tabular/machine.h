#ifndef TABULAR_MACHINE_H
#define TABULAR_MACHINE_H

#include "tabular/relation.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace tabular
{

// ---- Machine commands -------------------------------------------------------
// A machine is one query, prepared once: a state vector, the inputs the host
// supplies and five ordered lists of clauses (docs/definition.md, "Machines").
// Like the schema commands these are views, valid only during the call that
// consumes them, and names are resolved against the schema then.

// Where a clause takes a key or a table input from. Inside a step the instance
// supplies it, not the caller.
enum class source_kind : uint8_t
{
	State,     // a state column: the next vector as the step has written it so far; in an exit clause, current (the state being left)
	Input,     // one of the machine's inputs
	Clause,    // a value column of the row an earlier clause of the same list picked
	Literal,   // a constant
	Left,      // a bridge clause only: a state column as the step found it, the state being left
};

struct source
{
	source_kind      kind = source_kind::Literal;
	// State: the state column. Input: the machine input. Clause: the value
	// column of the earlier clause's table that is read.
	std::string_view name;
	// Clause: the earlier clause's position in the same list. Only an earlier
	// one, so the clauses of a list form a DAG by how they are written.
	uint32_t         clause  = UINT32_MAX;
	// Literal: a value of the target's type, a hash as its CityHash32.
	cell             literal = cell::Integer(0);
};

// One `where` (target a key column) or `given` (target a table input) entry.
struct clause_bind
{
	std::string_view target;
	source           from;
};

// state column := the picked row's value column, written to the next vector.
struct set_state
{
	std::string_view state;
	std::string_view column;
};

struct add_clause
{
	std::string_view              table;   // a best, an or or a weighted table
	std::span<clause_bind const>  where;   // exactly one per key column
	std::span<clause_bind const>  given;   // exactly one per table input
	std::span<set_state const>    set;
	// A Command column of the table (its suffix included) whose command the
	// run returns when the clause answers; empty for none.
	std::string_view              emit;
	// The clause this one overrides: the one directly before it in the same list,
	// by position; UINT32_MAX for none (docs/definition.md, "Hierarchy").
	uint32_t                      overrides = UINT32_MAX;
	// The file line the clause was written on, which a refusal names; 0 when built by hand.
	uint32_t                      line      = 0;
};

// A state column. A hash names one of its members; an int or a double holds
// any value, so a key reading one keeps its table's declared domain.
struct add_state
{
	std::string_view      name;
	column_type           type    = column_type::Hash;   // Hash, Int or Double
	std::span<cell const> members;                       // Hash only: each as its CityHash32
	cell                  initial = cell::Integer(0);    // a Hash's must be a member
	// As written, one per member when read from a document: a host naming a
	// state's value (a debug line) has only the hash otherwise. Empty when built
	// by hand.
	std::span<std::string_view const> member_names;
};

// When a clause list runs: on creating an instance, on entering a state, every
// step, on leaving a state, and on one hash state column's change from one exact
// member to another (bridge). Bridge is last, so the other lists keep their
// draw sites.
enum class trigger : uint8_t
{
	Create,
	Entry,
	Step,
	Exit,
	Bridge,
};
inline constexpr size_t kTriggerCount = 5;

struct create_machine
{
	std::string_view            name;
	std::span<add_state const>  state;
	// Named and typed like a table's inputs, and Hash or Int too, since a machine
	// input may feed a key. Every input is read by a getter the host resolves.
	std::span<add_input const>  inputs;
	std::span<add_clause const> create;
	std::span<add_clause const> entry;
	std::span<add_clause const> step;
	std::span<add_clause const> exit;
	// Each bridges one hash state column (docs/definition.md, "The bridge list").
	std::span<add_clause const> bridge;
	// The file line of the machine's bracket, which a refusal of its state or inputs names; 0 when
	// built by hand.
	uint32_t                    line = 0;
};

// Whether definition is well formed against the schema: names, types, arity and
// the clause rules of docs/definition.md ("Machines", "Hierarchy", "The bridge
// list"). No rows are read. Prepare checks this first.
//
// Every machine input, state column and clause that fails is an entry in
// record.validation, at the path {"machine <name>", then "input <name>", "state
// <name>" or "<list> clause <n> (table '<t>')"} and at the line the definition
// carries; a clause that reads a clause already refused adds none. A definition
// whose machine, input or state has no name is a precondition, not a refusal.
// Returns whether the machine is well formed.
bool CheckMachine(create_machine const& definition, schema const& tables, load_record& record);

struct machine_access;

// A machine proved against the table versions it holds: immutable, shared by
// every instance of it. Re-Prepare it when Stale.
class Machine
{
public:
	~Machine();
	Machine(Machine const&)            = delete;
	Machine& operator=(Machine const&) = delete;

	std::string_view name() const;

	// Whether a table the machine reads, or a table one of its clauses' key
	// domains is read from, has changed in store since it was prepared, so its
	// proof no longer speaks for the store's tables. store must be the one it
	// was prepared against.
	bool Stale(relation_store const& store) const;

	// The hash state columns (by place in the machine's state) whose change
	// runs clause `clause` of the entry or exit list on a step: the ones its
	// group keys on as state.<col>, or every hash column for a group that keys
	// on none (docs/definition.md, "Step" item 5). Sorted, distinct; empty for
	// the other lists. clause is one of the list's (asserted). A host that rebinds asks it which of a reload's entry and
	// exit commands enter or leave a state the migration reset.
	std::span<uint32_t const> EnteredOn(trigger list, uint32_t clause) const;

	void AddRef() const { _refs.fetch_add(1, std::memory_order_relaxed); }
	void Release() const;

private:
	friend struct machine_access;
	struct Data;
	explicit Machine(std::unique_ptr<Data>&& data);

	std::unique_ptr<Data const> _data;
	mutable std::atomic<int>    _refs{1};
};

// Proves the machine against store's current versions and lays it out (the proof
// is docs/definition.md, "Prepare"). A refusal is an entry in record.validation
// for each clause that fails, at the path CheckMachine names, and the answer is
// null. report, if given, is cleared and, if the machine is accepted, holds every
// run outside a clause's domain as an orphan, clause by clause in list order.
counted_ptr<Machine const> Prepare(create_machine const& definition, relation_store const& store,
	std::vector<run_note>* report, load_record& record);

}

#endif // TABULAR_MACHINE_H
