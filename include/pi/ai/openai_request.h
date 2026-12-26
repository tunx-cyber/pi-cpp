#pragma once

#include "pi/ai/openai_mini.h"
#include "pi/ai/transport_adapter.h"

namespace pi
{

/** 将当前对话、工具定义和推理选项映射到 Chat Completions 请求。 */
openai::ChatCompletionRequest build_openai_chat_request(const ModelInfo& model,
                                                        const std::vector<Message>& messages,
                                                        const StreamRequestOptions& opts);

}  // namespace pi
