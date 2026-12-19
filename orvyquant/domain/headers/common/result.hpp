#ifndef ORVYQUANT_DOMAIN_RESULT_HPP
#define ORVYQUANT_DOMAIN_RESULT_HPP

#include <concepts>
#include <cstddef>
#include <functional>
#include <type_traits>
#include <utility>
#include <variant>

namespace orvyquant {

    namespace detail {

        template <typename Payload, typename Source>
        concept Propagatable = std::is_void_v<Payload> || std::constructible_from<Payload, Source>;

        template <typename T, typename E,
                  bool NeedsCopyFallback = std::is_copy_assignable_v<std::variant<T, E>> &&
                                           !(std::is_move_assignable_v<T> && std::is_move_assignable_v<E>)>
        struct ResultStorage {
            using Variant = std::variant<T, E>;

            template <std::size_t Index, typename Payload>
            constexpr ResultStorage(std::in_place_index_t<Index> index, Payload &&payload) noexcept(std::is_nothrow_constructible_v<std::variant_alternative_t<Index, Variant>,
                                                                                                                                    Payload &&>)
                : data{index, std::forward<Payload>(payload)} {}

            Variant data;
        };

        // A variant with deleted move assignment can fall back to recursive
        // copy assignment when replacing an alternative.
        template <typename T, typename E>
        // NOLINTNEXTLINE(cppcoreguidelines-special-member-functions): move assignment is intentionally omitted to preserve the custom alternative-transition path.
        struct ResultStorage<T, E, true> : ResultStorage<T, E, false> {
            using Base = ResultStorage<T, E, false>;
            using Base::Base;
            using typename Base::Variant;

            ResultStorage(const ResultStorage &) = default;
            ResultStorage(ResultStorage &&) noexcept = default;

            ResultStorage &operator=(const ResultStorage &other) noexcept(std::is_nothrow_copy_assignable_v<Variant>) {
                if (other.data.index() == 0) {
                    assign<0>(other.data);
                } else {
                    assign<1>(other.data);
                }
                return *this;
            }

        private:
            template <std::size_t Index>
            void assign(const Variant &source) {
                const auto &incoming = std::get<Index>(source);
                if (this->data.index() == Index) {
                    std::get<Index>(this->data) = incoming;
                } else {
                    // A throwing copy leaves the active alternative intact.
                    auto copy(incoming);
                    this->data.template emplace<Index>(std::move(copy));
                }
            }
        };

    } // namespace detail

    /**
     * @brief Owns either a success value or a typed error.
     * @tparam T Success value type, or `void` for a payload-free success.
     * @tparam E Error type, which may be the same as `T`.
     *
     * Stored payloads must be nothrow move-constructible object types.
     * This keeps the result in a defined alternative when assignment changes
     * state, even if copying the incoming alternative throws.
     */
    template <typename T, typename E>
    class [[nodiscard]] Result {
        using StoredValue = std::conditional_t<std::is_void_v<T>, std::monostate, T>;
        using Storage = detail::ResultStorage<StoredValue, E>;

        static_assert(std::is_object_v<StoredValue> && std::is_object_v<E>,
                      "Result payloads must be object types");
        static_assert(std::is_nothrow_move_constructible_v<StoredValue> &&
                              std::is_nothrow_move_constructible_v<E>,
                      "Result alternatives must be nothrow move-constructible");

    public:
        using value_type = T;
        using error_type = E;

        /**
         * @brief Creates a result holding a success value.
         * @param value Value to move into the result.
         * @return The owning success result.
         */
        [[nodiscard]] static constexpr Result success(StoredValue value) noexcept
            requires(!std::is_void_v<T>)
        {
            return Result{std::in_place_index<0>, std::move(value)};
        }

        /// Creates a payload-free success for `Result<void, E>`.
        [[nodiscard]] static constexpr Result success() noexcept
            requires std::is_void_v<T>
        {
            return Result{std::in_place_index<0>, std::monostate{}};
        }

