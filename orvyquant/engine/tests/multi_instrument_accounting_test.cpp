#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <optional>
#include <span>
#include <variant>

namespace {

using namespace orvyquant;
using namespace std::chrono_literals;

constexpr InstrumentId first_instrument{101};
constexpr InstrumentId second_instrument{202};
constexpr CurrencyId usd{1};
constexpr MarketTimestamp first_acceptance_at{10s};
constexpr MarketTimestamp second_acceptance_at{11s};
constexpr MarketTimestamp first_fill_at{12s};
constexpr MarketTimestamp second_fill_at{13s};
constexpr auto first_price = Price::from_scaled_units(10'000).value();
constexpr auto second_price = Price::from_scaled_units(2'000).value();
constexpr auto first_quantity = Quantity::from_scaled_units(2).value();
constexpr auto second_quantity = Quantity::from_scaled_units(5).value();
constexpr auto opening_cash =
    Money::from_scaled_units(usd, 1'000'000, 2).value();
constexpr auto first_cash_debit =
    Money::from_scaled_units(usd, -600'000, 2).value();
constexpr auto second_cash_debit =
    Money::from_scaled_units(usd, -100'000, 2).value();
constexpr auto remaining_cash =
    Money::from_scaled_units(usd, 300'000, 2).value();
constexpr auto first_request =
    OrderRequest::market(first_instrument, OrderSide::Buy, first_quantity)
        .value();
constexpr auto second_request =
    OrderRequest::market(second_instrument, OrderSide::Buy, second_quantity)
        .value();
constexpr OrderSubmissionId first_submission{.sequence = 1,
                                             .submitter = OrderSubmitterId{1}};
constexpr OrderSubmissionId second_submission{.sequence = 2,
                                              .submitter = OrderSubmitterId{1}};

constexpr ReplayEvent market_observation(const InstrumentId instrument_id,
                                         const MarketTimestamp timestamp,
                                         const Price price) {
  const MarketEvent market{
      .timestamp = timestamp,
      .price = price,
      .instrument_id = instrument_id,
  };
  return ReplayEvent::from_payload(market, timestamp).value();
}

constexpr std::array feed{
    market_observation(first_instrument, first_acceptance_at, first_price),
    market_observation(second_instrument, second_acceptance_at, second_price),
    market_observation(first_instrument, first_fill_at, first_price),
    market_observation(second_instrument, second_fill_at, second_price),
};

struct NoFeeModel {
  struct Proposal {
    [[nodiscard]] std::span<const FeePosting> postings() const noexcept {
      return {};
    }
  };

  [[nodiscard]] Proposal prepare(const FeeModelEvent &) const noexcept {
    return {};
  }
  void commit(Proposal &&) noexcept {}
};

[[nodiscard]] std::optional<Fill>
fill_at_market_observation(const ReplayEvent &event, const WorkingOrder &order,
                           MarketTimestamp, OrderAcceptanceCutoff,
                           const ExecutionId execution_id) {
  const auto *market = std::get_if<MarketEvent>(&event.payload());
  const auto request = order.request();
  if (!market || market->instrument_id != request.instrument_id() ||
      order.open_quantity().scaled_units() == 0) {
    return std::nullopt;
  }
  return Fill::from_execution(execution_id, order.id(), request.instrument_id(),
                              request.side(), market->price,
                              order.open_quantity(), event.available_at());
}

[[nodiscard]] CashPosting cash_for_instrument(const Fill &fill,
                                              const WorkingOrder &,
                                              const WorkingOrder &) {
  // This fixture supplies each instrument's cash convention explicitly;
  // the accounting path does not infer cash from price times quantity.
  const auto amount = fill.instrument_id() == first_instrument
                          ? first_cash_debit
                          : second_cash_debit;
  return CashPosting{
      .amount = amount,
      .source = fill.execution_id(),
      .posting_time = fill.executed_at(),
  };
}

[[nodiscard]] bool cash_is(const ExecutionReplayContext &context,
                           const Money expected) {
  const auto actual = context.cash(expected.currency_id());
  return actual && actual->scaled_units() == expected.scaled_units() &&
         actual->currency_id() == expected.currency_id() &&
         actual->decimal_places() == expected.decimal_places();
}

[[nodiscard]] bool position_is(const ExecutionReplayContext &context,
                               const InstrumentId instrument_id,
                               const PositionSide side,
                               const Quantity quantity) {
  const auto position = context.position(instrument_id);
  return position && position->side() == side &&
         position->quantity().scaled_units() == quantity.scaled_units();
}

bool runs_two_instruments_through_shared_cash() {
  PortfolioLedger ledger;
  if (!ledger.open_cash_balance(opening_cash)) {
    return false;
  }

  std::optional<OrderId> first_order;
  std::optional<OrderId> second_order;
  std::size_t fill_reports = 0;
  bool accepted_first = false;
  bool accepted_second = false;
  bool saw_first_posting = false;
  bool saw_both_postings = false;
  bool valid = true;
  NoFeeModel fees;

  const auto replayed = replay_with_accounting(
      feed, fill_at_market_observation, cash_for_instrument, fees, ledger,
      [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
        if (const auto *market = std::get_if<MarketEvent>(&event.payload())) {
          if (market->timestamp == first_acceptance_at) {
            const auto receipt =
                context.submit(first_submission, first_request);
            accepted_first =
                receipt && receipt.value().is_new && receipt.value().order_id;
            if (accepted_first) {
              first_order = receipt.value().order_id;
            }
          } else if (market->timestamp == second_acceptance_at) {
            const auto receipt =
                context.submit(second_submission, second_request);
            accepted_second =
                receipt && receipt.value().is_new && receipt.value().order_id;
            if (accepted_second) {
              second_order = receipt.value().order_id;
            }
          } else if (market->timestamp == first_fill_at) {
            const auto order =
                first_order ? context.order(*first_order) : std::nullopt;
            saw_first_posting =
                order && order->status() == OrderStatus::Filled &&
                cash_is(context,
                        Money::from_scaled_units(usd, 400'000, 2).value()) &&
                position_is(context, first_instrument, PositionSide::Long,
                            first_quantity) &&
                !context.position(second_instrument);
            valid = valid && saw_first_posting;
          } else if (market->timestamp == second_fill_at) {
            const auto order =
                second_order ? context.order(*second_order) : std::nullopt;
            saw_both_postings =
                order && order->status() == OrderStatus::Filled &&
                cash_is(context, remaining_cash) &&
                position_is(context, first_instrument, PositionSide::Long,
                            first_quantity) &&
                position_is(context, second_instrument, PositionSide::Long,
                            second_quantity);
            valid = valid && saw_both_postings;
          }
        } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
          ++fill_reports;
          const bool is_first =
              fill->instrument_id() == first_instrument && first_order &&
              fill->order_id() == *first_order &&
              fill->execution_id() == ExecutionId{1} &&
              fill->price().scaled_units() == first_price.scaled_units() &&
              fill->quantity().scaled_units() ==
                  first_quantity.scaled_units() &&
              fill->executed_at() == first_fill_at;
          const bool is_second =
              fill->instrument_id() == second_instrument && second_order &&
              fill->order_id() == *second_order &&
              fill->execution_id() == ExecutionId{2} &&
              fill->price().scaled_units() == second_price.scaled_units() &&
              fill->quantity().scaled_units() ==
                  second_quantity.scaled_units() &&
              fill->executed_at() == second_fill_at;
          valid = valid && (is_first || is_second);
        } else if (std::holds_alternative<OrderUpdate>(event.payload())) {
          const auto timing = context.report_delivery_timing();
          valid = valid && timing &&
                  timing->kind == OrderReportKind::Acknowledgement;
        } else {
          valid = false;
        }
      });

  const auto cash = ledger.cash(usd);
  const auto first_position = ledger.position(first_instrument);
  const auto second_position = ledger.position(second_instrument);
  return replayed && valid && accepted_first && accepted_second &&
         saw_first_posting && saw_both_postings && fill_reports == 2 &&
         first_order && second_order && *first_order == OrderId{1} &&
         *second_order == OrderId{2} && cash &&
         cash->scaled_units() == remaining_cash.scaled_units() &&
         cash->currency_id() == remaining_cash.currency_id() &&
         cash->decimal_places() == remaining_cash.decimal_places() &&
         first_position && first_position->side() == PositionSide::Long &&
         first_position->quantity().scaled_units() ==
             first_quantity.scaled_units() &&
         second_position && second_position->side() == PositionSide::Long &&
         second_position->quantity().scaled_units() ==
             second_quantity.scaled_units();
}

} // namespace

int main() {
  if (!runs_two_instruments_through_shared_cash()) {
    std::fputs("Multi-instrument shared-cash accounting walkthrough failed\n",
               stderr);
    return 1;
  }
}
