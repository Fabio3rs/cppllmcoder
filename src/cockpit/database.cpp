#include "database.hpp"
#include "cockpit_runtime.hpp"
#include "sqlite3raii.hpp"
#include "time_utils.hpp"
#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <functional>
#include <stdexcept>
#include <unordered_map>

std::chrono::system_clock::time_point
parseSqliteTimestamp(std::string_view ts) {
    // SQLite uses UTC. Older agent messages use slashes and microseconds.
    if (ts.size() >= 10 && ts[4] == '/' && ts[7] == '/') {
        std::string normalized(ts);
        normalized[4] = normalized[7] = '-';
        return time_utils::parse_iso8601_ms(normalized)
            .value_or(std::chrono::system_clock::now());
    }
    return time_utils::parse_iso8601_ms(ts).value_or(
        std::chrono::system_clock::now());
}

std::vector<std::shared_ptr<TaskNode>>
loadTaskTreeFromDb(const std::string &db_path) {
    namespace fs = std::filesystem;
    if (!fs::exists(db_path)) {
        return {};
    }
    SqliteDb db(db_path);
    db.exec("PRAGMA foreign_keys = ON;");
    auto stmt = db.prepare(R"sql(
        SELECT id, parent_task_id, description, status
        FROM tasks
        ORDER BY created_at ASC;
    )sql",
                           "select tasks");
    struct Row {
        std::string id;
        std::string parent;
        std::string desc;
        std::string status;
    };
    std::vector<Row> rows;
    while (true) {
        const int rc = stmt.step();
        if (rc == SQLITE_DONE)
            break;
        if (rc != SQLITE_ROW)
            throw std::runtime_error("failed to step tasks query");
        auto cstr = [&](int idx) -> std::string {
            const unsigned char *txt = sqlite3_column_text(stmt.get(), idx);
            return txt ? reinterpret_cast<const char *>(txt) : "";
        };
        rows.push_back(Row{.id = cstr(0),
                           .parent = cstr(1),
                           .desc = cstr(2),
                           .status = cstr(3)});
    }
    std::unordered_map<std::string, std::shared_ptr<TaskNode>> map;
    map.reserve(rows.size());
    for (const auto &row : rows) {
        auto node = std::make_shared<TaskNode>();
        node->id = row.id;
        node->title = row.desc;
        node->status = row.status;
        node->owner = "agent";
        node->summary = row.desc;
        map.emplace(row.id, std::move(node));
    }
    std::vector<std::shared_ptr<TaskNode>> roots;
    for (const auto &row : rows) {
        auto it = map.find(row.id);
        if (it == map.end())
            continue;
        auto node = it->second;
        if (!row.parent.empty()) {
            auto parent_it = map.find(row.parent);
            if (parent_it != map.end()) {
                parent_it->second->children.push_back(node);
                continue;
            }
        }
        roots.push_back(node);
    }
    std::function<void(const std::shared_ptr<TaskNode> &, int)> set_depth =
        [&](const std::shared_ptr<TaskNode> &n, int depth) {
            n->depth = depth;
            for (auto &child : n->children) {
                set_depth(child, depth + 1);
            }
        };
    for (auto &root : roots) {
        set_depth(root, 0);
    }
    return roots;
}

std::vector<PointerItem> loadPointersFromDb(const std::string &db_path) {
    namespace fs = std::filesystem;
    if (!fs::exists(db_path)) {
        return {};
    }
    SqliteDb db(db_path);
    db.exec("PRAGMA foreign_keys = ON;");
    auto stmt = db.prepare(R"sql(
        SELECT p.id, p.micro_summary, p.file_path,
               p.offset_start, p.offset_end, p.updated_at
        FROM pointers p
        ORDER BY p.updated_at DESC
        LIMIT 200;
    )sql",
                           "select pointers");
    std::vector<PointerItem> pointers;
    while (true) {
        const int rc = stmt.step();
        if (rc == SQLITE_DONE)
            break;
        if (rc != SQLITE_ROW)
            break;
        auto cstr = [&](int idx) -> std::string {
            const unsigned char *txt = sqlite3_column_text(stmt.get(), idx);
            return txt ? reinterpret_cast<const char *>(txt) : "";
        };
        PointerItem ptr;
        ptr.id = cstr(0);
        ptr.summary = cstr(1);
        std::string file_path = cstr(2);
        int offset_start = sqlite3_column_int(stmt.get(), 3);
        ptr.source = std::format("{}:0x{:X}", file_path, offset_start);
        ptr.last_updated = cstr(5);
        pointers.push_back(std::move(ptr));
    }
    if (!pointers.empty()) {
        try {
            auto kg_stmt = db.prepare(R"sql(
                SELECT source_pointer_id, target_pointer_id, relationship_type
                FROM knowledge_graph
                ORDER BY created_at DESC
                LIMIT 500;
            )sql",
                                      "select knowledge_graph");
            std::unordered_map<std::string, std::vector<std::string>> rels;
            while (true) {
                const int rc = kg_stmt.step();
                if (rc == SQLITE_DONE)
                    break;
                if (rc != SQLITE_ROW)
                    break;
                auto cstr = [&](int idx) -> std::string {
                    const unsigned char *txt =
                        sqlite3_column_text(kg_stmt.get(), idx);
                    return txt ? reinterpret_cast<const char *>(txt) : "";
                };
                rels[cstr(0)].push_back(cstr(2) + " → " + cstr(1));
            }
            for (auto &ptr : pointers) {
                auto it = rels.find(ptr.id);
                if (it != rels.end()) {
                    ptr.related_pointers = it->second;
                }
            }
        } catch (...) {
        }
    }
    return pointers;
}

