#include "core/filesystem/lock.h"

#include <algorithm>
#include <atomic>
#include <map>

namespace kforge::files
{

namespace
{

// 进程内唯一注册表、注册表互斥量与竞争计数器。
// 既有边界：weak_ptr 失效后键仍保留在注册表中，首期不引入清理算法。
std::mutex g_registry_mutex;
std::atomic<std::uint64_t> g_source_lock_contentions{0};

std::map<std::string, std::weak_ptr<std::mutex>>& lock_registry()
{
    static std::map<std::string, std::weak_ptr<std::mutex>> registry;
    return registry;
}

}  // namespace

SourcePathLockGuard acquire_source_path_locks(const std::vector<std::string>& keys)
{
    std::vector<std::string> sorted;
    sorted.reserve(keys.size());
    for (const auto& key : keys)
    {
        if (!key.empty())
            sorted.push_back(key);
    }
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

    SourcePathLockGuard guard;
    if (sorted.empty())
        return guard;

    guard.mutexes_.reserve(sorted.size());
    {
        // 只在建表/查找时持登记表锁；真正的等待在登记表之外做，
        // 避免一次慢操作把所有文件操作都堵在登记表上。
        std::lock_guard registry_lock(g_registry_mutex);
        for (const auto& key : sorted)
        {
            auto& slot = lock_registry()[key];
            auto lock = slot.lock();
            if (!lock)
            {
                lock = std::make_shared<std::mutex>();
                slot = lock;
            }
            guard.mutexes_.push_back(std::move(lock));
        }
    }

    guard.locks_.reserve(guard.mutexes_.size());
    // 已按规范路径排序 → 全局取锁顺序一致，不会互相等待
    for (auto& mutex : guard.mutexes_)
    {
        std::unique_lock<std::mutex> lk(*mutex, std::defer_lock);
        if (!lk.try_lock())
        {
            g_source_lock_contentions.fetch_add(1, std::memory_order_release);
            lk.lock();
        }
        guard.locks_.push_back(std::move(lk));
    }
    return guard;
}

SourcePathLockGuard acquire_source_path_lock(const std::string& key)
{
    if (key.empty())
        return {};
    return acquire_source_path_locks(std::vector<std::string>{key});
}

std::uint64_t source_path_lock_contention_count() noexcept
{
    return g_source_lock_contentions.load(std::memory_order_acquire);
}

}  // namespace kforge::files
