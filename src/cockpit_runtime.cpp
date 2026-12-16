#include "cockpit_runtime.hpp"
#include <print>

void flattenTasks(const std::vector<std::shared_ptr<TaskNode>> &roots,
                  std::vector<std::shared_ptr<TaskNode>> &out) {
    out.clear();
    std::function<void(const std::shared_ptr<TaskNode> &)> dfs =
        [&](const std::shared_ptr<TaskNode> &n) {
            out.push_back(n);
            for (const auto &c : n->children) {
                dfs(c);
            }
        };
    for (const auto &r : roots) {
        dfs(r);
    }
}

void printSessionTable(const std::vector<SessionSummary> &sessions) {
    if (sessions.empty()) {
        std::print("no sessions found\n");
        return;
    }
    std::print("{:<38}{:<24}{:<18}{}\n", "id", "updated_at", "model",
               "messages");
    for (const auto &s : sessions) {
        std::print("{:<38}{:<24}{:<18}{}\n", s.id, s.updated_at, s.model,
                   s.message_count);
    }
}

std::vector<ToolItem> buildToolItemsFromRegistry(const ToolRegistry &registry) {
    std::vector<ToolItem> items;
    registry.forEach([&](const ToolMetadata &meta, const ITool &) {
        ToolItem item;
        item.name = meta.name;
        item.status = "ready";
        item.description = meta.description;
        item.risk_level = meta.is_sensitive ? "high" : "low";
        if (!meta.danger_tags.empty()) {
            item.risk_level = "medium";
            for (const auto &tag : meta.danger_tags) {
                if (tag == "write" || tag == "exec" || tag == "shell" ||
                    tag == "delete") {
                    item.risk_level = "high";
                    break;
                }
            }
        }
        items.push_back(std::move(item));
    });
    return items;
}
