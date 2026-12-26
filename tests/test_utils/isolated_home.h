#pragma once

#include <gtest/gtest.h>

#include <cstdlib>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "test_utils/scoped_env_var.h"

namespace pi_test
{

/** 每个用例独占 HOME 和当前目录，避免读到开发机配置或另一个用例的会话。 */
class IsolatedHomeTest : public ::testing::Test
{
   protected:
    void SetUp() override
    {
        original_cwd_ = std::filesystem::current_path();
        std::string path = (std::filesystem::temp_directory_path() / "pi_home_XXXXXX").string();
        ASSERT_NE(::mkdtemp(path.data()), nullptr);
        home_ = std::filesystem::canonical(path).string();
        // 让 Settings::load 的向上查找在临时目录内停止。
        ASSERT_TRUE(std::ofstream(std::filesystem::path(home_) / ".env").good());
        home_env_.emplace("HOME", home_.c_str());
        ASSERT_STREQ(std::getenv("HOME"), home_.c_str());
        std::filesystem::current_path(home_);
    }

    void TearDown() override
    {
        if (home_.empty()) return;
        std::filesystem::current_path(original_cwd_);
        home_env_.reset();
        std::filesystem::remove_all(home_);
    }

    std::string home_;

   private:
    std::filesystem::path original_cwd_;
    std::optional<ScopedEnvVar> home_env_;
};

}  // namespace pi_test
