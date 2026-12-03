#pragma once

#include "quark/Attributes.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

QUARK_BEGIN_NAMESPACE

/**
 * An ordered map in one sorted std::vector<std::pair<Key, Value>>: a lookup is a binary search over contiguous
 * memory, iteration a linear walk in key order, and the whole map a single allocation. For maps that are built
 * once (or change rarely) and are read often, and small ones (up to a few hundred entries) generally: per-symbol
 * limits, the positions of an account. std::map's node per entry costs an allocation and a cache miss per level.
 *
 * Inserting or erasing shifts the entries after it: O(n), and it invalidates references, pointers and iterators
 * (like any vector). Build large maps with reserve() and inserts in key order, which append, or from a vector
 * with from_unsorted(). Don't change a key through an iterator: the order is the map's invariant.
 *
 * Compare defaults to std::less<>, which is transparent: find("x") on a FlatMap<std::string, V> compares
 * against the char array without building a std::string.
 */
template <class Key, class Value, class Compare = std::less<>>
class FlatMap {
public:
    using key_type = Key;
    using mapped_type = Value;
    using value_type = std::pair<Key, Value>;
    using container_type = std::vector<value_type>;
    using size_type = std::size_t;
    using iterator = typename container_type::iterator;
    using const_iterator = typename container_type::const_iterator;
    using key_compare = Compare;

    FlatMap() = default;
    explicit FlatMap(Compare compare) : compare_(std::move(compare)) {}

    /// Duplicate keys keep the first entry, as std::map's constructor does.
    FlatMap(std::initializer_list<value_type> entries, Compare compare = Compare())
        : FlatMap(from_unsorted(container_type(entries), std::move(compare))) {}

    /// Sorts `entries` (stable, so of duplicate keys the first one stays) and drops the duplicates.
    [[nodiscard]] static FlatMap from_unsorted(container_type entries, Compare compare = Compare()) {
        FlatMap m(std::move(compare));
        const auto by_key = [&m](const value_type& a, const value_type& b) { return m.compare_(a.first, b.first); };
        std::stable_sort(entries.begin(), entries.end(), by_key);
        const auto same = [&m](const value_type& a, const value_type& b) {
            return !m.compare_(a.first, b.first) && !m.compare_(b.first, a.first);
        };
        entries.erase(std::unique(entries.begin(), entries.end(), same), entries.end());
        m.entries_ = std::move(entries);
        return m;
    }

    [[nodiscard]] iterator begin() noexcept { return entries_.begin(); }
    [[nodiscard]] iterator end() noexcept { return entries_.end(); }
    [[nodiscard]] const_iterator begin() const noexcept { return entries_.begin(); }
    [[nodiscard]] const_iterator end() const noexcept { return entries_.end(); }
    [[nodiscard]] const_iterator cbegin() const noexcept { return entries_.cbegin(); }
    [[nodiscard]] const_iterator cend() const noexcept { return entries_.cend(); }

    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
    [[nodiscard]] size_type size() const noexcept { return entries_.size(); }
    [[nodiscard]] size_type capacity() const noexcept { return entries_.capacity(); }
    void reserve(size_type n) { entries_.reserve(n); }
    void clear() noexcept { entries_.clear(); }
    void shrink_to_fit() { entries_.shrink_to_fit(); }

    /// The sorted entries, e.g. to hand them to a span or serialize them.
    [[nodiscard]] const container_type& entries() const noexcept { return entries_; }

    // ---- lookup: any key type Compare accepts

    template <class K>
    [[nodiscard]] iterator lower_bound(const K& key) {
        return std::lower_bound(entries_.begin(), entries_.end(), key,
                                [this](const value_type& e, const K& k) { return compare_(e.first, k); });
    }
    template <class K>
    [[nodiscard]] const_iterator lower_bound(const K& key) const {
        return std::lower_bound(entries_.begin(), entries_.end(), key,
                                [this](const value_type& e, const K& k) { return compare_(e.first, k); });
    }
    template <class K>
    [[nodiscard]] iterator upper_bound(const K& key) {
        return std::upper_bound(entries_.begin(), entries_.end(), key,
                                [this](const K& k, const value_type& e) { return compare_(k, e.first); });
    }
    template <class K>
    [[nodiscard]] const_iterator upper_bound(const K& key) const {
        return std::upper_bound(entries_.begin(), entries_.end(), key,
                                [this](const K& k, const value_type& e) { return compare_(k, e.first); });
    }

