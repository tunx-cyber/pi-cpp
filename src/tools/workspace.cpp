#include "pi/tools/workspace.h"

#include <filesystem>
#include <utility>

namespace pi
{
namespace
{

std::string detect_workspace_root(const std::string& cwd)
{
    std::error_code ec;
    auto directory = std::filesystem::weakly_canonical(cwd, ec);
    if (ec || !std::filesystem::is_directory(directory, ec)) return cwd;

    // Running from build/ is common. Use the nearest project marker as the tool workspace,
    // while retaining cwd when the binary is launched outside a source checkout.
    while (true)
    {
        const bool has_git = std::filesystem::is_directory(directory / ".git", ec);
        const bool has_cmake = std::filesystem::is_regular_file(directory / "CMakeLists.txt", ec);
        if (has_git || has_cmake) return directory.string();
        const auto parent = directory.parent_path();
        if (parent == directory) break;
        directory = parent;
    }
    return cwd;
}

}  // namespace

ToolWorkspace::ToolWorkspace(std::string cwd)
    : cwd_(std::move(cwd)), root_(detect_workspace_root(cwd_))
{
}

// Resolve tool paths inside the project workspace and follow symlinks before checking containment.
// This permits build/../src while preventing escapes through ../ or symlinks.
std::optional<std::string> ToolWorkspace::resolve(const std::string& requested,
                                                  bool allow_missing) const
{
    if (requested.empty()) return std::nullopt;
    std::error_code ec;
    const auto working_dir = std::filesystem::weakly_canonical(cwd_, ec);
    if (ec) return std::nullopt;
    const auto root = std::filesystem::weakly_canonical(root_, ec);
    if (ec) return std::nullopt;
    const auto input = std::filesystem::path(requested);
    const bool explicit_parent =
        !input.is_absolute() && !input.empty() && (*input.begin() == std::filesystem::path(".."));
    const auto candidate =
        input.is_absolute() ? input : (explicit_parent ? working_dir : root) / input;
    auto canonical = std::filesystem::weakly_canonical(candidate, ec);
    if (ec)
    {
        if (!allow_missing) return std::nullopt;
        const auto parent = std::filesystem::weakly_canonical(candidate.parent_path(), ec);
        if (ec) return std::nullopt;
        canonical = parent / candidate.filename();
    }
    const auto relative = std::filesystem::relative(canonical, root, ec);
    if (ec || (!relative.empty() &&
               (relative == std::filesystem::path("..") || relative.begin()->string() == "..")))
        return std::nullopt;
    return canonical.string();
}

}  // namespace pi
