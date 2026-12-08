#pragma once

#include "launcher/detail/traits.hpp"

#include <concepts>
#include <expected>
#include <tuple>
#include <type_traits>

namespace launcher::detail
{

template <typename T>
concept HasBuild = requires {
    typename function_traits<decltype(&std::decay_t<T>::build)>::return_type;
};

template <typename T>
concept HasDestroy = requires {
    typename function_traits<decltype(&std::decay_t<T>::destroy)>::return_type;
    requires std::tuple_size_v<
                 typename function_traits<decltype(&std::decay_t<T>::destroy)>::args_tuple> == 0;
};

template <typename T, typename... Servers>
concept RegisteredSlot =
    (std::is_same_v<std::decay_t<T>, std::decay_t<Servers>> || ...);

template <typename Tuple, typename... Servers>
struct tuple_all_registered : std::false_type
{
};

template <typename... Ts, typename... Servers>
struct tuple_all_registered<std::tuple<Ts...>, Servers...>
    : std::bool_constant<(RegisteredSlot<Ts, Servers...> && ...)>
{
};

template <typename Tuple, typename... Servers>
inline constexpr bool tuple_all_registered_v = tuple_all_registered<Tuple, Servers...>::value;

template <typename S, typename ParamTuple, typename... Servers>
struct invocable_build_impl : std::false_type
{
};

template <typename S, typename... Params, typename... Servers>
struct invocable_build_impl<S, std::tuple<Params...>, Servers...>
{
    using build_fn = decltype(&S::build);
    static constexpr bool value = []() consteval
    {
        if constexpr (function_traits<build_fn>::is_member)
        {
            return std::invocable<build_fn, slot_ref_type_t<S, Servers...>,
                                  slot_ref_type_t<Params, Servers...>...>;
        }
        else
        {
            return std::invocable<build_fn, slot_ref_type_t<Params, Servers...>...>;
        }
    }();
};

template <typename S, typename... Servers>
inline constexpr bool invocable_build_v = invocable_build_impl<
    S,
    remove_cvref_tuple_t<typename function_traits<decltype(&S::build)>::args_tuple>,
    Servers...>::value;

template <typename S, typename... Servers>
inline constexpr bool invocable_destroy_v = []() consteval
{
    using destroy_fn = decltype(&S::destroy);
    if constexpr (function_traits<destroy_fn>::is_member)
    {
        return std::invocable<destroy_fn, slot_ref_type_t<S, Servers...>>;
    }
    else
    {
        return std::invocable<destroy_fn>;
    }
}();

template <typename Ret, typename Error>
inline constexpr bool valid_return_for_v =
    std::is_same_v<Ret, void> ||
    (!std::is_void_v<Error> && std::is_same_v<Ret, std::expected<void, Error>>);

template <typename S, typename Error>
struct build_return_matches
    : std::bool_constant<valid_return_for_v<
          typename function_traits<decltype(&S::build)>::return_type,
          Error>>
{
};

template <typename S>
struct destroy_return_valid
    : std::bool_constant<ValidLifecycleReturn<
          typename function_traits<decltype(&S::destroy)>::return_type>>
{
};

template <typename S, typename Error>
struct destroy_return_matches
    : std::bool_constant<valid_return_for_v<
          typename function_traits<decltype(&S::destroy)>::return_type,
          Error>>
{
};

template <typename T, typename Error, typename... Servers>
concept BuildableService =
    HasBuild<std::decay_t<T>> &&
    RegisteredSlot<T, Servers...> &&
    build_return_matches<std::decay_t<T>, Error>::value &&
    tuple_all_registered_v<
        remove_cvref_tuple_t<
            typename function_traits<decltype(&std::decay_t<T>::build)>::args_tuple>,
        Servers...> &&
    invocable_build_v<std::decay_t<T>, Servers...>;

template <typename T>
concept Destroyable =
    HasDestroy<std::decay_t<T>> &&
    destroy_return_valid<std::decay_t<T>>::value;

template <typename T, typename Error, typename... Servers>
concept DestroyableService =
    Destroyable<T> &&
    RegisteredSlot<T, Servers...> &&
    destroy_return_matches<std::decay_t<T>, Error>::value &&
    invocable_destroy_v<std::decay_t<T>, Servers...>;

}  // namespace launcher::detail
