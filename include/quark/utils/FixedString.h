#pragma once

#include "quark/Attributes.h"
#include "quark/QuarkError.h"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

QUARK_BEGIN_NAMESPACE

/**
 * A string of at most Capacity chars stored inline: no allocation, trivially copyable (so a struct of them
 * can be memcpy'd, put in shared memory or a journal), and always NUL-terminated (c_str()). For names with a
 * known bound: tickers, coins, account names, exchange order ids.
 *
 * - From a string literal or char array: checked at compile time that it fits (`FixedString<8> s = "BTCUSDT";`).
 * - From a runtime string: assign() returns false and leaves the string unchanged when it doesn't fit, for
 *   input (a symbol file, an exchange message); the explicit constructor and operator= treat that as a bug
 *   (QuarkError, fatal with QUARK_NO_EXCEPTIONS).
 * - Converts implicitly to std::string_view, so it passes to functions taking one, and compares with strings.
 *   To log or format it, pass view(): the formatting backends don't know the type.
 *
 * The bytes after size() are always 0, so two equal strings are equal bytes, whatever they held before.
 */
template <std::size_t Capacity>
class FixedString {
    static_assert(Capacity > 0 && Capacity <= std::numeric_limits<uint16_t>::max());
    using Size = std::conditional_t<Capacity <= std::numeric_limits<uint8_t>::max(), uint8_t, uint16_t>;

    template <std::size_t N>
    static constexpr std::size_t length_of(const char (&s)[N]) noexcept {
        std::size_t n = 0;
        while (n < N && s[n] != '\0') ++n;
        return n;
    }

public:
    static constexpr std::size_t kCapacity = Capacity;

    constexpr FixedString() noexcept = default;

    /// A string literal or char array (up to its first NUL) that can't be too long: checked at compile time.
    template <std::size_t N>
        requires(N <= Capacity + 1)
    constexpr FixedString(const char (&s)[N]) noexcept {  // NOLINT(google-explicit-constructor): literals
        assign_fitting(s, length_of(s));
    }

    /// A literal that is too long doesn't compile (rather than reaching the runtime check below).
    template <std::size_t N>
        requires(N > Capacity + 1)
    FixedString(const char (&s)[N]) = delete;

    /// A runtime string that must fit: longer is a QuarkError. For input that may not fit, use assign().
    explicit FixedString(std::string_view s) { *this = s; }

    template <std::size_t N>
        requires(N <= Capacity + 1)
    constexpr FixedString& operator=(const char (&s)[N]) noexcept {
        assign_fitting(s, length_of(s));
        return *this;
    }
    template <std::size_t N>
        requires(N > Capacity + 1)
    FixedString& operator=(const char (&s)[N]) = delete;

    /// Longer than Capacity is a QuarkError (fatal with QUARK_NO_EXCEPTIONS); for input, use assign().
    FixedString& operator=(std::string_view s) {
        if (!assign(s)) [[unlikely]] {
            QUARK_THROW(QuarkError{"FixedString: " + std::to_string(s.size()) + " chars don't fit in " +
                                   std::to_string(Capacity)});
        }
        return *this;
    }

    /// Replaces the contents with `s`; false (and unchanged) if it is longer than Capacity.
    [[nodiscard]] constexpr bool assign(std::string_view s) noexcept {
        if (s.size() > Capacity) return false;
        assign_fitting(s.data(), s.size());
        return true;
    }

    constexpr void clear() noexcept { assign_fitting(nullptr, 0); }

    [[nodiscard]] constexpr const char* data() const noexcept { return data_; }
    [[nodiscard]] constexpr const char* c_str() const noexcept { return data_; }
    [[nodiscard]] constexpr std::size_t size() const noexcept { return size_; }
    [[nodiscard]] constexpr std::size_t length() const noexcept { return size_; }
    [[nodiscard]] constexpr bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }
    [[nodiscard]] constexpr char operator[](std::size_t i) const noexcept { return data_[i]; }

    [[nodiscard]] constexpr std::string_view view() const noexcept { return {data_, size_}; }
    constexpr operator std::string_view() const noexcept { return view(); }  // NOLINT(google-explicit-constructor)
    /// Cold path: allocates when longer than std::string's inline buffer.
    [[nodiscard]] std::string str() const { return std::string(view()); }

    friend constexpr bool operator==(const FixedString& a, const FixedString& b) noexcept { return a.view() == b.view(); }
    friend constexpr bool operator==(const FixedString& a, std::string_view b) noexcept { return a.view() == b; }
    template <std::size_t N>
    friend constexpr bool operator==(const FixedString& a, const char (&b)[N]) noexcept {
        return a.view() == std::string_view(b, length_of(b));
    }
    friend constexpr std::strong_ordering operator<=>(const FixedString& a, const FixedString& b) noexcept {
        return a.view() <=> b.view();
    }
    friend constexpr std::strong_ordering operator<=>(const FixedString& a, std::string_view b) noexcept {
        return a.view() <=> b;
    }
    template <std::size_t N>
    friend constexpr std::strong_ordering operator<=>(const FixedString& a, const char (&b)[N]) noexcept {
        return a.view() <=> std::string_view(b, length_of(b));
    }

private:
    // n <= Capacity. Zeroes what the previous contents used beyond n, which keeps the bytes after size() 0.
    constexpr void assign_fitting(const char* s, std::size_t n) noexcept {
        const std::size_t old = size_;
        if (std::is_constant_evaluated()) {
            for (std::size_t i = 0; i < n; ++i) data_[i] = s[i];
            for (std::size_t i = n; i < old; ++i) data_[i] = '\0';
        } else {
            // memmove: `s` may be a part of this string (s.assign(s.view().substr(1)))
            if (n != 0) std::memmove(data_, s, n);
            if (old > n) std::memset(data_ + n, 0, old - n);
        }
        size_ = static_cast<Size>(n);
    }

    char data_[Capacity + 1] = {};
    Size size_ = 0;
};

QUARK_END_NAMESPACE
