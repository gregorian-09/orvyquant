#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"
#include "orvyquant/domain/headers/execution/next_bar_open.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr InstrumentId stock{42};
    constexpr CurrencyId usd{1};
    constexpr FeeCategoryId commission{1};
    constexpr MarketTimestamp open_at{9h + 31min};
    constexpr auto close_at = open_at + 1min;
    constexpr auto opening_price =
            test_support::must_have_value(Price::from_scaled_units(10'100));
    constexpr auto ten_shares =
            test_support::must_have_value(Quantity::from_scaled_units(10));
    constexpr auto initial_cash =
            test_support::must_have_value(Money::from_scaled_units(usd, 1'000'000, 2));
    constexpr auto expected_cash =
            test_support::must_have_value(Money::from_scaled_units(usd, 898'900, 2));
    constexpr auto request = test_support::must_have_value(
            OrderRequest::market(stock, OrderSide::Buy, ten_shares));
    constexpr OrderSubmissionId close_signal{.sequence = 1,
                                             .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId open_signal{.sequence = 2,
                                            .submitter = OrderSubmitterId{1}};

    constexpr ReplayEvent completed_bar(const MarketTimestamp start,
                                        const MarketTimestamp end,
                                        const Price value) {
        const auto interval =
                test_support::must_have_value(BarInterval::from_bounds(start, end));
        const auto bar = test_support::must_have_value(
                BarEvent::from_observation(stock, interval, end,
                                           OhlcBar{.open = value,
                                                   .high = value,
                                                   .low = value,
                                                   .close = value,
                                                   .volume = std::nullopt}));
        return test_support::must_have_value(ReplayEvent::from_payload(bar, end));
    }

    constexpr auto prior_close = completed_bar(
            open_at - 1min, open_at,
            test_support::must_have_value(Price::from_scaled_units(10'000)));
    constexpr auto bar_open = test_support::must_have_value(
            ReplayEvent::from_payload(BarOpenEvent{.starts_at = open_at,
                                                   .price = opening_price,
                                                   .instrument_id = stock},
                                      open_at));
    constexpr auto following_close =
            completed_bar(open_at, close_at, opening_price);
    constexpr std::array feed{prior_close, bar_open, following_close};

    bool runs_stock_from_close_through_accounting() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(initial_cash)) {
            return false;
        }
        FlatPerOrderFeeModel fees{
                test_support::must_have_value(Money::from_scaled_units(usd, 100, 2)),
                commission};
        const auto cash_model = [](const Fill &fill,
                                   [[maybe_unused]] const WorkingOrder &before, // NOLINT(bugprone-easily-swappable-parameters): before and after snapshots form an intentionally ordered pair.
                                   [[maybe_unused]] const WorkingOrder &after) {
            const auto price_units = fill.price().scaled_units();
            const auto quantity_units = fill.quantity().scaled_units();
            if (price_units <= 0 ||
                std::cmp_greater(quantity_units,
                                 std::numeric_limits<std::int64_t>::max() /
                                         price_units)) {
                throw std::overflow_error{"Stock trade notional is out of range"};
            }
            const auto notional =
                    price_units * static_cast<std::int64_t>(quantity_units);
            const auto amount = fill.side() == OrderSide::Buy ? -notional : notional;
            return CashPosting{.amount = test_support::must_have_value(
                                       Money::from_scaled_units(usd, amount, 2)),
                               .source = fill.execution_id(),
                               .posting_time = fill.executed_at()};
        };

        std::optional<OrderId> entry_order;
        std::optional<OrderId> after_open_order;
        std::size_t fill_reports = 0;
        std::size_t opening_callbacks = 0;
        bool valid = true;
        bool late_order_still_working = false;
        bool late_order_ended_with_run = false;
        const auto account_matches = [&](const ExecutionReplayContext &context,
                                         const OrderId order_id,
                                         const OrderStatus status) {
            const auto order = context.order(order_id);
            const auto cash = context.cash(usd);
            const auto position = context.position(stock);
            return order && order->status() == status && cash &&
                   cash->scaled_units() == expected_cash.scaled_units() &&
                   cash->currency_id() == expected_cash.currency_id() &&
                   cash->decimal_places() == expected_cash.decimal_places() &&
                   position && position->side() == PositionSide::Long &&
                   position->quantity().scaled_units() == ten_shares.scaled_units();
        };

        const auto replayed = replay_with_accounting(
                feed, next_bar_open_fill, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    valid = valid && context.now() == event.available_at();
                    if (const auto *bar = std::get_if<BarEvent>(&event.payload())) {
                        if (bar->interval().end() == open_at) {
                            const auto receipt = context.submit(close_signal, request);
                            valid = valid && event.available_at() == open_at && receipt &&
                                    test_support::must_have_value(receipt).is_new &&
                                    test_support::must_have_value(receipt).order_id.has_value();
                            if (receipt) {
                                entry_order = test_support::must_have_value(receipt).order_id;
                            }
                        } else {
                            valid = valid && event.available_at() == close_at &&
                                    after_open_order && entry_order &&
                                    account_matches(context, *entry_order, OrderStatus::Filled);
                            const auto late_order = after_open_order
                                                            ? context.order(*after_open_order)
                                                            : std::nullopt;
                            late_order_still_working =
                                    late_order && late_order->status() == OrderStatus::Working &&
                                    late_order->open_quantity().scaled_units() ==
                                            ten_shares.scaled_units();
                            valid = valid && late_order_still_working;
                        }
                    } else if (const auto *open =
                                       std::get_if<BarOpenEvent>(&event.payload())) {
                        ++opening_callbacks;
                        const auto entry =
                                entry_order ? context.order(*entry_order) : std::nullopt;
                        valid = valid && open->starts_at == open_at &&
                                open->price.scaled_units() == opening_price.scaled_units() &&
                                entry && entry->status() == OrderStatus::Filled &&
                                entry->filled_quantity().scaled_units() ==
                                        ten_shares.scaled_units() &&
                                account_matches(context, *entry_order, OrderStatus::Filled);
                        const auto receipt = context.submit(open_signal, request);
                        valid = valid && receipt &&
                                test_support::must_have_value(receipt).is_new &&
                                test_support::must_have_value(receipt).order_id.has_value();
                        if (receipt) {
                            after_open_order = test_support::must_have_value(receipt).order_id;
                        }
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fill_reports;
                        valid =
                                valid && entry_order && fill->order_id() == *entry_order &&
                                fill->execution_id() == ExecutionId{1} &&
                                fill->instrument_id() == stock &&
                                fill->side() == OrderSide::Buy &&
                                fill->price().scaled_units() == opening_price.scaled_units() &&
                                fill->quantity().scaled_units() == ten_shares.scaled_units() &&
                                fill->executed_at() == open_at &&
                                event.available_at() == open_at &&
                                account_matches(context, *entry_order, OrderStatus::Filled);
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload())) {
                        const auto timing = context.report_delivery_timing();
                        if (timing && timing->kind == OrderReportKind::Acknowledgement) {
                            return;
                        }
                        const auto ended_order = after_open_order
                                                         ? context.order(*after_open_order)
                                                         : std::nullopt;
                        late_order_ended_with_run =
                                update->order_id() == after_open_order &&
                                update->status() == OrderStatus::Expired &&
                                update->closure_reason() == OrderClosureReason::RunEnded &&
                                update->effective_at() == close_at &&
                                update->filled_quantity().scaled_units() == 0 &&
                                update->open_quantity().scaled_units() == 0 &&
                                event.available_at() == close_at && ended_order &&
                                ended_order->status() == OrderStatus::Expired &&
                                ended_order->closure_reason() == OrderClosureReason::RunEnded;
                        valid = valid && late_order_ended_with_run;
                    } else {
                        valid = false;
                    }
                });

        const auto cash = ledger.cash(usd);
        const auto position = ledger.position(stock);
        return replayed && valid && opening_callbacks == 1 && fill_reports == 1 &&
               entry_order && after_open_order && *entry_order == OrderId{1} &&
               *after_open_order == OrderId{2} && cash &&
               cash->scaled_units() == expected_cash.scaled_units() &&
               cash->currency_id() == expected_cash.currency_id() &&
               cash->decimal_places() == expected_cash.decimal_places() && position &&
               position->side() == PositionSide::Long &&
               position->quantity().scaled_units() == ten_shares.scaled_units() &&
               late_order_still_working && late_order_ended_with_run;
    }

} // namespace

int main() try {
    if (!runs_stock_from_close_through_accounting()) {
        std::fputs("Stock next-bar-open accounting walkthrough failed\n", stderr);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
