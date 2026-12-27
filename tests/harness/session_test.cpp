#include "pi/harness/session.h"

#include <gtest/gtest.h>

#include <cstdio>

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>

#include "pi/harness/env.h"
#include "pi/harness/jsonl_repo.h"

namespace pi
{
namespace
{

class SessionTest : public ::testing::Test
{
   protected:
    void SetUp() override
    {
        char tmpl[] = "/tmp/pi_session_test_XXXXXX";
        root_ = mkdtemp(tmpl);
        fs_ = std::make_unique<PosixFileSystem>(root_);
    }

    void TearDown() override { std::filesystem::remove_all(root_); }

    std::string root_;
    std::unique_ptr<PosixFileSystem> fs_;
};

TEST(SessionStorageTest, UnopenedStorageRejectsWrites)
{
    JsonlSessionStorage storage;
    const auto result = storage.append_child(SessionTreeEntry{});
    ASSERT_FALSE(result.ok);
    EXPECT_EQ(result.error.code, SessionErrorCode::InvalidSession);
}

TEST_F(SessionTest, RoundTripWriteOpenAndBuildContext)
{
    JsonlSessionRepo repo(*fs_, root_ + "/sessions");
    const auto created = repo.create(root_);
    ASSERT_TRUE(created.ok) << created.error.message;
    auto session = created.value;

    // 写入一轮对话
    const auto user_id = session.append_message(Message::user("hello"));
    ASSERT_TRUE(user_id.ok);

    Message assistant;
    assistant.role = Role::Assistant;
    assistant.api = "openai-completions";
    assistant.provider = "deepseek";
    assistant.model = "deepseek-v4-flash";
    assistant.stopReason = StopReason::Stop;
    assistant.usage.input = 10;
    assistant.usage.output = 5;
    assistant.usage.totalTokens = 15;
    assistant.content.push_back(ContentBlock{});
    assistant.content.back().type = BlockType::Text;
    assistant.content.back().text = "hi there";
    const auto assistant_id = session.append_message(assistant);
    ASSERT_TRUE(assistant_id.ok);

    ASSERT_TRUE(session.append_model_change("deepseek", "deepseek-v4-flash").ok);
    ASSERT_TRUE(session.append_thinking_level_change("high").ok);

    // 重新打开
    const auto metadata = session.metadata();
    const auto reopened = repo.open(metadata);
    ASSERT_TRUE(reopened.ok) << reopened.error.message;

    const auto context = reopened.value.build_context();
    ASSERT_TRUE(context.ok) << context.error.message;
    const auto& ctx = context.value;
    ASSERT_EQ(ctx.messages.size(), 2u);
    EXPECT_EQ(ctx.messages[0].role, Role::User);
    EXPECT_EQ(ctx.messages[0].text_content(), "hello");
    EXPECT_EQ(ctx.messages[1].role, Role::Assistant);
    EXPECT_EQ(ctx.messages[1].text_content(), "hi there");
    EXPECT_EQ(ctx.messages[1].usage.output, 5);
    ASSERT_TRUE(ctx.model.has_value());
    EXPECT_EQ(ctx.model->first, "deepseek");
    EXPECT_EQ(ctx.model->second, "deepseek-v4-flash");
    EXPECT_EQ(ctx.thinkingLevel, "high");
}

TEST_F(SessionTest, ListFindsSessionsSortedByRecency)
{
    JsonlSessionRepo repo(*fs_, root_ + "/sessions");
    const auto first = repo.create(root_);
    ASSERT_TRUE(first.ok);
    const auto second = repo.create(root_);
    ASSERT_TRUE(second.ok);

    const auto sessions = repo.list(root_);
    ASSERT_TRUE(sessions.ok) << sessions.error.message;
    ASSERT_EQ(sessions.value.size(), 2u);
    // 新创建的在前
    EXPECT_EQ(sessions.value[0].id, second.value.metadata().id);
    EXPECT_EQ(sessions.value[1].id, first.value.metadata().id);
}

TEST_F(SessionTest, ContextFollowsParentChainAndKeepsOnlyLatestSummaryAndRecentMessages)
{
    const std::string path = root_ + "/branch.jsonl";
    ASSERT_TRUE(fs_->write_file(path,
                                R"({"type":"session","version":3,"id":"s"}
{"type":"thinking_level_change","id":"a","timestamp":"t","thinkingLevel":"high"}
{"type":"message","id":"b","parentId":"a","timestamp":"t","message":{"role":"user","content":[{"type":"text","text":"old"}]}}
{"type":"thinking_level_change","id":"x","parentId":"a","timestamp":"t","thinkingLevel":"off"}
{"type":"message","id":"c","parentId":"b","timestamp":"t","message":{"role":"user","content":[{"type":"text","text":"kept"}]}}
)")
                    .ok);
    auto opened = JsonlSessionStorage::open(*fs_, path);
    ASSERT_TRUE(opened.ok) << opened.error.message;
    Session session(std::make_shared<JsonlSessionStorage>(std::move(opened.value)));
    ASSERT_TRUE(session.append_compaction("earlier", "b", 100, {}, false).ok);
    ASSERT_TRUE(session.append_compaction("latest", "c", 80, {}, false).ok);
    ASSERT_TRUE(session.append_message(Message::user("next")).ok);
    const auto ctx = session.build_context();
    ASSERT_TRUE(ctx.ok);
    EXPECT_EQ(ctx.value.thinkingLevel, "high");
    ASSERT_EQ(ctx.value.messages.size(), 3u);
    EXPECT_NE(ctx.value.messages.front().text_content().find("latest"), std::string::npos);
    EXPECT_EQ(ctx.value.messages[1].text_content(), "kept");
    EXPECT_EQ(ctx.value.messages[2].text_content(), "next");
    ASSERT_EQ(session.get_branch("x").value.size(), 2u);
    EXPECT_EQ(session.get_entries().value.size(), 7u);
}

TEST_F(SessionTest, RejectsTypeMismatchedHeaderWithoutThrowing)
{
    // 合法 JSON 但 version 类型错误：应返回 Result 错误而不是抛异常终止进程
    ASSERT_TRUE(fs_->write_file(root_ + "/bad_header.jsonl",
                                "{\"type\":\"session\",\"version\":\"3\",\"id\":\"x\"}\n")
                    .ok);
    Result<JsonlSessionStorage, SessionError> storage;
    EXPECT_NO_THROW(storage = JsonlSessionStorage::open(*fs_, root_ + "/bad_header.jsonl"));
    EXPECT_FALSE(storage.ok);
}

TEST_F(SessionTest, RejectsTypeMismatchedEntryWithoutThrowing)
{
    ASSERT_TRUE(fs_->write_file(root_ + "/bad_entry.jsonl",
                                "{\"type\":\"session\",\"version\":3,\"id\":\"s\","
                                "\"timestamp\":\"2026-01-01T00:00:00.000Z\",\"cwd\":\"/tmp\"}\n"
                                "{\"type\":\"message\",\"id\":5,\"timestamp\":\"t\"}\n")
                    .ok);
    Result<JsonlSessionStorage, SessionError> storage;
    EXPECT_NO_THROW(storage = JsonlSessionStorage::open(*fs_, root_ + "/bad_entry.jsonl"));
    EXPECT_FALSE(storage.ok);
}

TEST_F(SessionTest, InvalidSessionFileRejected)
{
    ASSERT_TRUE(fs_->write_file(root_ + "/bad.jsonl", "not json\n").ok);
    const auto storage = JsonlSessionStorage::open(*fs_, root_ + "/bad.jsonl");
    EXPECT_FALSE(storage.ok);
}

TEST_F(SessionTest, RepoCreateUsesCwdEncoding)
{
    JsonlSessionRepo repo(*fs_, root_ + "/sessions");
    const auto created = repo.create("/some/path/with spaces");
    ASSERT_TRUE(created.ok);
    const auto sessions = repo.list("/some/path/with spaces");
    ASSERT_TRUE(sessions.ok);
    EXPECT_EQ(sessions.value.size(), 1u);
    // 其他 cwd 下看不到
    const auto others = repo.list("/other/path");
    ASSERT_TRUE(others.ok);
    EXPECT_TRUE(others.value.empty());
}

TEST_F(SessionTest, TruncatedTailLineIsRepairedOnOpen)
{
    // 回归：进程在追加中途被强杀（Ctrl+C/SIGKILL）会留下半行 JSON。
    // open 应截断到最后一个完整行并写回，而不是让整个会话打不开。
    JsonlSessionRepo repo(*fs_, root_ + "/sessions");
    const auto created = repo.create(root_);
    ASSERT_TRUE(created.ok);
    auto session = created.value;
    const auto id = session.append_message(Message::user("hello"));
    ASSERT_TRUE(id.ok);

    const std::string path = session.metadata().path;
    const auto appended = fs_->append_file(path, "{\"type\":\"mess");
    ASSERT_TRUE(appended.ok);

    const auto reopened = repo.open(session.metadata());
    ASSERT_TRUE(reopened.ok) << reopened.error.message;
    const auto context = reopened.value.build_context();
    ASSERT_TRUE(context.ok);
    ASSERT_EQ(context.value.messages.size(), 1u);
    EXPECT_EQ(context.value.messages[0].text_content(), "hello");

    // 半行已被截断移除
    const auto content = fs_->read_text_file(path);
    ASSERT_TRUE(content.ok);
    EXPECT_EQ(content.value.find("{\"type\":\"mess"), std::string::npos);
}

TEST_F(SessionTest, StreamingOpenPreservesRawPrefixAndRejectsInteriorCorruption)
{
    const std::string path = root_ + "/partial.jsonl";
    const std::string prefix =
        "\r\n{\"type\":\"session\",\"version\":3,\"id\":\"s\"}\r\n"
        "{\"type\":\"message\",\"message\":{\"role\":\"user\","
        "\"content\":\"hey\"},\"id\":\"one\",\"timestamp\":\"t\"}\r\n  \n";
    const std::string damaged = prefix + "{\"type\":\n  \n";
    ASSERT_TRUE(fs_->write_file(path, damaged + "{}\n").ok);
    auto failed = JsonlSessionStorage::open(*fs_, path);
    ASSERT_FALSE(failed.ok);
    EXPECT_EQ(failed.error.code, SessionErrorCode::InvalidEntry);
    EXPECT_EQ(fs_->read_text_file(path).value, damaged + "{}\n");

    ASSERT_TRUE(fs_->write_file(path, damaged).ok);
    auto repaired = JsonlSessionStorage::open(*fs_, path);
    ASSERT_TRUE(repaired.ok) << repaired.error.message;
    EXPECT_EQ(repaired.value.get_leaf_id().value, "one");
    EXPECT_EQ(fs_->read_text_file(path).value, prefix);
}

TEST_F(SessionTest, ResumeScansOnlyHeadersThenStreamsSelectedFile)
{
    struct CountingFs : PosixFileSystem
    {
        using PosixFileSystem::PosixFileSystem;
        size_t lines = 0;
        Result<std::string, FileError> read_text_file(const std::string&) override
        {
            ADD_FAILURE() << "resume should not buffer a complete JSONL file";
            return {};
        }
        Result<void, FileError> for_each_line(
            const std::string& path,
            const std::function<bool(const std::string&)>& callback) override
        {
            return PosixFileSystem::for_each_line(path,
                                                  [&](const std::string& line)
                                                  {
                                                      ++lines;
                                                      return callback(line);
                                                  });
        }
    } fs(root_);
    JsonlSessionRepo repo(fs, root_ + "/sessions");
    for (int i = 0; i < 2; ++i)
    {
        auto created = repo.create(root_);
        ASSERT_TRUE(created.ok);
        ASSERT_TRUE(created.value.append_message(Message::user("hello")).ok);
    }
    const auto list = repo.list(root_, false);
    ASSERT_TRUE(list.ok);
    ASSERT_EQ(list.value.size(), 2u);
    EXPECT_EQ(fs.lines, 2u);
    const auto reopened = repo.open(list.value.front());
    ASSERT_TRUE(reopened.ok) << reopened.error.message;
    EXPECT_EQ(fs.lines, 4u);
}

TEST_F(SessionTest, ConcurrentAppendsKeepLinearHistory)
{
    // 回归：REPL 中 UI 线程（/model 等切换）与 run 线程（消息持久化）会并发追加，
    // 存储必须保证历史链线性无分叉（并发下曾出现孤儿分支 + JSONL 行交错损坏）。
    JsonlSessionRepo repo(*fs_, root_ + "/sessions");
    const auto created = repo.create(root_);
    ASSERT_TRUE(created.ok);
    auto session = created.value;

    constexpr int kThreads = 4;
    constexpr int kPerThread = 50;
    std::vector<std::thread> threads;
    std::atomic<int> failures{0};
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back(
            [&session, t, &failures]
            {
                for (int i = 0; i < kPerThread; ++i)
                {
                    const auto id = session.append_message(
                        Message::user("t" + std::to_string(t) + "-" + std::to_string(i)));
                    if (!id.ok) failures.fetch_add(1);
                }
            });
    }
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(failures.load(), 0);

