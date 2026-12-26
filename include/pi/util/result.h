#pragma once

#include <utility>

namespace pi
{

template <typename TValue, typename TError>
struct [[nodiscard]] Result
{
    bool ok = false;
    TValue value{};
    TError error{};

    static Result ok_value(TValue value)
    {
        Result result;
        result.ok = true;
        result.value = std::move(value);
        return result;
    }
    static Result err_value(TError error)
    {
        Result result;
        result.ok = false;
        result.error = std::move(error);
        return result;
    }
};

template <typename TError>
struct [[nodiscard]] Result<void, TError>
{
    bool ok = false;
    TError error{};

    static Result ok_value()
    {
        Result result;
        result.ok = true;
        return result;
    }
    static Result err_value(TError error)
    {
        Result result;
        result.ok = false;
        result.error = std::move(error);
        return result;
    }
};

}  // namespace pi
