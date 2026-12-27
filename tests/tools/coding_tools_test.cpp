#include "pi/tools/coding_tools.h"

#include <gtest/gtest.h>

#include <cstdlib>

#include <algorithm>
#include <filesystem>
#include <fstream>

namespace pi
{
namespace
{

class WorkspaceToolsTest : public ::testing::Test
{
   protected:
    void SetUp() override
    {
        std::string pattern = (std::filesystem::temp_directory_path() / "pi_tools_XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        temp = std::filesystem::canonical(pattern);
        root = temp / "project";
        std::filesystem::create_directories(root / "build");
        std::ofstream(root / "CMakeLists.txt") << "project(test)\n";
        tools = make_coding_tools((root / "build").string());
    }

    void TearDown() override
    {
        if (!temp.empty()) std::filesystem::remove_all(temp);
    }

    std::string run(const std::string& name, const Json& args)
    {
        const auto it = std::find_if(tools.begin(), tools.end(),
                                     [&](const AgentTool& tool) { return tool.name == name; });
        if (it == tools.end())
        {
            ADD_FAILURE() << "Missing tool " << name;
            return {};
        }
        const auto result = it->execute("test-call", args, nullptr);
        EXPECT_EQ(result.content.size(), 1u);
        if (result.content.empty()) return {};
        EXPECT_EQ(result.content.front().type, BlockType::Text);
        return result.content.front().text;
    }

    std::filesystem::path temp;
    std::filesystem::path root;
    std::vector<AgentTool> tools;
};

TEST_F(WorkspaceToolsTest, RegistersDefaultToolsInOrder)
{
    std::vector<std::string> names;
    for (const auto& tool : tools) names.push_back(tool.name);
    EXPECT_EQ(names, (std::vector<std::string>{"read", "bash", "edit", "write", "grep", "find",
                                               "ls", "web_fetch", "web_search"}));
}

TEST_F(WorkspaceToolsTest, ReadStopsAtRequestedLinesAndMarksOnlyOmittedContent)
{
    const Json args = {{"path", "note"}, {"maxLines", 1}};
    std::ofstream(root / "note") << "first\nsecond\n";
    EXPECT_EQ(run("read", args), "first\n[... truncated]");
    std::ofstream(root / "note") << "first\n";
    EXPECT_EQ(run("read", args), "first\n");
    std::ofstream(root / "note") << "first";
    EXPECT_EQ(run("read", args), "first\n");
    std::ofstream(root / "note") << "";
    EXPECT_EQ(run("read", args), "(empty file)");
    const std::string full_chunk = std::string(8191, 'x') + "\n";
    std::ofstream(root / "note") << full_chunk << "more";
    EXPECT_EQ(run("read", args), full_chunk + "[... truncated]");
}

TEST_F(WorkspaceToolsTest, ReadBoundsSingleLongLineWithoutSplittingUtf8)
{
    const std::string prefix(256 * 1024 - 2, 'x');
    std::ofstream(root / "note") << prefix << "你好" << std::string(1024 * 1024, 'y');
    const auto text = run("read", {{"path", "note"}});
    EXPECT_EQ(text, prefix + "\n[... truncated]");
    EXPECT_NO_THROW((void)Json(text).dump());
}

TEST_F(WorkspaceToolsTest, BuildDirectoryUsesProjectRootWorkspace)
{
    EXPECT_EQ(run("read", {{"path", "CMakeLists.txt"}}), "project(test)\n");
    EXPECT_EQ(run("read", {{"path", "../CMakeLists.txt"}}), "project(test)\n");
    EXPECT_EQ(run("bash", {{"command", "pwd"}}), root.string() + "\n");
    EXPECT_EQ(run("bash", {{"command", "pwd"}, {"cwd", "build"}}),
              (root / "build").string() + "\n");
}

TEST_F(WorkspaceToolsTest, FileToolsUseTheSameProjectRoot)
{
    const std::string path = "src/hello.txt";
    const std::string absolute = (root / path).string();
    EXPECT_EQ(run("write", {{"path", path}, {"content", "one\ntwo\n"}}),
              "Wrote 8 bytes to " + absolute);
    EXPECT_EQ(
        run("edit", {{"path", path}, {"oldString", "two"}, {"newString", "three"}}).find("Edited "),
        0u);
    EXPECT_EQ(run("read", {{"path", absolute}}), "one\nthree\n");
    EXPECT_EQ(run("grep", {{"pattern", "three"}}), absolute + ":2: three\n");
    EXPECT_EQ(run("find", {{"path", "src"}}), absolute + "\n");
    EXPECT_EQ(run("ls", {{"path", "src"}}), "hello.txt\n");
}

TEST_F(WorkspaceToolsTest, RejectsPathsAndWorkingDirectoriesOutsideProject)
{
    std::filesystem::create_directory_symlink(temp, root / "link");
    for (const std::string dir : {"../..", "link"})
    {
        EXPECT_EQ(run("write", {{"path", dir + "/outside"}, {"content", "no"}}),
                  "Error: path must stay inside the workspace");
        EXPECT_FALSE(std::filesystem::exists(temp / "outside"));
        EXPECT_EQ(run("bash", {{"command", "pwd"}, {"cwd", dir}}),
                  "[bash error] working directory must stay inside the workspace");
    }
}

}  // namespace
}  // namespace pi
