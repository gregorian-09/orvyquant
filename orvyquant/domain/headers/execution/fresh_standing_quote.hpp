#ifndef ORVYQUANT_DOMAIN_FRESH_STANDING_QUOTE_HPP
#define ORVYQUANT_DOMAIN_FRESH_STANDING_QUOTE_HPP

#include "orvyquant/domain/headers/execution/next_quote_at_touch.hpp"
#include "orvyquant/domain/headers/market_data/quote_quality.hpp"

#include <chrono>
#include <optional>

namespace orvyquant {

    /**
     * @brief Fills marketable orders at the standing ask for buys or bid for sells.
     *
     * Replay supplies the instrument's latest usable quote and its remaining
     * displayed size. Each newly accepted order gets one attempt at its
     * arrival time. Any unfilled quantity remains working.
     */
    class FreshStandingQuotePolicy {
    public:
        /// Declares support for generic one-shot and resting validity instructions.
        [[nodiscard]] static constexpr bool
        supports_time_in_force(const OrderRequest &request) noexcept {
            return request.time_in_force() != TimeInForce::Unresolved;
        }

        /**
         * @brief Creates a policy with explicit freshness and liquidity assumptions.
         * @param maximum_age Inclusive limit from source observation to order
         * arrival. Zero permits only a quote observed at the arrival time.
         * @param unknown_size_rule Behavior when the selected side has unknown size.
         * @return The policy, or empty for a negative limit or invalid size rule.
         */
        [[nodiscard]] static constexpr std::optional<FreshStandingQuotePolicy>
        create(const std::chrono::nanoseconds maximum_age,
               const UnknownQuoteSizeRule unknown_size_rule) noexcept {
            if (maximum_age.count() < 0 ||
                !detail::valid_unknown_size_rule(unknown_size_rule)) {
                return std::nullopt;
            }
            return FreshStandingQuotePolicy{maximum_age, unknown_size_rule};
        }

        /// Returns the inclusive observation age limit for replay's standing cache.
        [[nodiscard]] constexpr std::chrono::nanoseconds
        maximum_quote_age() const noexcept {
            return maximum_age_;
        }

        /**
         * @brief Proposes one fill for an arriving order.
         * @param quote Available quote snapshot with the remaining displayed size on
         * each side.
         * @param order Newly accepted order. Inputs are borrowed for this call.
         * @param now Order arrival time in Unix-epoch nanoseconds.
         * @param execution Proposed run-local execution ID.
         * @return A fill at the selected side or empty if it cannot execute.
         */
        [[nodiscard]] std::optional<Fill>
        on_order_arrival(const QuoteEvent &quote, const WorkingOrder &order,
                         const MarketTimestamp now,
                         const ExecutionId execution) const noexcept {
            if (order.request().instrument_id() != quote.instrument_id ||
                !detail::quote_age_within(quote.timestamp, now, maximum_age_)) {
                return std::nullopt;
            }
            const auto &side = order.request().side() == OrderSide::Buy
                                       ? quote.top_of_book.ask
                                       : quote.top_of_book.bid;
            if (!side ||
                (!side->displayed_size &&
                 unknown_size_rule_ == UnknownQuoteSizeRule::WaitForKnownSize)) {
                return std::nullopt;
            }
            return detail::fill_at_price(side->price, side->displayed_size, order, now,
                                         execution);
        }

    private:
        constexpr FreshStandingQuotePolicy(
                const std::chrono::nanoseconds maximum_age,
                const UnknownQuoteSizeRule unknown_size_rule) noexcept
            : maximum_age_{maximum_age}, unknown_size_rule_{unknown_size_rule} {}

        std::chrono::nanoseconds maximum_age_;
        UnknownQuoteSizeRule unknown_size_rule_;
    };

} // namespace orvyquant

#endif
