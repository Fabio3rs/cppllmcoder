#pragma once
#include "cockpit_state.hpp"

namespace cockpit {
// Disengaged fields preserve the current view after a failed or skipped query.
// An engaged empty vector clears stale rows.
struct DatabaseUpdate {
    std::optional<std::vector<std::shared_ptr<TaskNode>>> tasks;
    std::optional<std::vector<PointerItem>> pointers;
    std::optional<std::vector<LogLine>> logs;
    std::vector<std::string> warnings;
};

DatabaseUpdate readDatabase(const std::string &path, const std::string &session,
                            bool include_pointers);
} // namespace cockpit
