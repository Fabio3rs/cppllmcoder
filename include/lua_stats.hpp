#pragma once

#include <cstdint>

enum class LuaMetering : int { Normal = 4096, Profiling = 128, Precise = 1 };

// One invocation of the user chunk. Durations exclude serialization and
// checkpointing. Memory is the total Lua heap, including persistent globals.
struct LuaStats {
    std::int64_t instructions = 0;
    int interval = 0;
    std::int64_t memory_before = 0;
    std::int64_t memory = 0;
    std::int64_t peak_memory = 0;
    std::int64_t released_bytes = 0;
    std::int64_t elapsed_us = 0;
    std::int64_t tool_calls = 0;
    std::int64_t tool_us = 0;
    bool running = false;

    double instructionsPerSecond() const {
        const auto active = elapsed_us - tool_us;
        return active > 0 ? static_cast<double>(instructions) * 1e6 /
                                static_cast<double>(active)
                          : 0.0;
    }
};
