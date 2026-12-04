#include <gtest/gtest.h>
#include "../src/csv_cells.h"

#include <string>

using tabular::detail::hash_names;

TEST(HashNames, ZeroIsRefusedAndRepeatsAreNot)
{
	hash_names  names;
	std::string why;
	EXPECT_FALSE(names.Note("anything", 0, 3, why));
	EXPECT_TRUE(why.find("hashes to 0") != std::string::npos) << why;
	EXPECT_TRUE(names.Note("a", 7, 4, why));
	EXPECT_TRUE(names.Note("a", 7, 9, why)) << "the same text again is a key, not a collision";
	EXPECT_FALSE(names.Note("b", 7, 10, why));
	EXPECT_TRUE(why.find("'a' on line 4") != std::string::npos) << why;
}
