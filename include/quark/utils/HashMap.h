#pragma once

#include "quark/Attributes.h"

#include "quark/third_party/unordered_dense/unordered_dense.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

QUARK_BEGIN_NAMESPACE

/**
 * Open-addressing hash tables (ankerl::unordered_dense, vendored in quark/third_party): the values live in one
 * contiguous std::vector, in insertion order, beside a compact index probed 16 slots at a time. A lookup is one
 * hash, one or two cache lines of index and the value; iteration is a walk over the vector. Use them instead of
 * std::unordered_map/set; include this header rather than the library, so a process has one copy of it.
 *
 * Unlike std::unordered_map:
 *   - Insertion can move every value (the vector grows) and erase moves the last value into the erased slot:
 *     references, pointers and iterators don't survive either. Keep the objects elsewhere (a std::deque, a
 *     SimpleObjectPool) and store indices or pointers when something holds on to them. reserve() up front sizes
 *     both arrays, after which inserting doesn't allocate until the size is passed.
 *   - Iteration order is insertion order until the first erase.
 *   - Keys must not change once inserted.
 *   - Errors that std::unordered_map throws (at() on a missing key, exceeding 2^32 values) throw std exceptions,
 *     or abort() in a build without exceptions. Prefer find() to at().
 *
 * Hashes: Hash<K> (the default) is the library's 64-bit hash, already avalanching, for integers, pointers,
 * enums, std::string, std::string_view and the types it specializes. For a key of your own, specialize
 * ankerl::unordered_dense::hash<K> with `using is_avalanching = void;` and a well-mixed result (see the
 * library's documentation), or pass a hash type.
 */
template <class T>
using Hash = ankerl::unordered_dense::hash<T>;

/// Hashes anything that converts to std::string_view, consistently: a StringHashMap keyed by std::string is
/// looked up with a std::string_view, a char array or another string type without building a std::string.
struct StringHash {
    using is_transparent = void;  // enables find(string_view) etc. with std::equal_to<>
    using is_avalanching = void;  // the result is well mixed: don't mix it again

    [[nodiscard]] uint64_t operator()(std::string_view s) const noexcept { return Hash<std::string_view>{}(s); }
};

template <class Key, class Value, class H = Hash<Key>, class KeyEqual = std::equal_to<Key>>
using HashMap = ankerl::unordered_dense::map<Key, Value, H, KeyEqual>;

template <class Key, class H = Hash<Key>, class KeyEqual = std::equal_to<Key>>
using HashSet = ankerl::unordered_dense::set<Key, H, KeyEqual>;

/// Keyed by std::string, looked up by std::string_view without allocating: map.find(view).
template <class Value>
using StringHashMap = HashMap<std::string, Value, StringHash, std::equal_to<>>;
using StringHashSet = HashSet<std::string, StringHash, std::equal_to<>>;

/// Keyed by views of strings that outlive the map (the names in a symbol table), so the keys cost no
/// allocation: the caller guarantees each key's characters stay valid and unchanged while it is in the map.
template <class Value>
using StringViewHashMap = HashMap<std::string_view, Value, StringHash, std::equal_to<>>;

QUARK_END_NAMESPACE
