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
// supplies, and four ordered lists of clauses, each clause one read of one
// best, or or weighted table. Like the schema commands these are views, valid only during the
// call that consumes them, and names are resolved against the schema then.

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
	// The clause this one overrides (Part 4 of the commands-and-messages
	// spec): the one directly before it in the same list, by position;
	// UINT32_MAX for none. An override is a left outer join with a coalesce:
	// it runs when the clause it overrides answered; a key tuple its table
	// has no run for is a miss (NULL), which writes nothing, emits nothing,
	// holds nothing and is not reported, so its table need not be total; a
	// hit writes its sets over that clause's and its emit replaces that
	// clause's. A later clause reading the overridden clause reads the
	// coalesced answer: the override's row's column of the same name when the
	// override hit and its table has one, else the overridden clause's. The
	// two give way level by level (owner, 2026-10-20): at each blanking of the
	// overridden clause's fall-through keys the override is tried first, so a
	// run the override finds less specifically than that clause's is a miss
	// too, and the override falls through on each of those keys, read from the
	// same source; its own fall-through keys give way first.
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
// member to another (a bridge, which replaces that column's exit and entry).
// Bridge is last, so the other lists keep their draw sites.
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
	// Named and typed like a table's inputs, and Hash or Int too, since a
	// machine input may feed a key. Every input is read by a getter the host
	// resolves. A message handler is an ordinary machine whose inputs are its
	// message type's payload, and the host steps it once per message; Tabular
	// has no message concept (commands-and-messages spec, Part 3).
	std::span<add_input const>  inputs;
	std::span<add_clause const> create;
	std::span<add_clause const> entry;
	std::span<add_clause const> step;
	std::span<add_clause const> exit;
	// Each bridges one hash state column c: it binds a key to left.<c> (the state
	// left) and a key to state.<c> (the state entered), and runs on a step that
	// changed c. A hit is c's whole transition, so c's exit and entry clauses do
	// not run; a key tuple with no run is a miss ("no bridge"), not a hold.
	std::span<add_clause const> bridge;
	// The file line of the machine's bracket, which a refusal of its state or inputs names; 0 when
	// built by hand.
	uint32_t                    line = 0;
};

// Whether definition is well formed against the schema: every name it uses
// exists, each clause reads a best, an or or a weighted table, every key and
// table input of each clause is bound once to a source of its type, sources
// name only earlier clauses, a literal for a ranged input is finite and in its
// range, sets read value columns of the state column's type, emit names a
// command column, an or clause is read only through its output and emits
// nothing, an entry, exit or bridge clause sets no hash state column, a left.<c>
// source is read only by a bridge clause, a bridge clause keys on left.<c> and
// state.<c> of exactly one hash column c, neither of them a fall-through key,
// overrides nothing and reads left only of c, each hash
// state's initial value is a member, and no ordinary key reads a clause's
// fall-through key, which may answer blank. An override directly follows the
// clause it overrides, sets only state columns that clause sets, emits only
// if it emits, neither it nor that clause reads an or table, that clause is
// not itself an override and always answers for want of no run (each of its
// keys closed by its source, or a fall-through key), the override falls
// through on each of that clause's fall-through keys from the same source,
// and no clause reads an
// override directly (it reads the coalesced answer through the clause
// overridden). No rows are read.
// Prepare checks this first.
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

	void AddRef() const { _refs.fetch_add(1, std::memory_order_relaxed); }
	void Release() const;

private:
	friend struct machine_access;
	struct Data;
	explicit Machine(std::unique_ptr<Data>&& data);

	std::unique_ptr<Data const> _data;
	mutable std::atomic<int>    _refs{1};
};

// Proves the machine and lays it out. For each clause, its key domain is read
// from its sources: a hash state column is closed by its members, an earlier
// best or weighted clause by the values its rows can answer, a literal is one
// value; any other source (a machine input, an int or double state column, an
// or clause's flags) closes nothing, and the key keeps the table's declared
// domain (an or or a weighted table declares none: its rows; fall-through
// keys the run with them all blank per tuple of the other keys, plus the runs
// keyed on values). A fall-through key is always open: whatever its source,
// keys with no run fall through to blanks. On a best table
// every tuple of that domain must have a run that is total over the table's
// inputs, with no dead row and no two owners' rows overlapping, which is the
// check a load makes, over this domain instead of the table's; on a weighted
// table every tuple must have a run; an or table answers 0 for a tuple with no
// run. An override or a bridge clause's table need not be total: its domain is
// cut to the tuples its rows have a run for, and each of those runs is proved as a
// best or weighted clause's is; a tuple with none is a miss at run time. A step
// clause's command is for staying (it is not returned on a step that changed a
// hash column the clause sets), so a step row that always changes one is refused
// when it carries a command other than `()`: its key for the column (bound to
// state.<c>) and its set cell both non-blank and different. A
// key closed by an overridden clause also takes the values its override's
// same-named column can answer. Every hash a set can write must be a member of its state column. A
// refusal is an entry in record.validation for each clause that fails, at the
// path CheckMachine names, and the answer is null; a clause that reads a
// clause already refused adds none. report, if given, is cleared and, if the
// machine is accepted, holds every run outside a clause's domain as an orphan,
// clause by clause in list order.
counted_ptr<Machine const> Prepare(create_machine const& definition, relation_store const& store,
	std::vector<run_note>* report, load_record& record);

}

#endif // TABULAR_MACHINE_H
