#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"
#include "orvyquant/domain/headers/execution/next_bar_open.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <stdexcept>
#include <variant>

namespace {

using namespace orvyquant;
using namespace std::chrono_literals;

constexpr InstrumentId stock{42};
constexpr CurrencyId usd{1};
constexpr FeeCategoryId commission{1};
constexpr MarketTimestamp open_at{9h + 31min};
constexpr auto close_at = open_at + 1min;
constexpr auto opening_price = Price::from_scaled_units(10'100).value();
constexpr auto ten_shares = Quantity::from_scaled_units(10).value();
constexpr auto initial_cash =
    Money::from_scaled_units(usd, 1'000'000, 2).value();
constexpr auto expected_cash =
    Money::from_scaled_units(usd, 898'900, 2).value();
constexpr auto request =
    OrderRequest::market(stock, OrderSide::Buy, ten_shares).value();
constexpr OrderSubmissionId close_signal{.sequence = 1,
                                         .submitter = OrderSubmitterId{1}};
constexpr OrderSubmissionId open_signal{.sequence = 2,
                                        .submitter = OrderSubmitterId{1}};

constexpr ReplayEvent completed_bar(const MarketTimestamp start,
                                    const MarketTimestamp end,
                                    const Price value) {
  const auto interval = BarInterval::from_bounds(start, end).value();
  const auto bar = BarEvent::from_observation(stock, interval, end,
                                              OhlcBar{.open = value,
                                                      .high = value,
                                                      .low = value,
                                                      .close = value,
                                                      .volume = std::nullopt})
                       .value();
  return ReplayEvent::from_payload(bar, end).value();
}

constexpr auto prior_close = completed_bar(
    open_at - 1min, open_at, Price::from_scaled_units(10'000).value());
constexpr auto bar_open =
    ReplayEvent::from_payload(BarOpenEvent{.starts_at = open_at,
                                           .price = opening_price,
                                           .instrument_id = stock},
                              open_at)
        .value();
constexpr auto following_close =
    completed_bar(open_at, close_at, opening_price);
constexpr std::array feed{prior_close, bar_open, following_close};

bool runs_stock_from_close_through_accounting() {
  PortfolioLedger ledger;
  if (!ledger.open_cash_balance(initial_cash)) {
    return false;
  }
  FlatPerOrderFeeModel fees{Money::from_scaled_units(usd, 100, 2).value(),
                            commission};
  const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                             const WorkingOrder &) {
    const auto price_units = fill.price().scaled_units();
    const auto quantity_units = fill.quantity().scaled_units();
    if (price_units <= 0 ||
        quantity_units >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max() / price_units)) {
      throw std::overflow_error{"Stock trade notional is out of range"};
    }
    const auto notional =
        price_units * static_cast<std::int64_t>(quantity_units);
    const auto amount = fill.side() == OrderSide::Buy ? -notional : notional;
    return CashPosting{.amount =
                           Money::from_scaled_units(usd, amount, 2).value(),
                       .source = fill.execution_id(),
                       .posting_time = fill.executed_at()};
  };

  std::optional<OrderId> entry_order;
  std::optional<OrderId> after_open_order;
  std::size_t fill_reports = 0;
  std::size_t opening_callbacks = 0;
  bool valid = true;
  bool late_order_still_working = false;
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
                    receipt.value().is_new &&
                    receipt.value().order_id.has_value();
            if (receipt) {
              entry_order = receipt.value().order_id;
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
          valid = valid && receipt && receipt.value().is_new &&
                  receipt.value().order_id.has_value();
          if (receipt) {
            after_open_order = receipt.value().order_id;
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
         late_order_still_working;
}

} // namespace

int main() {
  if (!runs_stock_from_close_through_accounting()) {
    std::fputs("Stock next-bar-open accounting walkthrough failed\n", stderr);
    return 1;
  }
}
