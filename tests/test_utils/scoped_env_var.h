#pragma once

#include <cstdlib>

#include <optional>
#include <string>

namespace pi_test
{
/** 临时清除/设置环境变量（析构时恢复），避免宿主环境干扰测试。 */
class ScopedEnvVar
{
   public:
    explicit ScopedEnvVar(const char* name, const char* value = nullptr) : name_(name)
    {
        if (const char* old = std::getenv(name)) old_ = std::string(old);
        if (value)
            setenv(name, value, 1);
        else
            unsetenv(name);
    }
    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

    ~ScopedEnvVar()
    {
        if (old_)
            setenv(name_.c_str(), old_->c_str(), 1);
        else
            unsetenv(name_.c_str());
    }

   private:
    std::string name_;
    std::optional<std::string> old_;
};

}  // namespace pi_test
