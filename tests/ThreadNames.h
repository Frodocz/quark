#pragma once

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>

namespace quark::test {

/// Whether a thread of this process is named `name` (/proc/self/task/*/comm), waiting up to `wait` for
/// it: a thread names itself once it runs.
inline bool has_thread_named(std::string_view name, std::chrono::milliseconds wait = std::chrono::milliseconds(1000)) {
    const auto deadline = std::chrono::steady_clock::now() + wait;
    do {
        for (const auto& task : std::filesystem::directory_iterator("/proc/self/task")) {
            std::ifstream in(task.path() / "comm");
            std::string comm;
            if (std::getline(in, comm) && comm == name) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

}  // namespace quark::test
