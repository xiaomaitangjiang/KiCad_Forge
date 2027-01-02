// 进程内按规范路径（source_key）排序加锁的 RAII 护栏与竞争计数。
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace kforge::files
{

/// 进程内按规范路径（source_key）排序加锁的 RAII 护栏：
/// - 统一锁序：editing_commit_mutex → SourcePathLockGuard（规范路径升序）→ DbSession；
/// - 保证每个 mutex 的 shared_ptr 活到对应 unique_lock 解锁之后，异常路径绝不泄漏锁。
class SourcePathLockGuard
{
public:
    SourcePathLockGuard() = default;
    ~SourcePathLockGuard() noexcept { unlock(); }

    SourcePathLockGuard(SourcePathLockGuard&&) noexcept = default;
    SourcePathLockGuard& operator=(SourcePathLockGuard&& other) noexcept
    {
        if (this != &other)
        {
            unlock();
            mutexes_ = std::move(other.mutexes_);
            locks_ = std::move(other.locks_);
        }
        return *this;
    }
    SourcePathLockGuard(const SourcePathLockGuard&) = delete;
    SourcePathLockGuard& operator=(const SourcePathLockGuard&) = delete;

    void unlock() noexcept
    {
        while (!locks_.empty())
            locks_.pop_back();
        mutexes_.clear();
    }

    [[nodiscard]] bool empty() const noexcept { return locks_.empty(); }

private:
    friend SourcePathLockGuard acquire_source_path_locks(const std::vector<std::string>& keys);
    // 成员声明顺序保证即使绕过 unlock() 也先析构 locks_ 再释放 mutexes_
    std::vector<std::shared_ptr<std::mutex>> mutexes_;
    std::vector<std::unique_lock<std::mutex>> locks_;
};

/// 按规范路径排序去重后一次取得全部来源文件锁；空键自动忽略。
[[nodiscard]] SourcePathLockGuard acquire_source_path_locks(const std::vector<std::string>& keys);

/// 单路径来源锁便捷入口。
[[nodiscard]] SourcePathLockGuard acquire_source_path_lock(const std::string& key);

/// 累计来源锁竞争次数（仅在 try_lock 未命中进入阻塞等待时递增，供观测与并发验证使用）。
[[nodiscard]] std::uint64_t source_path_lock_contention_count() noexcept;

}  // namespace kforge::files
