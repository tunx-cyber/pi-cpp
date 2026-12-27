#include "pi/app/repl_events.h"

#include <gtest/gtest.h>

namespace pi
{
namespace
{

using Type = ReplEventQueue::Event::Type;

TEST(ReplEventQueueTest, WakesOncePerBatchAndPreservesEventOrder)
{
    ReplEventQueue queue;
    EXPECT_FALSE(queue.push({Type::Delta, "", "", ""}));
    EXPECT_TRUE(queue.push({Type::Delta, "你", "", ""}));
    EXPECT_FALSE(queue.push({Type::Delta, "好", "", ""}));
    EXPECT_FALSE(queue.push({Type::ToolStart, "", "read", ""}));
    EXPECT_FALSE(queue.push({Type::ToolEnd, "", "read", ""}));
    EXPECT_FALSE(queue.push({Type::Delta, "after", "", ""}));
    EXPECT_FALSE(queue.push({Type::RunEnd, "", "", ""}));
    const auto events = queue.take_all();
    ASSERT_EQ(events.size(), 5u);
    EXPECT_EQ(events[0].text, "你好");
    EXPECT_EQ(events[1].type, Type::ToolStart);
    EXPECT_EQ(events[2].type, Type::ToolEnd);
    EXPECT_EQ(events[3].text, "after");
    EXPECT_EQ(events[4].type, Type::RunEnd);
    EXPECT_TRUE(queue.push({Type::ModelsLoaded, "", "", ""}));
    EXPECT_EQ(queue.take_all().size(), 1u);
}

TEST(ReplEventQueueTest, BurstsHaveBoundedMergeSizeWithoutLosingText)
{
    ReplEventQueue queue;
    int wakeups = 0;
    std::string expected;
    for (int i = 0; i < 10000; ++i)
    {
        const auto part = std::to_string(i);
        expected += part;
        if (queue.push({Type::Delta, part, "", ""})) ++wakeups;
    }
    EXPECT_EQ(wakeups, 1);
    const auto events = queue.take_all();
    EXPECT_EQ(events.size(), 3u);
    std::string actual;
    for (const auto& event : events)
    {
        EXPECT_LE(event.text.size(), 16 * 1024u);
        actual += event.text;
    }
    EXPECT_EQ(actual, expected);
}

}  // namespace
}  // namespace pi
