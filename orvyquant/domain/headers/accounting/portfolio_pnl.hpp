#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_PNL_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_PNL_HPP

#include "orvyquant/domain/headers/accounting/cash_asset_pnl.hpp"
#include "orvyquant/domain/headers/accounting/currency_conversion.hpp"

#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// A borrowed single-instrument P&L report with its portfolio identity.
    struct PortfolioPnlContribution {
        InstrumentId instrument_id;                              ///< Instrument represented by the report.
        std::reference_wrapper<const CashAssetPnlReport> report; ///< Report borrowed for this calculation.
    };

    /// Monetary part whose conversion or source availability failed.
    enum class PortfolioPnlPart : std::uint8_t { Report,
                                                 Realized,
                                                 Unrealized,
                                                 Fees,
                                                 Aggregate };

    /// Conversion or source-report diagnostic associated with an instrument.
    struct PortfolioPnlDiagnostic {
        std::optional<InstrumentId> instrument_id;                            ///< Empty for a portfolio-level overflow.
        PortfolioPnlPart part;                                                ///< Report component that could not be completed.
        std::variant<CashAssetPnlDiagnostic, CurrencyConversionError> reason; ///< Source or conversion failure.
    };

    /// One instrument's known P&L components converted to the reporting currency.
    struct PortfolioPnlComponent {
        InstrumentId instrument_id;            ///< Instrument represented by this row.
        std::optional<Money> gross_realized;   ///< Empty if source data or conversion failed.
        std::optional<Money> gross_unrealized; ///< Empty if the selected mark is unavailable.
        std::optional<Money> signed_fees;      ///< Charges are positive; rebates are negative.
        std::optional<Money> gross_total;      ///< Realized plus unrealized when both are known.
        std::optional<Money> net_total;        ///< Gross total less signed fees when complete.
    };

    /// Aggregated P&L, preserving known converted components when incomplete.
    struct PortfolioPnlResult {
        CurrencyId reporting_currency;                   ///< Reporting currency selected by the converter.
        std::optional<Money> gross_realized;             ///< Present when every realized component converts and sums.
        std::optional<Money> gross_unrealized;           ///< Present when every instrument has an eligible mark.
        std::optional<Money> signed_fees;                ///< Present when all in-scope fee components convert.
        std::optional<Money> gross_total;                ///< Present when realized and unrealized totals are known.
        std::optional<Money> net_total;                  ///< Present only when the portfolio report is complete.
        std::vector<PortfolioPnlComponent> components;   ///< Per-instrument converted results in input order.
        std::vector<PortfolioPnlDiagnostic> diagnostics; ///< Source and conversion failures.

        /// Returns whether every report component is available and net P&L is known.
        [[nodiscard]] bool complete() const noexcept {
            return net_total.has_value() && diagnostics.empty();
        }
    };

    /**
     * @brief Converts and aggregates per-instrument P&L reports without changing them.
     * @tparam Converter Explicit reporting-currency conversion policy.
     * @param reports One supplied P&L report per portfolio instrument.
     * @param converter Conversion policy selected for this snapshot.
     * @return Converted per-instrument components and aggregate totals; incomplete
     *         reports retain known components and diagnostics.
     * @throws std::bad_alloc If component or diagnostic storage cannot be allocated.
     */
    template <CurrencyConversionPolicy Converter>
    [[nodiscard]] PortfolioPnlResult calculate_portfolio_pnl(
            const std::span<const PortfolioPnlContribution> reports, const Converter &converter) {
        using OptionalMoney = std::optional<Money>;
        const auto zero = Money::from_scaled_units(converter.reporting_currency(), 0,
                                                   converter.output_scale().decimal_places());
        PortfolioPnlResult result{.reporting_currency = converter.reporting_currency(),
                                  .gross_realized = zero,
                                  .gross_unrealized = zero,
                                  .signed_fees = zero,
                                  .gross_total = zero,
                                  .net_total = zero,
                                  .components = {},
                                  .diagnostics = {}};
        bool realized_available = zero.has_value();
        bool unrealized_available = zero.has_value();
        bool fees_available = zero.has_value();
        for (const auto &contribution : reports) {
            const auto &source = contribution.report.get();
            PortfolioPnlComponent component{.instrument_id = contribution.instrument_id,
                                            .gross_realized = std::nullopt,
                                            .gross_unrealized = std::nullopt,
                                            .signed_fees = std::nullopt,
                                            .gross_total = std::nullopt,
                                            .net_total = std::nullopt};
            for (const auto &diagnostic : source.diagnostics) {
                result.diagnostics.push_back(PortfolioPnlDiagnostic{
                        .instrument_id = contribution.instrument_id,
                        .part = PortfolioPnlPart::Report,
                        .reason = diagnostic});
            }
            const auto add_component = [&](const Money value, OptionalMoney &aggregate,
                                           OptionalMoney PortfolioPnlComponent::*member,
                                           bool &available, const PortfolioPnlPart part) {
                const auto converted = converter.convert(value);
                if (!converted) {
                    available = false;
                    result.diagnostics.push_back(PortfolioPnlDiagnostic{
                            .instrument_id = contribution.instrument_id,
                            .part = part,
                            .reason = converted.error()});
                    return;
                }
                component.*member = converted.value();
                if (aggregate) {
                    aggregate = aggregate->checked_add(converted.value());
                    if (!aggregate) {
                        available = false;
                        result.diagnostics.push_back(PortfolioPnlDiagnostic{
                                .instrument_id = contribution.instrument_id,
                                .part = PortfolioPnlPart::Aggregate,
                                .reason = CurrencyConversionError::AmountOutOfRange});
                    }
                }
            };
            add_component(source.gross_realized, result.gross_realized,
                          &PortfolioPnlComponent::gross_realized,
                          realized_available, PortfolioPnlPart::Realized);
            if (source.gross_unrealized.has_value()) {
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded above.
                add_component(source.gross_unrealized.value(), result.gross_unrealized,
                              &PortfolioPnlComponent::gross_unrealized, unrealized_available,
                              PortfolioPnlPart::Unrealized);
            } else {
                unrealized_available = false;
            }
            if (source.signed_fee_total.has_value()) {
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded above.
                add_component(source.signed_fee_total.value(), result.signed_fees,
                              &PortfolioPnlComponent::signed_fees,
                              fees_available, PortfolioPnlPart::Fees);
            } else {
                fees_available = false;
            }
            if (component.gross_realized && component.gross_unrealized) {
                component.gross_total = component.gross_realized->checked_add(*component.gross_unrealized);
                if (!component.gross_total) {
                    result.diagnostics.push_back(PortfolioPnlDiagnostic{
                            .instrument_id = contribution.instrument_id,
                            .part = PortfolioPnlPart::Aggregate,
                            .reason = CurrencyConversionError::AmountOutOfRange});
                }
            }
            if (component.gross_total && component.signed_fees && source.diagnostics.empty()) {
                component.net_total = component.gross_total->checked_subtract(*component.signed_fees);
                if (!component.net_total) {
                    result.diagnostics.push_back(PortfolioPnlDiagnostic{
                            .instrument_id = contribution.instrument_id,
                            .part = PortfolioPnlPart::Aggregate,
                            .reason = CurrencyConversionError::AmountOutOfRange});
                }
            }
            result.components.push_back(component);
        }
        if (!realized_available) {
            result.gross_realized.reset();
        }
        if (!unrealized_available) {
            result.gross_unrealized.reset();
        }
        if (!fees_available) {
            result.signed_fees.reset();
        }
        if (result.gross_realized && result.gross_unrealized) {
            result.gross_total = result.gross_realized->checked_add(*result.gross_unrealized);
            if (!result.gross_total) {
                result.diagnostics.push_back(PortfolioPnlDiagnostic{
                        .instrument_id = std::nullopt,
                        .part = PortfolioPnlPart::Aggregate,
                        .reason = CurrencyConversionError::AmountOutOfRange});
            }
        } else {
            result.gross_total.reset();
        }
        if (result.gross_total && result.signed_fees && result.diagnostics.empty()) {
            result.net_total = result.gross_total->checked_subtract(*result.signed_fees);
            if (!result.net_total) {
                result.diagnostics.push_back(PortfolioPnlDiagnostic{
                        .instrument_id = std::nullopt,
                        .part = PortfolioPnlPart::Aggregate,
                        .reason = CurrencyConversionError::AmountOutOfRange});
            }
        } else {
            result.net_total.reset();
        }
        return result;
    }

} // namespace orvyquant

#endif
