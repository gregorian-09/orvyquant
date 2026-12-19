#ifndef ORVYQUANT_DOMAIN_NEXT_QUOTE_AT_TOUCH_HPP
#define ORVYQUANT_DOMAIN_NEXT_QUOTE_AT_TOUCH_HPP

#include "orvyquant/domain/headers/execution/fill_at_price.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"

#include <cstdint>
#include <optional>

namespace orvyquant {

    /// How to execute when the relevant quote side has no reported size.
    enum class UnknownQuoteSizeRule : std::uint8_t {
        AssumeFullRemainder, ///< Assume enough liquidity for the order's remaining
                             ///< quantity.
        WaitForKnownSize,    ///< Withhold execution when displayed size is unknown.
    };

    namespace detail {

        [[nodiscard]] constexpr bool
        valid_unknown_size_rule(const UnknownQuoteSizeRule rule) noexcept {
            return rule == UnknownQuoteSizeRule::AssumeFullRemainder ||
                   rule == UnknownQuoteSizeRule::WaitForKnownSize;
        }

    } // namespace detail

    /**
     * @brief Fills marketable orders at the next eligible quote's displayed side.
     *
     * Buys execute at the ask and sells at the bid. Known size is shared by
     * orders matched to the same quote event and consumed only after the
     * engine successfully applies a fill. The required size rule makes the
     * assumption for an unknown displayed size explicit.
     */
    class NextQuoteAtTouchPolicy {
    public:
        /// Declares support for generic one-shot and resting validity instructions.
        [[nodiscard]] static constexpr bool
        supports_time_in_force(const OrderRequest &request) noexcept {
            return request.time_in_force() != TimeInForce::Unresolved;
        }

        /// Identifies a quote observation eligible for this order without consuming
        /// size.
        [[nodiscard]] bool
        execution_attempt(const ReplayEvent &event, const WorkingOrder &order,
                          const MarketTimestamp accepted_at,
                          const OrderAcceptanceCutoff cutoff) const noexcept {
            const auto *quote = std::get_if<QuoteEvent>(&event.payload());
            return quote != nullptr && quote == current_quote_ &&
                   event.available_at() == available_at_ &&
                   quote->instrument_id == order.request().instrument_id() &&
                   accepted_at <= event.available_at() && cutoff.includes(order.id());
        }

        /**
         * @brief Creates a policy with an explicit unknown-size rule.
         * @param unknown_size_rule Action when the relevant side omits displayed
         * size.
         * @return The policy, or `std::nullopt` for an invalid enum value.
         */
        [[nodiscard]] static constexpr std::optional<NextQuoteAtTouchPolicy>
        create(const UnknownQuoteSizeRule unknown_size_rule) noexcept {
            if (!detail::valid_unknown_size_rule(unknown_size_rule)) {
                return std::nullopt;
            }
            return NextQuoteAtTouchPolicy{unknown_size_rule};
        }

        /**
         * @brief Borrows the current quote and initializes its liquidity budget.
         * @param event Replay event being matched. Its quote remains alive until
         * `end_event()`.
         */
        void begin_event(const ReplayEvent &event) noexcept {
            const auto *quote = std::get_if<QuoteEvent>(&event.payload());
            if (quote == nullptr) {
                end_event();
                return;
            }
            current_quote_ = quote;
            available_at_ = event.available_at();
            bid_remaining_ = quote->top_of_book.bid
                                     ? quote->top_of_book.bid->displayed_size
                                     : std::nullopt;
            ask_remaining_ = quote->top_of_book.ask
                                     ? quote->top_of_book.ask->displayed_size
                                     : std::nullopt;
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
         *         outside a limit, or lacks executable size. Quote freshness
         *         is determined by the replay's QuoteQualityPolicy.
         */
        [[nodiscard]] std::optional<Fill>
        operator()(const ReplayEvent &event, const WorkingOrder &order,
                   const MarketTimestamp accepted_at,
                   const OrderAcceptanceCutoff cutoff,
                   const ExecutionId execution) const noexcept {
            const auto *quote = std::get_if<QuoteEvent>(&event.payload());
            if (quote == nullptr || quote != current_quote_ ||
                event.available_at() != available_at_ ||
                order.request().instrument_id() != quote->instrument_id ||
                !cutoff.includes(order.id()) || accepted_at > event.available_at()) {
                return std::nullopt;
            }

            const auto &side = order.request().side() == OrderSide::Buy
                                       ? quote->top_of_book.ask
                                       : quote->top_of_book.bid;
            if (!side) {
                return std::nullopt;
            }
            const auto &remaining_size = order.request().side() == OrderSide::Buy
                                                 ? ask_remaining_
                                                 : bid_remaining_;
            if (!remaining_size &&
                unknown_size_rule_ == UnknownQuoteSizeRule::WaitForKnownSize) {
                return std::nullopt;
            }
            return detail::fill_at_price(side->price, remaining_size, order,
                                         event.available_at(), execution);
        }

        /**
         * @brief Consumes known displayed size after the engine commits the fill.
         * @param fill Successfully applied fill for the borrowed quote event.
         */
        void on_fill_applied(const Fill &fill) noexcept {
            if (current_quote_ == nullptr ||
                fill.instrument_id() != current_quote_->instrument_id ||
                fill.executed_at() != available_at_) {
                return;
            }
            const auto &side = fill.side() == OrderSide::Buy
                                       ? current_quote_->top_of_book.ask
                                       : current_quote_->top_of_book.bid;
            auto &remaining_size =
                    fill.side() == OrderSide::Buy ? ask_remaining_ : bid_remaining_;
            if (side && side->displayed_size && remaining_size) {
                remaining_size = remaining_size->checked_subtract(fill.quantity())
                                         .value_or(Quantity{});
            }
        }

    private:
        constexpr explicit NextQuoteAtTouchPolicy(
                const UnknownQuoteSizeRule unknown_size_rule) noexcept
            : unknown_size_rule_{unknown_size_rule} {}

        const QuoteEvent *current_quote_{};
        std::optional<Quantity> bid_remaining_;
        std::optional<Quantity> ask_remaining_;
        MarketTimestamp available_at_;
        UnknownQuoteSizeRule unknown_size_rule_{};
    };

} // namespace orvyquant

#endif
