#ifndef ORVYQUANT_DOMAIN_NEXT_QUOTE_MIDPOINT_HPP
#define ORVYQUANT_DOMAIN_NEXT_QUOTE_MIDPOINT_HPP

#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/execution/next_quote_at_touch.hpp"
#include "orvyquant/domain/headers/instruments/tick_size.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <numeric>
#include <optional>
#include <type_traits>
#include <utility>

namespace orvyquant {

    /// Selects the fill tick when the exact midpoint lies halfway between ticks.
    enum class MidpointPriceRounding : std::uint8_t {
        HalfUp,   ///< Choose the higher price, including for negative prices.
        HalfEven, ///< Choose the tick whose index on the zero-anchored grid is even.
    };

    enum class BothMidpointSizes : std::uint8_t {
        AverageDown, ///< Round the average down to a whole scaled quantity unit.
        AverageUp,   ///< Round the average up to a whole scaled quantity unit.
        Minimum,     ///< Use the smaller reported size.
    };

    enum class OneMidpointSize : std::uint8_t {
        UseKnown, ///< Use the sole reported size, including zero.
        Wait,     ///< Wait for a quote with size on both sides.
    };

    enum class NoMidpointSizes : std::uint8_t {
        Wait,                ///< Wait for a quote with size.
        AssumeFullRemainder, ///< Allow each eligible order's remaining quantity.
    };

    /// Selects a midpoint size estimate for each combination of reported sizes.
    class MidpointSizeRules {
    public:
        /**
         * @brief Sets all three size assumptions for the simulation.
         * @param both Rule when both sizes are present.
         * @param one Rule when exactly one size is present.
         * @param neither Rule when both sizes are absent.
         */
        constexpr MidpointSizeRules(const BothMidpointSizes both,
                                    const OneMidpointSize one,
                                    const NoMidpointSizes neither) noexcept
            : both_{both}, one_{one}, neither_{neither} {}

        /**
         * @brief Estimates the shared midpoint budget in scaled quantity units.
         * @param bid Reported bid size, if present.
         * @param ask Reported ask size, if present.
         * @return Zero to withhold fills, empty for an uncapped quote, or a positive
         * cap.
         */
        [[nodiscard]] constexpr std::optional<Quantity>
        operator()(const std::optional<Quantity> &bid,
                   const std::optional<Quantity> &ask) const noexcept {
            if (bid && ask) {
                const auto [small, large] =
                        std::ranges::minmax({bid->scaled_units(), ask->scaled_units()});
                switch (both_) {
                case BothMidpointSizes::Minimum:
                    return Quantity::from_scaled_units(small);
                case BothMidpointSizes::AverageDown:
                    return Quantity::from_scaled_units(std::midpoint(small, large));
                case BothMidpointSizes::AverageUp:
                    return Quantity::from_scaled_units(std::midpoint(large, small));
                }
            } else if (bid || ask) {
                if (one_ == OneMidpointSize::UseKnown) {
                    return bid ? bid : ask;
                }
            } else if (neither_ == NoMidpointSizes::AssumeFullRemainder) {
                return std::nullopt;
            }
            return Quantity{};
        }

    private:
        BothMidpointSizes both_;
        OneMidpointSize one_;
        NoMidpointSizes neither_;
    };

    /**
     * @brief Fills eligible orders at the rounded midpoint of the next usable L1
     * quote.
     *
     * Requires both quoted prices and a fixed grid on which both lie. The
     * grid increment and prices use the instrument's configured scale. Buy and
     * sell orders share one estimated budget per quote, consumed only after a
     * fill commits. An unfilled remainder waits for another eligible quote.
     * Replay applies quote quality and visits orders in acceptance order.
     * Use each instance on one replay thread at a time. Replay rejects nested
     * use of the same instance before consuming input.
     * @tparam TickLookup Callable resolving a fixed tick size by instrument ID.
     * @tparam SizeModel Callable estimating a shared budget from displayed sizes.
     */
    template <MidpointTickLookup TickLookup, MidpointSizeModel SizeModel>
        requires(!std::is_rvalue_reference_v<TickLookup> &&
                 !std::is_rvalue_reference_v<SizeModel>)
    class NextQuoteMidpointPolicy {
    public:
        /// Declares support for generic one-shot and resting validity instructions.
        [[nodiscard]] static constexpr bool
        supports_time_in_force(const OrderRequest &request) noexcept {
            return request.time_in_force() != TimeInForce::Unresolved;
        }

        /// Identifies a matching quote event without consuming its liquidity budget.
        [[nodiscard]] bool
        execution_attempt(const ReplayEvent &event, const WorkingOrder &order,
                          const MarketTimestamp accepted_at,
                          const OrderAcceptanceCutoff cutoff) const noexcept {
            const auto *quote = std::get_if<QuoteEvent>(&event.payload());
            return quote != nullptr && quote == quote_ &&
                   event.available_at() == available_at_ &&
                   quote->instrument_id == order.request().instrument_id() &&
                   accepted_at <= event.available_at() && cutoff.includes(order.id());
        }