    template <class K>
    [[nodiscard]] iterator find(const K& key) {
        const auto it = lower_bound(key);
        return it != entries_.end() && !compare_(key, it->first) ? it : entries_.end();
    }
    template <class K>
    [[nodiscard]] const_iterator find(const K& key) const {
        const auto it = lower_bound(key);
        return it != entries_.end() && !compare_(key, it->first) ? it : entries_.end();
    }
    template <class K>
    [[nodiscard]] bool contains(const K& key) const {
        return find(key) != entries_.end();
    }
    template <class K>
    [[nodiscard]] size_type count(const K& key) const {
        return contains(key) ? 1 : 0;
    }

    /// Pointer to the value, nullptr if `key` isn't there: the common lookup without an iterator comparison.
    template <class K>
    [[nodiscard]] Value* get(const K& key) {
        const auto it = find(key);
        return it == entries_.end() ? nullptr : &it->second;
    }
    template <class K>
    [[nodiscard]] const Value* get(const K& key) const {
        const auto it = find(key);
        return it == entries_.end() ? nullptr : &it->second;
    }

    // ---- insertion: an insert past the last key appends without shifting

    /// Inserts {key, Value(args...)} if `key` isn't there; returns the entry and whether it was inserted.
    template <class... Args>
    std::pair<iterator, bool> try_emplace(const Key& key, Args&&... args) {
        return try_emplace_impl(key, std::forward<Args>(args)...);
    }
    template <class... Args>
    std::pair<iterator, bool> try_emplace(Key&& key, Args&&... args) {
        return try_emplace_impl(std::move(key), std::forward<Args>(args)...);
    }

    std::pair<iterator, bool> insert(const value_type& entry) { return try_emplace(entry.first, entry.second); }
    std::pair<iterator, bool> insert(value_type&& entry) {
        return try_emplace(std::move(entry.first), std::move(entry.second));
    }

    /// Inserts {key, value} or overwrites the value of `key`.
    template <class V>
    std::pair<iterator, bool> insert_or_assign(const Key& key, V&& value) {
        auto result = try_emplace(key, std::forward<V>(value));
        if (!result.second) result.first->second = std::forward<V>(value);
        return result;
    }
    template <class V>
    std::pair<iterator, bool> insert_or_assign(Key&& key, V&& value) {
        auto result = try_emplace(std::move(key), std::forward<V>(value));
        if (!result.second) result.first->second = std::forward<V>(value);
        return result;
    }

    /// The value of `key`, value-initialized first if it isn't there.
    Value& operator[](const Key& key)
        requires std::is_default_constructible_v<Value>
    {
        return try_emplace(key).first->second;
    }
    Value& operator[](Key&& key)
        requires std::is_default_constructible_v<Value>
    {
        return try_emplace(std::move(key)).first->second;
    }

    // ---- erasure

    iterator erase(const_iterator pos) { return entries_.erase(pos); }
    iterator erase(const_iterator first, const_iterator last) { return entries_.erase(first, last); }

    /// Number of entries erased: 0 or 1.
    template <class K>
    size_type erase(const K& key)
        requires(!std::is_convertible_v<const K&, const_iterator>)
    {
        const auto it = find(key);
        if (it == entries_.end()) return 0;
        entries_.erase(it);
        return 1;
    }

    /// Erases every entry `pred` returns true for; returns how many.
    template <class Pred>
    size_type erase_if(Pred pred) {
        return static_cast<size_type>(std::erase_if(entries_, pred));
    }

    void swap(FlatMap& other) noexcept(std::is_nothrow_swappable_v<Compare>) {
        using std::swap;
        swap(entries_, other.entries_);
        swap(compare_, other.compare_);
    }

    friend bool operator==(const FlatMap& a, const FlatMap& b) { return a.entries_ == b.entries_; }

private:
    template <class K, class... Args>
    std::pair<iterator, bool> try_emplace_impl(K&& key, Args&&... args) {
        // the common build order, ascending keys, appends without a search
        if (entries_.empty() || compare_(entries_.back().first, key)) {
            entries_.emplace_back(std::piecewise_construct, std::forward_as_tuple(std::forward<K>(key)),
                                  std::forward_as_tuple(std::forward<Args>(args)...));
            return {std::prev(entries_.end()), true};
        }
        const auto it = lower_bound(key);
        if (it != entries_.end() && !compare_(key, it->first)) return {it, false};
        const auto pos = entries_.emplace(it, std::piecewise_construct, std::forward_as_tuple(std::forward<K>(key)),
                                          std::forward_as_tuple(std::forward<Args>(args)...));
        return {pos, true};
    }

    container_type entries_;
    [[no_unique_address]] Compare compare_{};
};

QUARK_END_NAMESPACE
