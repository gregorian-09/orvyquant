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
    constexpr OrderGroupId group_id{7};
    constexpr Price price =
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

    [[nodiscard]] std::optional<Fill>
    fill_open_quantity(const ReplayEvent &event, const WorkingOrder &order,
                       [[maybe_unused]] const MarketTimestamp accepted_at,
                       [[maybe_unused]] const OrderAcceptanceCutoff cutoff,
                       const ExecutionId execution_id) {
        const auto *market = std::get_if<MarketEvent>(&event.payload());
        if (market == nullptr || market->instrument_id != stock ||
            order.open_quantity().scaled_units() == 0) {
            return std::nullopt;
        }
        return Fill::from_execution(execution_id, order.id(), stock,
                                    order.request().side(), market->price,
                                    order.open_quantity(), event.available_at());
    }

    /**
     * @brief Shares fill capacity and commits sibling cancellations with the
     * exhausting fill.
     *
     * Three buy orders share a 100-unit OCO limit. The first fills 70; the
     * second can fill only the remaining 30, after which its remainder and
     * the third order are canceled. Strategy visibility advances as each
     * fill and cancellation report is delivered.
     */
    [[nodiscard]] bool oco_capacity_is_shared_and_report_order_is_visible() {
        constexpr std::array feed{market_at(submitted_at), market_at(executed_at)};
        constexpr OrderSubmissionId first_key{.sequence = 1,
                                              .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId second_key{.sequence = 2,
                                               .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId third_key{.sequence = 3,
                                              .submitter = OrderSubmitterId{1}};
        const auto first = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(70)));
        const auto second = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(100)));
        const auto third = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(100)));
        const OcoGroupDefinition definition{.id = group_id,
                                            .instrument_id = stock,
                                            .side = OrderSide::Buy,
                                            .maximum_fill = quantity(100),
                                            .reduce_only = false};

        std::uint64_t first_filled = 0;
        std::uint64_t second_filled = 0;
        std::size_t oco_closure_reports = 0;
        bool accepted = false;
        bool visible_transitions = true;
        const auto replayed = replay_with_execution(
                feed, fill_open_quantity,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == submitted_at &&
                        std::holds_alternative<MarketEvent>(event.payload())) {
                        const auto declared = context.create_oco_group(definition);
                        const auto retry = context.create_oco_group(definition);
                        const auto one =
                                context.submit_oco_member(group_id, first_key, first);
                        const auto two =
                                context.submit_oco_member(group_id, second_key, second);
                        const auto three =
                                context.submit_oco_member(group_id, third_key, third);
                        if (!declared || !retry || !one || !two || !three) {
                            accepted = false;
                            return;
                        }
                        accepted =
                                test_support::must_have_value(one).order_id == OrderId{1} &&
                                test_support::must_have_value(two).order_id == OrderId{2} &&
                                test_support::must_have_value(three).order_id == OrderId{3};
                        return;
                    }
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        const auto first_state = context.order(OrderId{1});
                        const auto second_state = context.order(OrderId{2});
                        const auto third_state = context.order(OrderId{3});
                        if (fill->order_id() == OrderId{1}) {
                            first_filled = fill->quantity().scaled_units();
                            visible_transitions =
                                    visible_transitions && first_state && second_state &&
                                    third_state && first_state->status() == OrderStatus::Filled &&
                                    second_state->status() == OrderStatus::Working &&
                                    third_state->status() == OrderStatus::Working;
                        } else if (fill->order_id() == OrderId{2}) {
                            second_filled = fill->quantity().scaled_units();
                            visible_transitions =
                                    visible_transitions && first_state && second_state &&
                                    third_state && first_state->status() == OrderStatus::Filled &&
                                    second_state->status() == OrderStatus::Canceled &&
                                    second_state->filled_quantity() == quantity(30) &&
                                    third_state->status() == OrderStatus::Working;
                        } else {
                            visible_transitions = false;
                        }
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload())) {
                        if (update->closure_reason() == OrderClosureReason::OcoGroup) {
                            ++oco_closure_reports;
                            visible_transitions = visible_transitions &&
                                                  update->status() == OrderStatus::Canceled;
                            if (update->order_id() == OrderId{2}) {
                                visible_transitions = visible_transitions &&
                                                      update->filled_quantity() == quantity(30);
                            } else if (update->order_id() == OrderId{3}) {
                                visible_transitions = visible_transitions &&
                                                      update->filled_quantity() == Quantity{};
                            } else {
                                visible_transitions = false;
                            }
                        }
                    }
                });
        return replayed && accepted && visible_transitions && first_filled == 70 &&
               second_filled == 30 && oco_closure_reports == 2;
    }

    /**
     * @brief Reserves a shared OCO exit capacity once instead of once per member.
     *
     * Two reduce-only sell members may each request the full 100-unit exit
     * while sharing a single 100-unit reservation against a long position.
     */
    [[nodiscard]] bool exit_oco_members_share_one_position_reservation() {
        constexpr CurrencyId usd{1};
        constexpr auto zero_cash =
                test_support::must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto opening_cash = test_support::must_have_value(
                Money::from_scaled_units(usd, 1'000'000, 2));
        constexpr std::array feed{market_at(submitted_at)};
        constexpr OrderSubmissionId first_key{.sequence = 12,
                                              .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId second_key{.sequence = 13,
                                               .submitter = OrderSubmitterId{1}};
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        const auto seed = test_support::must_have_value(Fill::from_execution(
                ExecutionId{900}, OrderId{900}, stock, OrderSide::Buy, price,
                quantity(100), MarketTimestamp{0ns}));
        const CashPosting seed_cash{.amount = zero_cash,
                                    .source = ExecutionId{900},
                                    .posting_time = MarketTimestamp{0ns}};
        if (!ledger.apply_trade(seed, seed_cash)) {
            return false;
        }
        const auto first =
                test_support::must_have_value(
                        OrderRequest::market(stock, OrderSide::Sell, quantity(100)))
                        .with_reduce_only();
        const auto second =
                test_support::must_have_value(
                        OrderRequest::market(stock, OrderSide::Sell, quantity(100)))
                        .with_reduce_only();
        const OcoGroupDefinition definition{.id = group_id,
                                            .instrument_id = stock,
                                            .side = OrderSide::Sell,
                                            .maximum_fill = quantity(100),
                                            .reduce_only = true};
        FlatPerOrderFeeModel fees{zero_cash, FeeCategoryId{1}};
        bool accepted = false;
        const auto cash_model = [zero_cash](const Fill &fill, const WorkingOrder &,
                                            const WorkingOrder &) {
            return CashPosting{.amount = zero_cash,
                               .source = fill.execution_id(),
                               .posting_time = fill.executed_at()};
        };
        const auto replayed = replay_with_accounting(
                feed, fill_open_quantity, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() != submitted_at ||
                        !std::holds_alternative<MarketEvent>(event.payload())) {
                        return;
                    }
                    const auto declared = context.create_oco_group(definition);
                    const auto one = context.submit_oco_member(group_id, first_key, first);
                    const auto two =
                            context.submit_oco_member(group_id, second_key, second);
                    accepted = declared && one && two &&
                               test_support::must_have_value(one).order_id.has_value() &&
                               test_support::must_have_value(two).order_id.has_value();
                });
        return replayed && accepted;
    }

} // namespace

int main() try {
    const bool shared = oco_capacity_is_shared_and_report_order_is_visible();
    const bool exits = exit_oco_members_share_one_position_reservation();
    if (!shared || !exits) {
        std::println(stderr,
                     "OCO replay failed: shared_capacity={} exit_reservation={}",
                     shared, exits);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
