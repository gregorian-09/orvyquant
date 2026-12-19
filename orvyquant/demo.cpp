#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/instruments/instrument_catalog.hpp"
#include "orvyquant/domain/headers/market_data/events.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <print>
#include <stdexcept>
#include <utility>
#include <variant>

namespace {

    template <typename Outcome>
    constexpr auto must_have_value(Outcome &&outcome) {
        if (!outcome.has_value()) {
            throw "Demo fixture expected a valid value";
        }
        return std::forward<Outcome>(outcome).value();
    }

    std::int64_t checked_notional(const orvyquant::Price price,
                                  const orvyquant::Quantity quantity) {
        const auto price_units = price.scaled_units();
        const auto quantity_units = quantity.scaled_units();
        if (price_units < 0) {
            throw std::overflow_error("Demo stock price cannot be negative");
        }
        if (price_units == 0) {
            return 0;
        }
        const auto maximum_quantity = static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max() / price_units);
        if (quantity_units > maximum_quantity) {
            throw std::overflow_error("Demo trade notional exceeds int64_t");
        }
        return price_units * static_cast<std::int64_t>(quantity_units);
    }

} // namespace

int main() noexcept try {
    using namespace std::chrono;
    using orvyquant::AssetClass;
    using orvyquant::Instrument;
    using orvyquant::InstrumentCatalog;
    using orvyquant::InstrumentId;
    using orvyquant::MarketEvent;
    using orvyquant::Price;
    using orvyquant::PriceScale;
    using orvyquant::Symbol;

    constexpr InstrumentId eur_usd{1};
    constexpr InstrumentId aapl{2};
    constexpr auto eur_usd_symbol = must_have_value(Symbol::parse("EUR/USD"));
    constexpr auto aapl_symbol = must_have_value(Symbol::parse("AAPL"));
    constexpr auto forex_scale =
            must_have_value(PriceScale::from_decimal_places(5));
    constexpr auto stock_scale =
            must_have_value(PriceScale::from_decimal_places(2));
    constexpr Instrument forex{
            .symbol = eur_usd_symbol,
            .asset_class = AssetClass::Forex,
            .price_scale = forex_scale,
    };
    constexpr Instrument stock{
            .symbol = aapl_symbol,
            .asset_class = AssetClass::Stock,
            .price_scale = stock_scale,
    };
    InstrumentCatalog instruments;
    if (!instruments.insert(eur_usd, forex) || !instruments.insert(aapl, stock)) {
        return 1;
    }

    constexpr auto timestamp = sys_days{2025y / January / 2} + hours{15};
    constexpr std::array events{
            MarketEvent{
                    .timestamp = timestamp,
                    .price = must_have_value(Price::from_scaled_units(103'500)),
                    .instrument_id = eur_usd,
            },
            MarketEvent{
                    .timestamp = timestamp,
                    .price = must_have_value(Price::from_scaled_units(24'385)),
                    .instrument_id = aapl,
            },
    };

    orvyquant::replay(events, [&instruments](const MarketEvent &event) {
        const auto *instrument = instruments.find(event.instrument_id);
        if (instrument == nullptr) {
            throw std::logic_error("Demo event references an unknown instrument");
        }
        std::println("{:%FT%T}Z {} {} (decimal scale {})",
                     floor<seconds>(event.timestamp), instrument->symbol.view(),
                     event.price.scaled_units(),
                     instrument->price_scale.decimal_places());
    });

    using namespace orvyquant;
    constexpr CurrencyId usd{1};
    constexpr auto one_share = must_have_value(Quantity::from_scaled_units(1));
    constexpr auto request =
            must_have_value(OrderRequest::market(aapl, OrderSide::Buy, one_share));
    constexpr auto opening_cash =
            must_have_value(Money::from_scaled_units(usd, 1'000'000, 2));
    constexpr auto fee_amount =
            must_have_value(Money::from_scaled_units(usd, 100, 2));
    constexpr auto next_time = timestamp + minutes{1};
    const auto scheduled = [](const MarketTimestamp at, const Price price) {
        return must_have_value(ReplayEvent::from_payload(
                ReplayPayload{MarketEvent{
                        .timestamp = at, .price = price, .instrument_id = aapl}},
                at));
    };
    const std::array accounting_events{
            scheduled(timestamp, must_have_value(Price::from_scaled_units(24'385))),
            scheduled(next_time, must_have_value(Price::from_scaled_units(24'500))),
    };
    PortfolioLedger ledger;
    if (!ledger.open_cash_balance(opening_cash)) {
        return 2;
    }
    FlatPerOrderFeeModel fees{fee_amount, FeeCategoryId{1}};
    const auto execution_policy =
            [](const ReplayEvent &event, const WorkingOrder &order, MarketTimestamp,
               OrderAcceptanceCutoff,
               const ExecutionId execution_id) -> std::optional<Fill> {
        const auto *market = std::get_if<MarketEvent>(&event.payload());
        if (market == nullptr || market->instrument_id != aapl ||
            order.open_quantity().scaled_units() == 0) {
            return std::nullopt;
        }
        return Fill::from_execution(execution_id, order.id(), aapl,
                                    order.request().side(), market->price,
                                    order.open_quantity(), event.available_at());
    };
    const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                               const WorkingOrder &) {
        const auto notional = checked_notional(fill.price(), fill.quantity());
        if (fill.side() == OrderSide::Buy &&
            notional == std::numeric_limits<std::int64_t>::min()) {
            throw std::overflow_error("Demo cash debit exceeds int64_t");
        }
        const auto movement = fill.side() == OrderSide::Buy ? -notional : notional;
        return CashPosting{
                .amount = must_have_value(Money::from_scaled_units(usd, movement, 2)),
                .source = fill.execution_id(),
                .posting_time = fill.executed_at(),
        };
    };
    const OrderSubmissionId submission{.sequence = 1,
                                       .submitter = OrderSubmitterId{1}};
    const auto replayed = replay_with_accounting(
            accounting_events, execution_policy, cash_model, fees, ledger,
            [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                if (event.available_at() == timestamp &&
                    std::holds_alternative<MarketEvent>(event.payload())) {
                    const auto receipt = context.submit(submission, request);
                    if (!receipt) {
                        throw std::logic_error("Demo order was not accepted");
                    }
                    const auto accepted = must_have_value(receipt);
                    if (!accepted.order_id) {
                        throw std::logic_error(
                                "Demo order receipt has no accepted order ID");
                    }
                }
                if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                    const auto cash = context.cash(usd);
                    const auto position = context.position(fill->instrument_id());
                    if (!cash || !position) {
                        throw std::logic_error("Demo accounting state is unavailable");
                    }
                    std::println("Fill execution={} price_units={} quantity={} "
                                 "cash_units={} position={}",
                                 static_cast<std::uint64_t>(fill->execution_id()),
                                 fill->price().scaled_units(),
                                 fill->quantity().scaled_units(), cash->scaled_units(),
                                 position->quantity().scaled_units());
                }
            });
    return replayed ? 0 : 3;
} catch (const std::exception &error) {
    std::fputs("Demo failed: ", stderr);
    std::fputs(error.what(), stderr);
    std::fputc('\n', stderr);
    return 1;
} catch (...) {
    std::fputs("Demo failed while constructing a checked domain value\n", stderr);
    return 1;
}
