#ifndef ORVYQUANT_DOMAIN_CASH_ASSET_FIFO_REALIZATION_HPP
#define ORVYQUANT_DOMAIN_CASH_ASSET_FIFO_REALIZATION_HPP

#include "orvyquant/domain/headers/accounting/cash_asset_pnl.hpp"
#include "orvyquant/domain/headers/results/trade_outcome.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Explicit terms used to realize one cash asset's FIFO position history.
    struct CashAssetFifoRealizationTerms {
        InstrumentId instrument_id; ///< Catalog ID to which these family terms apply.
        StockTerms stock_terms;     ///< Pricing currency and normalized share scale.
        PriceScale output_scale;    ///< Explicit monetary scale for every allocation.
        RoundingMode rounding;      ///< Explicit rounding rule used for fractional amounts.
    };

    /// Reconstructs simple cash-asset FIFO close allocations from committed fills.
    class CashAssetFifoRealizationPolicy {
    public:
        /**
         * @brief Owns the explicit terms for the instruments this model can realize.
         * @param instruments Per-instrument family terms, output scales, and rounding conventions.
         * @throws std::bad_alloc If configuration storage cannot be allocated.
         * @note Entries must be strictly ordered by `instrument_id`; duplicate or unordered terms are rejected by `realize`.
         */
        explicit CashAssetFifoRealizationPolicy(std::vector<CashAssetFifoRealizationTerms> instruments)
            : instruments_{std::move(instruments)} {}

        /**
         * @brief Produces model-specific close allocations without mutating run facts.
         * @tparam MetricBundle Compile-time result metric bundle carried by the view.
         * @param view Immutable run result and committed accounting prefix.
         * @return Allocations and per-instrument coverage, or a structural input error.
         * @throws std::bad_alloc If sorting or per-instrument staging requires more memory.
         *
         * Allocations follow ledger accounting sequence. This adapter marks an
         * instrument incomplete when a lifecycle transition changes its
         * position, because cash-asset FIFO does not transform lots for splits,
         * exercise, assignment, or settlement.
         */
        template <typename MetricBundle>
        [[nodiscard]] Result<TradeRealizationSeries, TradeRealizationError> realize(
                const RunResultView<MetricBundle> &view) const {
            using Outcome = Result<TradeRealizationSeries, TradeRealizationError>;
            if (!valid_configuration()) {
                return Outcome::failure(TradeRealizationError::InvalidTerms);
            }

            auto ordered_executions = std::vector<const RunExecutionRecord *>{};
            auto executions_by_id = std::map<ExecutionId, const RunExecutionRecord *>{};
            ordered_executions.reserve(view.committed_facts().executions.size());
            for (const auto &execution : view.committed_facts().executions) {
                if (execution.accounting_sequence == 0 ||
                    !executions_by_id.emplace(execution.fill.execution_id(), &execution).second) {
                    return Outcome::failure(TradeRealizationError::InvalidRunFacts);
                }
                ordered_executions.push_back(&execution);
            }
            std::ranges::sort(ordered_executions, {}, [](const RunExecutionRecord *execution) {
                return execution->accounting_sequence;
            });
            for (std::size_t index = 1; index < ordered_executions.size(); ++index) {
                if (ordered_executions.at(index - 1)->accounting_sequence ==
                    ordered_executions.at(index)->accounting_sequence) {
                    return Outcome::failure(TradeRealizationError::InvalidRunFacts);
                }
            }

            struct InstrumentFacts {
                std::vector<const RunExecutionRecord *> executions;
                bool lifecycle_changes_position{};
            };
            auto facts_by_instrument = std::map<InstrumentId, InstrumentFacts>{};
            for (const auto *execution : ordered_executions) {
                auto &instrument_facts =
                        facts_by_instrument.try_emplace(execution->fill.instrument_id()).first->second;
                instrument_facts.executions.push_back(execution);
            }
            for (const auto &transition : view.committed_facts().position_transitions) {
                auto &instrument_facts =
                        facts_by_instrument.try_emplace(transition.instrument_id).first->second;
                instrument_facts.lifecycle_changes_position =
                        instrument_facts.lifecycle_changes_position ||
                        transition.source_kind == PositionAccountingSourceKind::Lifecycle;
            }
            if (view.initial_account()) {
                for (const auto &position : view.initial_account()->positions) {
                    if (position.position.side() != PositionSide::Flat) {
                        static_cast<void>(facts_by_instrument.try_emplace(position.instrument_id));
                    }
                }
            }

            auto result = TradeRealizationSeries{};
            const auto freshness = MarkFreshness::from_maximum_age(std::nullopt);
            if (!freshness) {
                return Outcome::failure(TradeRealizationError::InvalidTerms);
            }
            for (const auto &configuration : instruments_) {
                const auto instrument_facts_found = facts_by_instrument.find(configuration.instrument_id);
                if (instrument_facts_found == facts_by_instrument.end()) {
                    continue;
                }
                const auto &instrument_facts = instrument_facts_found->second;
                auto fills = std::vector<CostBasisInput>{};
                fills.reserve(instrument_facts.executions.size());

                auto terms_missing = false;
                for (const auto *execution : instrument_facts.executions) {
                    if (!execution->price_scale || !execution->quantity_decimal_places ||
                        *execution->quantity_decimal_places !=
                                configuration.stock_terms.share_decimal_places()) {
                        terms_missing = true;
                        break;
                    }
                    fills.push_back(CostBasisInput{
                            .fill = execution->fill,
                            .pricing_currency = configuration.stock_terms.pricing_currency_id(),
                            .price_scale = *execution->price_scale,
                            .quantity_decimal_places = *execution->quantity_decimal_places});
                }
                if (terms_missing) {
                    result.coverage.push_back(make_coverage(
                            configuration.instrument_id, TradeRealizationStatus::Failed,
                            "cash-asset-terms-missing",
                            "A committed fill lacks its point-in-time price or quantity scale."));
                    continue;
                }
                if (fills.empty()) {
                    auto status = view.accounting_capture() == RunAccountingCaptureStatus::Complete
                                          ? TradeRealizationStatus::Complete
                                          : TradeRealizationStatus::Incomplete;
                    auto code = view.accounting_capture() == RunAccountingCaptureStatus::Complete
                                        ? std::string{}
                                        : std::string{"accounting-capture-incomplete"};
                    auto message = code.empty()
                                           ? std::string{}
                                           : std::string{"Realization covers only the captured accounting prefix."};
                    if (instrument_facts.lifecycle_changes_position) {
                        status = TradeRealizationStatus::Incomplete;
                        code = "lifecycle-realization-unsupported";
                        message = "Cash-asset FIFO terms do not model lifecycle position adjustments.";
                    }
                    result.coverage.push_back(make_coverage(configuration.instrument_id, status,
                                                            std::move(code), std::move(message)));
                    continue;
                }

                const auto input = CashAssetPnlInput{
                        .instrument_id = configuration.instrument_id,
                        .terms = configuration.stock_terms,
                        .output_scale = configuration.output_scale,
                        .as_of = view.metadata().simulation_end,
                        .mark_freshness = *freshness,
                        .fills = fills,
                        .fee_postings = {},
                        .mark = std::nullopt};
                const auto report = CashAssetFifoPnlModel{configuration.rounding}.calculate(input);
                if (!report) {
                    result.coverage.push_back(make_coverage(
                            configuration.instrument_id, TradeRealizationStatus::Failed,
                            cash_asset_error_code(report.error()),
                            "The cash-asset FIFO model could not realize committed fills."));
                    continue;
                }
                const auto only_expected_missing_mark = std::ranges::all_of(
                        report.value().diagnostics, [](const CashAssetPnlDiagnostic &diagnostic) {
                            const auto *pnl_error = std::get_if<CashAssetPnlError>(&diagnostic);
                            return pnl_error != nullptr && *pnl_error == CashAssetPnlError::MissingMark;
                        });
                if (!only_expected_missing_mark) {
                    result.coverage.push_back(make_coverage(
                            configuration.instrument_id, TradeRealizationStatus::Failed,
                            "cash-asset-realization-incomplete",
                            "The model returned a non-mark diagnostic while calculating realized P&L."));
                    continue;
                }

                auto instrument_allocations = std::vector<TradeRealizedAllocation>{};
                instrument_allocations.reserve(report.value().realized_slices.size());
                for (const auto &slice : report.value().realized_slices) {
                    const auto closing = executions_by_id.find(slice.closing_execution_id);
                    if (closing == executions_by_id.end() ||
                        closing->second->fill.instrument_id() != configuration.instrument_id) {
                        return Outcome::failure(TradeRealizationError::InvalidRunFacts);
                    }
                    instrument_allocations.push_back(TradeRealizedAllocation{
                            .accounting_sequence = closing->second->accounting_sequence,
                            .instrument_id = configuration.instrument_id,
                            .source_kind = PositionAccountingSourceKind::Execution,
                            .position_side = slice.position_side,
                            .quantity = slice.quantity,
                            .quantity_decimal_places = slice.quantity_decimal_places,
                            .gross_realized = slice.gross_realized,
                            .opening_execution_id = slice.opening_execution_id,
                            .closing_execution_id = slice.closing_execution_id});
                }
                result.allocations.insert(result.allocations.end(), instrument_allocations.begin(),
                                          instrument_allocations.end());
                auto status = view.accounting_capture() == RunAccountingCaptureStatus::Complete
                                      ? TradeRealizationStatus::Complete
                                      : TradeRealizationStatus::Incomplete;
                auto code = std::string{};
                auto message = std::string{};
                if (view.accounting_capture() != RunAccountingCaptureStatus::Complete) {
                    code = "accounting-capture-incomplete";
                    message = "Realization covers only the captured accounting prefix.";
                }
                if (instrument_facts.lifecycle_changes_position) {
                    status = TradeRealizationStatus::Incomplete;
                    code = "lifecycle-realization-unsupported";
                    message = "Cash-asset FIFO terms do not model lifecycle position adjustments.";
                }
                result.coverage.push_back(make_coverage(configuration.instrument_id, status,
                                                        std::move(code), std::move(message)));
            }
            std::ranges::stable_sort(result.allocations, [](const TradeRealizedAllocation &left,
                                                            const TradeRealizedAllocation &right) {
                if (left.accounting_sequence != right.accounting_sequence) {
                    return left.accounting_sequence < right.accounting_sequence;
                }
                return left.instrument_id < right.instrument_id;
            });
            std::ranges::sort(result.coverage, {}, &TradeRealizationCoverage::instrument_id);
            if (!result.is_consistent()) {
                return Outcome::failure(TradeRealizationError::InvalidRunFacts);
            }
            return Outcome::success(std::move(result));
        }

    private:
        [[nodiscard]] bool valid_configuration() const noexcept {
            return std::ranges::is_sorted(instruments_, {}, &CashAssetFifoRealizationTerms::instrument_id) &&
                   std::ranges::adjacent_find(instruments_, {}, &CashAssetFifoRealizationTerms::instrument_id) ==
                           instruments_.end();
        }

        [[nodiscard]] static TradeRealizationCoverage make_coverage(
                const InstrumentId instrument_id, const TradeRealizationStatus status,
                std::string code, std::string message) {
            auto row = TradeRealizationCoverage{.instrument_id = instrument_id,
                                                .model = {.name = "cash-asset-fifo", .version = "1"},
                                                .status = status,
                                                .diagnostics = {}};
            if (!code.empty()) {
                row.diagnostics.push_back(
                        MetricDiagnostic{.code = std::move(code), .message = std::move(message)});
            }
            return row;
        }

        [[nodiscard]] static const char *cash_asset_error_code(const CashAssetPnlError error) noexcept {
            switch (error) {
            case CashAssetPnlError::MissingMark:
                return "cash-asset-missing-mark";
            case CashAssetPnlError::InstrumentMismatch:
                return "cash-asset-instrument-mismatch";
            case CashAssetPnlError::InvalidFillPrice:
                return "cash-asset-invalid-fill-price";
            case CashAssetPnlError::FillCurrencyMismatch:
                return "cash-asset-fill-currency-mismatch";
            case CashAssetPnlError::OutOfOrderFills:
                return "cash-asset-out-of-order-fills";
            case CashAssetPnlError::InvalidMarkScale:
                return "cash-asset-invalid-mark-scale";
            case CashAssetPnlError::FeeCurrencyMismatch:
                return "cash-asset-fee-currency-mismatch";
            case CashAssetPnlError::FeeScaleMismatch:
                return "cash-asset-fee-scale-mismatch";
            case CashAssetPnlError::InvalidCostBasisInput:
                return "cash-asset-invalid-cost-basis";
            case CashAssetPnlError::AmountOutOfRange:
                return "cash-asset-amount-out-of-range";
            case CashAssetPnlError::InvalidRoundingMode:
                return "cash-asset-invalid-rounding";
            }
            return "cash-asset-unknown-error";
        }

        std::vector<CashAssetFifoRealizationTerms> instruments_;
    };

} // namespace orvyquant

#endif
