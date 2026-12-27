#pragma once

#include <chrono>
#include <cstdint>

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "pi/ai/types.h"

namespace pi
{

/** Look up a built-in model by id. */
std::optional<ModelInfo> get_model(const std::string& modelId);

/** 内置模型覆盖的 provider 列表。 */
std::vector<std::string> get_providers();

/** 某个 provider 下的内置模型。 */
std::vector<ModelInfo> get_models(const std::string& provider);

/**
 * 为注册表里没有的模型 id 推断能力模板（reasoning / thinkingLevelMap / 上下文窗口等）。
 *
 * `GET /models` 只返回 id，不带能力信息；若直接把远端模型当成纯文本模型，
 * 支持思考的模型（如 deepseek-flash）会被错误地限制为 thinking=off。
 * 匹配顺序：
 *   1. id 前缀与已注册模型的 provider 一致（deepseek-flash → deepseek）；
 *   2. 端点 host 与已注册模型一致（同一个服务商）。
 * 找不到返回 nullopt，调用方应使用保守默认值（不支持思考、较小上下文窗口）。
 */
std::optional<ModelInfo> find_model_template(const std::string& modelId,
                                             const std::string& baseUrl);

/** 根据当前端点解析模型。优先使用内置元数据，远端 id 继承同族能力或使用通用配置。 */
ModelInfo resolve_model_info(const std::string& modelId, const std::string& baseUrl);

/** Equality by id + provider. */
bool models_are_equal(const ModelInfo& a, const ModelInfo& b);

/** GET /models 返回的单个模型（OpenAI 兼容格式，仅保留展示/切换所需字段）。 */
struct RemoteModel
{
    std::string id;
    std::string ownedBy;
    int64_t created = 0;
};

/** GET /models 的结果；error 为空表示成功。 */
struct RemoteModelList
{
    std::vector<RemoteModel> models;
    std::string error;
};

inline constexpr std::chrono::milliseconds kModelListTimeout{10000};

/**
 * 调用 OpenAI 兼容端点的 `GET {baseUrl}/models` 列出模型。
 * 不抛异常：失败时 models 为空、error 为说明（HTTP 错误/网络错误/响应格式不符）。
 * apiKey 为空时不发送 Authorization 头（兼容无需鉴权的本地端点）。
 */
RemoteModelList list_remote_models(const std::string& baseUrl, const std::string& apiKey,
                                   std::chrono::milliseconds timeout = kModelListTimeout,
                                   std::shared_ptr<std::atomic<bool>> abort = {});

/**
 * 解析 GET /models 的响应（独立出来便于单测）。
 * statusCode >= 400 时提取 error.message 作为 error。
 */
RemoteModelList parse_model_list_response(long statusCode, const std::string& body);

}  // namespace pi
