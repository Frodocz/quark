#include "quark/utils/FixedString.h"

#include <gtest/gtest.h>

#include "QuarkTest.h"

#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <type_traits>

namespace {

using quark::FixedString;

static_assert(std::is_trivially_copyable_v<FixedString<64>>);
static_assert(sizeof(FixedString<64>) == 66);                  // 64 chars, the NUL, a 1-byte size
static_assert(sizeof(FixedString<300>) == 304);                // 2-byte size past 255, aligned
static_assert(FixedString<7>("BTCUSDT").size() == 7);          // a literal that just fits
static_assert(!std::is_constructible_v<FixedString<6>, const char (&)[8]>);  // a literal too long: compile error
static_assert(!std::is_assignable_v<FixedString<6>&, const char (&)[8]>);
static_assert(std::is_constructible_v<FixedString<6>, std::string_view>);   // runtime strings: checked at run time
static_assert(!std::is_convertible_v<std::string, FixedString<8>>);           // runtime strings: explicit
static_assert(FixedString<8>("BTC") == "BTC");

TEST(FixedString, LiteralsAndViews) {
    FixedString<16> s = "BTCUSDT";
    EXPECT_EQ(s.size(), 7U);
    EXPECT_FALSE(s.empty());
    EXPECT_EQ(s.view(), "BTCUSDT");
    EXPECT_STREQ(s.c_str(), "BTCUSDT");
    EXPECT_EQ(FixedString<16>::capacity(), 16U);
    const std::string_view v = s;  // implicit
    EXPECT_EQ(v, "BTCUSDT");
    EXPECT_EQ(s.str(), std::string("BTCUSDT"));
    s = "ETH";
    EXPECT_EQ(s, "ETH");
    s.clear();
    EXPECT_TRUE(s.empty());
    EXPECT_STREQ(s.c_str(), "");
}

TEST(FixedString, CharArrayStopsAtItsNul) {
    char buf[16] = {};
    std::memcpy(buf, "abc", 3);
    const FixedString<15> s(buf);
    EXPECT_EQ(s.size(), 3U);
}

TEST(FixedString, AssignRefusesWhatDoesNotFit) {
    FixedString<4> s = "abc";
    EXPECT_TRUE(s.assign("wxyz"));
    EXPECT_EQ(s, "wxyz");
    EXPECT_FALSE(s.assign("12345"));
    EXPECT_EQ(s, "wxyz");  // unchanged
    EXPECT_TRUE(s.assign(""));
    EXPECT_TRUE(s.empty());
}

TEST(FixedString, RuntimeStringThatDoesNotFitIsAnError) {
    const std::string long_name(9, 'x');
    FixedString<8> s;
    QUARK_EXPECT_ERROR(s = long_name, "9 chars don't fit in 8");
    QUARK_EXPECT_ERROR([[maybe_unused]] const FixedString<8> t{long_name}, "don't fit");
    s = std::string(8, 'y');
    EXPECT_EQ(s.size(), 8U);
}

TEST(FixedString, BytesAfterTheSizeAreZero) {
    FixedString<16> a = "Binance_Spot";
    a = "BTC";
    const FixedString<16> b = "BTC";
    EXPECT_EQ(std::memcmp(&a, &b, sizeof a), 0);
    EXPECT_EQ(a.c_str()[3], '\0');
}

TEST(FixedString, ComparesWithEveryStringType) {
    const FixedString<16> s = "BTCUSDT";
    const std::string str = "BTCUSDT";
    EXPECT_TRUE(s == str);
    EXPECT_TRUE(str == s);
    EXPECT_TRUE(s == std::string_view("BTCUSDT"));
    EXPECT_TRUE(std::string_view("BTCUSDT") == s);
    EXPECT_TRUE(s == "BTCUSDT");
    EXPECT_TRUE("BTCUSDT" == s);
    EXPECT_TRUE(s != "BTCUSDC");
    EXPECT_TRUE(s == FixedString<64>("BTCUSDT"));  // another capacity, through string_view
    EXPECT_TRUE(s < "ETHUSDT");
    EXPECT_TRUE(FixedString<16>("A") < FixedString<16>("B"));
}

TEST(FixedString, WorksAsAnOrderedMapKey) {
    std::map<FixedString<16>, int, std::less<>> m;
    m.emplace("ETHUSDT", 2);
    m.emplace("BTCUSDT", 1);
    EXPECT_EQ(m.begin()->first, "BTCUSDT");
    EXPECT_EQ(m.find(std::string_view("ETHUSDT"))->second, 2);
}

TEST(FixedString, CopiesAreIndependent) {
    FixedString<16> a = "abc";
    FixedString<16> b = a;
    b = "xyz";
    EXPECT_EQ(a, "abc");
    EXPECT_EQ(b, "xyz");
}

}  // namespace
