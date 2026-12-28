#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_RESULT_PROVIDER_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_RESULT_PROVIDER_HPP

#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"
#include "orvyquant/domain/headers/results/run_result_facts.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <cstdint>
#include <cstddef>
#include <concepts>
#include <functional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Supplies authoritative account snapshots and committed history for a run.
    template <typename Provider>
    concept RunAccountingCaptureProvider =
            !std::is_reference_v<Provider> &&
            requires(const Provider &provider, const MarketTimestamp effective_at) {
                { provider.account_snapshot(effective_at) } -> std::same_as<RunAccountSnapshot>;
                { provider.committed_facts() } -> std::same_as<RunCommittedFacts>;
            };

    /** @brief Combines valuation with owned snapshots from one ledger and order registry.
     * @tparam ValuationProvider Read-only mark and conversion observation source.
     * @param ledger Authoritative account ledger owned by the replay thread.
     * @param orders Accepted-order registry owned by the replay thread.
     * @param valuation_provider Caller-selected mark and conversion provider.
     * @param include_external_orders Whether committed facts include `orders`.
     * @param terms Optional point-in-time terms used to capture instrument scales.
     *
     * The referenced ledger, order registry, and optional terms catalog must
     * outlive this provider. The ledger and registry are accessed on their
     * owning run thread. Returned snapshots own their values. Provider methods
     * may throw allocation errors; a wrong-thread ledger visit throws
     * std::logic_error.
     */
    template <typename ValuationProvider>
        requires std::move_constructible<ValuationProvider> &&
                 requires(const ValuationProvider &provider, const MarketTimestamp effective_at) {
                     { provider.observe(effective_at) } -> std::same_as<EquityObservation>;
                 }
    class PortfolioRunResultProvider {
    public:
        /**
         * @brief Binds an owner-thread ledger and caller-selected valuation provider.
         * @param ledger Ledger read by account snapshots and committed-fact capture.
         * @param orders Caller-owned order registry included when requested.
         * @param valuation_provider Read-only marks and conversion policy.
         * @param include_external_orders Whether committed facts include `orders`.
         * @param terms Optional point-in-time catalog used to capture instrument scales.
         */
        PortfolioRunResultProvider(const PortfolioLedger &ledger, const OrderSubmissions &orders,
                                   ValuationProvider valuation_provider,
                                   const bool include_external_orders = true,
                                   const InstrumentTermsCatalog *terms = nullptr)
            : ledger_{std::cref(ledger)}, orders_{std::cref(orders)},
              valuation_provider_{std::move(valuation_provider)},
              include_external_orders_{include_external_orders}, terms_{terms} {}

        /// Returns the caller-selected equity observation for this exact time.
        [[nodiscard]] EquityObservation observe(const MarketTimestamp effective_at) const {
            return valuation_provider_.observe(effective_at);
        }

        /// Returns pooled cash and net positions in deterministic identity order.
        [[nodiscard]] RunAccountSnapshot account_snapshot(
                const MarketTimestamp effective_at) const {
            RunAccountSnapshot snapshot{
                    .effective_at = effective_at, .cash = {}, .positions = {}};
            const bool cash_visited = ledger_.get().visit_cash_balances(
                    [&](const CurrencyId &currency_id, const Money amount) {
                        snapshot.cash.push_back(RunCashBalance{.currency_id = currency_id,
                                                               .amount = amount});
                    });
            const bool positions_visited = ledger_.get().visit_positions(
                    [&](const InstrumentId instrument_id, const Position &position) {
                        snapshot.positions.push_back(RunPositionBalance{
                                .instrument_id = instrument_id, .position = position, .quantity_decimal_places = quantity_scale(instrument_id, effective_at)});
                    });
            if (!cash_visited || !positions_visited) {
                throw std::logic_error("portfolio snapshot requested outside the ledger owner thread");
            }
            return snapshot;
        }

        /// Copies accepted orders and committed ledger facts once for the result.
        [[nodiscard]] RunCommittedFacts committed_facts() const {
            RunCommittedFacts facts;
            if (include_external_orders_) {
                orders_.get().visit_orders_with_acceptance(
                        [&](const OrderSubmissionId &submission_id, const WorkingOrder &order,
                            const std::optional<MarketTimestamp> &accepted_at) {
                            const auto scales = accepted_at
                                                        ? instrument_scales(order.request().instrument_id(), *accepted_at)
                                                        : std::nullopt;
                            facts.orders.push_back(RunOrderRecord{
                                    .submission_id = submission_id, .order = order, .price_scale = scales ? std::optional<PriceScale>{scales->price_scale} : std::nullopt, .quantity_decimal_places = scales ? std::optional<std::uint8_t>{scales->quantity_decimal_places} : std::nullopt});
                        });
            }
            if (!ledger_.get().visit_posted_trades(
                        [&](const Fill &fill, const CashPosting &posting,
                            const std::span<const FeePosting> fees,
                            const std::uint64_t accounting_sequence) {
                            const auto scales = instrument_scales(fill.instrument_id(), fill.executed_at());
                            facts.executions.push_back(RunExecutionRecord{
                                    .fill = fill,
                                    .cash_posting = posting,
                                    .fees = std::vector<FeePosting>(fees.begin(), fees.end()),
                                    .price_scale = scales ? std::optional<PriceScale>{scales->price_scale}
                                                          : std::nullopt,
                                    .quantity_decimal_places = scales
                                                                       ? std::optional<std::uint8_t>{scales->quantity_decimal_places}
                                                                       : std::nullopt,
                                    .accounting_sequence = accounting_sequence});
                        })) {
                throw std::logic_error("trade history requested outside the ledger owner thread");
            }
            if (!ledger_.get().visit_lifecycle_history(
                        [&](const InstrumentLifecycleEvent &event,
                            const MarketTimestamp &applied_at, const LifecyclePostingPlan &plan,
                            const std::uint64_t accounting_sequence) {
                            facts.lifecycle_events.push_back(RunLifecycleRecord{
                                    .event = event,
                                    .applied_at = applied_at,
                                    .plan = plan,
                                    .accounting_sequence = accounting_sequence});
                        })) {
                throw std::logic_error("lifecycle history requested outside the ledger owner thread");
            }
            if (!ledger_.get().visit_position_transitions(
                        [&](const PositionAccountingTransition &transition) {
                            facts.position_transitions.push_back(RunPositionTransition{
                                    .accounting_sequence = transition.accounting_sequence,
                                    .instrument_id = transition.instrument_id,
                                    .before = transition.before,
                                    .after = transition.after,
                                    .effective_at = transition.effective_at,
                                    .applied_at = transition.applied_at,
                                    .source_kind = transition.source_kind,
                                    .quantity_decimal_places = quantity_scale(
                                            transition.instrument_id, transition.effective_at)});
                        })) {
                throw std::logic_error("position history requested outside the ledger owner thread");
            }
            if (!ledger_.get().visit_order_lifecycle_fee_history(
                        [&](const OrderLifecycleFeeEventId &id,
                            const MarketTimestamp &effective_at,
                            const std::span<const FeePosting> fees) {
                            facts.lifecycle_fees.push_back(RunLifecycleFeeRecord{
                                    .id = id,
                                    .effective_at = effective_at,
                                    .fees = std::vector<FeePosting>(fees.begin(), fees.end())});
                        })) {
                throw std::logic_error("order-fee history requested outside the ledger owner thread");
            }
            if (!ledger_.get().visit_cash_transfers(
                        [&](const CashPosting &posting) {
                            facts.cash_transfers.push_back(posting);
                        })) {
                throw std::logic_error("cash-transfer history requested outside the ledger owner thread");
            }
            if (!ledger_.get().visit_open_receivables(
                        [&](const LifecycleEventKey &id,
                            const LifecycleReceivableBalance &balance) {
                            facts.open_receivables.push_back(
                                    RunOutstandingReceivable{.id = id, .balance = balance});
                        })) {
                throw std::logic_error("receivable state requested outside the ledger owner thread");
            }
            if (!ledger_.get().visit_open_obligations(
                        [&](const LifecycleEventKey &id, const LifecycleDueObligation &balance) {
                            facts.open_obligations.push_back(
                                    RunOutstandingObligation{.id = id, .balance = balance});
                        })) {
                throw std::logic_error("obligation state requested outside the ledger owner thread");
            }
            return facts;
        }

    private:
        struct InstrumentScales {
            PriceScale price_scale;
            std::uint8_t quantity_decimal_places;
        };

        [[nodiscard]] std::optional<InstrumentScales> instrument_scales(
                const InstrumentId instrument_id, const MarketTimestamp at) const {
            if (terms_ == nullptr) {
                return std::nullopt;
            }
            const auto selected = terms_->find(instrument_id, at, at);
            if (!selected) {
                return std::nullopt;
            }
            const auto &common = selected.value()->terms;
            return InstrumentScales{.price_scale = common.price_scale,
                                    .quantity_decimal_places = common.quantity_decimal_places};
        }

        [[nodiscard]] std::optional<std::uint8_t> quantity_scale(
                const InstrumentId instrument_id, const MarketTimestamp at) const {
            const auto scales = instrument_scales(instrument_id, at);
            return scales ? std::optional<std::uint8_t>{scales->quantity_decimal_places}
                          : std::nullopt;
        }

        std::reference_wrapper<const PortfolioLedger> ledger_;
        std::reference_wrapper<const OrderSubmissions> orders_;
        ValuationProvider valuation_provider_;
        bool include_external_orders_;
        const InstrumentTermsCatalog *terms_{};
    };

} // namespace orvyquant

#endif
