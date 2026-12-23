#include "orvyquant/domain/headers/accounting/portfolio_pnl.hpp"
#include "orvyquant/domain/headers/execution/next_bar_open.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <vector>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;

    template <typename T>
    constexpr T require_value(const std::optional<T> value) {
        assert(value);
        return *value;
    }

    constexpr auto usd = CurrencyId{1};
    constexpr auto instrument = InstrumentId{42};
    constexpr auto commission = FeeCategoryId{1};
    constexpr auto scale = require_value(PriceScale::from_decimal_places(2));
    constexpr auto terms = require_value(StockTerms::from_share_decimal_places(usd, 0));
    constexpr auto start = MarketTimestamp{10s};

    ReplayEvent opening(const MarketTimestamp at, const std::int64_t price) {
        return require_value(ReplayEvent::from_payload(
                ReplayPayload{BarOpenEvent{.starts_at = at,
                                           .price = require_value(Price::from_scaled_units(price)),
                                           .instrument_id = instrument}},
                at));
    }

    struct RecordingBarOpenPolicy {
        std::vector<Fill> *fills;

        [[nodiscard]] static constexpr bool supports_time_in_force(const OrderRequest &request) noexcept {
            return NextBarOpenPolicy::supports_time_in_force(request);
        }

        [[nodiscard]] static constexpr bool execution_attempt(
                const ReplayEvent &event, const WorkingOrder &order,
                const MarketTimestamp accepted_at, const OrderAcceptanceCutoff cutoff) noexcept {
            return NextBarOpenPolicy::execution_attempt(event, order, accepted_at, cutoff);
        }

        [[nodiscard]] std::optional<Fill> operator()(
                const ReplayEvent &event, const WorkingOrder &order,
                const MarketTimestamp accepted_at, const OrderAcceptanceCutoff cutoff,
                const ExecutionId execution) const noexcept {
            return NextBarOpenPolicy{}(event, order, accepted_at, cutoff, execution);
        }

        void on_fill_applied(const Fill &fill) const noexcept { fills->push_back(fill); }
    };

    struct RecordingFeeModel {
        struct Proposal {
            FeePosting posting;

            explicit Proposal(const FeePosting value) noexcept : posting{value} {}
            Proposal(const Proposal &) = delete;
            Proposal &operator=(const Proposal &) = delete;
            Proposal(Proposal &&) noexcept = default;
            Proposal &operator=(Proposal &&) noexcept = default;
            ~Proposal() = default;

            [[nodiscard]] std::span<const FeePosting> postings() const noexcept {
                return {&posting, 1};
            }
        };

        std::vector<FeePosting> *committed;
        Money fee;

        [[nodiscard]] Proposal prepare(const FeeModelEvent &event) const noexcept {
            return Proposal{FeePosting{.amount = fee,
                                       .posting_time = event.fill.executed_at(),
                                       .attribution = event.fill.order_id(),
                                       .category_id = commission}};
        }

        void commit(Proposal proposal) const noexcept { committed->push_back(proposal.posting); }
    };

    // These two order snapshots have identical types because they are fixed by
    // the production cash-model contract; their semantic roles are explicit.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    CashPosting cash_for_fill(const Fill &fill, const WorkingOrder &before,
                              const WorkingOrder &after) {
        static_cast<void>(before);
        static_cast<void>(after);
        const auto amount = require_value(checked_amount_for_quantity(
                fill.price().scaled_units(), fill.quantity().scaled_units(), 0,
                fill.side() == OrderSide::Buy, RoundingMode::HalfEven));
        return CashPosting{.amount = require_value(Money::from_scaled_units(usd, amount, 2)),
                           .source = fill.execution_id(),
                           .posting_time = fill.executed_at()};
    }

    CashAssetPnlReport simple_report(const CurrencyId currency, const std::int64_t realized,
                                     const std::optional<std::int64_t> unrealized,
                                     const std::optional<std::int64_t> fees,
                                     const bool missing_mark = false) {
        const auto realized_money = require_value(Money::from_scaled_units(currency, realized, 2));
        const auto unrealized_money = unrealized
                                              ? Money::from_scaled_units(currency, *unrealized, 2)
                                              : std::nullopt;
        const auto fee_money = fees ? Money::from_scaled_units(currency, *fees, 2) : std::nullopt;
        std::optional<Money> gross_total;
        std::optional<Money> net_total;
        if (unrealized_money) {
            gross_total = realized_money.checked_add(*unrealized_money);
            if (gross_total && fee_money) {
                net_total = gross_total->checked_subtract(*fee_money);
            }
        }
        std::vector<CashAssetPnlDiagnostic> diagnostics;
        if (missing_mark) {
            diagnostics.emplace_back(CashAssetPnlError::MissingMark);
        }
        return CashAssetPnlReport{.pricing_currency = currency,
                                  .gross_realized = realized_money,
                                  .gross_unrealized = unrealized_money,
                                  .gross_total = gross_total,
                                  .fee_components = {},
                                  .signed_fee_total = fee_money,
                                  .net_total = net_total,
                                  .diagnostics = std::move(diagnostics)};
    }

    bool aggregates_direct_currency_pnl_and_keeps_incomplete_components() {
        constexpr auto eur = CurrencyId{2};
        constexpr auto fx_source = InstrumentId{99};
        const auto observed = start + 5min;
        const auto freshness = require_value(MarkFreshness::from_maximum_age(std::nullopt));
        const auto rate = CurrencyRateMark{.observed_at = observed,
                                           .available_at = observed,
                                           .rate = require_value(Price::from_scaled_units(110)),
                                           .source_instrument_id = fx_source,
                                           .base_currency = eur,
                                           .quote_currency = usd,
                                           .rate_scale = scale};
        const std::array routes{CurrencyConversionRoute{
                .input_currency = eur,
                .base_currency = eur,
                .quote_currency = usd,
                .orientation = CurrencyRateOrientation::Direct,
                .source_instrument_id = fx_source,
                .rate = rate,
                .freshness = freshness}};
        const ConfiguredCurrencyConverter converter{usd, scale, routes, observed};
        const auto dollar_report = simple_report(usd, 1'000, 200, 100);
        const auto euro_report = simple_report(eur, 2'000, 1'000, 500);
        const auto incomplete_report = simple_report(usd, 100, std::nullopt, 20, true);
        const std::array complete_contributions{
                PortfolioPnlContribution{.instrument_id = InstrumentId{1},
                                         .report = std::cref(dollar_report)},
                PortfolioPnlContribution{.instrument_id = InstrumentId{2},
                                         .report = std::cref(euro_report)},
        };
        const auto complete = calculate_portfolio_pnl(complete_contributions, converter);
        const std::array partial_contributions{
                complete_contributions.at(0),
                complete_contributions.at(1),
                PortfolioPnlContribution{.instrument_id = InstrumentId{3},
                                         .report = std::cref(incomplete_report)},
        };
        const auto partial = calculate_portfolio_pnl(partial_contributions, converter);
        if (!complete.complete() || !complete.gross_realized || !complete.gross_unrealized ||
            !complete.signed_fees || !complete.gross_total || !complete.net_total || partial.complete() ||
            !partial.gross_realized || !partial.signed_fees || partial.gross_unrealized ||
            partial.gross_total || partial.net_total || partial.diagnostics.size() != 1U) {
            return false;
        }
        return complete.gross_realized.value().scaled_units() == 3'200 &&
               complete.gross_unrealized.value().scaled_units() == 1'300 &&
               complete.signed_fees.value().scaled_units() == 650 &&
               complete.gross_total.value().scaled_units() == 4'500 &&
               complete.net_total.value().scaled_units() == 3'850 &&
               partial.gross_realized.value().scaled_units() == 3'300 &&
               partial.signed_fees.value().scaled_units() == 670;
    }

    bool replays_and_reports_fifo_pnl_without_mark_lookahead() {
        const auto first_fill_at = start + 1min;
        const auto second_fill_at = start + 2min;
        const auto third_fill_at = start + 3min;
        const auto mark_at = start + 4min;
        const auto interval = require_value(BarInterval::from_bounds(third_fill_at, mark_at));
        const auto close = require_value(Price::from_scaled_units(11'500));
        const auto bar = require_value(BarEvent::from_observation(
                instrument, interval, mark_at,
                OhlcBar{.open = close,
                        .high = require_value(Price::from_scaled_units(12'000)),
                        .low = close,
                        .close = close,
                        .volume = std::nullopt}));
        const std::array events{
                opening(start, 10'000),
                opening(first_fill_at, 10'000),
                opening(second_fill_at, 11'000),
                opening(third_fill_at, 12'000),
                require_value(ReplayEvent::from_payload(ReplayPayload{bar}, mark_at)),
        };
        const auto two = require_value(Quantity::from_scaled_units(2));
        const auto three = require_value(Quantity::from_scaled_units(3));
        const auto four = require_value(Quantity::from_scaled_units(4));
        const auto first_request = require_value(OrderRequest::market(instrument, OrderSide::Buy, two));
        const auto second_request = require_value(OrderRequest::market(instrument, OrderSide::Buy, three));
        const auto third_request = require_value(OrderRequest::market(instrument, OrderSide::Sell, four));
        const auto opening_cash = require_value(Money::from_scaled_units(usd, 1'000'000, 2));
        const auto fee = require_value(Money::from_scaled_units(usd, 100, 2));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }

        std::vector<Fill> fills;
        fills.reserve(3);
        std::vector<FeePosting> fees;
        fees.reserve(3);
        RecordingBarOpenPolicy execution{&fills};
        RecordingFeeModel fee_model{.committed = &fees, .fee = fee};
        const std::array keys{
                OrderSubmissionId{.sequence = 1, .submitter = OrderSubmitterId{1}},
                OrderSubmissionId{.sequence = 2, .submitter = OrderSubmitterId{1}},
                OrderSubmissionId{.sequence = 3, .submitter = OrderSubmitterId{1}},
        };
        const std::array requests{first_request, second_request, third_request};
        bool submissions_accepted = true;
        std::optional<ValuationMark> latest_mark;
        const auto mark_freshness = require_value(MarkFreshness::from_maximum_age(std::nullopt));
        const DefaultMarkPolicy mark_policy{ValuationMarkSource::CompletedBarClose, mark_freshness};
        bool no_mark_before_delivery = false;
        const auto replayed = replay_with_accounting(
                events, execution, cash_for_fill, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == start) {
                        submissions_accepted = submissions_accepted &&
                                               context.submit(keys.at(0), requests.at(0)).has_value();
                    } else if (event.available_at() == first_fill_at) {
                        submissions_accepted = submissions_accepted &&
                                               context.submit(keys.at(1), requests.at(1)).has_value();
                    } else if (event.available_at() == second_fill_at) {
                        submissions_accepted = submissions_accepted &&
                                               context.submit(keys.at(2), requests.at(2)).has_value();
                    } else if (event.available_at() == third_fill_at) {
                        const auto selected = mark_policy.select(event, scale, event.available_at());
                        no_mark_before_delivery = selected && !selected.value();
                    } else if (event.available_at() == mark_at) {
                        const auto selected = mark_policy.select(event, scale, event.available_at());
                        if (selected) {
                            latest_mark = selected.value();
                        }
                    }
                });
        if (!replayed || !submissions_accepted || !no_mark_before_delivery || !latest_mark ||
            fills.size() != 3 || fees.size() != 3) {
            return false;
        }

        std::vector<CostBasisInput> basis_inputs;
        basis_inputs.reserve(fills.size());
        for (const auto &fill : fills) {
            basis_inputs.push_back(CostBasisInput{.fill = fill,
                                                  .pricing_currency = usd,
                                                  .price_scale = scale,
                                                  .quantity_decimal_places = 0});
        }
        const CashAssetFifoPnlModel pnl_model{RoundingMode::HalfEven};
        const auto final_pnl = pnl_model.calculate(CashAssetPnlInput{
                .instrument_id = instrument,
                .terms = terms,
                .output_scale = scale,
                .as_of = mark_at,
                .mark_freshness = mark_freshness,
                .fills = basis_inputs,
                .fee_postings = fees,
                .mark = latest_mark});
        const auto early_pnl = pnl_model.calculate(CashAssetPnlInput{
                .instrument_id = instrument,
                .terms = terms,
                .output_scale = scale,
                .as_of = third_fill_at,
                .mark_freshness = mark_freshness,
                .fills = basis_inputs,
                .fee_postings = fees,
                .mark = std::nullopt});
        if (!final_pnl || !early_pnl) {
            return false;
        }
        const std::array contribution{PortfolioPnlContribution{
                .instrument_id = instrument, .report = std::cref(final_pnl.value())}};
        const ConfiguredCurrencyConverter converter{usd, scale, {}, mark_at};
        const auto portfolio_pnl = calculate_portfolio_pnl(contribution, converter);
        const auto position = ledger.position(instrument);
        const auto cash = ledger.cash(usd);
        if (!portfolio_pnl.complete() || !portfolio_pnl.net_total || !position || !cash ||
            portfolio_pnl.net_total.value().scaled_units() != 6'200 ||
            early_pnl.value().gross_realized.scaled_units() != 6'000 ||
            !early_pnl.value().signed_fee_total || early_pnl.value().net_total ||
            position->quantity().scaled_units() != 1 || cash->scaled_units() != 994'700) {
            return false;
        }
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): checked in the prior condition.
        if (early_pnl.value().signed_fee_total.value().scaled_units() != 300) {
            return false;
        }
        const auto position_value = CashAssetValuationModel::value(*position, terms, scale, *latest_mark);
        if (!position_value) {
            return false;
        }
        const std::array cash_values{*cash};
        const std::array position_values{PositionEquityContribution{
                .instrument_id = instrument, .value = position_value.value()}};
        const auto equity = calculate_portfolio_equity(cash_values, position_values, converter);
        if (!equity.total) {
            return false;
        }
        const auto opening_equity_change = equity.total->checked_subtract(opening_cash);
        return equity.total->scaled_units() == 1'006'200 && opening_equity_change &&
               opening_equity_change->scaled_units() == portfolio_pnl.net_total.value().scaled_units();
    }

} // namespace

int main() noexcept try {
    if (!replays_and_reports_fifo_pnl_without_mark_lookahead()) {
        std::fputs("Replay FIFO P&L or mark availability check failed\n", stderr);
        return 1;
    }
    if (!aggregates_direct_currency_pnl_and_keeps_incomplete_components()) {
        std::fputs("Portfolio P&L currency aggregation check failed\n", stderr);
        return 1;
    }
} catch (...) {
    std::fputs("Unexpected exception in replay portfolio P&L verification\n", stderr);
    return 1;
}
