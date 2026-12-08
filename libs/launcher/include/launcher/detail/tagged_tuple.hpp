#pragma once

#include <concepts>
#include <cstddef>
#include <tuple>
#include <type_traits>
#include <utility>

namespace launcher::detail
{

template <typename T>
concept TaggedElement = requires {
    typename T::first_type;
    typename T::second_type;
};

template <typename...>
struct all_unique : std::true_type
{
};

template <typename T, typename... Rest>
struct all_unique<T, Rest...>
    : std::bool_constant<(!std::is_same_v<T, Rest> && ...) && all_unique<Rest...>::value>
{
};

template <typename Tag, typename... Pairs>
struct index_of;

template <typename Tag, typename First, typename... Rest>
struct index_of<Tag, First, Rest...>
    : std::integral_constant<std::size_t, std::is_same_v<Tag, typename First::first_type>
                                              ? 0
                                              : 1 + index_of<Tag, Rest...>::value>
{
};

// Sentinel base case; guarded by has_tag_v / static_assert in TaggedTuple.
template <typename Tag>
struct index_of<Tag> : std::integral_constant<std::size_t, 0>
{
};

template <typename Tag>
struct tag_t
{
    using tag_type = Tag;

    template <typename T>
    constexpr auto operator()(T&& value) const
    {
        return std::pair<Tag, std::decay_t<T>>{std::forward<T>(value)};
    }
};

template <typename T>
tag_t(T) -> tag_t<T>;

template <TaggedElement... Pairs>
requires(all_unique<typename Pairs::first_type...>::value)
class TaggedTuple
{
private:
    std::tuple<typename Pairs::second_type...> values_;

    template <typename Tag>
    static constexpr std::size_t idx_v = index_of<Tag, Pairs...>::value;

    template <typename Tag>
    static constexpr bool has_tag_v = (std::is_same_v<Tag, typename Pairs::first_type> || ...);

public:
    constexpr TaggedTuple() = default;

    template <typename... Us>
    explicit constexpr TaggedTuple(Us&&... args) : values_(std::forward<Us>(args)...)
    {
    }

    template <typename... Ts>
    explicit constexpr TaggedTuple(const std::tuple<Ts...>& tup) : values_(tup)
    {
    }

    template <typename... Ts>
    explicit constexpr TaggedTuple(std::tuple<Ts...>&& tup) : values_(std::move(tup))
    {
    }

    template <auto Tag>
    constexpr decltype(auto) get(this auto&& self)
    {
        using Tag_T = typename std::remove_cvref_t<decltype(Tag)>::tag_type;
        static_assert(has_tag_v<Tag_T>, "Tag not found in TaggedTuple.");
        return std::get<idx_v<Tag_T>>(std::forward_like<decltype(self)>(self.values_));
    }

    template <typename Tag>
    constexpr decltype(auto) get(this auto&& self)
    {
        static_assert(has_tag_v<Tag>, "Tag not found in TaggedTuple.");
        return std::get<idx_v<Tag>>(std::forward_like<decltype(self)>(self.values_));
    }

    template <std::size_t I>
    constexpr decltype(auto) get(this auto&& self)
    {
        static_assert(I < sizeof...(Pairs), "Index out of range.");
        return std::get<I>(std::forward_like<decltype(self)>(self.values_));
    }

    static constexpr std::size_t size() noexcept
    {
        return sizeof...(Pairs);
    }

    template <typename Tag>
    static constexpr bool contains() noexcept
    {
        return has_tag_v<Tag>;
    }

    constexpr auto& as_tuple() & noexcept { return values_; }
    constexpr const auto& as_tuple() const& noexcept { return values_; }
    constexpr auto as_tuple() && { return std::move(values_); }
};

template <typename... Pairs>
requires(TaggedElement<std::decay_t<Pairs>> && ...)
TaggedTuple(Pairs&&...) -> TaggedTuple<std::decay_t<Pairs>...>;

template <typename... Tags, typename... Values>
TaggedTuple(std::pair<Tags, Values>...) -> TaggedTuple<std::pair<Tags, Values>...>;

}  // namespace launcher::detail

namespace std
{

template <launcher::detail::TaggedElement... Pairs>
struct tuple_size<launcher::detail::TaggedTuple<Pairs...>>
    : integral_constant<size_t, sizeof...(Pairs)>
{
};

template <size_t I, launcher::detail::TaggedElement... Pairs>
struct tuple_element<I, launcher::detail::TaggedTuple<Pairs...>>
{
    using type = tuple_element_t<I, tuple<typename Pairs::second_type...>>;
};

}  // namespace std
