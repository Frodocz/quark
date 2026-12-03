# unordered_dense

Vendored from https://github.com/martinus/unordered_dense, tag **v5.3.3**
(commit 7c58a8b7a48e790fe72f6508eb3b46317cbba9d5), MIT license (see LICENSE).

Files: `include/ankerl/unordered_dense.h` and `include/ankerl/stl.h`, unmodified.

Use it through `quark/utils/HashMap.h` (`quark::HashMap`, `quark::HashSet`, `quark::StringHash`), not directly, so
every module of a process uses this one copy. The library puts its code in a versioned inline namespace
(`ankerl::unordered_dense::v5_3_3`), so another copy of another version elsewhere can't break the ODR.

To upgrade: replace both files, update the tag and commit above, read the library's upgrade notes, then run the
quark tests and the trading build.
