#include "quark/utils/HashMap.h"
#include "quark/utils/FixedString.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>
#include <vector>

// Counts heap allocations: lookups by view must not build a std::string. As in TimerQueueTest.cpp, every
// non-aligned form is replaced, so each new/delete pair agrees on malloc/free (the aligned forms keep their
// default, self-consistent implementation).
#if defined(__GNUC__) && !defined(__clang__)
    // GCC flags the malloc/free pairing of the replaced operators below as mismatched
    #pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
static std::atomic<std::size_t> g_allocations{0};

static void* counted_malloc(std::size_t n) noexcept {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    return std::malloc(n == 0 ? 1 : n);
}
[[noreturn]] static void out_of_memory() {
#if defined(__cpp_exceptions)
    throw std::bad_alloc();
#else
    std::abort();  // what operator new does in a build without exceptions
#endif
}
void* operator new(std::size_t n) {
    if (void* p = counted_malloc(n)) return p;
    out_of_memory();
}
void* operator new[](std::size_t n) {
    if (void* p = counted_malloc(n)) return p;
    out_of_memory();
}
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return counted_malloc(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return counted_malloc(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

namespace {

using quark::HashMap;
using quark::HashSet;
using quark::StringHashMap;
using quark::StringViewHashMap;

TEST(HashMap, BasicMapOperations) {
    HashMap<uint32_t, int> m;
    EXPECT_TRUE(m.try_emplace(7, 70).second);
    EXPECT_FALSE(m.try_emplace(7, 71).second);  // already there: unchanged
    m[8] = 80;
    m.insert_or_assign(7, 72);
    ASSERT_EQ(m.size(), 2U);
    EXPECT_EQ(m.find(7)->second, 72);
    EXPECT_EQ(m.at(8), 80);
    EXPECT_TRUE(m.contains(8));
    EXPECT_EQ(m.find(9), m.end());
    EXPECT_EQ(m.erase(7), 1U);
    EXPECT_EQ(m.erase(7), 0U);
    EXPECT_EQ(m.size(), 1U);
}

TEST(HashMap, IteratesInInsertionOrderUntilAnErase) {
    HashMap<int, int> m;
    for (int k : {50, 10, 40, 20, 30}) m.try_emplace(k, k);
    std::vector<int> keys;
    for (const auto& [k, v] : m) keys.push_back(k);
    EXPECT_EQ(keys, (std::vector<int>{50, 10, 40, 20, 30}));

    // erase moves the last value into the hole: the documented reason not to keep references
    m.erase(10);
    keys.clear();
    for (const auto& [k, v] : m) keys.push_back(k);
    EXPECT_EQ(keys, (std::vector<int>{50, 30, 40, 20}));
}

TEST(HashMap, ReserveThenInsertDoesNotAllocate) {
    HashMap<uint64_t, uint64_t> m;
    m.reserve(1000);
    const std::size_t before = g_allocations.load();
    for (uint64_t i = 0; i < 1000; ++i) m.try_emplace(i * 0x9E3779B97F4A7C15ULL, i);
    EXPECT_EQ(g_allocations.load(), before);
    EXPECT_EQ(m.size(), 1000U);
    for (uint64_t i = 0; i < 1000; ++i) ASSERT_EQ(m.find(i * 0x9E3779B97F4A7C15ULL)->second, i);
}

TEST(HashMap, StringHashMapLooksUpByViewWithoutAllocating) {
    StringHashMap<int> m;
    m.try_emplace("Binance_LinearSwap_BTCUSDT", 1);  // longer than std::string's inline buffer
    m.try_emplace("Bitget_LinearSwap_ETHUSDT", 2);

    const std::string_view key = "Binance_LinearSwap_BTCUSDT";
    const quark::FixedString<64> fixed = "Bitget_LinearSwap_ETHUSDT";
    const char array[] = "Binance_LinearSwap_BTCUSDT";
    const std::size_t before = g_allocations.load();
    EXPECT_EQ(m.find(key)->second, 1);
    EXPECT_EQ(m.find(fixed.view())->second, 2);
    EXPECT_EQ(m.find(std::string_view(array))->second, 1);
    EXPECT_TRUE(m.contains(std::string_view("Bitget_LinearSwap_ETHUSDT")));
    EXPECT_EQ(m.find(std::string_view("Binance_LinearSwap_ETHUSDT")), m.end());
    EXPECT_EQ(g_allocations.load(), before);
}

TEST(HashMap, StringHashIsTheSameForEveryStringType) {
    const quark::StringHash h;
    const std::string s = "BTCUSDT";
    EXPECT_EQ(h(s), h(std::string_view("BTCUSDT")));
    EXPECT_EQ(h(quark::FixedString<16>("BTCUSDT")), h(s));
    EXPECT_NE(h(std::string_view("BTCUSDT")), h(std::string_view("BTCUSDC")));
}

TEST(HashMap, StringViewHashMapKeysPointIntoTheirOwner) {
    const std::vector<std::string> names = {"Binance_LinearSwap_BTCUSDT", "Bitget_LinearSwap_BTCUSDT"};
    StringViewHashMap<std::size_t> by_name;
    for (std::size_t i = 0; i < names.size(); ++i) by_name.try_emplace(names[i], i);
    const std::string probe = "Bitget_LinearSwap_BTCUSDT";  // another buffer, same characters
    EXPECT_EQ(by_name.find(probe)->second, 1U);
    EXPECT_EQ(by_name.find(probe)->first.data(), names[1].data());
}

TEST(HashMap, HashSetAndEnumKeys) {
    enum class Venue : uint8_t { Binance, Bitget };
    HashSet<Venue> venues;
    EXPECT_TRUE(venues.insert(Venue::Bitget).second);
    EXPECT_FALSE(venues.insert(Venue::Bitget).second);
    EXPECT_TRUE(venues.contains(Venue::Bitget));
    EXPECT_FALSE(venues.contains(Venue::Binance));
}

}  // namespace
