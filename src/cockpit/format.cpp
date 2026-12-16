#include "cockpit_state.hpp"
#include <ctime>
#include <format>

using namespace ftxui;

std::string modeToString(AgentMode mode) {
    switch (mode) {
    case AgentMode::Ask:
        return "ASK";
    case AgentMode::Guide:
        return "GUIDE";
    case AgentMode::Agent:
        return "AGENT";
    case AgentMode::Yolo:
        return "YOLO";
    }
    return "UNKNOWN";
}

Color modeToColor(AgentMode mode) {
    switch (mode) {
    case AgentMode::Ask:
        return Color::Blue;
    case AgentMode::Guide:
        return Color::Yellow;
    case AgentMode::Agent:
        return Color::Green;
    case AgentMode::Yolo:
        return Color::Red;
    }
    return Color::White;
}

Color statusColor(const std::string &status) {
    if (status == "completed" || status == "ready")
        return Color::Green;
    if (status == "running")
        return Color::Yellow;
    if (status == "queued" || status == "restricted")
        return Color::Magenta;
    if (status == "failed")
        return Color::Red;
    return Color::White;
}

Color logColor(LogKind kind) {
    switch (kind) {
    case LogKind::System:
        return Color::Cyan;
    case LogKind::LLM:
        return Color::Blue;
    case LogKind::Lua:
        return Color::Yellow;
    case LogKind::Tool:
        return Color::Green;
    case LogKind::DB:
        return Color::Magenta;
    case LogKind::Agent:
        return Color::White;
    case LogKind::MCP:
        return Color::Cyan;
    case LogKind::FS:
        return Color::Blue;
    case LogKind::Warning:
        return Color::YellowLight;
    case LogKind::Error:
        return Color::Red;
    }
    return Color::White;
}

std::string logKindLabel(LogKind kind) {
    switch (kind) {
    case LogKind::System:
        return "SYS";
    case LogKind::LLM:
        return "LLM";
    case LogKind::Lua:
        return "LUA";
    case LogKind::Tool:
        return "TOOL";
    case LogKind::DB:
        return "DB";
    case LogKind::Agent:
        return "AGENT";
    case LogKind::MCP:
        return "MCP";
    case LogKind::FS:
        return "FS";
    case LogKind::Warning:
        return "WARN";
    case LogKind::Error:
        return "ERR";
    }
    return "?";
}

std::string timestampStr(const std::chrono::system_clock::time_point &tp) {
    using namespace std::chrono;
    const auto seconds_part = floor<seconds>(tp);
    const auto time = system_clock::to_time_t(seconds_part);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &time);
#else
    localtime_r(&time, &local);
#endif
    return std::format("{:02}:{:02}:{:02}.{:03}", local.tm_hour, local.tm_min,
                       local.tm_sec,
                       duration_cast<milliseconds>(tp - seconds_part).count());
}

std::string indentForDepth(int depth) {
    return std::string(static_cast<size_t>(depth) * 2, ' ');
}
