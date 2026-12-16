#include "model.hpp"
#include "cockpit_runtime.hpp"
#include "database.hpp"
#include <algorithm>
#include <utility>

namespace cockpit {

static void clampIndex(int &index, std::size_t count) {
    index = count == 0 ? 0 : std::clamp(index, 0, static_cast<int>(count - 1));
}

void Model::pushLog(LogKind kind, std::string text) {
    LogLine log{};
    log.timestamp = std::chrono::system_clock::now();
    log.kind = kind;
    log.task_id = "T-001";
    log.session_id = state.session_id;
    log.text = std::move(text);
    state.logs.push_back(std::move(log));
}

void Model::trimChat() {
    auto &items = state.conversation;
    if (items.size() <= kMaxChatItems)
        return;
    auto removed = items.size() - kMaxChatItems;
    items.erase(items.begin(), items.end() - kMaxChatItems);
    state.selected_chat =
        std::max(0, state.selected_chat - static_cast<int>(removed));
}

void Model::applyDatabase(DatabaseUpdate update) {
    if (update.tasks) {
        state.root_tasks = std::move(*update.tasks);
        flattenTasks(state.root_tasks, state.flat_tasks);
        task_entries.clear();
        for (const auto &t : state.flat_tasks) {
            task_entries.push_back(indentForDepth(t->depth) + t->title + " [" +
                                   t->status + "]");
        }
        clampIndex(state.selected_task, task_entries.size());
    }
    if (update.pointers) {
        state.pointers = std::move(*update.pointers);
        pointer_entries.clear();
        for (const auto &p : state.pointers) {
            pointer_entries.push_back(p.id + "  " + p.source);
        }
        clampIndex(state.selected_pointer, pointer_entries.size());
    }
    if (update.logs)
        state.db_logs = std::move(*update.logs);
    for (auto &warning : update.warnings)
        pushLog(LogKind::Warning, std::move(warning));
    if (update.logs || !update.warnings.empty())
        rebuildLogs();
}

void Model::rebuildTools() {
    tool_entries.clear();
    for (const auto &t : state.tools) {
        tool_entries.push_back(t.name + " [" + t.status + "]");
    }
    clampIndex(state.selected_tool, tool_entries.size());
}

#ifdef CPPLLMCODER_MCP
void Model::rebuildMcp(const std::map<std::string, std::string> &servers) {
    mcp_names.clear();
    mcp_entries.clear();
    for (const auto &[alias, endpoint] : servers) {
        const auto prefix = "mcp." + alias + ".";
        const auto count =
            std::ranges::count_if(state.tools, [&](const auto &tool) {
                return tool.name.starts_with(prefix);
            });
        const bool local = endpoint.starts_with('/');
        mcp_names.push_back(alias);
        mcp_entries.push_back(
            alias + (local ? "  stdio  " : "  HTTP  ") + std::to_string(count) +
            " tools  " +
            (local ? endpoint : endpoint.substr(0, endpoint.find('?'))));
    }
    clampIndex(selected_mcp, mcp_names.size());
}
#endif

void Model::reloadDiff() {
    state.diff_hunks = loadDiffFromGit();
    diff_entries.clear();
    for (const auto &d : state.diff_hunks) {
        diff_entries.push_back(std::string(d.staged ? "[✔] " : "[ ] ") +
                               d.file_path);
    }
    clampIndex(state.selected_diff, diff_entries.size());
}

void Model::rebuildLogs() {
    if (state.logs.size() > kMaxLogs) {
        state.logs.erase(state.logs.begin(), state.logs.end() - kMaxLogs);
    }
    merged_logs = state.logs;
    merged_logs.insert(merged_logs.end(), state.db_logs.begin(),
                       state.db_logs.end());
    std::ranges::sort(merged_logs, {}, &LogLine::timestamp);
    log_entries.clear();
    for (const auto &log : merged_logs) {
        log_entries.push_back(timestampStr(log.timestamp) + " [" +
                              logKindLabel(log.kind) + "] " + log.task_id +
                              " " + log.text);
    }
    clampIndex(state.selected_log, log_entries.size());
}

void Model::initialize() {
    pushLog(LogKind::System, "CPP-LLM-CODER cockpit initialized");
    trimChat();
    rebuildTools();
    reloadDiff();
    rebuildLogs();
}

} // namespace cockpit
