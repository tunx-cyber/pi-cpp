#pragma once

#include <optional>
#include <string>

namespace pi
{

/** 内置工具的项目根目录和启动目录。普通相对路径从项目根解析，以 .. 开头时从启动目录解析。 */
class ToolWorkspace
{
   public:
    explicit ToolWorkspace(std::string cwd);
    const std::string& root() const { return root_; }
    std::optional<std::string> resolve(const std::string& requested,
                                       bool allow_missing = false) const;

   private:
    std::string cwd_;
    std::string root_;
};

}  // namespace pi
