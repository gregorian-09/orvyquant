#ifndef ORVYQUANT_ENGINE_INSTRUMENT_LIFECYCLE_MODEL_HPP
#define ORVYQUANT_ENGINE_INSTRUMENT_LIFECYCLE_MODEL_HPP

#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/common/checked_arithmetic.hpp"
#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"
#include "orvyquant/domain/headers/replay/replay_scheduler.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// An effective time after which an instrument cannot accept or execute orders.
    struct InstrumentLifecycleCutoff {
        InstrumentId instrument_id;   ///< Instrument closed to new orders and executions.
        MarketTimestamp effective_at; ///< Inclusive time of the trading cutoff.
    };

    /// Prepared accounting and order-state effects for one lifecycle revision.
    class InstrumentLifecycleProposal {
    public:
        explicit InstrumentLifecycleProposal(LifecyclePostingPlan postings,
                                             const std::optional<InstrumentId> cancel_orders = std::nullopt)
            : postings_{std::move(postings)}, cancel_orders_{cancel_orders} {}

        /// Returns the exact ledger postings staged by the selected model.
        [[nodiscard]] const LifecyclePostingPlan &postings() const noexcept { return postings_; }

        /// Returns the instrument whose working orders must be cancelled on commit.
        [[nodiscard]] std::optional<InstrumentId> cancel_orders_for_instrument() const noexcept {
            return cancel_orders_;
        }

        /// Returns the permanent trading cutoff committed with this lifecycle transition.
        [[nodiscard]] std::optional<InstrumentLifecycleCutoff> trading_cutoff() const noexcept {
            return trading_cutoff_;
        }

        /// Requests generic cancellation of outstanding orders in an instrument on commit.
        void cancel_orders_for(const InstrumentId instrument) noexcept {
            cancel_orders_ = instrument;
        }

        /// Closes trading and stages cancellation of outstanding orders at the supplied time.
        void close_instrument_at(const InstrumentId instrument,
                                 const MarketTimestamp effective_at) noexcept {
            cancel_orders_ = instrument;
            trading_cutoff_ = InstrumentLifecycleCutoff{.instrument_id = instrument, .effective_at = effective_at};
        }

    private:
        LifecyclePostingPlan postings_;
        std::optional<InstrumentId> cancel_orders_;
        std::optional<InstrumentLifecycleCutoff> trading_cutoff_;
    };

    using LifecycleApplyError = std::variant<LifecycleDiagnostic, LifecycleTransactionError,
                                             ApplyFillError>;
    using LifecycleReplayError = std::variant<LifecycleEventStoreError, InstrumentTermsError,
                                              LifecycleApplyError, ReplayScheduleError, ReplayFeedMergeDiagnostic>;

    /**
     * @brief Applies a prepared model proposal to the portfolio and order registry atomically.
     * @param model Selected family or user lifecycle model.
     * @param event Event revision being applied.
     * @param terms Point-in-time terms selected for the event's effective time.
     * @param applied_at Replay time at which the lifecycle transition is applied.
     * @param ledger Portfolio accounting state.
     * @param orders Working-order registry; used when a policy requests cancellation.
     * @param quantity_terms Catalog used to validate all asset-leg scales; required for asset legs.
     * @return Applied, exact retry, a model diagnostic, or a transaction error.
     * @throws std::bad_alloc If model, order, or ledger staging cannot allocate.
     *
     * Model preparation is side-effect-free. New ledger effects, staged order
     * cancellations, and model state commit inside one no-throw finalization
     * boundary. A failed transaction discards staged order and model state.
     * Asset legs are rejected when the destination instrument's terms are
     * unavailable or declare a different quantity scale.
     */
    template <InstrumentLifecycleModel Model>
    [[nodiscard]] Result<LifecyclePostingStatus, LifecycleApplyError> apply_instrument_lifecycle(
            Model &model, const InstrumentLifecycleEvent &event,
            const InstrumentTermsRevision &terms, const MarketTimestamp applied_at,
            PortfolioLedger &ledger,
            OrderSubmissions &orders,
            const InstrumentTermsCatalog *quantity_terms = nullptr) {
        using Outcome = Result<LifecyclePostingStatus, LifecycleApplyError>;
        if (ledger.lifecycle_event(event.envelope.key)) {
            const auto *prior_plan = ledger.lifecycle_plan(event.envelope.key);
            if (!prior_plan) {
                return Outcome::failure(LifecycleApplyError{LifecyclePostingError::ConflictingRevision});
            }
            const auto retried = ledger.apply_lifecycle_event(event, *prior_plan, applied_at);
            if (!retried) {
                return Outcome::failure(LifecycleApplyError{std::move(retried).error()});
            }
            return Outcome::success(retried.value());
        }
        auto prepared = model.prepare(event, terms, ledger);
        if (!prepared) {
            return Outcome::failure(LifecycleApplyError{std::move(prepared).error()});
        }
        auto proposal = std::move(prepared).value();

        std::optional<OrderSubmissions::PreparedInstrumentCancellation> cancellation;
        const auto instrument = proposal.cancel_orders_for_instrument();
        const auto cutoff = proposal.trading_cutoff();
        if (instrument || cutoff) {
            const auto target = cutoff ? cutoff->instrument_id : *instrument;
            auto staged = orders.prepare_cancel_instrument(target,
                                                           cutoff ? std::optional<MarketTimestamp>{cutoff->effective_at} : std::nullopt,
                                                           cutoff ? OrderClosureReason::InstrumentLifecycle : OrderClosureReason::CorporateAction);
            if (!staged) {
                return Outcome::failure(LifecycleApplyError{staged.error()});
            }
            cancellation.emplace(std::move(staged).value());
        }

        const auto finalize = [&]() noexcept {
            if (cancellation) {
                cancellation->commit();
            }
            model.commit(std::move(proposal));
        };
        const auto committed = quantity_terms
                                       ? ledger.apply_lifecycle_event(event, proposal.postings(), applied_at,
                                                                      *quantity_terms, finalize)
                                       : ledger.apply_lifecycle_event(event, proposal.postings(), applied_at, finalize);
        if (!committed) {
            return Outcome::failure(LifecycleApplyError{std::move(committed).error()});
        }
        return Outcome::success(committed.value());
    }

} // namespace orvyquant

#endif
