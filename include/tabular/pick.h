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

}

#endif // TABULAR_PICK_H