    // 重新打开：条目数一致，且父子链全程线性（每条 parentId == 前一条 id）
    const auto reopened = repo.open(session.metadata());
    ASSERT_TRUE(reopened.ok) << reopened.error.message;
    const auto branch = reopened.value.get_branch();
    ASSERT_TRUE(branch.ok) << branch.error.message;
    ASSERT_EQ(branch.value.size(), static_cast<size_t>(kThreads * kPerThread));
    std::string prev_id;
    for (const auto& entry : branch.value)
    {
        if (!prev_id.empty())
        {
            EXPECT_EQ(entry.parentId, prev_id);
        }
        prev_id = entry.id;
    }
}

TEST_F(SessionTest, ListSessionsPopulatesPreviewAndMessageCount)
{
    JsonlSessionRepo repo(*fs_, root_ + "/sessions");

    // 会话 1：多行首条用户消息 + 一条 assistant（共 2 条消息）
    const auto created = repo.create(root_);
    ASSERT_TRUE(created.ok);
    auto s1 = created.value;
    ASSERT_TRUE(s1.append_message(Message::user("line one\nline  two\tthree")).ok);
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.stopReason = StopReason::Stop;
    assistant.content.push_back(ContentBlock{});
    assistant.content.back().type = BlockType::Text;
    assistant.content.back().text = "reply";
    ASSERT_TRUE(s1.append_message(assistant).ok);

    // 会话 2：超长首条消息（>80 字符，应截断）
    const std::string long_text(200, 'x');
    const auto created2 = repo.create(root_);
    ASSERT_TRUE(created2.ok);
    auto s2 = created2.value;
    ASSERT_TRUE(s2.append_message(Message::user(long_text)).ok);

    const auto listed = repo.list(root_);
    ASSERT_TRUE(listed.ok) << listed.error.message;
    ASSERT_EQ(listed.value.size(), 2u);

    // 通过 id 定位（时间戳可能同毫秒，顺序按 id 兜底，不依赖创建先后）
    const SessionMetadata* meta1 = nullptr;
    const SessionMetadata* meta2 = nullptr;
    for (const auto& m : listed.value)
    {
        if (m.id == s1.metadata().id) meta1 = &m;
        if (m.id == s2.metadata().id) meta2 = &m;
    }
    ASSERT_NE(meta1, nullptr);
    ASSERT_NE(meta2, nullptr);

    // 预览：换行/制表符折叠为单空格，连续空白压缩
    EXPECT_EQ(meta1->preview, "line one line two three");
    EXPECT_EQ(meta1->messageCount, 2);
    // 长文本按 80 字符截断（UTF-8 边界安全）
    EXPECT_GT(meta2->preview.size(), 80u);
    EXPECT_EQ(meta2->preview.substr(0, 80), std::string(80, 'x'));
    EXPECT_EQ(meta2->messageCount, 1);
}

TEST_F(SessionTest, ListSkipsImagePayloadWhenBuildingPreview)
{
    JsonlSessionRepo repo(*fs_, root_ + "/sessions");
    const auto created = repo.create(root_);
    ASSERT_TRUE(created.ok);
    auto session = created.value;

    Message image_message;
    image_message.role = Role::User;
    ContentBlock image;
    image.type = BlockType::Image;
    image.mimeType = "image/png";
    image.data = std::string(100000, 'A');
    image_message.content.push_back(image);
    ASSERT_TRUE(session.append_message(image_message).ok);
    ASSERT_TRUE(session.append_message(Message::user("after image")).ok);

    const auto listed = repo.list(root_);
    ASSERT_TRUE(listed.ok) << listed.error.message;
    ASSERT_EQ(listed.value.size(), 1u);
    // 图片消息只计数，不解析 base64；预览取第一条纯文本用户消息
    EXPECT_EQ(listed.value[0].messageCount, 2);
    EXPECT_EQ(listed.value[0].preview, "after image");
}

}  // namespace
}  // namespace pi
