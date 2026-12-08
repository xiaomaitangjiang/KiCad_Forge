#pragma once

#include "launcher/detail/concepts.hpp"
#include "launcher/detail/tagged_tuple.hpp"
#include "launcher/detail/traits.hpp"

#include <array>
#include <concepts>
#include <cstddef>
#include <expected>
#include <functional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace launcher
{

template <typename Service>
struct ServiceTag
{
};

template <typename Error, typename... Servers>
struct Outcome
{
    std::expected<void, Error> result{};
    std::variant<ServiceTag<std::decay_t<Servers>>...> fail{};

    [[nodiscard]] constexpr bool ok() const noexcept { return result.has_value(); }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] constexpr const Error& error() const { return result.error(); }
};

template <typename... Servers>
struct Outcome<void, Servers...>
{
    std::variant<ServiceTag<std::decay_t<Servers>>...> fail{};

    [[nodiscard]] constexpr bool ok() const noexcept { return true; }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return true; }
};

template <typename Service, typename Error, typename... Servers>
[[nodiscard]] constexpr bool failed_by(const Outcome<Error, Servers...>& outcome) noexcept
{
    if constexpr (std::is_void_v<Error>)
    {
        return false;
    }
    else
    {
        return !outcome.ok() &&
               std::holds_alternative<ServiceTag<std::decay_t<Service>>>(outcome.fail);
    }
}

template <typename... SlotSpecs>
class ManagedLauncher;

template <typename... Servers>
requires(sizeof...(Servers) > 0 &&
         !(std::is_rvalue_reference_v<Servers> || ...) &&
         detail::all_unique<std::decay_t<Servers>...>::value &&
         !std::is_same_v<detail::deduced_error_t<Servers...>, detail::inconsistent_error_type>)
class Launcher;

namespace detail
{

template <typename T>
struct is_launcher : std::false_type
{
};

template <typename... Servers>
struct is_launcher<Launcher<Servers...>> : std::true_type
{
};

template <typename T>
inline constexpr bool is_launcher_v = is_launcher<T>::value;

}  // namespace detail

template <typename... Servers>
requires(sizeof...(Servers) > 0 &&
         !(std::is_rvalue_reference_v<Servers> || ...) &&
         detail::all_unique<std::decay_t<Servers>...>::value &&
         !std::is_same_v<detail::deduced_error_t<Servers...>, detail::inconsistent_error_type>)
class Launcher
{
public:
    using Error = detail::deduced_error_t<Servers...>;
    using OutcomeType = Outcome<Error, Servers...>;

private:
    template <typename... SlotSpecs>
    friend class ManagedLauncher;

    static constexpr std::size_t count_v = sizeof...(Servers);
    static constexpr bool has_cleanup_v = (detail::Destroyable<std::decay_t<Servers>> || ...);

    struct NoCleanup
    {
    };
    using CleanupState = std::conditional_t<has_cleanup_v, std::array<bool, count_v>, NoCleanup>;

    static constexpr CleanupState initial_cleanup() noexcept
    {
        if constexpr (has_cleanup_v)
        {
            return {(!detail::HasBuild<std::decay_t<Servers>> &&
                     detail::Destroyable<std::decay_t<Servers>>)...};
        }
        else
        {
            return {};
        }
    }

    template <typename S>
    static constexpr std::size_t slot_index() noexcept
    {
        constexpr std::array matches{std::is_same_v<S, std::decay_t<Servers>>...};
        for (std::size_t i = 0; i < count_v; ++i)
        {
            if (matches[i])
                return i;
        }
        return count_v;
    }

    template <typename S>
    using slot_t = std::reference_wrapper<std::remove_reference_t<S>>;
    using Storage = detail::TaggedTuple<
        std::pair<detail::SlotKey<std::decay_t<Servers>>, slot_t<Servers>>...>;

    template <typename S, typename Fn, typename Tuple>
    static void invoke_lifecycle(OutcomeType& outcome, Fn fn, Tuple&& args)
    {
        using ret_t = typename detail::function_traits<Fn>::return_type;
        if constexpr (std::is_void_v<ret_t>)
        {
            std::apply(fn, std::forward<Tuple>(args));
        }
        else
        {
            auto r = std::apply(fn, std::forward<Tuple>(args));
            if (!r.has_value())
            {
                outcome.result = std::unexpected(std::move(r).error());
                outcome.fail = ServiceTag<S>{};
            }
        }
    }

    template <typename S>
    OutcomeType launch_if_buildable()
    {
        OutcomeType out;
        if constexpr (detail::HasBuild<std::decay_t<S>>)
        {
            out = launch<S>();
        }
        return out;
    }

    template <typename S>
    OutcomeType destroy_if_destroyable()
    {
        OutcomeType out;
        if constexpr (detail::Destroyable<std::decay_t<S>>)
        {
            out = destroy<S>();
        }
        return out;
    }

    template <std::size_t... S>
    OutcomeType launch_all_impl(std::index_sequence<S...> /*unused*/)
    {
        OutcomeType outcome;
        using pack = std::tuple<Servers...>;
        if constexpr (std::is_void_v<Error>)
        {
            (launch_if_buildable<std::tuple_element_t<S, pack>>(), ...);
        }
        else
        {
            (void)((([&] {
                using SlotT = std::tuple_element_t<S, pack>;
                using T = std::decay_t<SlotT>;
                auto r = launch_if_buildable<SlotT>();
                if (!r.ok() && outcome.ok())
                {
                    outcome.result = std::move(r.result);
                    outcome.fail = ServiceTag<T>{};
                }
                return outcome.ok();
            })()) && ...);
        }
        return outcome;
    }

