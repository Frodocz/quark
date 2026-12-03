#include "quark/utils/FlatMap.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using quark::FlatMap;

template <class M>
std::vector<int> keys_of(const M& m) {
    std::vector<int> keys;
    for (const auto& [k, v] : m) keys.push_back(k);
    return keys;
}

TEST(FlatMap, KeepsKeysSorted) {
    FlatMap<int, std::string> m;
    for (int k : {30, 10, 50, 20, 40}) EXPECT_TRUE(m.try_emplace(k, std::to_string(k)).second);
    EXPECT_EQ(keys_of(m), (std::vector<int>{10, 20, 30, 40, 50}));
    EXPECT_FALSE(m.try_emplace(30, "again").second);
    EXPECT_EQ(m.find(30)->second, "30");
    EXPECT_EQ(m.find(35), m.end());
    EXPECT_EQ(m.lower_bound(35)->first, 40);
    EXPECT_EQ(m.upper_bound(40)->first, 50);
    EXPECT_EQ(m.upper_bound(50), m.end());
}

TEST(FlatMap, InsertOrAssignAndSubscript) {
    FlatMap<uint32_t, double> m;
    EXPECT_TRUE(m.insert_or_assign(5U, 1.5).second);
    EXPECT_FALSE(m.insert_or_assign(5U, 2.5).second);
    EXPECT_DOUBLE_EQ(m.find(5U)->second, 2.5);
    m[7] += 3;  // value-initialized first
    EXPECT_DOUBLE_EQ(m[7], 3.0);
    EXPECT_EQ(m.size(), 2U);
    EXPECT_TRUE(m.insert({1U, 0.5}).second);
    EXPECT_EQ(m.begin()->first, 1U);
}

TEST(FlatMap, GetReturnsAPointerOrNull) {
    FlatMap<int, int> m{{2, 20}, {1, 10}};
    ASSERT_NE(m.get(2), nullptr);
    EXPECT_EQ(*m.get(2), 20);
    int* one = m.get(1);
    ASSERT_NE(one, nullptr);
    *one = 11;
    EXPECT_EQ(m.find(1)->second, 11);
    EXPECT_EQ(m.get(3), nullptr);
    const auto& c = m;
    const int* const_one = c.get(1);
    ASSERT_NE(const_one, nullptr);
    EXPECT_EQ(*const_one, 11);
}

TEST(FlatMap, ErasesByKeyIteratorAndPredicate) {
    FlatMap<int, int> m{{1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5}};
    EXPECT_EQ(m.erase(3), 1U);
    EXPECT_EQ(m.erase(3), 0U);
    m.erase(m.begin());
    EXPECT_EQ(keys_of(m), (std::vector<int>{2, 4, 5}));
    EXPECT_EQ(m.erase_if([](const auto& e) { return e.first % 2 == 0; }), 2U);
    EXPECT_EQ(keys_of(m), (std::vector<int>{5}));
}

TEST(FlatMap, FromUnsortedKeepsTheFirstOfDuplicates) {
    const auto m = FlatMap<int, char>::from_unsorted({{3, 'a'}, {1, 'b'}, {3, 'c'}, {2, 'd'}, {1, 'e'}});
    EXPECT_EQ(keys_of(m), (std::vector<int>{1, 2, 3}));
    EXPECT_EQ(m.find(1)->second, 'b');
    EXPECT_EQ(m.find(3)->second, 'a');

    // the initializer list does the same, as std::map's
    const FlatMap<int, char> l{{2, 'x'}, {2, 'y'}};
    EXPECT_EQ(l.size(), 1U);
    EXPECT_EQ(l.find(2)->second, 'x');
}

TEST(FlatMap, TransparentLookupOfStringKeys) {
    FlatMap<std::string, int> m{{"ETHUSDT", 2}, {"BTCUSDT", 1}};
    EXPECT_EQ(m.find(std::string_view("BTCUSDT"))->second, 1);
    EXPECT_EQ(m.find("ETHUSDT")->second, 2);
    EXPECT_TRUE(m.contains("ETHUSDT"));
    EXPECT_EQ(m.count("XRPUSDT"), 0U);
    EXPECT_EQ(m.erase(std::string_view("BTCUSDT")), 1U);
}

TEST(FlatMap, CustomCompare) {
    FlatMap<double, double, std::greater<>> bids;  // best (highest) first
    bids.try_emplace(100.0, 1);
    bids.try_emplace(101.0, 2);
    bids.try_emplace(99.5, 3);
    EXPECT_DOUBLE_EQ(bids.begin()->first, 101.0);
    EXPECT_DOUBLE_EQ(std::prev(bids.end())->first, 99.5);
}

TEST(FlatMap, AscendingInsertsAppend) {
    FlatMap<int, int> m;
    m.reserve(100);
    const auto* data = m.entries().data();
    for (int i = 0; i < 100; ++i) m.try_emplace(i, i);
    EXPECT_EQ(m.entries().data(), data);  // no reallocation, no shifting
    EXPECT_EQ(m.size(), 100U);
}

TEST(FlatMap, MatchesStdMapUnderRandomOperations) {
    std::mt19937 rng(42);
    std::uniform_int_distribution<int> key(0, 200), op(0, 3);
    FlatMap<int, int> flat;
    std::map<int, int> reference;
    for (int i = 0; i < 20000; ++i) {
        const int k = key(rng);
        switch (op(rng)) {
            case 0: EXPECT_EQ(flat.try_emplace(k, i).second, reference.try_emplace(k, i).second); break;
            case 1: EXPECT_EQ(flat.insert_or_assign(k, i).second, reference.insert_or_assign(k, i).second); break;
            case 2: EXPECT_EQ(flat.erase(k), reference.erase(k)); break;
            default: EXPECT_EQ(flat.contains(k), reference.contains(k)); break;
        }
    }
    ASSERT_EQ(flat.size(), reference.size());
    EXPECT_TRUE(std::equal(flat.begin(), flat.end(), reference.begin(),
                           [](const auto& a, const auto& b) { return a.first == b.first && a.second == b.second; }));
}

TEST(FlatMap, EqualityAndSwap) {
    FlatMap<int, int> a{{1, 1}, {2, 2}};
    FlatMap<int, int> b{{2, 2}, {1, 1}};
    EXPECT_EQ(a, b);
    FlatMap<int, int> c{{3, 3}};
    a.swap(c);
    EXPECT_EQ(a.size(), 1U);
    EXPECT_EQ(c, b);
}

}  // namespace
