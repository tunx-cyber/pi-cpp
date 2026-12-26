#include "pi/tools/bash_tool.h"

#include <filesystem>

#include "pi/harness/env.h"
#include "pi/tools/text_tool.h"

namespace pi
{

AgentTool make_bash_tool(const ToolWorkspace& workspace)
{
    return make_text_tool(
        "bash", "Execute a shell command and return its output.",
        Json{{"type", "object"},
             {"properties",
              Json{{"command",
                    Json{{"type", "string"}, {"description", "Shell command to execute"}}},
                   {"cwd", Json{{"type", "string"},
                                {"description", "Working directory (defaults to session cwd)"}}}}},
             {"required", Json::array({"command"})}},
        [workspace](const Json& args,
                    const std::shared_ptr<std::atomic<bool>>& signal) -> std::string
        {
            PosixShell shell;
            ExecOptions options;
            const auto working_dir = workspace.resolve(args.value("cwd", workspace.root()));
            if (!working_dir || !std::filesystem::is_directory(*working_dir))
            {
                return "[bash error] working directory must stay inside the workspace";
            }
            options.cwd = *working_dir;
            options.abort = signal;
            options.timeoutSeconds = 120;
            // 单条命令最多保留 256 KiB：`yes` / 大文件 cat 等不能让进程内存无界增长。
            options.maxOutputBytes = 256 * 1024;
            const auto executed = shell.exec(args.value("command", ""), options);
            std::string text;
            if (!executed.ok)
            {
                text = "[bash error] " + executed.error.message;
            }
            else
            {
                text = executed.value.stdout;
                if (!executed.value.stderr.empty()) text += "\n[stderr]\n" + executed.value.stderr;
                if (executed.value.exitCode != 0)
                    text += "\n[exit code " + std::to_string(executed.value.exitCode) + "]";
                if (executed.value.truncatedBytes > 0)
                    text +=
                        "\n[output truncated: " + std::to_string(executed.value.truncatedBytes) +
                        " bytes dropped]";
            }
            return text.empty() ? "(no output)" : text;
        });
}

}  // namespace pi
