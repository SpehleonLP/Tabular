#include <gtest/gtest.h>
#include "record_matchers.h"
#include "tabular/relation.h"

#include <string>
#include <string_view>
#include <vector>

using namespace tabular;
using namespace tabular_test;

namespace
{

add_column const kSpawnColumns[] = {
	{"package", column_type::Hash,   true},
	{"section", column_type::Hash,   true},
	{"x",       column_type::Double, false},
	{"y",       column_type::Double, false},
};

outcome<schema> BuildOne(create_table const& table)
{
	return BuildSchema(std::span<create_table const>(&table, 1));
}

outcome<schema> SpawnPointsWith(order_by const& order)
{
	return BuildOne(create_table{"spawn_points", kSpawnColumns, &order});
}

}

TEST(RelationSchema, EmptyListBuildsNoTables)
{
	auto s = BuildSchema({});
	ASSERT_TRUE(s.has_value()) << s.text();
	EXPECT_TRUE(s->tables().empty());
}

TEST(RelationSchema, TablesAndColumnsKeepTheirOrder)
{
	add_column const rules[] = {
		{"when", column_type::Condition, false},
		{"then", column_type::Command,   false},
	};
	create_table const tables[] = {
		{"spawn_points", kSpawnColumns},
		{"rules", rules},
	};
	auto s = BuildSchema(tables);
	ASSERT_TRUE(s.has_value()) << s.text();
	ASSERT_EQ(s->tables().size(), 2u);

	table_def const& t = s->tables()[0];
	EXPECT_EQ(t.name, "spawn_points");
	ASSERT_EQ(t.columns.size(), 4u);
	EXPECT_EQ(t.columns[0].name, "package");
	EXPECT_EQ(t.columns[0].type, column_type::Hash);
	EXPECT_TRUE(t.columns[0].key);
	EXPECT_EQ(t.columns[3].name, "y");
	EXPECT_EQ(t.columns[3].type, column_type::Double);
	EXPECT_FALSE(t.columns[3].key);

	table_def const& r = s->tables()[1];
	EXPECT_EQ(r.name, "rules");
	EXPECT_EQ(r.columns[0].type, column_type::Condition);
	EXPECT_EQ(r.columns[1].type, column_type::Command);
}

TEST(RelationSchema, CommandViewsNeedNotOutliveTheBuild)
{
	outcome<schema> s;
	{
		std::string name   = "temporary";
		std::string column = "n";
		add_column const columns[] = {{column, column_type::Int, false}};
		s = BuildOne(create_table{name, columns});
		name.assign("overwritten");
		column.assign("z");
	}
	ASSERT_TRUE(s.has_value()) << s.text();
	EXPECT_EQ(s->tables()[0].name, "temporary");
	EXPECT_EQ(s->tables()[0].columns[0].name, "n");
}

TEST(RelationSchema, FindTableAndColumnByName)
{
	auto s = BuildOne(create_table{"spawn_points", kSpawnColumns});
	ASSERT_TRUE(s.has_value()) << s.text();

	auto table = s->FindTable("spawn_points");
	ASSERT_TRUE(table.has_value());
	EXPECT_EQ(*table, 0u);

	auto column = s->FindColumn(*table, "y");
	ASSERT_TRUE(column.has_value());
	EXPECT_EQ(*column, 3u);

	EXPECT_FALSE(s->FindTable("nope").has_value());
	EXPECT_FALSE(s->FindColumn(*table, "z").has_value());
}

TEST(RelationSchema, DuplicateTableNameIsRefused)
{
	add_column const columns[] = {{"n", column_type::Int, false}};
	create_table const tables[] = {{"a", columns}, {"a", columns}};
	auto s = BuildSchema(tables);
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "is defined twice", "table a")) << s.text();
}

