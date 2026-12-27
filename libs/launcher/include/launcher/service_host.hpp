#pragma once

#include <concepts>
#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace launcher
{

/// @brief RAII, type-erased owner for services used with `Launcher`.
///
/// `ServiceHost` turns rvalues and non-movable types into address-stable
/// lvalue references. Owned objects are destroyed in reverse order of
/// insertion when the host is cleared, destroyed, or move-assigned over.
///
/// @note A `ServiceHost` must outlive every `Launcher` that references its
///       objects.
class ServiceHost
{
private:
    using ErasedPtr = std::unique_ptr<void, void (*)(void*) noexcept>;

public:
    /// @brief Creates an empty host.
    ServiceHost() = default;
    /// @brief Deleted: a host owns its services and cannot be copied.
    ServiceHost(const ServiceHost&) = delete;
    /// @brief Deleted: a host owns its services and cannot be copied.
    ServiceHost& operator=(const ServiceHost&) = delete;

    /// @brief Transfers ownership of all hosted services.
    /// @param other The host to move from.
    ServiceHost(ServiceHost&&) noexcept = default;
    /// @brief Clears the current services, then takes ownership from `other`.
    /// @param other The host to move from.
    /// @return `*this`.
    ServiceHost& operator=(ServiceHost&& other) noexcept
    {
        if (this != &other)
        {
            clear();
            slots_ = std::move(other.slots_);
        }
        return *this;
    }

    /// @brief Destroys all hosted services in reverse insertion order.
    ~ServiceHost() noexcept
    {
        clear();
    }

    /// @brief Owns a value and returns a stable reference to it.
    /// @tparam T The service type, deduced from `value`.
    /// @param value The value to move into the host.
    /// @return A reference valid until the host is cleared or destroyed.
    template <typename T>
    requires(!std::is_lvalue_reference_v<T> &&
             std::move_constructible<std::remove_cvref_t<T>> &&
             std::constructible_from<std::remove_cvref_t<T>, T&&>)
    [[nodiscard]] std::remove_cvref_t<T>& own(T&& value)
    {
        using Value = std::remove_cvref_t<T>;
        return emplace<Value>(std::forward<T>(value));
    }

    /// @brief Constructs a service in place and returns a stable reference.
    /// @tparam T The service type to construct.
    /// @tparam Args The constructor argument types.
    /// @param args Arguments forwarded to `T`'s constructor.
    /// @return A reference valid until the host is cleared or destroyed.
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

    /// @brief Destroys all hosted services in reverse insertion order.
    void clear() noexcept
    {
        while (!slots_.empty())
        {
            slots_.pop_back();
        }
    }

    /// @brief Returns the number of hosted services.
    /// @return The current slot count.
    [[nodiscard]] std::size_t size() const noexcept { return slots_.size(); }
    /// @brief Returns `true` when no services are hosted.
    /// @return `true` if no services are hosted, `false` otherwise.
    [[nodiscard]] bool empty() const noexcept { return slots_.empty(); }

private:
    std::vector<ErasedPtr> slots_;
};

}  // namespace launcher
