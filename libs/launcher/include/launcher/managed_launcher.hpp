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

/// @brief Marker requesting that `make_launcher` own a value.
/// @tparam T The service type.
template <typename T>
struct OwnedArg
{
    /// @brief The service type stored by the marker.
    using service_type = T;
    /// @brief The value to move into the managed launcher.
    T value;
};

/// @brief Marker requesting that `make_launcher` construct a service in place.
/// @tparam T The service type.
/// @tparam StoredArgs The stored constructor argument types.
template <typename T, typename... StoredArgs>
struct EmplaceArg
{
    /// @brief The service type stored by the marker.
    using service_type = T;
    /// @brief The constructor arguments, stored for later in-place construction.
    std::tuple<StoredArgs...> args;
};

/// @brief Slot specification for a borrowed lvalue service.
/// @tparam T The service type.
template <typename T>
struct BorrowedSlot
{
    /// @brief The service type stored by the slot.
    using service_type = T;
    /// @brief The non-owning storage type.
    using storage_type = std::reference_wrapper<T>;
};

/// @brief Slot specification for an owned service.
/// @tparam T The service type.
template <typename T>
struct OwnedSlot
{
    /// @brief The service type stored by the slot.
    using service_type = T;
    /// @brief The owning storage type.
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

/// @brief Wraps a value so `make_launcher` owns it in a stable slot.
/// @tparam T The service type, deduced from `value`.
/// @param value The value to move into the managed launcher.
/// @return An `OwnedArg` marker.
template <typename T>
requires(!std::is_lvalue_reference_v<T> &&
         !detail::is_arg_marker_v<std::remove_cvref_t<T>> &&
         std::move_constructible<std::remove_cvref_t<T>> &&
         std::constructible_from<std::remove_cvref_t<T>, T&&>)
[[nodiscard]] constexpr OwnedArg<std::remove_cvref_t<T>> own(T&& value)
{
    return OwnedArg<std::remove_cvref_t<T>>{std::forward<T>(value)};
}

/// @brief Selects in-place construction for `make_launcher`.
/// @tparam T The service type to construct.
/// @tparam Args The constructor argument types.
/// @param args Arguments forwarded to `T`'s constructor.
/// @return An `EmplaceArg` marker holding the forwarded arguments.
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

/// @brief Owning launcher combining stable slot storage with `Launcher`.
///
/// Slots are constructed left to right. `destroy_all()` tears services down
/// right to left, then the owned slots themselves are destroyed right to left.
/// Borrowed lvalues are referenced, not owned.
///
/// @tparam SlotSpecs The slot specifications, in construction order.
template <typename... SlotSpecs>
class ManagedLauncher
{
public:
    /// @brief The pure-lvalue launcher bound to the stored slots.
    using InnerLauncher = Launcher<typename SlotSpecs::service_type...>;
    /// @brief The common error type deduced from the services, or `void`.
    using Error = typename InnerLauncher::Error;
    /// @brief The `Outcome` type returned by lifecycle operations.
    using OutcomeType = typename InnerLauncher::OutcomeType;

private:
    using Storage = detail::OrderedStorage<typename SlotSpecs::storage_type...>;

    template <std::size_t... I>
    InnerLauncher build_inner(std::index_sequence<I...> /*unused*/) noexcept
    {
        return InnerLauncher(detail::deref_slot(detail::storage_get<I>(storage_))...);
    }

public:
    /// @brief Constructs slots from `args` and binds the inner launcher.
    /// @tparam Args The marker or borrowed-lvalue argument types.
    /// @param args Borrowed lvalues, `own(...)` markers, or `emplace<T>(...)`
    ///             markers, in construction order.
    template <typename... Args>
    requires(sizeof...(Args) == sizeof...(SlotSpecs))
    explicit ManagedLauncher(Args&&... args)
        : storage_(std::forward<Args>(args)...),
          launcher_(build_inner(std::make_index_sequence<sizeof...(SlotSpecs)>{}))
    {
    }

    /// @brief Deleted: a managed launcher owns its slots and cannot be copied.
    ManagedLauncher(const ManagedLauncher&) = delete;
    /// @brief Deleted: a managed launcher owns its slots and cannot be copied.
    ManagedLauncher& operator=(const ManagedLauncher&) = delete;

    /// @brief Moves the owned slots and the bound launcher.
    /// @param other The managed launcher to move from.
    ManagedLauncher(ManagedLauncher&& other) noexcept = default;

    /// @brief Tears down the current services, then moves from `other`.
    /// @param other The managed launcher to move from.
    /// @return `*this`.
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

    /// @brief Destroys the bound launcher, then the owned slots in reverse order.
    ~ManagedLauncher() = default;

    /// @brief Returns the stored reference to `Service`.
    /// @tparam Service The service type to look up.
    /// @param self The managed launcher object, forwarded with its value category.
    /// @return A reference to the service, preserving constness.
    /// @pre `Service` is one of the managed service types.
    template <typename Service>
    requires detail::RegisteredSlot<Service, typename SlotSpecs::service_type...>
    constexpr decltype(auto) get(this auto&& self) noexcept
    {
        return std::forward_like<decltype(self)>(self.launcher_).template get<Service>();
    }

    /// @brief Builds one service through the inner launcher.
    /// @tparam Service The service type to build.
    /// @return An `OutcomeType` describing success or the first failure.
    template <typename Service>
    requires detail::BuildableService<Service, Error, typename SlotSpecs::service_type...>
    OutcomeType launch()
    {
        return launcher_.template launch<Service>();
    }

    /// @brief Builds every buildable service in slot order.
    /// @return An `OutcomeType` describing success or the first failure.
    OutcomeType launch_all()
    {
        return launcher_.launch_all();
    }

    /// @brief Destroys one service at most once.
    /// @tparam Service The service type to destroy.
    /// @return An `OutcomeType` describing success or the first failure.
    template <typename Service>
    requires detail::DestroyableService<Service, Error, typename SlotSpecs::service_type...>
    OutcomeType destroy()
    {
        return launcher_.template destroy<Service>();
    }

    /// @brief Destroys every destroyable service in reverse slot order.
    /// @return An `OutcomeType` describing success or the first failure.
    OutcomeType destroy_all()
    {
        return launcher_.destroy_all();
    }

    /// @brief Returns the underlying pure-lvalue launcher.
    /// @return A mutable reference to the inner launcher.
    constexpr InnerLauncher& underlying() & noexcept { return launcher_; }
    /// @brief Returns the underlying pure-lvalue launcher.
    /// @return A const reference to the inner launcher.
    constexpr const InnerLauncher& underlying() const& noexcept { return launcher_; }
    /// @brief Returns the underlying pure-lvalue launcher by move.
    /// @return An rvalue reference to the inner launcher.
    constexpr InnerLauncher&& underlying() && noexcept { return std::move(launcher_); }

private:
    Storage storage_;
    InnerLauncher launcher_;
};

/// @brief Creates a `ManagedLauncher` from borrowed lvalues and ownership markers.
/// @tparam Args The marker or borrowed-lvalue argument types.
/// @param args Borrowed lvalues, `own(...)` markers, or `emplace<T>(...)`
///             markers, in construction order.
/// @return A managed launcher owning the marked services and referencing the
///         borrowed lvalues.
template <typename... Args>
requires(sizeof...(Args) > 0 && (detail::ValidMakeLauncherArg<Args> && ...))
[[nodiscard]] auto make_launcher(Args&&... args)
{
    return ManagedLauncher<detail::slot_spec_t<Args>...>(std::forward<Args>(args)...);
}

}  // namespace launcher
