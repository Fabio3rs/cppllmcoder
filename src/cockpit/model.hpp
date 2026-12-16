#pragma once
#include "agent_driver.hpp"
#include "cockpit_state.hpp"
#include <map>
#include <span>

namespace cockpit {
struct DatabaseUpdate;
// FTXUI menus keep pointers to these vectors and their selection indices.
struct Model {
    CockpitState state;
    std::vector<std::string> task_entries, pointer_entries, tool_entries,
        diff_entries, log_entries;
    std::vector<LogLine> merged_logs;
    bool multiline = false;
    bool mcp_busy = false;

    void initialize();
    void applyDatabase(DatabaseUpdate update);
    void trimChat();
    static constexpr std::size_t kMaxChatItems = 512;
    static constexpr std::size_t kMaxLogs = 1000;
    void applyEvents(std::span<const AgentEvent> events);
    void pushLog(LogKind kind, std::string text);
    void reloadDiff();
    void rebuildLogs();

    void rebuildTools();
#ifdef CPPLLMCODER_MCP
    int selected_mcp = 0;
    std::vector<std::string> mcp_entries, mcp_names;
    void rebuildMcp(const std::map<std::string, std::string> &servers);
#endif
};
} // namespace cockpit
