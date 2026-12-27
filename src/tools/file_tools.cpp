#include "pi/tools/file_tools.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "pi/tools/text_tool.h"

namespace pi
{
namespace
{

std::string read_file_text(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) return "";
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

std::string read_preview(std::ifstream& file, int max_lines,
                         const std::shared_ptr<std::atomic<bool>>& signal)
{
    // 直接按块读取。即使整个文件只有一行，也不让 getline 分配整行的内存。
    constexpr size_t kMaxBytes = 256 * 1024;
    char buffer[8192];
    std::string out;
    int lines = 0;
    while (out.size() < kMaxBytes && lines < max_lines)
    {
        if (signal && signal->load()) return "Error: read aborted";
        file.read(buffer, std::min(sizeof(buffer), kMaxBytes - out.size()));
        if (file.bad()) return "Error: failed to read file";
        const auto count = static_cast<size_t>(file.gcount());
        if (count == 0) break;
        size_t end = 0;
        while (end < count && lines < max_lines)
        {
            if (buffer[end++] == '\n') ++lines;
        }
        out.append(buffer, end);
        if (end < count) return out + "[... truncated]";
        if (file.eof()) break;
    }
    if (out.empty()) return "(empty file)";
    const int next = file.peek();
    if (next != std::char_traits<char>::eof())
    {
        // 截断点落在 UTF-8 续字节上时，回退到上一个完整字符的末尾。
        if (out.size() == kMaxBytes && (next & 0xc0) == 0x80)
        {
            size_t cut = out.size() - 1;
            while (cut > 0 && (out[cut] & 0xc0) == 0x80) --cut;
            out.resize(cut);
        }
        if (!out.empty() && out.back() != '\n') out += '\n';
        out += "[... truncated]";
    }
    else if (out.back() != '\n')
        out += '\n';
    return out;
}

std::string join_lines(const std::vector<std::string>& lines, size_t maxLines)
{
    std::string out;
    for (size_t i = 0; i < lines.size() && i < maxLines; ++i)
    {
        out += lines[i] + "\n";
    }
    if (lines.size() > maxLines)
    {
        out += "[... " + std::to_string(lines.size() - maxLines) + " more lines truncated]";
    }
    return out;
}

}  // namespace

AgentTool make_read_tool(const ToolWorkspace& workspace)
{
    return make_text_tool(
        "read", "Read a text file from disk (up to 256 KiB, default 2000 lines).",
        Json{{"type", "object"},
             {"properties", Json{{"path", Json{{"type", "string"},
                                               {"description", "Absolute or cwd-relative path"}}},
                                 {"maxLines", Json{{"type", "integer"},
                                                   {"description", "Cap on lines returned"}}}}},
             {"required", Json::array({"path"})}},
        [workspace](const Json& args,
                    const std::shared_ptr<std::atomic<bool>>& signal) -> std::string
        {
            const auto resolved = workspace.resolve(args.value("path", ""));
            const std::string path = resolved.value_or("");
            struct stat st;
            if (lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            {
                return "Error: file not found: " + path;
            }
            std::ifstream file(path, std::ios::binary);
            if (!file) return "Error: cannot read " + path;
            return read_preview(file, std::clamp(args.value("maxLines", 2000), 1, 100000), signal);
        });
}

AgentTool make_edit_tool(const ToolWorkspace& workspace)
{
    return make_text_tool(
        "edit", "Apply a search/replace edit to a file.",
        Json{{"type", "object"},
             {"properties",
              Json{{"path", Json{{"type", "string"}}},
                   {"oldString", Json{{"type", "string"},
                                      {"description", "Text to find (must match exactly once)"}}},
                   {"newString", Json{{"type", "string"}}}}},
             {"required", Json::array({"path", "oldString", "newString"})}},
        [workspace](const Json& args, const std::shared_ptr<std::atomic<bool>>&) -> std::string
        {
            const auto resolved = workspace.resolve(args.value("path", ""));
            const std::string path = resolved.value_or("");
            if (path.empty())
            {
                return "Error: file not found or path outside workspace: " +
                       args.value("path", std::string(""));
            }
            const std::string content = read_file_text(path);
            const std::string old_string = args.value("oldString", "");
            const std::string new_string = args.value("newString", "");
            size_t pos = content.find(old_string);
            if (pos == std::string::npos)
            {
                return "Error: oldString not found in " + path;
            }
            if (content.find(old_string, pos + old_string.size()) != std::string::npos)
            {
                return "Error: oldString matches multiple times in " + path;
            }
            std::string updated =
                content.substr(0, pos) + new_string + content.substr(pos + old_string.size());
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            if (!file)
            {
                return "Error: cannot write " + path;
            }
            file.write(updated.data(), static_cast<std::streamsize>(updated.size()));
            return "Edited " + path + " (replaced " + std::to_string(old_string.size()) +
                   " chars with " + std::to_string(new_string.size()) + " chars)";
        });
}

AgentTool make_write_tool(const ToolWorkspace& workspace)
{
    return make_text_tool(
        "write", "Create or overwrite a file with the given content.",
        Json{{"type", "object"},
             {"properties",
              Json{{"path", Json{{"type", "string"}}}, {"content", Json{{"type", "string"}}}}},
             {"required", Json::array({"path", "content"})}},
        [workspace](const Json& args, const std::shared_ptr<std::atomic<bool>>&) -> std::string
        {
            const auto resolved = workspace.resolve(args.value("path", ""), true);
            const std::string path = resolved.value_or("");
            if (path.empty())
            {
                return "Error: path must stay inside the workspace";
            }
            const std::string dir = path.substr(0, path.find_last_of('/'));
            if (!dir.empty())
            {
                std::filesystem::create_directories(dir);
            }
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            if (!file)
            {
                return "Error: cannot write " + path;
            }
            const std::string content = args.value("content", "");
            file.write(content.data(), static_cast<std::streamsize>(content.size()));
            return "Wrote " + std::to_string(content.size()) + " bytes to " + path;
        });
}

AgentTool make_grep_tool(const ToolWorkspace& workspace)
{
    return make_text_tool(
        "grep", "Search for a pattern in files, returning matching lines.",
        Json{{"type", "object"},
             {"properties", Json{{"pattern", Json{{"type", "string"}}},
                                 {"path", Json{{"type", "string"},
                                               {"description", "File or directory to search"}}},
                                 {"maxResults", Json{{"type", "integer"}}}}},
             {"required", Json::array({"pattern"})}},
        [workspace](const Json& args,
                    const std::shared_ptr<std::atomic<bool>>& signal) -> std::string
        {
            const auto resolved = workspace.resolve(args.value("path", workspace.root()));
            const std::string path = resolved.value_or("");
            const std::string pattern = args.value("pattern", "");
            const int max_results =
                args.contains("maxResults") ? args["maxResults"].get<int>() : 50;
            std::vector<std::string> matches;
            constexpr int kMaxSearchDepth = 32;
            std::function<void(const std::string&, int)> search =
                [&](const std::string& dir, int depth)
            {
                if (depth > kMaxSearchDepth) return;  // 防病态深目录栈溢出
                DIR* d = opendir(dir.c_str());
                if (!d) return;
                struct dirent* entry;
                while ((entry = readdir(d)) != nullptr &&
                       static_cast<int>(matches.size()) < max_results)
                {
                    // 目录遍历响应 abort（Ctrl+C/Esc）：返回已收集的部分结果
                    if (signal && signal->load()) break;
                    const std::string name = entry->d_name;
                    if (name == "." || name == ".." || name == ".git" || name == "build" ||
                        name == "node_modules")
                        continue;
                    const std::string full = dir + "/" + name;
                    struct stat st;
                    if (lstat(full.c_str(), &st) != 0) continue;
                    if (S_ISDIR(st.st_mode))
                    {
                        search(full, depth + 1);
                        continue;
                    }
                    if (!S_ISREG(st.st_mode)) continue;
                    std::ifstream file(full);
                    std::string line;
                    int line_number = 0;
                    while (std::getline(file, line) &&
                           static_cast<int>(matches.size()) < max_results)
                    {
                        if (signal && signal->load()) break;
                        ++line_number;
                        if (line.find(pattern) != std::string::npos)
                        {
                            matches.push_back(full + ":" + std::to_string(line_number) + ": " +
                                              line);
                        }
                    }
                }
                closedir(d);
            };
            struct stat st;
            if (lstat(path.c_str(), &st) != 0)
            {
                return "Error: path not found: " + path;
            }
            if (S_ISDIR(st.st_mode))
            {
                search(path, 0);
            }
            else
            {
                std::ifstream file(path);
                std::string line;
                int line_number = 0;
                while (std::getline(file, line) && static_cast<int>(matches.size()) < max_results)
                {
                    ++line_number;
                    if (line.find(pattern) != std::string::npos)
                    {
                        matches.push_back(path + ":" + std::to_string(line_number) + ": " + line);
                    }
                }
            }
            std::string text = join_lines(matches, static_cast<size_t>(max_results));
            return text.empty() ? "(no matches)" : text;
        });
}

AgentTool make_find_tool(const ToolWorkspace& workspace)
{
    return make_text_tool(
        "find", "List files in a directory tree.",
        Json{{"type", "object"},
             {"properties",
              Json{{"path", Json{{"type", "string"}}}, {"maxResults", Json{{"type", "integer"}}}}},
             {"required", Json::array()}},
        [workspace](const Json& args,
                    const std::shared_ptr<std::atomic<bool>>& signal) -> std::string
        {
            const auto resolved = workspace.resolve(args.value("path", workspace.root()));
            const std::string path = resolved.value_or("");
            const int max_results =
                args.contains("maxResults") ? args["maxResults"].get<int>() : 100;
            std::vector<std::string> files;
            std::function<void(const std::string&, int)> walk =
                [&](const std::string& dir, int depth)
            {
                if (depth > 6 || static_cast<int>(files.size()) >= max_results) return;
                DIR* d = opendir(dir.c_str());
                if (!d) return;
                struct dirent* entry;
                while ((entry = readdir(d)) != nullptr &&
                       static_cast<int>(files.size()) < max_results)
                {
                    // 目录遍历响应 abort（Ctrl+C/Esc）
                    if (signal && signal->load()) break;
                    const std::string name = entry->d_name;
                    if (name == "." || name == ".." || name == ".git" || name == "build" ||
                        name == "node_modules")
                        continue;
                    const std::string full = dir + "/" + name;
                    struct stat st;
                    if (lstat(full.c_str(), &st) != 0) continue;
                    files.push_back(full);
                    if (S_ISDIR(st.st_mode)) walk(full, depth + 1);
                }
                closedir(d);
            };
            walk(path, 0);
            std::string text = join_lines(files, static_cast<size_t>(max_results));
            return text.empty() ? "(no files)" : text;
        });
}

AgentTool make_ls_tool(const ToolWorkspace& workspace)
{
    return make_text_tool(
        "ls", "List directory contents.",
        Json{{"type", "object"},
             {"properties", Json{{"path", Json{{"type", "string"}}}}},
             {"required", Json::array()}},
        [workspace](const Json& args, const std::shared_ptr<std::atomic<bool>>&) -> std::string
        {
            const auto resolved = workspace.resolve(args.value("path", workspace.root()));
            const std::string path = resolved.value_or("");
            DIR* d = opendir(path.c_str());
            if (!d)
            {
                return "Error: cannot list " + path;
            }
            std::vector<std::string> names;
            struct dirent* entry;
            while ((entry = readdir(d)) != nullptr)
            {
                const std::string name = entry->d_name;
                if (name == "." || name == "..") continue;
                names.push_back(name);
            }
            closedir(d);
            std::sort(names.begin(), names.end());
            std::string text = join_lines(names, names.size());
            return text.empty() ? "(empty directory)" : text;
        });
}

}  // namespace pi
