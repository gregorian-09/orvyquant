#ifndef ORVYQUANT_ENGINE_FX_LIFECYCLE_MODEL_HPP
#define ORVYQUANT_ENGINE_FX_LIFECYCLE_MODEL_HPP

#include "orvyquant/engine/headers/instrument_lifecycle_model.hpp"

namespace orvyquant {

    /// Built-in product-specific FX settlement inputs; it never assumes a shared T+2 rule.
    class FxLifecycleModel {
    public:
        using Proposal = InstrumentLifecycleProposal;

        /**
         * @brief Prepares deliverable-spot legs, tom/next rolls, and explicit NDF outcomes.
         * @param event Normalized FX lifecycle or value-date event.
         * @param terms Product-specific FX terms and currencies.
         * @param ledger Read-only cash and due-obligation state.
         * @return Deferred cash obligations, supplied cash postings, or a missing-input diagnostic.
         */
        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> prepare(
            const InstrumentLifecycleEvent& event, const InstrumentTermsRevision& terms,
            const PortfolioLedger& ledger) {
            using Outcome = Result<Proposal, LifecycleDiagnostic>;
            const auto instrument = one_instrument(event);
            if (!instrument || *instrument != terms.terms.instrument_id ||
                terms.terms.asset_class != AssetClass::Forex) {
                return fail(event, instrument, LifecyclePreparationIssue::WrongInstrumentFamily);
            }
            if (event.envelope.action != LifecycleRevisionAction::Original) {
                return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }

            if (const auto* spot = std::get_if<FxDeliverableSpotTradeEvent>(&event.payload)) {
                const auto* spot_terms = std::get_if<DeliverableSpotTerms>(&terms.family_terms);
                if (spot_terms == nullptr) {
                    if (const auto* rolling = std::get_if<RollingSpotTerms>(&terms.family_terms)) {
                        spot_terms = &rolling->spot;
                    }
                }
                const auto* fill = ledger.execution_fill(spot->execution_id);
                if (fill == nullptr) {
                    return fail(event, instrument, LifecyclePreparationIssue::MissingLifecycleReference);
                }
                if (spot_terms == nullptr || fill->instrument_id() != *instrument ||
                    !valid_spot_legs(spot_terms->base_currency, spot_terms->quote_currency,
                        spot->legs, fill->side()) ||
                    event.envelope.effective_at != fill->executed_at() ||
                    spot->value_at < fill->executed_at()) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                std::vector<LifecycleSettlementLeg> legs;
                legs.reserve(spot->legs.size());
                for (const auto& leg : spot->legs) {
                    legs.emplace_back(leg);
                }
                LifecyclePostingPlan plan;
                plan.obligations.emplace_back(CreateLifecycleObligation{
                    .id = event.envelope.key, .due_at = spot->value_at, .legs = std::move(legs)});
                return Outcome::success(Proposal{std::move(plan)});
            }

            if (const auto* rollover = std::get_if<FxTomNextRolloverEvent>(&event.payload)) {
                const auto* rolling = std::get_if<RollingSpotTerms>(&terms.family_terms);
                const auto obligation = ledger.obligation(rollover->obligation);
                if (rolling == nullptr || !obligation ||
                    obligation->due_at != rollover->previous_value_date ||
                    rollover->next_value_date <= rollover->previous_value_date ||
                    std::ranges::any_of(rollover->adjustment_legs, [&](const auto& leg) {
                        const auto currency = leg.amount.currency_id();
                        return currency != rolling->spot.base_currency && currency != rolling->spot.quote_currency;
                    })) {
                    return fail(event, instrument, LifecyclePreparationIssue::MissingLifecycleReference);
                }
                LifecyclePostingPlan plan;
                plan.obligations.emplace_back(RollLifecycleObligation{
                    .id = rollover->obligation,
                    .previous_due_at = rollover->previous_value_date,
                    .next_due_at = rollover->next_value_date});
                for (const auto& leg : rollover->adjustment_legs) {
                    plan.cash.push_back({leg.amount});
                }
                return Outcome::success(Proposal{std::move(plan)});
            }

            if (const auto* fixing = std::get_if<FxNdfFixingEvent>(&event.payload)) {
                if (!std::holds_alternative<NonDeliverableForwardTerms>(terms.family_terms)) {
                    return fail(event, instrument, LifecyclePreparationIssue::WrongInstrumentFamily);
                }
                if (fixing->fixing_rate.scaled_units() <= 0 ||
                    fixing->fixing_at != event.envelope.effective_at ||
                    fixing->fixing_at > event.envelope.known_at) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                return Outcome::success(Proposal{LifecyclePostingPlan{}});
            }

            if (const auto* settlement = std::get_if<FxNdfSettlementEvent>(&event.payload)) {
                const auto* ndf = std::get_if<NonDeliverableForwardTerms>(&terms.family_terms);
                const auto* fixing = ledger.lifecycle_event(settlement->fixing);
                if (ndf == nullptr || fixing == nullptr ||
                    fixing->envelope.terms_instrument_id != *instrument ||
                    !std::holds_alternative<FxNdfFixingEvent>(fixing->payload)) {
                    return fail(event, instrument, LifecyclePreparationIssue::MissingLifecycleReference);
                }
                if (event.envelope.effective_at < std::get<FxNdfFixingEvent>(fixing->payload).fixing_at) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                if (!settlement->authoritative_amount) {
                    return fail(event, instrument, LifecyclePreparationIssue::UnresolvedNdfSettlement);
                }
                if (settlement->authoritative_amount->currency_id() != ndf->settlement_currency) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                LifecyclePostingPlan plan;
                if (settlement->authoritative_amount->scaled_units() != 0) {
                    plan.cash.push_back({*settlement->authoritative_amount});
                }
                return Outcome::success(Proposal{std::move(plan)});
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

        [[nodiscard]] static bool valid_spot_legs(const CurrencyId base,
            const CurrencyId quote, const std::vector<LifecycleCashLeg>& legs,
            const OrderSide side) noexcept {
            if (base == quote || legs.size() != 2) {
                return false;
            }
            bool found_base = false;
            bool found_quote = false;
            std::optional<std::int64_t> base_units;
            std::optional<std::int64_t> quote_units;
            for (const auto& leg : legs) {
                const auto currency = leg.amount.currency_id();
                if (currency == base && !found_base) {
                    found_base = true;
                    base_units = leg.amount.scaled_units();
                } else if (currency == quote && !found_quote) {
                    found_quote = true;
                    quote_units = leg.amount.scaled_units();
                } else {
                    return false;
                }
            }
            return found_base && found_quote && base_units && quote_units &&
                   *base_units != 0 && *quote_units != 0 &&
                   ((*base_units < 0) != (*quote_units < 0)) &&
                   ((*base_units > 0) == (side == OrderSide::Buy));
        }
    };

}  // namespace orvyquant

#endif
