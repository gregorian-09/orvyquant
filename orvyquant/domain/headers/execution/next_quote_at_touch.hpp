#ifndef ORVYQUANT_DOMAIN_NEXT_QUOTE_AT_TOUCH_HPP
#define ORVYQUANT_DOMAIN_NEXT_QUOTE_AT_TOUCH_HPP

#include "orvyquant/domain/headers/orders/working_order.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace orvyquant {

    /// How to execute when the relevant quote side has no reported size.
    enum class UnknownQuoteSizeRule : std::uint8_t {
        AssumeFullRemainder, ///< Assume enough liquidity for the order's remaining quantity.
        WaitForKnownSize,    ///< Leave the order working until a known size is reported.
    };

    /**
     * @brief Fills marketable orders at the next fresh quote's displayed side.
     *
     * Buys execute at the ask and sells at the bid. Known size is shared by
     * orders matched to the same quote event and consumed only after the
     * engine successfully applies a fill. The required size rule makes the
     * assumption for an unknown displayed size explicit.
     */
    class NextQuoteAtTouchPolicy {
    public:
        /**
         * @brief Creates a policy with an explicit unknown-size rule and freshness bound.
         * @param unknown_size_rule Action when the relevant side omits displayed size.
         * @param maximum_quote_age Maximum allowed observation-to-availability delay.
         * @return The policy, or `std::nullopt` for a negative age or invalid enum value.
         */
        [[nodiscard]] static constexpr std::optional<NextQuoteAtTouchPolicy> create(
            const UnknownQuoteSizeRule unknown_size_rule,
            const std::chrono::nanoseconds maximum_quote_age) noexcept {
            if (maximum_quote_age.count() < 0 ||
                (unknown_size_rule != UnknownQuoteSizeRule::AssumeFullRemainder &&
                 unknown_size_rule != UnknownQuoteSizeRule::WaitForKnownSize)) {
                return std::nullopt;
            }
            return NextQuoteAtTouchPolicy{unknown_size_rule, maximum_quote_age};
        }

        /**
         * @brief Borrows the current quote and initializes its liquidity budget.
         * @param event Replay event being matched. Its quote remains alive until `end_event()`.
         */
        void begin_event(const ReplayEvent& event) noexcept {
            const auto* quote = std::get_if<QuoteEvent>(&event.payload());
            if (!quote) {
                end_event();
                return;
            }
            current_quote_ = quote;
            available_at_ = event.available_at();
            bid_remaining_ = quote->top_of_book.bid
                ? quote->top_of_book.bid->displayed_size : std::nullopt;
            ask_remaining_ = quote->top_of_book.ask
                ? quote->top_of_book.ask->displayed_size : std::nullopt;
        }

        /// Ends the quote borrow after all eligible orders have been matched.
        void end_event() noexcept {
            current_quote_ = nullptr;
            bid_remaining_.reset();
            ask_remaining_.reset();
        }

        /**
         * @brief Proposes a fill at the quote side for one eligible order.
         * @param event Current replay event.
         * @param order Current working-order snapshot.
         * @param accepted_at Order acceptance time.
         * @param cutoff Orders accepted after this cutoff are ineligible.
         * @param execution Run-unique ID proposed by replay.
         * @return A side-priced fill, or empty when the quote is unusable,
         *         stale, outside a limit, or lacks executable size.
         */
        [[nodiscard]] std::optional<Fill> operator()(
            const ReplayEvent& event, const WorkingOrder& order,
            const MarketTimestamp accepted_at, const OrderAcceptanceCutoff cutoff,
            const ExecutionId execution) const noexcept {
            const auto* quote = std::get_if<QuoteEvent>(&event.payload());
            if (!quote || quote != current_quote_ || event.available_at() != available_at_ ||
                order.request().instrument_id() != quote->instrument_id ||
                !cutoff.includes(order.id()) || accepted_at > event.available_at() || !is_fresh()) {
                return std::nullopt;
            }

            const auto& side = order.request().side() == OrderSide::Buy
                ? quote->top_of_book.ask : quote->top_of_book.bid;
            if (!side) {
                return std::nullopt;
            }
            const auto price = side->price;
            const auto limit = order.request().limit_price();
            if (limit && (order.request().side() == OrderSide::Buy
                              ? price.scaled_units() > limit->scaled_units()
                              : price.scaled_units() < limit->scaled_units())) {
                return std::nullopt;
            }

            auto quantity = order.open_quantity();
            const auto& remaining_size = order.request().side() == OrderSide::Buy
                ? ask_remaining_ : bid_remaining_;
            if (remaining_size) {
                const auto available = remaining_size->scaled_units();
                if (available == 0) {
                    return std::nullopt;
                }
                const auto requested = quantity.scaled_units();
                const auto capped = Quantity::from_scaled_units(available < requested ? available : requested);
                if (!capped) {
                    return std::nullopt;
                }
                quantity = *capped;
            } else if (unknown_size_rule_ == UnknownQuoteSizeRule::WaitForKnownSize) {
                return std::nullopt;
            }
            if (quantity.scaled_units() == 0) {
                return std::nullopt;
            }
            return Fill::from_execution(execution, order.id(), quote->instrument_id, order.request().side(),
                                        price, quantity, event.available_at());
        }

        /**
         * @brief Consumes known displayed size after the engine commits the fill.
         * @param fill Successfully applied fill for the borrowed quote event.
         */
        void on_fill_applied(const Fill& fill) noexcept {
            if (!current_quote_ || fill.instrument_id() != current_quote_->instrument_id ||
                fill.executed_at() != available_at_) {
                return;
            }
            const auto& side = fill.side() == OrderSide::Buy
                ? current_quote_->top_of_book.ask : current_quote_->top_of_book.bid;
            auto& remaining_size = fill.side() == OrderSide::Buy ? ask_remaining_ : bid_remaining_;
            if (side && side->displayed_size && remaining_size) {
                remaining_size = remaining_size->checked_subtract(fill.quantity()).value_or(Quantity{});
            }
        }

    private:
        constexpr NextQuoteAtTouchPolicy(
            const UnknownQuoteSizeRule unknown_size_rule,
            const std::chrono::nanoseconds maximum_quote_age) noexcept
            : maximum_quote_age_{maximum_quote_age}, unknown_size_rule_{unknown_size_rule} {}

        [[nodiscard]] bool is_fresh() const noexcept {
            const auto observed = current_quote_->timestamp.time_since_epoch().count();
            const auto available = available_at_.time_since_epoch().count();
            if (available < observed) {
                return false;
            }
            const auto age = static_cast<std::uint64_t>(available) - static_cast<std::uint64_t>(observed);
            return age <= static_cast<std::uint64_t>(maximum_quote_age_.count());
        }

        const QuoteEvent* current_quote_{};
        std::optional<Quantity> bid_remaining_{};
        std::optional<Quantity> ask_remaining_{};
        MarketTimestamp available_at_{};
        std::chrono::nanoseconds maximum_quote_age_{};
        UnknownQuoteSizeRule unknown_size_rule_{};
    };

}  // namespace orvyquant

#endif