        /**
         * @brief Creates a midpoint policy with explicit price and size choices.
         * @param tick_lookup Instrument tick lookup. Missing tick data withholds
         * fills.
         * @param rounding Rule for rounding the exact midpoint to the tick grid.
         * @param size_model Size estimator. Zero withholds fills and empty allows
         *                   uncapped fills. It is called once per usable quote
         *                   with eligible orders, after price validation.
         * @pre Explicit lvalue reference callables must outlive the policy.
         */
        NextQuoteMidpointPolicy(TickLookup tick_lookup,
                                const MidpointPriceRounding rounding,
                                SizeModel size_model)
            : tick_lookup_{std::forward<TickLookup>(tick_lookup)},
              size_model_{std::forward<SizeModel>(size_model)}, rounding_{rounding} {}

        /// Starts a run, returning false if this instance is active.
        [[nodiscard]] bool try_begin_replay() noexcept {
            return !std::exchange(active_, true);
        }

        /// Releases the run after a successful `try_begin_replay()`.
        void end_replay() noexcept { active_ = false; }

        /**
         * @brief Borrows the quote for this matching pass.
         * @param event Replay event, kept alive through `end_event()`.
         */
        void begin_event(const ReplayEvent &event) noexcept {
            quote_ = std::get_if<QuoteEvent>(&event.payload());
            available_at_ = event.available_at();
            initialized_ = false;
        }

        /// Ends the current quote borrow.
        void end_event() noexcept { quote_ = nullptr; }

        /**
         * @brief Proposes a simulated fill within the order limit and quote budget.
         * @param event The current replay event.
         * @param order The working order snapshot.
         * @param accepted_at Acceptance time in Unix epoch nanoseconds.
         * @param cutoff Last acceptance eligible for this observation.
         * @param execution Proposed execution ID for the run.
         * @return The proposed fill, or empty if no fill is possible.
         */
        [[nodiscard]] std::optional<Fill>
        operator()(const ReplayEvent &event, const WorkingOrder &order,
                   const MarketTimestamp accepted_at,
                   const OrderAcceptanceCutoff cutoff,
                   const ExecutionId execution) noexcept {
            if (quote_ == nullptr ||
                quote_ != std::get_if<QuoteEvent>(&event.payload()) ||
                available_at_ != event.available_at() ||
                quote_->instrument_id != order.request().instrument_id() ||
                !cutoff.includes(order.id()) || accepted_at > available_at_) {
                return std::nullopt;
            }
            if (!initialized_) {
                initialize_quote();
            }
            if (!price_) {
                return std::nullopt;
            }
            return detail::fill_at_price(*price_, remaining_, order, available_at_,
                                         execution);
        }

        /**
         * @brief Deducts a committed fill from the current quote's shared budget.
         * @param fill Fill committed by replay for the current quote.
         */
        void on_fill_applied(const Fill &fill) noexcept {
            if (quote_ != nullptr && remaining_.has_value() &&
                fill.instrument_id() == quote_->instrument_id &&
                fill.executed_at() == available_at_) {
                remaining_ =
                        remaining_->checked_subtract(fill.quantity()).value_or(Quantity{});
            }
        }

    private:
        void initialize_quote() noexcept {
            initialized_ = true;
            price_.reset();
            const auto &[bid, ask] = quote_->top_of_book;
            if (!bid || !ask) {
                return;
            }
            const auto tick =
                    std::invoke(tick_lookup_, InstrumentId{quote_->instrument_id});
            if (!tick || !tick->is_on_tick(bid->price) ||
                !tick->is_on_tick(ask->price)) {
                return;
            }
            const auto increment = tick->increment().scaled_units();
            const auto [lower, upper] =
                    std::ranges::minmax({bid->price.scaled_units() / increment,
                                         ask->price.scaled_units() / increment});
            auto middle = std::midpoint(lower, upper);
            const bool half_tick = (lower % 2 == 0) != (upper % 2 == 0);
            switch (rounding_) {
            case MidpointPriceRounding::HalfUp:
                middle += half_tick;
                break;
            case MidpointPriceRounding::HalfEven:
                middle += half_tick && middle % 2 != 0;
                break;
            default:
                return;
            }
            // Rounded indices remain between the quoted indices, so scaling is safe.
            price_ = Price::from_scaled_units(middle * increment);
            remaining_ =
                    std::invoke(size_model_, bid->displayed_size, ask->displayed_size);
        }

        [[no_unique_address]] TickLookup
                tick_lookup_; // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members):
                              // explicit lvalue callable types intentionally borrow their
                              // state.
        [[no_unique_address]] SizeModel
                size_model_; // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members):
                             // explicit lvalue callable types intentionally borrow their
                             // state.
        const QuoteEvent *quote_{};
        MarketTimestamp available_at_;
        std::optional<Price> price_;
        std::optional<Quantity> remaining_;
        MidpointPriceRounding rounding_;
        bool initialized_{false};
        bool active_{false};
    };

} // namespace orvyquant

#endif
