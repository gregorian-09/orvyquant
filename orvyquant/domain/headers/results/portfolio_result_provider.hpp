#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_RESULT_PROVIDER_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_RESULT_PROVIDER_HPP

#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"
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
     *
     * The referenced ledger and order registry must outlive this provider and
     * be accessed on their owning run thread. Returned snapshots own their
     * values. Provider methods may throw allocation errors; a wrong-thread
     * visit throws std::logic_error.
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
         */
        PortfolioRunResultProvider(const PortfolioLedger &ledger, const OrderSubmissions &orders,
                                   ValuationProvider valuation_provider,
                                   const bool include_external_orders = true)
            : ledger_{std::cref(ledger)}, orders_{std::cref(orders)},
              valuation_provider_{std::move(valuation_provider)},
              include_external_orders_{include_external_orders} {}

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
                                .instrument_id = instrument_id, .position = position});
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
                orders_.get().visit_orders(
                        [&](const OrderSubmissionId &submission_id, const WorkingOrder &order) {
                            facts.orders.push_back(RunOrderRecord{
                                    .submission_id = submission_id, .order = order});
                        });
            }
            if (!ledger_.get().visit_posted_trades(
                        [&](const Fill &fill, const CashPosting &posting,
                            const std::span<const FeePosting> fees) {
                            facts.executions.push_back(RunExecutionRecord{
                                    .fill = fill,
                                    .cash_posting = posting,
                                    .fees = std::vector<FeePosting>(fees.begin(), fees.end())});
                        })) {
                throw std::logic_error("trade history requested outside the ledger owner thread");
            }
            if (!ledger_.get().visit_lifecycle_history(
                        [&](const InstrumentLifecycleEvent &event,
                            const MarketTimestamp &applied_at, const LifecyclePostingPlan &plan) {
                            facts.lifecycle_events.push_back(RunLifecycleRecord{
                                    .event = event, .applied_at = applied_at, .plan = plan});
                        })) {
                throw std::logic_error("lifecycle history requested outside the ledger owner thread");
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
        std::reference_wrapper<const PortfolioLedger> ledger_;
        std::reference_wrapper<const OrderSubmissions> orders_;
        ValuationProvider valuation_provider_;
        bool include_external_orders_;
    };

} // namespace orvyquant

#endif