TEST(RelationSchema, DuplicateColumnNameIsRefused)
{
	add_column const columns[] = {{"n", column_type::Int, false}, {"n", column_type::Double, false}};
	auto s = BuildOne(create_table{"a", columns});
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "declared twice", "n")) << s.text();
}

TEST(RelationSchema, EmptyNamesAreRefused)
{
	add_column const columns[] = {{"n", column_type::Int, false}};
	EXPECT_FALSE(BuildOne(create_table{"", columns}).has_value());

	add_column const unnamed[] = {{"", column_type::Int, false}};
	EXPECT_FALSE(BuildOne(create_table{"a", unnamed}).has_value());
}

TEST(RelationSchema, TableWithoutColumnsIsRefused)
{
	auto s = BuildOne(create_table{"bare", {}});
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "has no columns", "table bare")) << s.text();
}

TEST(RelationSchema, OnlyHashFlagsAndIntCanBeKeys)
{
	for (column_type type : {column_type::Double, column_type::Condition, column_type::Command})
	{
		add_column const columns[] = {{"k", type, true}};
		auto s = BuildOne(create_table{"a", columns});
		ASSERT_FALSE(s.has_value());
		EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "cannot be a key", "k")) << s.text();
	}
	for (column_type type : {column_type::Hash, column_type::Flags, column_type::Int})
	{
		add_column const columns[] = {{"k", type, true}};
		EXPECT_TRUE(BuildOne(create_table{"a", columns}).has_value());
	}
}

TEST(RelationSchema, OrderIsRecorded)
{
	uint32_t const columns[] = {1, 0};
	auto s = SpawnPointsWith(order_by{columns, true});
	ASSERT_TRUE(s.has_value()) << s.text();
	table_def const& t = s->tables()[0];
	ASSERT_EQ(t.order.size(), 2u);
	EXPECT_EQ(t.order[0], 1u);
	EXPECT_EQ(t.order[1], 0u);
	EXPECT_TRUE(t.unique);
}

TEST(RelationSchema, TableWithoutOrderKeepsInsertionOrder)
{
	auto s = BuildOne(create_table{"spawn_points", kSpawnColumns});
	ASSERT_TRUE(s.has_value()) << s.text();
	EXPECT_EQ(s->tables()[0].order.size(), 0u);
	EXPECT_FALSE(s->tables()[0].unique);
}

TEST(RelationSchema, BadOrdersAreRefused)
{
	auto noColumns = SpawnPointsWith(order_by{{}, false});
	ASSERT_FALSE(noColumns.has_value());
	EXPECT_TRUE(HasErrorAtSegment(noColumns.record, "validation", "names no columns", "table spawn_points")) << noColumns.text();

	uint32_t const missing[] = {9};
	auto missingColumn = SpawnPointsWith(order_by{missing, false});
	ASSERT_FALSE(missingColumn.has_value());
	EXPECT_TRUE(HasError(missingColumn.record, "validation", "9")) << missingColumn.text();

	uint32_t const twice[] = {1, 1};
	auto repeated = SpawnPointsWith(order_by{twice, false});
	ASSERT_FALSE(repeated.has_value());
	EXPECT_TRUE(HasErrorAtSegment(repeated.record, "validation", "names it twice", "section")) << repeated.text();

	uint32_t const real[] = {2};
	auto onDouble = SpawnPointsWith(order_by{real, false});
	ASSERT_FALSE(onDouble.has_value());
	EXPECT_TRUE(HasErrorAtSegment(onDouble.record, "validation", "cannot be in an order", "x")) << onDouble.text();

	add_column const rules[] = {{"when", column_type::Condition, false}};
	uint32_t const first[] = {0};
	order_by const byCondition{first, false};
	auto onCondition = BuildOne(create_table{"rules", rules, &byCondition});
	ASSERT_FALSE(onCondition.has_value());
	EXPECT_TRUE(HasErrorAtSegment(onCondition.record, "validation", "cannot be in an order", "when")) << onCondition.text();
}

