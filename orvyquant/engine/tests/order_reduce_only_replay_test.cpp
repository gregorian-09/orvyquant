#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <print>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr InstrumentId stock{42};
    constexpr CurrencyId usd{1};
    constexpr auto zero_cash =
            test_support::must_have_value(Money::from_scaled_units(usd, 0, 2));
    constexpr auto opening_cash =
            test_support::must_have_value(Money::from_scaled_units(usd, 1'000'000, 2));
    constexpr auto price =
            test_support::must_have_value(Price::from_scaled_units(10'000));
    constexpr MarketTimestamp submitted_at{1s};
    constexpr MarketTimestamp executed_at{2s};

    constexpr Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }

    constexpr ReplayEvent market_at(const MarketTimestamp time) {
        return test_support::must_have_value(ReplayEvent::from_payload(
                ReplayPayload{MarketEvent{
                        .timestamp = time, .price = price, .instrument_id = stock}},
                time));
    }

    [[nodiscard]] bool open_long_position(PortfolioLedger &ledger,
                                          const Quantity shares) {
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        const auto seed =
                Fill::from_execution(ExecutionId{900}, OrderId{900}, stock,
                                     OrderSide::Buy, price, shares, MarketTimestamp{0ns});
        if (!seed) {
            return false;
        }
        const auto posting = CashPosting{.amount = zero_cash,
                                         .source = ExecutionId{900},
                                         .posting_time = MarketTimestamp{0ns}};
        return ledger.apply_trade(*seed, posting).has_value();
    }

    [[nodiscard]] std::optional<Fill>
    fill_entire_open_order(const ReplayEvent &event, const WorkingOrder &order,
                           [[maybe_unused]] const MarketTimestamp accepted_at,
                           [[maybe_unused]] const OrderAcceptanceCutoff cutoff,
                           const ExecutionId execution) {
        const auto *market = std::get_if<MarketEvent>(&event.payload());
        if (market == nullptr || market->instrument_id != stock ||
            order.open_quantity().scaled_units() == 0) {
            return std::nullopt;
        }
        return Fill::from_execution(execution, order.id(), stock,
                                    order.request().side(), market->price,
                                    order.open_quantity(), event.available_at());
    }

    [[nodiscard]] CashPosting
    zero_trade_cash(const Fill &fill, [[maybe_unused]] const WorkingOrder &before, // NOLINT(bugprone-easily-swappable-parameters): snapshots have distinct before/after roles.
                    [[maybe_unused]] const WorkingOrder &after) {
        return CashPosting{.amount = zero_cash,
                           .source = fill.execution_id(),
                           .posting_time = fill.executed_at()};
    }

    /**
     * @brief Reserves a long position across multiple reduce-only exits.
     *
     * A 70-unit and 30-unit sell reserve a 100-unit long. A third unit is
     * rejected before receiving an order ID; the accepted exits then close
     * exactly to flat without opening a short position.
     */
    [[nodiscard]] bool reduce_only_reservations_prevent_oversubscription() {
        constexpr std::array feed{market_at(submitted_at), market_at(executed_at)};
        constexpr OrderSubmissionId first_key{.sequence = 1,
                                              .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId second_key{.sequence = 2,
                                               .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId excess_key{.sequence = 3,
                                               .submitter = OrderSubmitterId{1}};
        const auto first_request =
                test_support::must_have_value(
                        OrderRequest::market(stock, OrderSide::Sell, quantity(70)))
                        .with_reduce_only();
        const auto second_request =
                test_support::must_have_value(
                        OrderRequest::market(stock, OrderSide::Sell, quantity(30)))
                        .with_reduce_only();
        const auto excess_request =
                test_support::must_have_value(
                        OrderRequest::market(stock, OrderSide::Sell, quantity(1)))
                        .with_reduce_only();
        PortfolioLedger ledger;
        if (!open_long_position(ledger, quantity(100))) {
            return false;
        }
        FlatPerOrderFeeModel fees{zero_cash, FeeCategoryId{1}};
        std::optional<OrderId> first_id;
        std::optional<OrderId> second_id;
        std::optional<Position> final_position;
        bool accepted_as_expected = false;
        const auto replayed = replay_with_accounting(
                feed, fill_entire_open_order, zero_trade_cash, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    const auto timing = context.report_delivery_timing();
                    if (timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (event.available_at() == submitted_at) {
                        const auto first = context.submit(first_key, first_request);
                        const auto second = context.submit(second_key, second_request);
                        const auto excess = context.submit(excess_key, excess_request);
                        accepted_as_expected =
                                first && second &&
                                test_support::must_have_value(first).order_id.has_value() &&
                                test_support::must_have_value(second).order_id.has_value() &&
                                *test_support::must_have_value(first).order_id == OrderId{1} &&
                                *test_support::must_have_value(second).order_id == OrderId{2} &&
                                !excess &&
                                std::get_if<OrderSubmissionError>(&excess.error()) != nullptr &&
                                std::get<OrderSubmissionError>(excess.error()) ==
                                        OrderSubmissionError::ReduceOnlyExceedsAvailable;
                    }
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        const auto state = context.order(fill->order_id());
                        accepted_as_expected = accepted_as_expected && state &&
                                               state->status() == OrderStatus::Filled &&
                                               state->filled_quantity() == fill->quantity();
                    }
                    if (event.available_at() == executed_at) {
                        first_id = OrderId{1};
                        second_id = OrderId{2};
                        final_position = context.position(stock);
                    }
                });
        return replayed && accepted_as_expected && first_id && second_id &&
               final_position && final_position->side() == PositionSide::Flat &&
               final_position->quantity().scaled_units() == 0;
    }

    /**
     * @brief Caps a reduce-only fill after another order shrinks the position.
     *
     * An ordinary sell reduces a long 100 to 20 before the 60-unit reduce-only
     * exit is matched. Replay presents a 20-unit execution view, fills only
     * those shares, and cancels the remaining 40 under the risk lifecycle.
     */
    [[nodiscard]] bool reduce_only_execution_is_capped_to_live_exposure() {
        constexpr std::array feed{market_at(submitted_at), market_at(executed_at)};
        constexpr OrderSubmissionId ordinary_key{.sequence = 11,
                                                 .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId exit_key{.sequence = 12,
                                             .submitter = OrderSubmitterId{1}};
        const auto ordinary = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Sell, quantity(80)));
        const auto exit =
                test_support::must_have_value(
                        OrderRequest::market(stock, OrderSide::Sell, quantity(60)))
                        .with_reduce_only();
        PortfolioLedger ledger;
        if (!open_long_position(ledger, quantity(100))) {
            return false;
        }
        FlatPerOrderFeeModel fees{zero_cash, FeeCategoryId{1}};
        std::uint64_t ordinary_filled = 0;
        std::uint64_t exit_filled = 0;
        bool canceled_for_risk = false;
        std::optional<Position> final_position;
        const auto replayed = replay_with_accounting(
                feed, fill_entire_open_order, zero_trade_cash, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    const auto timing = context.report_delivery_timing();
                    if (timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (event.available_at() == submitted_at) {
                        const auto first = context.submit(ordinary_key, ordinary);
                        const auto second = context.submit(exit_key, exit);
                        canceled_for_risk =
                                first && second &&
                                test_support::must_have_value(first).order_id == OrderId{1} &&
                                test_support::must_have_value(second).order_id == OrderId{2};
                    }
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        if (fill->order_id() == OrderId{1}) {
                            ordinary_filled = fill->quantity().scaled_units();
                        } else if (fill->order_id() == OrderId{2}) {
                            exit_filled = fill->quantity().scaled_units();
                        }
                    }
                    if (const auto *update = std::get_if<OrderUpdate>(&event.payload())) {
                        if (update->order_id() == OrderId{2}) {
                            canceled_for_risk =
                                    canceled_for_risk &&
                                    update->status() == OrderStatus::Canceled &&
                                    update->closure_reason() == OrderClosureReason::RiskPolicy &&
                                    update->filled_quantity() == quantity(20) &&
                                    update->open_quantity() == Quantity{};
                        }
                    }
                    if (event.available_at() == executed_at) {
                        final_position = context.position(stock);
                    }
                });
        return replayed && canceled_for_risk && ordinary_filled == 80 &&
               exit_filled == 20 && final_position &&
               final_position->side() == PositionSide::Flat &&
               final_position->quantity().scaled_units() == 0;
    }

    /**
     * @brief Rejects reduce-only requests when replay lacks position accounting.
     *
     * The engine cannot make a no-cross-flat guarantee from orders and prices
     * alone, so it records a deterministic rejection instead of accepting one.
     */
    [[nodiscard]] bool reduce_only_requires_accounting_state() {
        constexpr std::array feed{market_at(submitted_at)};
        constexpr OrderSubmissionId key{.sequence = 21,
                                        .submitter = OrderSubmitterId{1}};
        const auto request =
                test_support::must_have_value(
                        OrderRequest::market(stock, OrderSide::Sell, quantity(1)))
                        .with_reduce_only();
        bool rejected = false;
        const auto replayed = replay_with_execution(
                feed, fill_entire_open_order,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == submitted_at) {
                        const auto result = context.submit(key, request);
                        rejected =
                                !result &&
                                std::get_if<OrderSubmissionError>(&result.error()) != nullptr &&
                                std::get<OrderSubmissionError>(result.error()) ==
                                                   OrderSubmissionError::ReduceOnlyRequiresAccounting;
                    }
                });
        return replayed && rejected;
    }

} // namespace

int main() try {
    const bool reservations = reduce_only_reservations_prevent_oversubscription();
    const bool live_cap = reduce_only_execution_is_capped_to_live_exposure();
    const bool requires_accounting = reduce_only_requires_accounting_state();
    if (!reservations || !live_cap || !requires_accounting) {
        std::println(
                stderr,
                "reduce-only replay failed: reservations={} live_cap={} accounting={}",
                reservations, live_cap, requires_accounting);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
