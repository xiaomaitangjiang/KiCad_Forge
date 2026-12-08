#pragma once

#include "launcher/core.hpp"
#include "launcher/detail/traits.hpp"

#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>

namespace launcher
{

template <typename T>
struct OwnedArg
{
    using service_type = T;
    T value;
};

template <typename T, typename... StoredArgs>
struct EmplaceArg
{
    using service_type = T;
    std::tuple<StoredArgs...> args;
};

template <typename T>
struct BorrowedSlot
{
    using service_type = T;
    using storage_type = std::reference_wrapper<T>;
};

template <typename T>
struct OwnedSlot
{
    using service_type = T;
    using storage_type = std::unique_ptr<T>;
};

namespace detail
{

template <typename T>
struct is_arg_marker : std::false_type
{
};

template <typename T>
struct is_arg_marker<OwnedArg<T>> : std::true_type
{
};

template <typename T, typename... Args>
struct is_arg_marker<EmplaceArg<T, Args...>> : std::true_type
{
};

template <typename T>
inline constexpr bool is_arg_marker_v = is_arg_marker<std::remove_cvref_t<T>>::value;

template <typename Arg>
concept ValidMakeLauncherArg =
    (std::is_lvalue_reference_v<Arg> && !is_arg_marker_v<std::remove_cvref_t<Arg>>) ||
    (!std::is_lvalue_reference_v<Arg> &&
     !std::is_const_v<std::remove_reference_t<Arg>> &&
     is_arg_marker_v<std::remove_cvref_t<Arg>>);

template <typename Arg>
struct slot_spec_for;

template <typename T>
struct slot_spec_for<T&>
{
    using type = BorrowedSlot<T>;
};

template <typename T>
struct slot_spec_for<OwnedArg<T>>
{
    using type = OwnedSlot<T>;
};

template <typename T, typename... Args>
struct slot_spec_for<EmplaceArg<T, Args...>>
{
    using type = OwnedSlot<T>;
};

template <typename Arg>
using slot_spec_t = typename slot_spec_for<Arg>::type;

template <typename Slot, typename Arg>
decltype(auto) make_storage_slot(Arg&& arg)
{
    using RawArg = std::remove_cvref_t<Arg>;
    if constexpr (is_arg_marker_v<RawArg>)
    {
        using T = typename RawArg::service_type;
        if constexpr (std::is_same_v<RawArg, OwnedArg<T>>)
        {
            return std::make_unique<T>(std::move(arg.value));
        }
        else
        {
            return std::apply(
                [](auto&&... unpacked) {
                    return std::make_unique<T>(std::forward<decltype(unpacked)>(unpacked)...);
                },
                std::move(arg.args));
        }
    }
    else
    {
        return std::ref(arg);
    }
}

template <typename... StorageTs>
struct OrderedStorage;

template <>
struct OrderedStorage<>
{
    OrderedStorage() = default;
};

template <typename Head, typename... Tail>
struct OrderedStorage<Head, Tail...>
{
    Head head;
    LAUNCHER_NO_UNIQUE_ADDRESS OrderedStorage<Tail...> tail;

    template <typename FirstArg, typename... RestArgs>
    requires(sizeof...(RestArgs) == sizeof...(Tail))
    explicit OrderedStorage(FirstArg&& first, RestArgs&&... rest)
        : head(make_storage_slot<Head>(std::forward<FirstArg>(first))),
          tail(std::forward<RestArgs>(rest)...)
    {
    }

