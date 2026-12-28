#ifndef ORVYQUANT_DOMAIN_CASH_ASSET_PNL_HPP
#define ORVYQUANT_DOMAIN_CASH_ASSET_PNL_HPP

#include "orvyquant/domain/headers/accounting/cost_basis.hpp"
#include "orvyquant/domain/headers/accounting/valuation.hpp"
#include "orvyquant/domain/headers/common/checked_arithmetic.hpp"

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// A fill history and eligible valuation inputs for one cash asset.
    struct CashAssetPnlInput {
        InstrumentId instrument_id;               ///< Asset whose fills and mark are reported.
        StockTerms terms;                         ///< Pricing currency and share quantity convention.
        PriceScale output_scale;                  ///< Explicit scale for gross P&L and fee totals.
        MarketTimestamp as_of;                    ///< Snapshot time; later fills and fees are ignored.
        MarkFreshness mark_freshness;             ///< Availability and age rule applied to the mark.
        std::span<const CostBasisInput> fills;    ///< Committed fills in delivery order for this asset.
        std::span<const FeePosting> fee_postings; ///< Fees attributed to this asset's report scope.
        std::optional<ValuationMark> mark;        ///< Selected mark; required only while exposure remains.
    };

    /// Recoverable issues that make a cash-asset P&L report incomplete.
    enum class CashAssetPnlError : std::uint8_t {
        MissingMark,           ///< Open exposure has no selected valuation mark.
        InstrumentMismatch,    ///< A fill or mark belongs to another instrument.
        InvalidFillPrice,      ///< The cash-asset fill has a nonpositive execution price.
        FillCurrencyMismatch,  ///< A fill's pricing currency differs from stock terms.
        OutOfOrderFills,       ///< Committed fills are not in nondecreasing execution-time order.
        InvalidMarkScale,      ///< A mark cannot be represented at the configured output scale.
        FeeCurrencyMismatch,   ///< A fee was not converted into the asset's pricing currency.
        FeeScaleMismatch,      ///< A fee does not use the configured P&L output scale.
        InvalidCostBasisInput, ///< A fill cannot be applied to the configured FIFO book.
        AmountOutOfRange,      ///< A checked P&L component or aggregate is not representable.
        InvalidRoundingMode,   ///< The configured monetary rounding mode is invalid.
    };

    /// Diagnostics retained with known P&L components when the report is incomplete.
    using CashAssetPnlDiagnostic = std::variant<CashAssetPnlError, ValuationError>;

    /// One FIFO lot portion closed by a committed cash-asset execution.
    struct CashAssetRealizedSlice {
        Money gross_realized;                 ///< Signed gross P&L for this exact matched portion.
        ExecutionId opening_execution_id;     ///< Execution that opened the matched lot.
        ExecutionId closing_execution_id;     ///< Execution that closed this portion of the lot.
        Quantity quantity;                    ///< Matched units in `quantity_decimal_places`.
        MarketTimestamp opened_at;            ///< Opening execution time of the matched lot.
        MarketTimestamp closed_at;            ///< Closing execution time.
        PositionSide position_side;           ///< Direction of the exposure being closed.
        std::uint8_t quantity_decimal_places; ///< Explicit scale for `quantity`.
    };

    static_assert(std::is_trivially_copyable_v<CashAssetRealizedSlice>);
    static_assert(sizeof(CashAssetRealizedSlice) <= 64);

    /// Gross cash-asset P&L, signed fees, and completeness for one snapshot.
    struct CashAssetPnlReport {
        CurrencyId pricing_currency;                         ///< Currency used for every reported monetary component.
        Money gross_realized;                                ///< Known realized P&L through the snapshot time.
        std::optional<Money> gross_unrealized;               ///< Empty when open exposure cannot be marked.
        std::optional<Money> gross_total;                    ///< Realized plus unrealized, only when both are known.
        std::vector<FeePosting> fee_components;              ///< In-scope postings effective by `as_of`, kept signed.
        std::optional<Money> signed_fee_total;               ///< Positive charges and negative rebates in P&L units.
        std::optional<Money> net_total;                      ///< Gross total minus signed fees when complete.
        std::vector<CashAssetPnlDiagnostic> diagnostics;     ///< Incompleteness reasons; component values remain available.
        std::vector<CashAssetRealizedSlice> realized_slices; ///< Exact FIFO allocations for closed lot portions.

        /// Returns whether all required components were computed successfully.
        [[nodiscard]] bool complete() const noexcept {
            return net_total.has_value() && diagnostics.empty();
        }
    };

    /// Built-in single-currency FIFO report model for simple cash assets.
    class CashAssetFifoPnlModel {
    public:
        /// Selects the explicit rounding mode used for fractional cash amounts.
        explicit constexpr CashAssetFifoPnlModel(const RoundingMode rounding) noexcept
            : rounding_{rounding} {}

        /**
         * @brief Calculates realized, unrealized, and net P&L without mutating inputs.
         * @param input Committed fill history, relevant fees, and a point-in-time mark.
         * @return Known components and diagnostics; missing marks leave net P&L unset.
         * @throws std::bad_alloc If temporary FIFO state or report components cannot be allocated.
         *
         * Fees supplied to this per-asset model must already be converted to the
         * asset pricing currency at their posting time. Future-effective fees are
         * excluded. Fill order at equal timestamps is preserved as supplied.
         */
        [[nodiscard]] Result<CashAssetPnlReport, CashAssetPnlError> calculate(
                const CashAssetPnlInput &input) const {
            using Outcome = Result<CashAssetPnlReport, CashAssetPnlError>;
            if (!valid_rounding(rounding_)) {
                return Outcome::failure(CashAssetPnlError::InvalidRoundingMode);
            }
            auto realized = zero_money(input.terms.pricing_currency_id(), input.output_scale);
            if (!realized) {
                return Outcome::failure(CashAssetPnlError::AmountOutOfRange);
            }
            CashAssetPnlReport report{.pricing_currency = input.terms.pricing_currency_id(),
                                      .gross_realized = *realized,
                                      .gross_unrealized = std::nullopt,
                                      .gross_total = std::nullopt,
                                      .fee_components = {},
                                      .signed_fee_total = std::nullopt,
                                      .net_total = std::nullopt,
                                      .diagnostics = {},
                                      .realized_slices = {}};
            FifoCostBasisBook basis;
            std::optional<MarketTimestamp> previous_fill_time;
            for (const auto &fill_input : input.fills) {
                const auto &fill = fill_input.fill;
                if (previous_fill_time && fill.executed_at() < *previous_fill_time) {
                    return Outcome::failure(CashAssetPnlError::OutOfOrderFills);
                }
                previous_fill_time = fill.executed_at();
                if (fill.executed_at() > input.as_of) {
                    continue;
                }
                if (fill.instrument_id() != input.instrument_id) {
                    return Outcome::failure(CashAssetPnlError::InstrumentMismatch);
                }
                if (fill.price().scaled_units() <= 0) {
                    return Outcome::failure(CashAssetPnlError::InvalidFillPrice);
                }
                if (fill_input.pricing_currency != input.terms.pricing_currency_id()) {
                    return Outcome::failure(CashAssetPnlError::FillCurrencyMismatch);
                }
                auto matches = realized_for_fill(basis.lots(input.instrument_id), fill_input,
                                                 input.output_scale, rounding_);
                if (!matches) {
                    return Outcome::failure(matches.error());
                }
                for (auto &slice : matches.value()) {
                    const auto updated_realized = report.gross_realized.checked_add(slice.gross_realized);
                    if (!updated_realized) {
                        return Outcome::failure(CashAssetPnlError::AmountOutOfRange);
                    }
                    report.gross_realized = *updated_realized;
                    report.realized_slices.push_back(slice);
                }
                auto proposal = basis.prepare(fill_input);
                if (!proposal) {
                    return Outcome::failure(CashAssetPnlError::InvalidCostBasisInput);
                }
                if (!basis.commit(std::move(proposal).value())) {
                    return Outcome::failure(CashAssetPnlError::InvalidCostBasisInput);
                }
            }

            const auto zero_fees = zero_money(input.terms.pricing_currency_id(), input.output_scale);
            if (!zero_fees) {
                return Outcome::failure(CashAssetPnlError::AmountOutOfRange);
            }
            auto fee_total = *zero_fees;
            bool fees_compatible = true;
            for (const auto &fee : input.fee_postings) {
                if (fee.posting_time > input.as_of) {
                    continue;
                }
                report.fee_components.push_back(fee);
                if (fee.amount.currency_id() != input.terms.pricing_currency_id()) {
                    report.diagnostics.emplace_back(CashAssetPnlError::FeeCurrencyMismatch);
                    fees_compatible = false;
                    continue;
                }
                if (fee.amount.decimal_places() != input.output_scale.decimal_places()) {
                    report.diagnostics.emplace_back(CashAssetPnlError::FeeScaleMismatch);
                    fees_compatible = false;
                    continue;
                }
                const auto next_fee_total = fee_total.checked_add(fee.amount);
                if (!next_fee_total) {
                    report.diagnostics.emplace_back(CashAssetPnlError::AmountOutOfRange);
                    fees_compatible = false;
                    continue;
                }
                fee_total = *next_fee_total;
            }
            if (fees_compatible) {
                report.signed_fee_total = fee_total;
            }

            const auto lots = basis.lots(input.instrument_id);
            if (lots.empty()) {
                report.gross_unrealized = *zero_fees;
            } else if (!input.mark) {
                report.diagnostics.emplace_back(CashAssetPnlError::MissingMark);
            } else {
                append_unrealized(report, lots, input, rounding_);
            }
            if (report.gross_unrealized) {
                report.gross_total = report.gross_realized.checked_add(*report.gross_unrealized);
                if (!report.gross_total) {
                    report.diagnostics.emplace_back(CashAssetPnlError::AmountOutOfRange);
                }
            }
            if (report.gross_total && report.signed_fee_total && report.diagnostics.empty()) {
                report.net_total = report.gross_total->checked_subtract(*report.signed_fee_total);
                if (!report.net_total) {
                    report.diagnostics.emplace_back(CashAssetPnlError::AmountOutOfRange);
                }
            }
            return Outcome::success(std::move(report));
        }

    private:
        [[nodiscard]] static constexpr bool valid_rounding(const RoundingMode rounding) noexcept {
            return rounding == RoundingMode::TowardZero || rounding == RoundingMode::AwayFromZero ||
                   rounding == RoundingMode::HalfUp || rounding == RoundingMode::HalfEven;
        }

        [[nodiscard]] static constexpr std::optional<Money> zero_money(
                const CurrencyId currency, const PriceScale scale) noexcept {
            return Money::from_scaled_units(currency, 0, scale.decimal_places());
        }

        [[nodiscard]] static constexpr std::optional<PositionSide> side_for(const OrderSide side) noexcept {
            switch (side) {
            case OrderSide::Buy:
                return PositionSide::Long;
            case OrderSide::Sell:
                return PositionSide::Short;
            }
            return std::nullopt;
        }

        [[nodiscard]] static constexpr std::optional<std::uint64_t> quantity_at_scale(
                const Quantity quantity, const std::uint8_t from, const std::uint8_t to) noexcept {
            if (from > to) {
                return std::nullopt;
            }
            auto units = quantity.scaled_units();
            for (auto place = from; place < to; ++place) {
                if (units > std::numeric_limits<std::uint64_t>::max() / 10) {
                    return std::nullopt;
                }
                units *= 10;
            }
            return units;
        }

        [[nodiscard]] static constexpr std::optional<std::int64_t> exact_price_units_at_scale(
                const Price price, const PriceScale from, const PriceScale common) noexcept {
            auto factor = std::uint64_t{1};
            for (int place = from.decimal_places(); place < common.decimal_places(); ++place) {
                if (factor > std::numeric_limits<std::uint64_t>::max() / 10) {
                    return std::nullopt;
                }
                factor *= 10;
            }
            return checked_amount_for_ratio(price.scaled_units(), factor, 1, false,
                                            RoundingMode::TowardZero);
        }

        [[nodiscard]] static constexpr std::optional<std::uint64_t> power_of_ten(
                const int exponent) noexcept {
            auto factor = std::uint64_t{1};
            for (int place = 0; place < exponent; ++place) {
                if (factor > std::numeric_limits<std::uint64_t>::max() / 10) {
                    return std::nullopt;
                }
                factor *= 10;
            }
            return factor;
        }

        [[nodiscard]] static Result<Money, CashAssetPnlError> price_difference_amount(
                const CostBasisLot &lot, const Price exit_price, const PriceScale exit_scale,
                const CurrencyId currency, const Quantity matched,
                const std::uint8_t matched_scale, const PriceScale output_scale,
                const RoundingMode rounding) {
            using Outcome = Result<Money, CashAssetPnlError>;
            if (lot.pricing_currency != currency) {
                return Outcome::failure(CashAssetPnlError::FillCurrencyMismatch);
            }
            const auto common_scale = PriceScale::from_decimal_places(
                    std::max(lot.price_scale.decimal_places(), exit_scale.decimal_places()));
            if (!common_scale) {
                return Outcome::failure(CashAssetPnlError::AmountOutOfRange);
            }
            const auto entry_units = exact_price_units_at_scale(lot.entry_price, lot.price_scale, *common_scale);
            const auto exit_units = exact_price_units_at_scale(exit_price, exit_scale, *common_scale);
            if (!entry_units || !exit_units) {
                return Outcome::failure(CashAssetPnlError::AmountOutOfRange);
            }
            auto difference_units = lot.side == PositionSide::Long ? *exit_units - *entry_units
                                                                   : *entry_units - *exit_units;
            if (difference_units == 0) {
                const auto zero = zero_money(currency, output_scale);
                return zero ? Outcome::success(*zero) : Outcome::failure(CashAssetPnlError::AmountOutOfRange);
            }

            const auto exponent = common_scale->decimal_places() + matched_scale - output_scale.decimal_places();
            std::optional<std::int64_t> amount;
            if (exponent >= 0) {
                auto reduced_exponent = exponent;
                auto quantity_units = matched.scaled_units();
                while (reduced_exponent > 19 && difference_units % 10 == 0) {
                    difference_units /= 10;
                    --reduced_exponent;
                }
                while (reduced_exponent > 19 && quantity_units % 10 == 0) {
                    quantity_units /= 10;
                    --reduced_exponent;
                }
                const auto divisor = power_of_ten(reduced_exponent);
                amount = divisor ? checked_amount_for_ratio(difference_units, quantity_units, *divisor,
                                                            false, rounding)
                                 : std::nullopt;
            } else {
                const auto factor = power_of_ten(-exponent);
                const auto scaled_difference = factor
                                                       ? checked_amount_for_ratio(difference_units, *factor, 1,
                                                                                  false, RoundingMode::TowardZero)
                                                       : std::nullopt;
                amount = scaled_difference
                                 ? checked_amount_for_ratio(*scaled_difference, matched.scaled_units(), 1,
                                                            false, rounding)
                                 : std::nullopt;
            }
            if (!amount) {
                return Outcome::failure(CashAssetPnlError::AmountOutOfRange);
            }
            const auto result = Money::from_scaled_units(currency, *amount, output_scale.decimal_places());
            return result ? Outcome::success(*result) : Outcome::failure(CashAssetPnlError::AmountOutOfRange);
        }

        [[nodiscard]] static Result<std::vector<CashAssetRealizedSlice>, CashAssetPnlError> realized_for_fill(
                const std::span<const CostBasisLot> lots, const CostBasisInput &fill,
                const PriceScale output_scale, const RoundingMode rounding) {
            using Outcome = Result<std::vector<CashAssetRealizedSlice>, CashAssetPnlError>;
            std::vector<CashAssetRealizedSlice> slices;
            const auto fill_side = side_for(fill.fill.side());
            if (!fill_side || lots.empty() || lots.front().side == *fill_side) {
                return Outcome::success(std::move(slices));
            }
            auto remaining = fill.fill.quantity();
            auto remaining_scale = fill.quantity_decimal_places;
            for (const auto &lot : lots) {
                if (remaining.scaled_units() == 0) {
                    break;
                }
                const auto common_scale = std::max(remaining_scale, lot.quantity_decimal_places);
                const auto fill_units = quantity_at_scale(remaining, remaining_scale, common_scale);
                const auto lot_units = quantity_at_scale(lot.quantity, lot.quantity_decimal_places, common_scale);
                if (!fill_units || !lot_units) {
                    return Outcome::failure(CashAssetPnlError::AmountOutOfRange);
                }
                const auto matched_units = std::min(*fill_units, *lot_units);
                const auto matched = Quantity::from_scaled_units(matched_units);
                if (!matched) {
                    return Outcome::failure(CashAssetPnlError::AmountOutOfRange);
                }
                const auto amount = price_difference_amount(
                        lot, fill.fill.price(), fill.price_scale, fill.pricing_currency,
                        *matched, common_scale, output_scale, rounding);
                if (!amount) {
                    return Outcome::failure(amount.error());
                }
                const auto next_remaining = Quantity::from_scaled_units(*fill_units - matched_units);
                if (!next_remaining) {
                    return Outcome::failure(CashAssetPnlError::AmountOutOfRange);
                }
                slices.push_back(CashAssetRealizedSlice{
                        .gross_realized = amount.value(),
                        .opening_execution_id = lot.opening_execution_id,
                        .closing_execution_id = fill.fill.execution_id(),
                        .quantity = *matched,
                        .opened_at = lot.opened_at,
                        .closed_at = fill.fill.executed_at(),
                        .position_side = lot.side,
                        .quantity_decimal_places = common_scale});
                remaining = *next_remaining;
                remaining_scale = common_scale;
            }
            return Outcome::success(std::move(slices));
        }

        static void append_unrealized(CashAssetPnlReport &report, const std::span<const CostBasisLot> lots,
                                      const CashAssetPnlInput &input, const RoundingMode rounding) {
            if (!input.mark) {
                report.diagnostics.emplace_back(CashAssetPnlError::MissingMark);
                return;
            }
            const auto selected_mark = *input.mark;
            if (selected_mark.instrument_id != input.instrument_id) {
                report.diagnostics.emplace_back(CashAssetPnlError::InstrumentMismatch);
                return;
            }
            if (const auto ineligible = input.mark_freshness.error_at(selected_mark, input.as_of)) {
                report.diagnostics.emplace_back(*ineligible);
                return;
            }
            if (selected_mark.value.scaled_units() <= 0) {
                report.diagnostics.emplace_back(ValuationError::InvalidPrice);
                return;
            }
            auto unrealized = zero_money(input.terms.pricing_currency_id(), input.output_scale);
            if (!unrealized) {
                report.diagnostics.emplace_back(CashAssetPnlError::AmountOutOfRange);
                return;
            }
            for (const auto &lot : lots) {
                const auto amount = price_difference_amount(
                        lot, selected_mark.value, selected_mark.price_scale, lot.pricing_currency,
                        lot.quantity, lot.quantity_decimal_places, input.output_scale, rounding);
                if (!amount) {
                    report.diagnostics.emplace_back(amount.error());
                    return;
                }
                const auto sum = unrealized->checked_add(amount.value());
                if (!sum) {
                    report.diagnostics.emplace_back(CashAssetPnlError::AmountOutOfRange);
                    return;
                }
                unrealized = sum;
            }
            report.gross_unrealized = *unrealized;
        }

        RoundingMode rounding_;
    };

    /// Extension contract for a read-only cash-asset P&L snapshot model.
    template <typename Policy>
    concept CashAssetPnlPolicy = requires(
            const Policy &policy, const CashAssetPnlInput &input) {
        { policy.calculate(input) }
          -> std::same_as<Result<CashAssetPnlReport, CashAssetPnlError>>;
    };

} // namespace orvyquant

#endif
