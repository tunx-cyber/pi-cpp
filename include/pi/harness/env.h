#pragma once

#include <sys/types.h>

#include <cstddef>
#include <cstdint>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "pi/util/result.h"

namespace pi
{

enum class FileErrorCode
{
    Aborted,
    NotFound,
    PermissionDenied,
    NotDirectory,
    IsDirectory,
    Invalid,
    NotSupported,
    Unknown
};

struct FileError
{
    FileErrorCode code = FileErrorCode::Unknown;
    std::string message;
    std::string path;
};

enum class ExecutionErrorCode
{
    Aborted,
    Timeout,
    ShellUnavailable,
    SpawnError,
    CallbackError,
    Unknown
};

struct ExecutionError
{
    ExecutionErrorCode code = ExecutionErrorCode::Unknown;
    std::string message;
};

enum class FileKind
{
    File,
    Directory,
    Symlink
};

struct FileInfo
{
    std::string name;
    std::string path;
    FileKind kind = FileKind::File;
    int64_t size = 0;
    int64_t mtimeMs = 0;
};

struct ExecOptions
{
    std::string cwd;
    std::map<std::string, std::string> env;
    std::optional<int> timeoutSeconds;
    std::shared_ptr<std::atomic<bool>> abort;
    /** 单次命令保留的输出上限（0 = 不限制）；超出部分丢弃并计入 truncatedBytes。 */
    size_t maxOutputBytes = 0;
    std::function<void(const std::string&)> onStdout;
    std::function<void(const std::string&)> onStderr;
};

struct ExecResult
{
    std::string stdout;
    std::string stderr;
    int exitCode = 0;
    size_t truncatedBytes = 0;
};

/** 文件系统能力接口（POSIX 实现；操作不抛异常，失败编码为 Result）。 */
class FileSystem
{
   public:
    virtual ~FileSystem() = default;
    virtual std::string cwd() const = 0;
    virtual Result<std::string, FileError> absolute_path(const std::string& path) = 0;
    virtual Result<std::string, FileError> join_path(const std::vector<std::string>& parts) = 0;
    virtual Result<std::string, FileError> read_text_file(const std::string& path) = 0;
    virtual Result<std::vector<std::string>, FileError> read_text_lines(const std::string& path,
                                                                        int maxLines = -1) = 0;
    /** 逐行流式读取（不把整个文件载入内存）；callback 返回 false 时提前停止。 */
    virtual Result<void, FileError> for_each_line(
        const std::string& path, const std::function<bool(const std::string&)>& callback) = 0;
    virtual Result<void, FileError> write_file(const std::string& path,
                                               const std::string& content) = 0;
    virtual Result<void, FileError> append_file(const std::string& path,
                                                const std::string& content) = 0;
    virtual Result<FileInfo, FileError> file_info(const std::string& path) = 0;
    virtual Result<std::vector<FileInfo>, FileError> list_dir(const std::string& path) = 0;
    virtual Result<std::string, FileError> canonical_path(const std::string& path) = 0;
    virtual Result<bool, FileError> exists(const std::string& path) = 0;
    virtual Result<void, FileError> create_dir(const std::string& path, bool recursive = true) = 0;
    virtual Result<void, FileError> remove(const std::string& path, bool recursive = false) = 0;
};

/** Shell 执行能力。 */
class Shell
{
   public:
    virtual ~Shell() = default;
    virtual Result<ExecResult, ExecutionError> exec(const std::string& command,
                                                    const ExecOptions& options) = 0;
};

/** POSIX 文件系统实现。 */
class PosixFileSystem : public FileSystem
{
   public:
    explicit PosixFileSystem(std::string cwd) : cwd_(std::move(cwd)) {}

    std::string cwd() const override { return cwd_; }

    Result<std::string, FileError> absolute_path(const std::string& path) override;
    Result<std::string, FileError> join_path(const std::vector<std::string>& parts) override;
    Result<std::string, FileError> read_text_file(const std::string& path) override;
    Result<std::vector<std::string>, FileError> read_text_lines(const std::string& path,
                                                                int maxLines) override;
    Result<void, FileError> for_each_line(
        const std::string& path, const std::function<bool(const std::string&)>& callback) override;
    Result<void, FileError> write_file(const std::string& path,
                                       const std::string& content) override;
    Result<void, FileError> append_file(const std::string& path,
                                        const std::string& content) override;
    Result<FileInfo, FileError> file_info(const std::string& path) override;
    Result<std::vector<FileInfo>, FileError> list_dir(const std::string& path) override;
    Result<std::string, FileError> canonical_path(const std::string& path) override;
    Result<bool, FileError> exists(const std::string& path) override;
    Result<void, FileError> create_dir(const std::string& path, bool recursive) override;
    Result<void, FileError> remove(const std::string& path, bool recursive) override;

   private:
    std::string resolve(const std::string& path) const;
    std::string cwd_;
};

/** POSIX shell：fork/exec /bin/sh，abort 时 kill。 */
class PosixShell : public Shell
{
   public:
    Result<ExecResult, ExecutionError> exec(const std::string& command,
                                            const ExecOptions& options) override;

    /** 强制终止所有通过本类启动的子进程（进程组）。退出前调用一次。 */
    static void kill_all_children();

   private:
    static void register_child(pid_t pid);

    static std::mutex children_mutex_;
    static std::set<pid_t> children_;
};

}  // namespace pi