    OrderedStorage(OrderedStorage&&) noexcept = default;
    OrderedStorage& operator=(OrderedStorage&&) noexcept = default;
    OrderedStorage(const OrderedStorage&) = delete;
    OrderedStorage& operator=(const OrderedStorage&) = delete;
};

template <std::size_t I, typename Head, typename... Tail>
constexpr auto& storage_get(OrderedStorage<Head, Tail...>& storage) noexcept
{
    if constexpr (I == 0)
        return storage.head;
    else
        return storage_get<I - 1>(storage.tail);
}

template <std::size_t I, typename Head, typename... Tail>
constexpr const auto& storage_get(const OrderedStorage<Head, Tail...>& storage) noexcept
{
    if constexpr (I == 0)
        return storage.head;
    else
        return storage_get<I - 1>(storage.tail);
}

template <typename T>
constexpr T& deref_slot(std::reference_wrapper<T>& slot) noexcept
{
    return slot.get();
}

template <typename T>
constexpr T& deref_slot(std::unique_ptr<T>& slot) noexcept
{
    return *slot;
}

template <typename T>
void reset_slot_if_owned(std::reference_wrapper<T>& /*unused*/) noexcept
{
}

template <typename T>
void reset_slot_if_owned(std::unique_ptr<T>& slot) noexcept
{
    slot.reset();
}

inline void reset_owned_reverse(OrderedStorage<>& /*unused*/) noexcept
{
}

template <typename Head, typename... Tail>
void reset_owned_reverse(OrderedStorage<Head, Tail...>& storage) noexcept
{
    reset_owned_reverse(storage.tail);
    reset_slot_if_owned(storage.head);
}

}  // namespace detail

template <typename T>
requires(!std::is_lvalue_reference_v<T> &&
         !detail::is_arg_marker_v<std::remove_cvref_t<T>> &&
         std::move_constructible<std::remove_cvref_t<T>> &&
         std::constructible_from<std::remove_cvref_t<T>, T&&>)
[[nodiscard]] constexpr OwnedArg<std::remove_cvref_t<T>> own(T&& value)
{
    return OwnedArg<std::remove_cvref_t<T>>{std::forward<T>(value)};
}

template <typename T, typename... Args>
requires(!std::is_reference_v<T> && !std::is_volatile_v<T> &&
         std::constructible_from<T, Args...> &&
         std::constructible_from<
             T, std::conditional_t<std::is_lvalue_reference_v<Args>, Args, std::decay_t<Args>>...>)
[[nodiscard]] constexpr auto emplace(Args&&... args)
{
    return EmplaceArg<
        T,
        std::conditional_t<std::is_lvalue_reference_v<Args>, Args, std::decay_t<Args>>...>{
        std::tuple<
            std::conditional_t<std::is_lvalue_reference_v<Args>, Args, std::decay_t<Args>>...>(
            std::forward<Args>(args)...)};
}

template <typename... SlotSpecs>
class ManagedLauncher
{
public:
    using InnerLauncher = Launcher<typename SlotSpecs::service_type...>;
    using Error = typename InnerLauncher::Error;
    using OutcomeType = typename InnerLauncher::OutcomeType;

private:
    using Storage = detail::OrderedStorage<typename SlotSpecs::storage_type...>;

    template <std::size_t... I>
    InnerLauncher build_inner(std::index_sequence<I...> /*unused*/) noexcept
    {
        return InnerLauncher(detail::deref_slot(detail::storage_get<I>(storage_))...);
    }

public:
    template <typename... Args>
    requires(sizeof...(Args) == sizeof...(SlotSpecs))
    explicit ManagedLauncher(Args&&... args)
        : storage_(std::forward<Args>(args)...),
          launcher_(build_inner(std::make_index_sequence<sizeof...(SlotSpecs)>{}))
    {
    }

    ManagedLauncher(const ManagedLauncher&) = delete;
    ManagedLauncher& operator=(const ManagedLauncher&) = delete;

    ManagedLauncher(ManagedLauncher&& other) noexcept = default;

    ManagedLauncher& operator=(ManagedLauncher&& other) noexcept
    {
        if (this != &other)
        {
            launcher_.destroy_all_unchecked();
            detail::reset_owned_reverse(storage_);
            storage_ = std::move(other.storage_);
            launcher_ = std::move(other.launcher_);
        }
        return *this;
    }

    ~ManagedLauncher() = default;

    template <typename Service>
    requires detail::RegisteredSlot<Service, typename SlotSpecs::service_type...>
    constexpr decltype(auto) get(this auto&& self) noexcept
    {
        return std::forward_like<decltype(self)>(self.launcher_).template get<Service>();
    }

    template <typename Service>
    requires detail::BuildableService<Service, Error, typename SlotSpecs::service_type...>
    OutcomeType launch()
    {
        return launcher_.template launch<Service>();
    }

    OutcomeType launch_all()
    {
        return launcher_.launch_all();
    }

    template <typename Service>
    requires detail::DestroyableService<Service, Error, typename SlotSpecs::service_type...>
    OutcomeType destroy()
    {
        return launcher_.template destroy<Service>();
    }

    OutcomeType destroy_all()
    {
        return launcher_.destroy_all();
    }

    constexpr InnerLauncher& underlying() & noexcept { return launcher_; }
    constexpr const InnerLauncher& underlying() const& noexcept { return launcher_; }
    constexpr InnerLauncher&& underlying() && noexcept { return std::move(launcher_); }

private:
    Storage storage_;
    InnerLauncher launcher_;
};

template <typename... Args>
requires(sizeof...(Args) > 0 && (detail::ValidMakeLauncherArg<Args> && ...))
[[nodiscard]] auto make_launcher(Args&&... args)
{
    return ManagedLauncher<detail::slot_spec_t<Args>...>(std::forward<Args>(args)...);
}

}  // namespace launcher