std::vector<LogLine> loadLogsFromDb(const std::string &db_path,
                                    const std::string &session_id, int limit) {
    namespace fs = std::filesystem;
    if (!fs::exists(db_path)) {
        return {};
    }
    SqliteDb db(db_path);
    db.exec("PRAGMA foreign_keys = ON;");
    auto stmt = db.prepare(R"sql(
        SELECT created_at, task_id, role, content, duration_ms
        FROM messages
        WHERE session_id = ?
        ORDER BY created_at DESC
        LIMIT ?
    )sql",
                           "select messages");
    stmt.bind(1, session_id).bind(2, limit);
    std::vector<LogLine> logs;
    while (true) {
        const int rc = stmt.step();
        if (rc == SQLITE_DONE)
            break;
        if (rc != SQLITE_ROW)
            throw std::runtime_error("failed to step messages query");
        auto cstr = [&](int idx) -> std::string {
            const unsigned char *txt = sqlite3_column_text(stmt.get(), idx);
            return txt ? reinterpret_cast<const char *>(txt) : "";
        };
        LogLine log;
        log.timestamp = parseSqliteTimestamp(cstr(0));
        log.task_id = cstr(1);
        log.session_id = session_id;
        log.kind = LogKind::LLM;
        log.text = cstr(2) + ": " + cstr(3);
        int duration = sqlite3_column_int(stmt.get(), 4);
        if (duration > 0)
            log.duration_ms = duration;
        logs.push_back(std::move(log));
    }
    auto tool_stmt = db.prepare(R"sql(
        SELECT created_at, task_id, tool_name, status, result_summary, duration_ms
        FROM tool_invocations
        WHERE session_id = ?
        ORDER BY created_at DESC
        LIMIT ?
    )sql",
                                "select tool invocations");
    tool_stmt.bind(1, session_id).bind(2, limit);
    while (true) {
        const int rc = tool_stmt.step();
        if (rc == SQLITE_DONE)
            break;
        if (rc != SQLITE_ROW)
            throw std::runtime_error("failed to step tool_invocations");
        auto cstr = [&](int idx) -> std::string {
            const unsigned char *txt =
                sqlite3_column_text(tool_stmt.get(), idx);
            return txt ? reinterpret_cast<const char *>(txt) : "";
        };
        LogLine log;
        log.timestamp = parseSqliteTimestamp(cstr(0));
        log.task_id = cstr(1);
        log.session_id = session_id;
        log.kind = LogKind::Tool;
        log.text = cstr(2) + " (" + cstr(3) + "): " + cstr(4);
        int duration = sqlite3_column_int(tool_stmt.get(), 5);
        if (duration > 0)
            log.duration_ms = duration;
        logs.push_back(std::move(log));
    }
    auto exec_stmt = db.prepare(R"sql(
        SELECT created_at, task_id, lua_script, duration_ms
        FROM execution_logs
        WHERE session_id = ?
        ORDER BY created_at DESC
        LIMIT ?
    )sql",
                                "select execution logs");
    exec_stmt.bind(1, session_id).bind(2, limit);
    while (true) {
        const int rc = exec_stmt.step();
        if (rc == SQLITE_DONE)
            break;
        if (rc != SQLITE_ROW)
            throw std::runtime_error("failed to step execution_logs");
        auto cstr = [&](int idx) -> std::string {
            const unsigned char *txt =
                sqlite3_column_text(exec_stmt.get(), idx);
            return txt ? reinterpret_cast<const char *>(txt) : "";
        };
        LogLine log;
        log.timestamp = parseSqliteTimestamp(cstr(0));
        log.task_id = cstr(1);
        log.session_id = session_id;
        log.kind = LogKind::Lua;
        log.text = "lua: " + cstr(2);
        int duration = sqlite3_column_int(exec_stmt.get(), 3);
        if (duration > 0)
            log.duration_ms = duration;
        logs.push_back(std::move(log));
    }
    std::ranges::sort(logs, {}, &LogLine::timestamp);
    if (static_cast<int>(logs.size()) > limit) {
        logs.erase(
            logs.begin(),
            logs.begin() +
                static_cast<long>(logs.size() - static_cast<size_t>(limit)));
    }
    return logs;
}

namespace cockpit {
DatabaseUpdate readDatabase(const std::string &path, const std::string &session,
                            bool include_pointers) {
    DatabaseUpdate update;
    auto read = [&](auto &destination, const char *label, auto query) {
        try {
            destination = query();
        } catch (const std::exception &e) {
            update.warnings.push_back(
                std::format("{} sync failed: {}", label, e.what()));
        }
    };
    read(update.tasks, "Task", [&] { return loadTaskTreeFromDb(path); });
    read(update.logs, "Log", [&] { return loadLogsFromDb(path, session); });
    if (include_pointers)
        read(update.pointers, "Pointer",
             [&] { return loadPointersFromDb(path); });
    return update;
}
} // namespace cockpit
