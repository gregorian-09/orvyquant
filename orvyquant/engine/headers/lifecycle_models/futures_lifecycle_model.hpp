#ifndef ORVYQUANT_ENGINE_FUTURES_LIFECYCLE_MODEL_HPP
#define ORVYQUANT_ENGINE_FUTURES_LIFECYCLE_MODEL_HPP

#include "orvyquant/engine/headers/instrument_lifecycle_model.hpp"

namespace orvyquant {

    /// Built-in futures settlement and unresolved physical-delivery cutoff behavior.
    class FuturesLifecycleModel {
    public:
        using Proposal = InstrumentLifecycleProposal;

        /**
         * @brief Applies an authoritative variation amount or reports missing model inputs.
         * @param event Official settlement or physical-delivery cutoff.
         * @param terms Effective contract-month terms.
         * @param ledger Read-only position and accounting state.
         * @return Cash/position postings or a diagnostic; no inferred mark is used.
         */
        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> prepare(
            const InstrumentLifecycleEvent& event, const InstrumentTermsRevision& terms,
            const PortfolioLedger& ledger) {
            using Outcome = Result<Proposal, LifecycleDiagnostic>;
            const auto instrument = one_instrument(event);
            const auto* future = std::get_if<FuturesInstrumentTerms>(&terms.family_terms);
            if (!instrument || *instrument != terms.terms.instrument_id || future == nullptr ||
                terms.terms.asset_class != AssetClass::Future) {
                return fail(event, instrument, LifecyclePreparationIssue::WrongInstrumentFamily);
            }
            if (event.envelope.action != LifecycleRevisionAction::Original) {
                return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }

            if (const auto* settlement = std::get_if<FuturesSettlementEvent>(&event.payload)) {
                if (!settlement->authoritative_variation) {
                    return fail(event, instrument, LifecyclePreparationIssue::MissingRequiredInput);
                }
                if (settlement->authoritative_variation->currency_id() != future->settlement_currency) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                const auto current = ledger.position(*instrument);
                if (settlement->final_settlement && future->settlement_type == FuturesSettlementType::Physical &&
                    current && current->quantity().scaled_units() != 0) {
                    return fail(event, instrument, LifecyclePreparationIssue::UnresolvedDeliveryExposure);
                }
                if (settlement->final_settlement &&
                    future->settlement_type == FuturesSettlementType::AdapterDefined) {
                    return fail(event, instrument, LifecyclePreparationIssue::MissingRequiredInput);
                }
                LifecyclePostingPlan plan;
                if (settlement->authoritative_variation->scaled_units() != 0) {
                    plan.cash.push_back({*settlement->authoritative_variation});
                }
                if (settlement->final_settlement && current && current->quantity().scaled_units() != 0) {
                    plan.positions.push_back({*instrument,
                        current->side() == PositionSide::Long ? PositionSide::Short : PositionSide::Long,
                        current->quantity()});
                }
                Proposal proposal{std::move(plan), settlement->final_settlement
                    ? instrument : std::nullopt};
                if (settlement->final_settlement) {
                    proposal.close_instrument_at(*instrument, event.envelope.effective_at);
                }
                return Outcome::success(std::move(proposal));
            }

            if (const auto* cutoff = std::get_if<PhysicalDeliveryCutoffEvent>(&event.payload)) {
                if (cutoff->cutoff_at != event.envelope.effective_at) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                const auto current = ledger.position(*instrument);
                if (future->settlement_type == FuturesSettlementType::Physical && current &&
                    current->quantity().scaled_units() != 0) {
                    return fail(event, instrument, LifecyclePreparationIssue::UnresolvedDeliveryExposure);
                }
                Proposal proposal{LifecyclePostingPlan{}, instrument};
                proposal.close_instrument_at(*instrument, event.envelope.effective_at);
                return Outcome::success(std::move(proposal));
            }

            if (const auto* settlement = std::get_if<LifecycleObligationSettlementEvent>(&event.payload)) {
                if (!ledger.obligation(settlement->obligation)) {
                    return fail(event, instrument, LifecyclePreparationIssue::MissingLifecycleReference);
                }
                LifecyclePostingPlan plan;
                plan.obligations.emplace_back(SettleLifecycleObligation{settlement->obligation});
                return Outcome::success(Proposal{std::move(plan)});
            }
            return fail(event, instrument, LifecyclePreparationIssue::UnsupportedPayload);
        }

        /// This built-in model has no private state to commit.
        static void commit([[maybe_unused]] const Proposal &proposal) noexcept {}

    private:
        [[nodiscard]] static std::optional<InstrumentId> one_instrument(
            const InstrumentLifecycleEvent& event) noexcept {
            if (std::ranges::find(event.envelope.affected_instruments,
                                  event.envelope.terms_instrument_id) ==
                event.envelope.affected_instruments.end()) {
                return std::nullopt;
            }
            return event.envelope.terms_instrument_id;
        }

        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> fail(
            const InstrumentLifecycleEvent& event, const std::optional<InstrumentId> instrument,
            const LifecyclePreparationIssue issue) {
            return Result<Proposal, LifecycleDiagnostic>::failure(
                LifecycleDiagnostic{.event = event.envelope.key,
                                    .instrument_id = instrument,
                                    .issue = issue});
        }
    };

}  // namespace orvyquant

#endif
