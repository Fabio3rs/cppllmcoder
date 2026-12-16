#include "cockpit_runtime.hpp"
#include <array>
#include <cstdio>

std::string detectGitBranch() {
    FILE *pipe = popen("git rev-parse --abbrev-ref HEAD 2>/dev/null", "r");
    if (!pipe) {
        return "(unknown)";
    }
    std::array<char, 256> buf{};
    std::string result;
    while (fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
        result += buf.data();
    }
    pclose(pipe);
    while (!result.empty() &&
           (result.back() == '\n' || result.back() == '\r')) {
        result.pop_back();
    }
    return result.empty() ? "(detached)" : result;
}

std::vector<DiffHunk> loadDiffFromGit() {
    std::vector<DiffHunk> hunks;
    FILE *pipe = popen("git diff --unified=3 --no-color", "r");
    if (!pipe) {
        return hunks;
    }
    std::string output;
    std::array<char, 512> buffer{};
    while (true) {
        size_t n = std::fread(buffer.data(), 1, buffer.size(), pipe);
        if (n == 0)
            break;
        output.append(buffer.data(), n);
    }
    pclose(pipe);
    DiffHunk current;
    bool in_hunk = false;
    std::string_view content{output};
    size_t pos = 0;
    auto push_current = [&]() {
        if (in_hunk && !current.file_path.empty()) {
            hunks.push_back(current);
        }
    };
    while (pos <= content.size()) {
        size_t next = content.find('\n', pos);
        std::string_view line_view = next == std::string_view::npos
                                         ? content.substr(pos)
                                         : content.substr(pos, next - pos);
        std::string line{line_view};
        if (line.starts_with("diff --git ")) {
            push_current();
            current = DiffHunk{};
            in_hunk = true;
            auto pos = line.find(" b/");
            current.file_path = pos != std::string::npos ? line.substr(pos + 3)
                                                         : line.substr(11);
        } else if (line.starts_with("@@")) {
            current.lines.push_back(line);
        } else if (in_hunk) {
            current.lines.push_back(line);
        }
        if (next == std::string_view::npos)
            break;
        pos = next + 1;
    }
    push_current();
    return hunks;
}
