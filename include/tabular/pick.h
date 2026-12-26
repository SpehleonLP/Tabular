#ifndef TABULAR_PICK_H
#define TABULAR_PICK_H

#include "tabular/relation.h"

#include <optional>
#include <span>
#include <vector>

namespace tabular
{

// What a pick is given. Keys select the key run (the table's leading order
// columns); inputs are the table's declared inputs in order, which the caller
// resolved, since Tabular resolves no names; this_in goes to the row's script
// condition.
struct pick_query
{
	std::span<cell const> keys;
	std::span<cell const> inputs;
	void const*           this_in = nullptr;
	// The inputs' previous values, parallel to inputs, which an edge band
	// compares against: required (and checked as inputs are) for a table with
	// an edge, and otherwise empty or ignored.
	std::span<cell const> previous = {};
};

// A query matches the table it is given: the pick the table was declared with,
// one key per key column, one input per declared input, and previous values
// for a table with an edge. Each pick asserts it, since the caller reads them
// off the table's definition. What a pick can refuse is a value: an input a
// running script drove to NaN or to a flag set wider than 32 bits, a Hash or
// Flags key that is not a 32-bit value (a script's signed field sign-extends),
// or a script condition that cannot answer. PickWeighted has no inputs and no
// conditions, so a bad key is all it can refuse.
//
// A script condition that cannot answer fails the pick with its error; it is
// never read as "does not hold". The rules of each pick (bands, ranking, edges,
// the OR, the draw) are in docs/definition.md.
//
// PickBest: the best row of the key run, or empty when no row holds.
tl::expected<std::optional<size_t>, ErrorContext> PickBest(TableVersion const& version, pick_query const& query);
tl::expected<std::optional<size_t>, ErrorContext> PickBest(relation_store const& store, uint32_t table, pick_query const& query);

// Every row of the key run that holds, in row order.
tl::expected<std::vector<size_t>, ErrorContext> PickAll(TableVersion const& version, pick_query const& query);
tl::expected<std::vector<size_t>, ErrorContext> PickAll(relation_store const& store, uint32_t table, pick_query const& query);

// The OR of the output column over every row of the key run that holds; 0 when
// none does.
tl::expected<uint32_t, ErrorContext> PickOr(TableVersion const& version, pick_query const& query);
tl::expected<uint32_t, ErrorContext> PickOr(relation_store const& store, uint32_t table, pick_query const& query);

// PickWeighted: one row of the key run drawn by weight with Draw(seed, site);
// empty only when the key has no run. Nothing is tested first.
tl::expected<std::optional<size_t>, ErrorContext> PickWeighted(TableVersion const& version, pick_query const& query,
	uint64_t seed, uint64_t site);
tl::expected<std::optional<size_t>, ErrorContext> PickWeighted(relation_store const& store, uint32_t table,
	pick_query const& query, uint64_t seed, uint64_t site);

// What a bridge pick answered: Hit, the first row of the target's run whose from
// and gates all hold; Pending, no row hits but at least one fails only on the
// wait gate; Miss, neither.
enum class bridge_outcome : uint8_t { Hit, Pending, Miss };

struct bridge_answer
{
	bridge_outcome outcome   = bridge_outcome::Miss;
	size_t         row       = SIZE_MAX;   // Hit: the row; Pending: the last row held but for the wait gate
	uint32_t       wait_bits = 0;          // Pending: the wait-gate bits of every row still waiting
};

// PickBridge: keys = {to}; inputs in declared order (the from input as a hash
// cell, each gate's input as a flags cell). A row's from holds when it is 0
// (any) or equals the input; a gate holds when its bits are 0 or share a bit
// with the input. Rows are tried in row order and the first that holds wins, so
// an earlier wildcard beats a later specific row. It cannot fail: the query
// matches the table's shape (asserted) and its flag inputs fit 32 bits
// (asserted), as the caller reads them off a table that declared them. Allocates
// nothing.
bridge_answer PickBridge(TableVersion const& version, pick_query const& query);

// A table version whose evaluation never runs script, so a pick needs no script
// context: it has no condition column, the only part of a table that calls one.
// Only PlainTable mints one. Move-only: a copy would be a hidden AddRef.
class plain_table
{
public:
	plain_table(plain_table&&) = default;
	plain_table& operator=(plain_table&&) = default;
	plain_table(plain_table const&) = delete;
	plain_table& operator=(plain_table const&) = delete;
	TableVersion const& version() const;
private:
	friend std::optional<plain_table> PlainTable(counted_ptr<TableVersion const>&& version, load_record& record);
	explicit plain_table(counted_ptr<TableVersion const>&& version);
	counted_ptr<TableVersion const> _version;
};

// The version as a plain table, or empty with validation Errors in record: one
// at {table name, column name} for the column whose evaluation would run script,
// and one at {table name} for a table with a fall-through key and more keys than
// a plain pick retries on the stack (16), since a plain pick allocates nothing.
std::optional<plain_table> PlainTable(counted_ptr<TableVersion const>&& version, load_record& record);

// The checked picks' answers, for a table whose evaluation never runs script. The query must
// match the table's shape, and its keys and inputs must be values the checked
// pick would accept: no NaN for a ranged input, no infinity for a cyclic one,
// flag sets and hash or flag keys that fit 32 bits widened without sign. All of
// it is asserted, as PickBridge asserts it, because a host reads them off its
// own state. They allocate nothing.
std::optional<size_t> PickBest(plain_table const& table, pick_query const& query);
uint32_t              PickOr(plain_table const& table, pick_query const& query);
std::optional<size_t> PickWeighted(plain_table const& table, pick_query const& query, uint64_t seed, uint64_t site);

}

#endif // TABULAR_PICK_H