        /**
         * @brief Creates a result holding an error.
         * @param error Error to move into the result.
         * @return The owning failure result.
         */
        [[nodiscard]] static constexpr Result failure(E error) noexcept {
            return Result{std::in_place_index<1>, std::move(error)};
        }

        /// Returns whether the result holds a success value.
        [[nodiscard]] constexpr bool has_value() const noexcept {
            return storage_.data.index() == 0;
        }

        /// Equivalent to `has_value()`.
        constexpr explicit operator bool() const noexcept {
            return has_value();
        }

        /**
         * @brief Accesses the success value.
         * @return A reference to the stored value. Keep it within the
         *         lifetime of the stored value. A void success returns nothing.
         * @throws std::bad_variant_access If the result holds an error.
         * @{
         */
        constexpr decltype(auto) value() & {
            return get_value(storage_.data);
        }

        [[nodiscard]] constexpr decltype(auto) value() const & {
            return get_value(storage_.data);
        }

        constexpr decltype(auto) value() && {
            return get_value(std::move(storage_.data));
        }

        [[nodiscard]] constexpr decltype(auto) value() const && {
            return get_value(std::move(storage_.data));
        }
        /// @}

        /**
         * @brief Accesses the error.
         * @return A reference to the stored error. Keep it within the
         *         lifetime of the error held by this result.
         * @throws std::bad_variant_access If the result holds a success value.
         * @{
         */
        [[nodiscard]] constexpr E &error() & {
            return std::get<1>(storage_.data);
        }

        [[nodiscard]] constexpr const E &error() const & {
            return std::get<1>(storage_.data);
        }

        [[nodiscard]] constexpr E &&error() && {
            return std::get<1>(std::move(storage_.data));
        }

        [[nodiscard]] constexpr const E &&error() const && {
            return std::get<1>(std::move(storage_.data));
        }
        /// @}

