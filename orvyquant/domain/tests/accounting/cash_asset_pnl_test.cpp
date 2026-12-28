#include "orvyquant/domain/headers/accounting/cash_asset_pnl.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <variant>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;

    template <typename Value>
    constexpr Value require_value(const std::optional<Value> value) {
        assert(value);
        return *value;
    }

    constexpr auto usd = CurrencyId{1};
    constexpr auto stock = InstrumentId{7};
    constexpr auto price_scale = require_value(PriceScale::from_decimal_places(2));
    constexpr auto stock_terms = require_value(StockTerms::from_share_decimal_places(usd, 0));
    constexpr auto at_open = MarketTimestamp{};

    CostBasisInput fill_input(const std::uint64_t execution, const OrderSide side,
                              const std::int64_t price, const std::uint64_t quantity,
                              const MarketTimestamp at, const PriceScale scale = price_scale) {
        const auto fill = require_value(Fill::from_execution(
                ExecutionId{execution}, OrderId{execution}, stock, side,
                require_value(Price::from_scaled_units(price)),
                require_value(Quantity::from_scaled_units(quantity)), at));
        return CostBasisInput{.fill = fill, .pricing_currency = usd, .price_scale = scale, .quantity_decimal_places = 0};
    }

    FeePosting fee(const std::uint64_t order, const std::int64_t amount, const MarketTimestamp at) {
        return FeePosting{.amount = require_value(Money::from_scaled_units(usd, amount, 2)),
                          .posting_time = at,
                          .attribution = OrderId{order},
                          .category_id = FeeCategoryId{1}};
    }

    ValuationMark mark(const std::int64_t price, const MarketTimestamp observed,
                       const MarketTimestamp available, const PriceScale scale = price_scale) {
        return ValuationMark{.observed_at = observed,
                             .available_at = available,
                             .value = require_value(Price::from_scaled_units(price)),
                             .instrument_id = stock,
                             .price_scale = scale,
                             .source = ValuationMarkSource::CompletedBarClose};
    }

    CashAssetPnlInput report_input(const std::span<const CostBasisInput> fills,
                                   const std::span<const FeePosting> fees,
                                   const MarketTimestamp as_of,
                                   const std::optional<ValuationMark> selected_mark,
                                   const PriceScale output_scale = price_scale) {
        return CashAssetPnlInput{.instrument_id = stock,
                                 .terms = stock_terms,
                                 .output_scale = output_scale,
                                 .as_of = as_of,
                                 .mark_freshness = require_value(MarkFreshness::from_maximum_age(std::nullopt)),
                                 .fills = fills,
                                 .fee_postings = fees,
                                 .mark = selected_mark};
    }

    /** @brief Checks the specification's FIFO gross and fee-adjusted P&L example. */
    bool reports_fifo_example_components() {
        const std::array fills{
                fill_input(1, OrderSide::Buy, 10'000, 2, at_open),
                fill_input(2, OrderSide::Buy, 11'000, 3, at_open + 1ns),
                fill_input(3, OrderSide::Sell, 12'000, 4, at_open + 2ns),
        };
        const std::array fees{
                fee(1, 100, at_open),
                fee(2, 100, at_open + 1ns),
                fee(3, 100, at_open + 2ns),
        };
        const auto input = report_input(fills, fees, at_open + 3ns,
                                        mark(11'500, at_open + 3ns, at_open + 3ns));
        const auto result = CashAssetFifoPnlModel{RoundingMode::HalfEven}.calculate(input);
        if (!result) {
            return false;
        }
        const auto &report = result.value();
        return report.complete() && report.gross_realized.scaled_units() == 6'000 &&
               report.realized_slices.size() == 2 &&
               report.realized_slices.at(0).opening_execution_id == ExecutionId{1} &&
               report.realized_slices.at(0).closing_execution_id == ExecutionId{3} &&
               report.realized_slices.at(0).quantity.scaled_units() == 2 &&
               report.realized_slices.at(0).gross_realized.scaled_units() == 4'000 &&
               report.realized_slices.at(1).opening_execution_id == ExecutionId{2} &&
               report.realized_slices.at(1).closing_execution_id == ExecutionId{3} &&
               report.realized_slices.at(1).quantity.scaled_units() == 2 &&
               report.realized_slices.at(1).gross_realized.scaled_units() == 2'000 &&
               report.gross_unrealized && report.gross_unrealized->scaled_units() == 500 &&
               report.gross_total && report.gross_total->scaled_units() == 6'500 &&
               report.signed_fee_total && report.signed_fee_total->scaled_units() == 300 &&
               report.net_total && report.net_total->scaled_units() == 6'200 &&
               report.fee_components.size() == fees.size();
    }

    /** @brief Retains realized P&L and fees when an open position lacks a mark. */
    bool preserves_known_components_without_mark() {
        const std::array fills{fill_input(10, OrderSide::Buy, 10'000, 1, at_open)};
        const std::array fees{fee(10, 100, at_open), fee(10, -25, at_open + 10ns)};
        const auto input = report_input(fills, fees, at_open + 5ns, std::nullopt);
        const auto result = CashAssetFifoPnlModel{RoundingMode::HalfEven}.calculate(input);
        if (!result) {
            return false;
        }
        const auto &report = result.value();
        return !report.complete() && report.gross_realized.scaled_units() == 0 &&
               !report.gross_unrealized && !report.gross_total && report.signed_fee_total &&
               report.signed_fee_total->scaled_units() == 100 && report.fee_components.size() == 1 &&
               report.diagnostics.size() == 1 &&
               std::get_if<CashAssetPnlError>(&report.diagnostics.front()) != nullptr &&
               *std::get_if<CashAssetPnlError>(&report.diagnostics.front()) == CashAssetPnlError::MissingMark &&
               !report.net_total;
    }

    /** @brief Rejects stale marks without discarding known realized and fee values. */
    bool diagnoses_stale_mark() {
        const std::array fills{fill_input(20, OrderSide::Buy, 10'000, 1, at_open)};
        const std::array fees{fee(20, 50, at_open)};
        auto input = report_input(fills, fees, at_open + 10ns,
                                  mark(10'500, at_open, at_open));
        input.mark_freshness = require_value(MarkFreshness::from_maximum_age(5ns));
        const auto result = CashAssetFifoPnlModel{RoundingMode::HalfEven}.calculate(input);
        return result && !result.value().complete() && !result.value().gross_unrealized &&
               result.value().gross_realized.scaled_units() == 0 && result.value().signed_fee_total &&
               result.value().signed_fee_total->scaled_units() == 50 &&
               result.value().diagnostics.size() == 1 &&
               std::get_if<ValuationError>(&result.value().diagnostics.front()) != nullptr &&
               *std::get_if<ValuationError>(&result.value().diagnostics.front()) == ValuationError::StaleMark;
    }

    /** @brief Counts a negative fee as a rebate and excludes a future fee posting. */
    bool rebates_increase_net_and_future_fees_are_excluded() {
        const std::array fills{
                fill_input(30, OrderSide::Buy, 10'000, 1, at_open),
                fill_input(31, OrderSide::Sell, 11'000, 1, at_open + 1ns),
                fill_input(32, OrderSide::Buy, 9'000, 1, at_open + 5ns),
        };
        const std::array fees{fee(30, -50, at_open), fee(31, 200, at_open + 5ns)};
        const auto input = report_input(fills, fees, at_open + 2ns, std::nullopt);
        const auto result = CashAssetFifoPnlModel{RoundingMode::HalfEven}.calculate(input);
        return result && result.value().complete() && result.value().gross_realized.scaled_units() == 1'000 &&
               result.value().gross_unrealized && result.value().gross_unrealized->scaled_units() == 0 &&
               result.value().signed_fee_total && result.value().signed_fee_total->scaled_units() == -50 &&
               result.value().net_total && result.value().net_total->scaled_units() == 1'050 &&
               result.value().fee_components.size() == 1;
    }

    /** @brief Computes realized and unrealized gains for a short cash-asset position. */
    bool reports_short_position_pnl() {
        const std::array fills{
                fill_input(40, OrderSide::Sell, 12'000, 2, at_open),
                fill_input(41, OrderSide::Buy, 11'000, 1, at_open + 1ns),
        };
        const auto input = report_input(fills, {}, at_open + 2ns,
                                        mark(11'500, at_open + 2ns, at_open + 2ns));
        const auto result = CashAssetFifoPnlModel{RoundingMode::HalfEven}.calculate(input);
        return result && result.value().complete() && result.value().gross_realized.scaled_units() == 1'000 &&
               result.value().realized_slices.size() == 1 &&
               result.value().realized_slices.at(0).position_side == PositionSide::Short &&
               result.value().realized_slices.at(0).opening_execution_id == ExecutionId{40} &&
               result.value().realized_slices.at(0).closing_execution_id == ExecutionId{41} &&
               result.value().realized_slices.at(0).quantity.scaled_units() == 1 &&
               result.value().realized_slices.at(0).gross_realized.scaled_units() == 1'000 &&
               result.value().gross_unrealized && result.value().gross_unrealized->scaled_units() == 500 &&
               result.value().gross_total && result.value().gross_total->scaled_units() == 1'500 &&
               result.value().signed_fee_total && result.value().signed_fee_total->scaled_units() == 0 &&
               result.value().net_total && result.value().net_total->scaled_units() == 1'500;
    }

    /** @brief Closes only the old side of a reversal and records no synthetic opening outcome. */
    bool records_realization_for_reversal_without_closing_reversed_exposure() {
        const std::array fills{
                fill_input(70, OrderSide::Buy, 10'000, 2, at_open),
                fill_input(71, OrderSide::Sell, 11'000, 3, at_open + 1ns),
        };
        const auto input = report_input(
                fills, {}, at_open + 2ns, mark(11'000, at_open + 2ns, at_open + 2ns));
        const auto result = CashAssetFifoPnlModel{RoundingMode::HalfEven}.calculate(input);
        if (!result || !result.value().complete() || result.value().realized_slices.size() != 1) {
            return false;
        }
        const auto &slice = result.value().realized_slices.at(0);
        return result.value().gross_realized.scaled_units() == 2'000 &&
               result.value().gross_unrealized && result.value().gross_unrealized->scaled_units() == 0 &&
               slice.opening_execution_id == ExecutionId{70} &&
               slice.closing_execution_id == ExecutionId{71} &&
               slice.position_side == PositionSide::Long &&
               slice.quantity.scaled_units() == 2 &&
               slice.quantity_decimal_places == 0 &&
               slice.opened_at == at_open && slice.closed_at == at_open + 1ns &&
               slice.gross_realized.scaled_units() == 2'000;
    }

    /** @brief Keeps gross components when a fee still needs explicit currency conversion. */
    bool preserves_gross_when_fee_currency_is_unavailable() {
        const std::array fills{
                fill_input(50, OrderSide::Buy, 10'000, 1, at_open),
                fill_input(51, OrderSide::Sell, 11'000, 1, at_open + 1ns),
        };
        const std::array fees{
                FeePosting{.amount = require_value(Money::from_scaled_units(CurrencyId{2}, 100, 2)),
                           .posting_time = at_open + 1ns,
                           .attribution = OrderId{51},
                           .category_id = FeeCategoryId{1}},
        };
        const auto input = report_input(fills, fees, at_open + 2ns, std::nullopt);
        const auto result = CashAssetFifoPnlModel{RoundingMode::HalfEven}.calculate(input);
        return result && !result.value().complete() && result.value().gross_realized.scaled_units() == 1'000 &&
               result.value().gross_unrealized && result.value().gross_unrealized->scaled_units() == 0 &&
               result.value().gross_total && result.value().gross_total->scaled_units() == 1'000 &&
               !result.value().signed_fee_total && !result.value().net_total &&
               result.value().fee_components.size() == 1 && result.value().diagnostics.size() == 1 &&
               std::get_if<CashAssetPnlError>(&result.value().diagnostics.front()) != nullptr &&
               *std::get_if<CashAssetPnlError>(&result.value().diagnostics.front()) ==
                       CashAssetPnlError::FeeCurrencyMismatch;
    }

    /** @brief Subtracts prices before rounding a coarse-scale realized and unrealized amount. */
    bool rounds_price_difference_after_subtraction() {
        const auto coarse_scale = require_value(PriceScale::from_decimal_places(0));
        const auto fine_scale = require_value(PriceScale::from_decimal_places(1));
        const std::array fills{
                fill_input(60, OrderSide::Buy, 14, 2, at_open, fine_scale),
                fill_input(61, OrderSide::Sell, 16, 1, at_open + 1ns, fine_scale),
        };
        const auto input = report_input(
                fills, {}, at_open + 2ns, mark(16, at_open + 2ns, at_open + 2ns, fine_scale), coarse_scale);
        const auto result = CashAssetFifoPnlModel{RoundingMode::HalfEven}.calculate(input);
        const auto precise_scale = require_value(PriceScale::from_decimal_places(2));
        const auto precise_input = report_input(
                fills, {}, at_open + 2ns, mark(16, at_open + 2ns, at_open + 2ns, fine_scale), precise_scale);
        const auto precise_result = CashAssetFifoPnlModel{RoundingMode::HalfEven}.calculate(precise_input);
        return result && result.value().complete() && result.value().gross_realized.scaled_units() == 0 &&
               result.value().gross_unrealized && result.value().gross_unrealized->scaled_units() == 0 &&
               result.value().gross_total && result.value().gross_total->scaled_units() == 0 && precise_result &&
               precise_result.value().complete() && precise_result.value().gross_realized.scaled_units() == 20 &&
               precise_result.value().gross_unrealized &&
               precise_result.value().gross_unrealized->scaled_units() == 20 &&
               precise_result.value().gross_total && precise_result.value().gross_total->scaled_units() == 40;
    }

    static_assert(CashAssetPnlPolicy<CashAssetFifoPnlModel>);

} // namespace

int main() noexcept try {
    if (!reports_fifo_example_components() || !preserves_known_components_without_mark() ||
        !diagnoses_stale_mark() || !rebates_increase_net_and_future_fees_are_excluded() ||
        !reports_short_position_pnl() ||
        !records_realization_for_reversal_without_closing_reversed_exposure() ||
        !preserves_gross_when_fee_currency_is_unavailable() ||
        !rounds_price_difference_after_subtraction()) {
        std::fputs("Cash-asset P&L report violated its contract\n", stderr);
        return 1;
    }
} catch (...) {
    std::fputs("Unexpected exception in cash-asset P&L verification\n", stderr);
    return 1;
}
