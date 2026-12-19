#ifndef ORVYQUANT_DOMAIN_NEXT_TRADE_PRINT_HPP
#define ORVYQUANT_DOMAIN_NEXT_TRADE_PRINT_HPP

#include "orvyquant/domain/headers/execution/fill_at_price.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"

#include <cstdint>
#include <optional>
#include <utility>

namespace orvyquant {

    /// Determines whether a print at the order's limit price qualifies.
    enum class TradePrintLimitRule : std::uint8_t {
        TouchOrBetter, ///< Accept a print at the limit or a better price.
        TradeThrough,  ///< Require a price strictly better than the limit.
    };

    /// Selects the quantity assumption for a print with no reported size.
    enum class UnknownTradeSizeRule : std::uint8_t {
        AssumeFullRemainder, ///< Allow each eligible order's open quantity.
        WaitForKnownSize,    ///< Withhold execution until a print reports size.
    };

    /**
     * @brief Fills working orders at the price of the next qualifying reported
     * trade.
     *
     * Orders must have been accepted by the trade's source time and before
     * replay presents that print to the strategy. Fills take effect at its
     * availability time. Known size is one shared budget for buys and sells,
     * used in acceptance order. Committed fills consume it and working
     * remainders wait for another print. Zero is a known size and allows no
     * fill. This model treats reported trades as simulated execution
     * opportunities without inferring queue position or trade direction.
     * Use each instance on its replay thread. Nested replay using that
     * instance returns `PolicyInUse`. Copies inherit the rules and start idle.
     */
    class NextTradePrintPolicy {
    public:
        /// Copies the rules into an independent instance with no active replay or
        /// print.
        constexpr NextTradePrintPolicy(const NextTradePrintPolicy &other) noexcept
            : NextTradePrintPolicy{other.limit_rule_, other.unknown_size_rule_} {}

        NextTradePrintPolicy &operator=(const NextTradePrintPolicy &) = delete;
        /// Moves configuration into an independent, idle policy instance.
        constexpr NextTradePrintPolicy(NextTradePrintPolicy &&other) noexcept
            : NextTradePrintPolicy{other.limit_rule_, other.unknown_size_rule_} {}
        NextTradePrintPolicy &operator=(NextTradePrintPolicy &&) = delete;
        ~NextTradePrintPolicy() = default;

        /// Declares support for every generic TIF; FOK is checked against this
        /// print's size.
        [[nodiscard]] static constexpr bool
        supports_time_in_force(const OrderRequest &request) noexcept {
            return request.time_in_force() != TimeInForce::Unresolved;
        }

        /// Identifies an eligible print attempt without consuming its size budget.
        [[nodiscard]] bool
        execution_attempt(const ReplayEvent &event, const WorkingOrder &order,
                          const MarketTimestamp accepted_at,
                          const OrderAcceptanceCutoff cutoff) const noexcept {
            const auto *print = std::get_if<TradePrintEvent>(&event.payload());
            return print != nullptr && print_ == print &&
                   event.available_at() == available_at_ &&
                   print->instrument_id == order.request().instrument_id() &&
                   accepted_at <= print->timestamp && cutoff.includes(order.id());
        }

        /**
         * @brief Creates a policy with explicit limit and quantity assumptions.
         * @param limit_rule Qualification for limit orders. Market orders need no
         * price test.
         * @param unknown_size_rule Behavior when the print has no reported size.
         * @return The policy, or empty if either rule is invalid.
         */
        [[nodiscard]] static constexpr std::optional<NextTradePrintPolicy>
        create(const TradePrintLimitRule limit_rule,
               const UnknownTradeSizeRule unknown_size_rule) noexcept {
            if ((limit_rule != TradePrintLimitRule::TouchOrBetter &&
                 limit_rule != TradePrintLimitRule::TradeThrough) ||
                (unknown_size_rule != UnknownTradeSizeRule::AssumeFullRemainder &&
                 unknown_size_rule != UnknownTradeSizeRule::WaitForKnownSize)) {
                return std::nullopt;
            }
            return NextTradePrintPolicy{limit_rule, unknown_size_rule};
        }

        /// Starts a run, returning false if the policy instance is already active.
        [[nodiscard]] bool try_begin_replay() noexcept {
            return !std::exchange(active_, true);
        }

        /// Releases the instance after a successful `try_begin_replay()`.
        void end_replay() noexcept { active_ = false; }

        /**
         * @brief Borrows the print and opens its size budget for one matching pass.
         * @param print The reported trade, kept alive until `end_event()`.
         * @param available_at Print availability in Unix epoch nanoseconds.
         */
        void begin_trade_print(const TradePrintEvent &print,
                               const MarketTimestamp available_at) noexcept {
            print_ = &print;
            remaining_ = print.trade.size;
            available_at_ = available_at;
        }

        /// Ends the current trade print borrow and its matching pass.
        void end_event() noexcept { print_ = nullptr; }

        /// Reports whether the current print can supply any further simulated
        /// liquidity.
        [[nodiscard]] bool can_match_more_orders() const noexcept {
            return print_ != nullptr &&
                   (remaining_ ? remaining_->scaled_units() != 0
                               : unknown_size_rule_ ==
                                         UnknownTradeSizeRule::AssumeFullRemainder);
        }

        /**
         * @brief Proposes one fill within the order's limit and the remaining print
         * size.
         * @param event Current replay event.
         * @param order The working order snapshot.
         * @param accepted_at Order acceptance in Unix epoch nanoseconds.
         * @param cutoff Last order acceptance eligible for the matching pass.
         * @param execution Proposed run-local execution ID.
         * @return The proposed fill, or empty if the order cannot match this print.
         */
        [[nodiscard]] std::optional<Fill>
        operator()(const ReplayEvent &event, const WorkingOrder &order,
                   const MarketTimestamp accepted_at,
                   const OrderAcceptanceCutoff cutoff,
                   const ExecutionId execution) noexcept {
            if (!can_match_more_orders() ||
                print_ != std::get_if<TradePrintEvent>(&event.payload()) ||
                event.available_at() != available_at_ ||
                accepted_at > print_->timestamp || !cutoff.includes(order.id())) {
                return std::nullopt;
            }
            const auto request = order.request();
            if (request.instrument_id() != print_->instrument_id) {
                return std::nullopt;
            }
            const auto price = print_->trade.price;
            const auto limit = request.limit_price();
            if (limit && limit_rule_ == TradePrintLimitRule::TradeThrough &&
                limit->scaled_units() == price.scaled_units()) {
                return std::nullopt;
            }
            return detail::fill_at_price(price, remaining_, order, available_at_,
                                         execution);
        }

        /**
         * @brief Deducts a committed fill from the shared print size.
         * @param fill Fill committed by replay for the current print.
         */
        void on_fill_applied(const Fill &fill) noexcept {
            if (print_ != nullptr && remaining_.has_value() &&
                fill.instrument_id() == print_->instrument_id &&
                fill.executed_at() == available_at_) {
                remaining_ =
                        remaining_->checked_subtract(fill.quantity()).value_or(Quantity{});
            }
        }

    private:
        constexpr NextTradePrintPolicy(
                const TradePrintLimitRule limit_rule,
                const UnknownTradeSizeRule unknown_size_rule) noexcept
            : limit_rule_{limit_rule}, unknown_size_rule_{unknown_size_rule} {}

        const TradePrintEvent *print_{};
        std::optional<Quantity> remaining_;
        MarketTimestamp available_at_;
        TradePrintLimitRule limit_rule_;
        UnknownTradeSizeRule unknown_size_rule_;
        bool active_{false};
    };

} // namespace orvyquant

#endif
