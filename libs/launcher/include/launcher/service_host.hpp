#pragma once

#include <concepts>
#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace launcher
{

class ServiceHost
{
private:
    using ErasedPtr = std::unique_ptr<void, void (*)(void*) noexcept>;

public:
    ServiceHost() = default;
    ServiceHost(const ServiceHost&) = delete;
    ServiceHost& operator=(const ServiceHost&) = delete;

    ServiceHost(ServiceHost&&) noexcept = default;
    ServiceHost& operator=(ServiceHost&& other) noexcept
    {
        if (this != &other)
        {
            clear();
            slots_ = std::move(other.slots_);
        }
        return *this;
    }

    ~ServiceHost() noexcept
    {
        clear();
    }

    template <typename T>
    requires(!std::is_lvalue_reference_v<T> &&
             std::move_constructible<std::remove_cvref_t<T>> &&
             std::constructible_from<std::remove_cvref_t<T>, T&&>)
    [[nodiscard]] std::remove_cvref_t<T>& own(T&& value)
    {
        using Value = std::remove_cvref_t<T>;
        return emplace<Value>(std::forward<T>(value));
    }

    template <typename T, typename... Args>
    requires(!std::is_reference_v<T> && !std::is_volatile_v<T> &&
             std::constructible_from<T, Args...>)
    [[nodiscard]] T& emplace(Args&&... args)
    {
        auto* raw = new T(std::forward<Args>(args)...);
        void* erased = const_cast<void*>(static_cast<const void*>(raw));
        ErasedPtr guard(erased, +[](void* p) noexcept {
            if constexpr (std::is_const_v<T>)
            {
                delete static_cast<T*>(static_cast<const void*>(p));
            }
            else
            {
                delete static_cast<T*>(p);
            }
        });
        slots_.push_back(std::move(guard));
        return *raw;
    }

    void clear() noexcept
    {
        while (!slots_.empty())
        {
            slots_.pop_back();
        }
    }

    [[nodiscard]] std::size_t size() const noexcept { return slots_.size(); }
    [[nodiscard]] bool empty() const noexcept { return slots_.empty(); }

private:
    std::vector<ErasedPtr> slots_;
};

}  // namespace launcher