    template <std::size_t... S>
    OutcomeType destroy_all_impl(std::index_sequence<S...> /*unused*/)
    {
        OutcomeType outcome;
        using pack = std::tuple<Servers...>;
        constexpr std::size_t N = sizeof...(Servers);
        if constexpr (std::is_void_v<Error>)
        {
            (destroy_if_destroyable<std::tuple_element_t<N - 1 - S, pack>>(), ...);
        }
        else
        {
            (void)((([&] {
                using SlotT = std::tuple_element_t<N - 1 - S, pack>;
                using T = std::decay_t<SlotT>;
                auto r = destroy_if_destroyable<SlotT>();
                if (!r.ok() && outcome.ok())
                {
                    outcome.result = std::move(r.result);
                    outcome.fail = ServiceTag<T>{};
                }
                return outcome.ok();
            })()) && ...);
        }
        return outcome;
    }

    template <std::size_t... S>
    void destroy_all_unchecked_impl(std::index_sequence<S...> /*unused*/) noexcept
    {
        using pack = std::tuple<Servers...>;
        constexpr std::size_t N = sizeof...(Servers);
        (void)(void([&] {
            try
            {
                (void)destroy_if_destroyable<std::tuple_element_t<N - 1 - S, pack>>();
            }
            catch (...)
            {
            }
        }()), ...);
    }

    void destroy_all_unchecked() noexcept
    {
        destroy_all_unchecked_impl(std::make_index_sequence<count_v>{});
    }

public:
    template <typename... Ts>
    requires(sizeof...(Ts) == count_v &&
             !(sizeof...(Ts) == 1 && (std::same_as<std::remove_cvref_t<Ts>, Launcher> && ...)) &&
             (std::is_lvalue_reference_v<Ts> && ...) &&
             (std::convertible_to<Ts, std::remove_reference_t<Servers>&> && ...))
    explicit constexpr Launcher(Ts&&... servers) noexcept
        : slots_(std::ref(static_cast<std::remove_reference_t<Servers>&>(servers))...)
    {
    }

    Launcher(const Launcher&) = delete;
    Launcher& operator=(const Launcher&) = delete;

    Launcher(Launcher&& other) noexcept
        : slots_(std::move(other.slots_)),
          cleanup_(std::exchange(other.cleanup_, CleanupState{}))
    {
    }

    Launcher& operator=(Launcher&& other) noexcept
    {
        if (this != &other)
        {
            destroy_all_unchecked();
            slots_ = std::move(other.slots_);
            cleanup_ = std::exchange(other.cleanup_, CleanupState{});
        }
        return *this;
    }

    ~Launcher()
    {
        destroy_all_unchecked();
    }

    template <typename Service>
    requires detail::RegisteredSlot<Service, Servers...>
    constexpr decltype(auto) get(this auto&& self) noexcept
    {
        using S = std::decay_t<Service>;
        return std::forward_like<decltype(self)>(self.slots_)
            .template get<detail::SlotKey<S>>()
            .get();
    }

    template <typename Service>
    requires detail::BuildableService<Service, Error, Servers...>
    OutcomeType launch()
    {
        OutcomeType outcome;
        using S = std::decay_t<Service>;
        using build_fn = decltype(&S::build);
        using traits = detail::function_traits<build_fn>;
        using bare_args_t = detail::remove_cvref_tuple_t<typename traits::args_tuple>;

        auto deps = detail::find_args<bare_args_t>(
            slots_, std::make_index_sequence<std::tuple_size_v<bare_args_t>>{});

        // Mark cleanup before invoking build so partial resources from a failing
        // or throwing build are still cleaned up.
        if constexpr (detail::Destroyable<S>)
            cleanup_[slot_index<S>()] = true;

        if constexpr (traits::is_member)
        {
            auto full_args = std::tuple_cat(std::forward_as_tuple(get<S>()), std::move(deps));
            invoke_lifecycle<S>(outcome, &S::build, std::move(full_args));
        }
        else
        {
            invoke_lifecycle<S>(outcome, &S::build, std::move(deps));
        }
        return outcome;
    }

    OutcomeType launch_all()
    {
        return launch_all_impl(std::make_index_sequence<count_v>{});
    }

    template <typename Service>
    requires detail::DestroyableService<Service, Error, Servers...>
    OutcomeType destroy()
    {
        OutcomeType outcome;
        using S = std::decay_t<Service>;
        if constexpr (has_cleanup_v)
        {
            if (!std::exchange(cleanup_[slot_index<S>()], false))
                return outcome;
        }

        using destroy_fn = decltype(&S::destroy);
        if constexpr (detail::function_traits<destroy_fn>::is_member)
        {
            invoke_lifecycle<S>(outcome, &S::destroy, std::forward_as_tuple(get<S>()));
        }
        else
        {
            invoke_lifecycle<S>(outcome, &S::destroy, std::tuple<>{});
        }
        return outcome;
    }

    OutcomeType destroy_all()
    {
        return destroy_all_impl(std::make_index_sequence<count_v>{});
    }

private:
    Storage slots_;
    LAUNCHER_NO_UNIQUE_ADDRESS CleanupState cleanup_ = initial_cleanup();
};

template <typename... Ts>
requires(sizeof...(Ts) > 0 &&
         !(sizeof...(Ts) == 1 && (detail::is_launcher_v<std::remove_cvref_t<Ts>> && ...)) &&
         (std::is_lvalue_reference_v<Ts> && ...))
Launcher(Ts&&...) -> Launcher<std::remove_reference_t<Ts>...>;

}  // namespace launcher