TEST(RelationSchema, ARefusalReportsTheTableItRefused)
{
	uint32_t const   byKey[] = {0};
	order_by const   order{byKey, false};
	add_column const fine[]   = {{"v", column_type::Int}};
	add_column const noDomain[] = {{"k", column_type::Int, true}, {"v", column_type::Int}};
	create_table const tables[] = {
		{"fine", fine},
		{"keyed", noDomain, &order, true, {}, pick_policy::Best},
	};
	auto s = BuildSchema(tables);
	ASSERT_FALSE(s.has_value());
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "no domain", "table keyed")) << s.text();
	EXPECT_EQ(ErrorCount(s.record, "validation"), 1u) << "the table that is fine adds nothing";

	auto good = BuildSchema(std::span<create_table const>(tables, 1));
	ASSERT_TRUE(good.has_value());
	EXPECT_TRUE(good.record.validation.empty());

	// A cycle is reported at the first table of the loop.
	add_column const aColumns[] = {{"k", column_type::Int, true, UINT32_MAX, {domain_kind::Column, {}, "b", "k"}},
	                               {"v", column_type::Int}};
	add_column const bColumns[] = {{"k", column_type::Int, true, UINT32_MAX, {domain_kind::Column, {}, "a", "k"}},
	                               {"v", column_type::Int}};
	create_table const looped[] = {
		{"fine", fine},
		{"a", aColumns, &order, true, {}, pick_policy::Best},
		{"b", bColumns, &order, true, {}, pick_policy::Best},
	};
	auto cycle = BuildSchema(looped);
	ASSERT_FALSE(cycle.has_value());
	EXPECT_TRUE(HasErrorAtSegment(cycle.record, "validation", "cycle", "table a")) << cycle.text();
}

TEST(RelationSchema, EveryBadTableIsReportedNotTheFirst)
{
	add_column const duplicated[] = {{"n", column_type::Int, false}, {"n", column_type::Int, false}};
	add_column const fine[]       = {{"v", column_type::Int}};
	add_column const unkeyable[]  = {{"k", column_type::Double, true}};
	create_table const tables[] = {
		{"first", duplicated},
		{"fine", fine},
		{"third", unkeyable},
		{"bare", {}},
	};
	auto s = BuildSchema(tables);
	ASSERT_FALSE(s.has_value());
	EXPECT_EQ(ErrorCount(s.record, "validation"), 3u) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "twice", "table first")) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "cannot be a key", "table third")) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "no columns", "table bare")) << s.text();
}

TEST(RelationSchema, EveryBadColumnOfATableIsReported)
{
	add_column const columns[] = {{"a", column_type::Double, true}, {"b", column_type::Condition, true}, {"c", column_type::Int}};
	auto s = BuildOne(create_table{"t", columns});
	ASSERT_FALSE(s.has_value());
	EXPECT_EQ(ErrorCount(s.record, "validation"), 2u) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "cannot be a key", "a")) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "cannot be a key", "b")) << s.text();
}

TEST(RelationSchema, ADomainNamingARefusedTableAddsNoEntryOfItsOwn)
{
	add_column const unkeyable[] = {{"k", column_type::Double, true}};
	add_column const reader[]    = {{"k", column_type::Int, true, UINT32_MAX, {domain_kind::Column, {}, "broken", "k"}},
	                                {"v", column_type::Int}};
	uint32_t const   byKey[] = {0};
	order_by const   order{byKey, false};
	create_table const tables[] = {
		{"broken", unkeyable},
		{"reader", reader, &order, true, {}, pick_policy::Best},
	};
	auto s = BuildSchema(tables);
	ASSERT_FALSE(s.has_value());
	EXPECT_EQ(ErrorCount(s.record, "validation"), 1u) << s.text();
	EXPECT_TRUE(HasErrorAtSegment(s.record, "validation", "cannot be a key", "table broken")) << s.text();
}