        /// Runs a success callback returning a Result with the same error type.
        template <typename F>
            requires detail::Propagatable<E, E &>
        constexpr auto and_then(F &&f) & {
            return and_then_impl(*this, std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<E, const E &>
        constexpr auto and_then(F &&f) const & {
            return and_then_impl(*this, std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<E, E &&>
        constexpr auto and_then(F &&f) && {
            return and_then_impl(std::move(*this), std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<E, const E &&>
        constexpr auto and_then(F &&f) const && {
            return and_then_impl(std::move(*this), std::forward<F>(f));
        }

        /// Runs an error callback returning a Result with the same value type.
        template <typename F>
            requires detail::Propagatable<T, StoredValue &>
        constexpr auto or_else(F &&f) & {
            return or_else_impl(*this, std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<T, const StoredValue &>
        constexpr auto or_else(F &&f) const & {
            return or_else_impl(*this, std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<T, StoredValue &&>
        constexpr auto or_else(F &&f) && {
            return or_else_impl(std::move(*this), std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<T, const StoredValue &&>
        constexpr auto or_else(F &&f) const && {
            return or_else_impl(std::move(*this), std::forward<F>(f));
        }

        /// Maps a success value and propagates an existing error.
        template <typename F>
            requires detail::Propagatable<E, E &>
        constexpr auto transform(F &&f) & {
            return transform_impl(*this, std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<E, const E &>
        constexpr auto transform(F &&f) const & {
            return transform_impl(*this, std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<E, E &&>
        constexpr auto transform(F &&f) && {
            return transform_impl(std::move(*this), std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<E, const E &&>
        constexpr auto transform(F &&f) const && {
            return transform_impl(std::move(*this), std::forward<F>(f));
        }

        /// Maps an error and propagates an existing success value.
        template <typename F>
            requires detail::Propagatable<T, StoredValue &>
        constexpr auto transform_error(F &&f) & {
            return transform_error_impl(*this, std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<T, const StoredValue &>
        constexpr auto transform_error(F &&f) const & {
            return transform_error_impl(*this, std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<T, StoredValue &&>
        constexpr auto transform_error(F &&f) && {
            return transform_error_impl(std::move(*this), std::forward<F>(f));
        }

        template <typename F>
            requires detail::Propagatable<T, const StoredValue &&>
        constexpr auto transform_error(F &&f) const && {
            return transform_error_impl(std::move(*this), std::forward<F>(f));
        }

    private:
        template <typename, typename>
        friend class Result;

        template <typename Storage>
        static constexpr decltype(auto) get_value(Storage &&storage) {
            if constexpr (std::is_void_v<T>) {
                (void)std::get<0>(std::forward<Storage>(storage));
            } else {
                return std::get<0>(std::forward<Storage>(storage));
            }
        }

        template <typename Self, typename F>
        static constexpr decltype(auto) invoke_value(Self &&self, F &&f) {
            if constexpr (std::is_void_v<T>) {
                return std::invoke(std::forward<F>(f));
            } else {
                return std::invoke(std::forward<F>(f), std::forward<Self>(self).value());
            }
        }

        template <typename Next, typename Self>
        static constexpr Next propagate_success(Self &&self) {
            if constexpr (std::is_void_v<T>) {
                return Next::success();
            } else {
                return Next{std::in_place_index<0>, std::forward<Self>(self).value()};
            }
        }

        template <typename Self, typename F>
        static constexpr auto and_then_impl(Self &&self, F &&f) {
            using Next = std::remove_cvref_t<decltype(invoke_value(std::forward<Self>(self), std::forward<F>(f)))>;
            static_assert(std::is_same_v<Next, Result<typename Next::value_type, E>>,
                          "and_then must return Result with the same error type");
            if (self.has_value()) {
                return invoke_value(std::forward<Self>(self), std::forward<F>(f));
            }
            return Next{std::in_place_index<1>, std::forward<Self>(self).error()};
        }

        template <typename Self, typename F>
        static constexpr auto or_else_impl(Self &&self, F &&f) {
            using Next = std::remove_cvref_t<
                    std::invoke_result_t<F, decltype(std::forward<Self>(self).error())>>;
            static_assert(std::is_same_v<Next, Result<T, typename Next::error_type>>,
                          "or_else must return Result with the same value type");
            if (self.has_value()) {
                return propagate_success<Next>(std::forward<Self>(self));
            }
            return std::invoke(std::forward<F>(f), std::forward<Self>(self).error());
        }

        template <typename Self, typename F>
        static constexpr auto transform_impl(Self &&self, F &&f) {
            using U = std::remove_cv_t<decltype(invoke_value(std::forward<Self>(self), std::forward<F>(f)))>;
            using Next = Result<U, E>;
            if (!self.has_value()) {
                return Next{std::in_place_index<1>, std::forward<Self>(self).error()};
            }
            if constexpr (std::is_void_v<U>) {
                invoke_value(std::forward<Self>(self), std::forward<F>(f));
                return Next::success();
            } else {
                return Next{std::in_place_index<0>,
                            invoke_value(std::forward<Self>(self), std::forward<F>(f))};
            }
        }

        template <typename Self, typename F>
        static constexpr auto transform_error_impl(Self &&self, F &&f) {
            using G = std::remove_cv_t<
                    std::invoke_result_t<F, decltype(std::forward<Self>(self).error())>>;
            using Next = Result<T, G>;
            if (self.has_value()) {
                return propagate_success<Next>(std::forward<Self>(self));
            }
            return Next{std::in_place_index<1>,
                        std::invoke(std::forward<F>(f), std::forward<Self>(self).error())};
        }

        template <std::size_t Index, typename Payload>
        constexpr Result(std::in_place_index_t<Index> index, Payload &&payload) noexcept(std::is_nothrow_constructible_v<
                                                                                         std::variant_alternative_t<Index, typename Storage::Variant>, Payload &&>)
            : storage_{index, std::forward<Payload>(payload)} {}

        Storage storage_;
    };

} // namespace orvyquant

#endif
