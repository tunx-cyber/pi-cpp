#pragma once

#include <deque>
#include <mutex>
#include <string>

#include "pi/ai/model_registry.h"

namespace pi
{

/** 由对话和模型发现线程写入，UI 线程批量取出。 */
class ReplEventQueue
{
   public:
    struct Event
    {
        enum class Type
        {
            Delta,
            ImageLoaded,
            RunEnd,
            ToolStart,
            ToolEnd,
            ModelsLoaded,
        };
        Type type = Type::Delta;
        std::string text;
        std::string toolName;
        std::string detail;  // ToolStart 的命令参数或 ToolEnd 的输出
        bool isError = false;
        RemoteModelList models{};
    };

    /** 从空队列变为非空时返回 true，调用方负责唤醒 UI。 */
    bool push(Event event);
    std::deque<Event> take_all();

   private:
    std::mutex mutex_;
    std::deque<Event> events_;
};

}  // namespace pi
