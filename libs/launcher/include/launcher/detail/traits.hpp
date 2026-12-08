#pragma once

#include <concepts>
#include <cstddef>
#include <expected>
#include <tuple>
#include <type_traits>

#if defined(_MSC_VER) && !defined(__clang__)
#define LAUNCHER_NO_UNIQUE_ADDRESS [[msvc::no_unique_address]]
#else
#define LAUNCHER_NO_UNIQUE_ADDRESS [[no_unique_address]]
#endif

namespace launcher::detail
{

template <typename T>
struct function_traits;

template <typename Ret, typename... Args>
struct function_traits<Ret (*)(Args...)>
{
    static constexpr bool is_member = false;
    using return_type = Ret;
    using args_tuple = std::tuple<Args...>;
};

template <typename Ret, typename... Args>
struct function_traits<Ret (*)(Args...) noexcept>
{
    static constexpr bool is_member = false;
    using return_type = Ret;
    using args_tuple = std::tuple<Args...>;
};

template <typename Ret, typename... Args>
struct function_traits<Ret(Args...)>
{
    static constexpr bool is_member = false;
    using return_type = Ret;
    using args_tuple = std::tuple<Args...>;
};

template <typename Ret, typename... Args>
struct function_traits<Ret(Args...) noexcept>
{
    static constexpr bool is_member = false;
    using return_type = Ret;
    using args_tuple = std::tuple<Args...>;
};

template <typename Ret, typename Class, typename... Args>
struct function_traits<Ret (Class::*)(Args...)>
{
    static constexpr bool is_member = true;
    using class_type = Class;
    using return_type = Ret;
    using args_tuple = std::tuple<Args...>;
};

template <typename Ret, typename Class, typename... Args>
struct function_traits<Ret (Class::*)(Args...) noexcept>
{
    static constexpr bool is_member = true;
    using class_type = Class;
    using return_type = Ret;
    using args_tuple = std::tuple<Args...>;
};

template <typename Ret, typename Class, typename... Args>
struct function_traits<Ret (Class::*)(Args...) const>
{
    static constexpr bool is_member = true;
    using class_type = Class;
    using return_type = Ret;
    using args_tuple = std::tuple<Args...>;
};

template <typename Ret, typename Class, typename... Args>
struct function_traits<Ret (Class::*)(Args...) const noexcept>
{
    static constexpr bool is_member = true;
    using class_type = Class;
    using return_type = Ret;
    using args_tuple = std::tuple<Args...>;
};

template <typename Tuple>
struct remove_cvref_tuple;

template <typename... Ts>
struct remove_cvref_tuple<std::tuple<Ts...>>
{
    using type = std::tuple<std::remove_cvref_t<Ts>...>;
};

template <typename Tuple>
using remove_cvref_tuple_t = typename remove_cvref_tuple<Tuple>::type;

template <typename T>
struct is_void_expected : std::false_type
{
};

template <typename E>
struct is_void_expected<std::expected<void, E>> : std::true_type
{
};

template <typename T>
inline constexpr bool is_void_expected_v = is_void_expected<std::remove_cvref_t<T>>::value;

template <typename T>
concept ValidLifecycleReturn = std::same_as<T, void> || is_void_expected_v<T>;

template <typename T>
struct error_type_of
{
    using type = void;
};

template <typename E>
struct error_type_of<std::expected<void, E>>
{
    using type = E;
};

template <typename T>
using error_type_of_t = typename error_type_of<std::remove_cvref_t<T>>::type;

template <typename T>
struct SlotKey
{
};

struct inconsistent_error_type
{
};

template <typename A, typename B>
struct common_error_pair
{
    using type = std::conditional_t<
        std::is_same_v<A, inconsistent_error_type> || std::is_same_v<B, inconsistent_error_type>,
        inconsistent_error_type,
        std::conditional_t<
            std::is_void_v<A>,
            B,
            std::conditional_t<
                std::is_void_v<B> || std::is_same_v<A, B>,
                A,
                inconsistent_error_type>>>;
};

template <typename... Es>
struct common_error_type;

template <>
struct common_error_type<>
{
    using type = void;
};

template <typename E>
struct common_error_type<E>
{
    using type = E;
};

template <typename First, typename Second, typename... Rest>
struct common_error_type<First, Second, Rest...>
{
    using type = typename common_error_type<typename common_error_pair<First, Second>::type, Rest...>::type;
};

template <typename... Es>
using common_error_type_t = typename common_error_type<Es...>::type;

template <typename T>
struct build_error_type
{
    using type = void;
};

template <typename T>
requires requires { typename function_traits<decltype(&std::decay_t<T>::build)>::return_type; }
struct build_error_type<T>
{
    using type = error_type_of_t<
        typename function_traits<decltype(&std::decay_t<T>::build)>::return_type>;
};

template <typename T>
struct destroy_error_type
{
    using type = void;
};

template <typename T>
requires requires {
    typename function_traits<decltype(&std::decay_t<T>::destroy)>::return_type;
    requires std::tuple_size_v<
                 typename function_traits<decltype(&std::decay_t<T>::destroy)>::args_tuple> == 0;
}
struct destroy_error_type<T>
{
    using type = error_type_of_t<
        typename function_traits<decltype(&std::decay_t<T>::destroy)>::return_type>;
};

template <typename... Servers>
using deduced_error_t = common_error_type_t<
    typename build_error_type<Servers>::type...,
    typename destroy_error_type<Servers>::type...>;

template <typename Target, typename... Servers>
struct slot_ref_type;

template <typename Target>
struct slot_ref_type<Target>
{
    using type = Target&;
};

template <typename Target, typename First, typename... Rest>
struct slot_ref_type<Target, First, Rest...>
{
    using type = std::conditional_t<
        std::is_same_v<std::decay_t<Target>, std::decay_t<First>>,
        std::remove_reference_t<First>&,
        typename slot_ref_type<Target, Rest...>::type>;
};

template <typename Target, typename... Servers>
using slot_ref_type_t = typename slot_ref_type<Target, Servers...>::type;

template <typename Tuple, typename Storage, std::size_t... I>
constexpr auto find_args(Storage& storage, std::index_sequence<I...>) noexcept
{
    return std::forward_as_tuple(
        storage.template get<SlotKey<std::tuple_element_t<I, Tuple>>>().get()...);
}

}  // namespace launcher::detail
