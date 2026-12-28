#ifndef ORVYQUANT_ENGINE_OPTION_LIFECYCLE_MODEL_HPP
#define ORVYQUANT_ENGINE_OPTION_LIFECYCLE_MODEL_HPP

#include "orvyquant/engine/headers/instrument_lifecycle_model.hpp"

namespace orvyquant {

    /// Built-in explicit option exercise, assignment, expiry, and due-leg settlement behavior.
    class OptionLifecycleModel {
    public:
        using Proposal = InstrumentLifecycleProposal;

        /**
         * @brief Converts explicit option outcomes into position and deferred-leg postings.
         * @param event Exercise, assignment, expiration, or obligation settlement input.
         * @param terms Full option series and deliverable terms.
         * @param ledger Read-only option position and obligations.
         * @return Atomic posting intents or a diagnostic; moneyness is never inferred.
         */
        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> prepare(
            const InstrumentLifecycleEvent& event, const InstrumentTermsRevision& terms,
            const PortfolioLedger& ledger) {
            using Outcome = Result<Proposal, LifecycleDiagnostic>;
            const auto instrument = one_instrument(event);
            const auto* option = std::get_if<OptionInstrumentTerms>(&terms.family_terms);
            if (!instrument || *instrument != terms.terms.instrument_id || option == nullptr ||
                terms.terms.asset_class != AssetClass::Option) {
                return fail(event, instrument, LifecyclePreparationIssue::WrongInstrumentFamily);
            }
            if (event.envelope.action != LifecycleRevisionAction::Original) {
                return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }

            if (const auto* exercise = std::get_if<OptionExerciseEvent>(&event.payload)) {
                if (exercise->settlement_at < event.envelope.effective_at ||
                    event.envelope.effective_at > option->exercise_cutoff ||
                    (option->exercise_style == OptionExerciseStyle::European &&
                     event.envelope.effective_at != option->exercise_cutoff) ||
                    option->exercise_style == OptionExerciseStyle::Bermudan ||
                    option->exercise_style == OptionExerciseStyle::AdapterDefined) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                return prepare_position_outcome(event, *instrument, terms.terms, *option, ledger,
                    exercise->contracts, PositionSide::Long, exercise->settlement_at,
                    exercise->due_legs);
            }
            if (const auto* assignment = std::get_if<OptionAssignmentEvent>(&event.payload)) {
                if (assignment->settlement_at < event.envelope.effective_at ||
                    event.envelope.effective_at > option->exercise_cutoff ||
                    (option->exercise_style == OptionExerciseStyle::European &&
                     event.envelope.effective_at != option->exercise_cutoff) ||
                    option->exercise_style == OptionExerciseStyle::Bermudan ||
                    option->exercise_style == OptionExerciseStyle::AdapterDefined) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                return prepare_position_outcome(event, *instrument, terms.terms, *option, ledger,
                    assignment->contracts, PositionSide::Short, assignment->settlement_at,
                    assignment->due_legs);
            }
            if (const auto* expiry = std::get_if<OptionExpirationEvent>(&event.payload)) {
                auto prepared = prepare_expiration(event, *instrument, terms.terms, *option, ledger, *expiry);
                if (prepared) {
                    prepared.value().close_instrument_at(*instrument, event.envelope.effective_at);
                }
                return prepared;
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

        [[nodiscard]] static Result<LifecyclePositionAdjustment, LifecycleDiagnostic> reduce_position(
            const InstrumentLifecycleEvent& event, const InstrumentId instrument,
            const PortfolioLedger& ledger, const Quantity contracts,
            const PositionSide expected_side, const std::uint8_t quantity_scale) {
            using Outcome = Result<LifecyclePositionAdjustment, LifecycleDiagnostic>;
            const auto fail_adjustment = [&](const LifecyclePreparationIssue issue) {
                return Outcome::failure(LifecycleDiagnostic{.event = event.envelope.key,
                                                           .instrument_id = instrument,
                                                           .issue = issue});
            };
            if (contracts.scaled_units() == 0 || quantity_scale > max_quantity_decimal_places) {
                return fail_adjustment(LifecyclePreparationIssue::InvalidEventData);
            }
            const auto position = ledger.position(instrument);
            if (!position || position->quantity().scaled_units() == 0) {
                return fail_adjustment(LifecyclePreparationIssue::MissingPosition);
            }
            if (position->side() != expected_side ||
                contracts.scaled_units() > position->quantity().scaled_units()) {
                return fail_adjustment(LifecyclePreparationIssue::InsufficientPosition);
            }
            const auto direction = expected_side == PositionSide::Long
                ? PositionSide::Short : PositionSide::Long;
            return Outcome::success({instrument, direction, contracts});
        }

        [[nodiscard]] static Result<std::vector<LifecycleSettlementLeg>, LifecycleDiagnostic>
        deliverable_legs(const InstrumentLifecycleEvent& event, const InstrumentId instrument,
                          const CommonInstrumentTerms& common, const OptionInstrumentTerms& terms,
                          const Quantity contracts, const bool invert) {
            using Outcome = Result<std::vector<LifecycleSettlementLeg>, LifecycleDiagnostic>;
            if (contracts.scaled_units() == 0) {
                return Outcome::failure({.event = event.envelope.key,
                                         .instrument_id = instrument,
                                         .issue = LifecyclePreparationIssue::InvalidEventData});
            }
            std::uint64_t contract_scale = 1;
            for (std::uint8_t place = 0; place < common.quantity_decimal_places; ++place) {
                contract_scale *= 10;
            }
            std::vector<LifecycleSettlementLeg> legs;
            legs.reserve(terms.deliverable.size());
            for (const auto& source_leg : terms.deliverable) {
                const auto result = std::visit([&]<typename Leg>(const Leg& leg)
                    -> Result<LifecycleSettlementLeg, LifecycleDiagnostic> {
                    if constexpr (std::is_same_v<Leg, OptionAssetDeliverable>) {
                        const auto converted = detail::checked_unsigned_product_divide(
                            leg.scaled_quantity, contracts.scaled_units(), contract_scale);
                        if (!converted || converted->remainder != 0 ||
                            leg.quantity_decimal_places > max_quantity_decimal_places) {
                            return Result<LifecycleSettlementLeg, LifecycleDiagnostic>::failure(
                                {.event = event.envelope.key,
                                 .instrument_id = instrument,
                                 .issue = LifecyclePreparationIssue::ArithmeticOutOfRange});
                        }
                        LifecycleAssetLeg output{leg.instrument_id,
                            {converted->quotient, leg.quantity_decimal_places, leg.negative != invert}};
                        return Result<LifecycleSettlementLeg, LifecycleDiagnostic>::success(output);
                    } else {
                        const auto amount_units = checked_amount_for_quantity(
                            leg.amount.scaled_units(), contracts.scaled_units(),
                            common.quantity_decimal_places, invert, terms.settlement_rounding);
                        if (!amount_units) {
                            return Result<LifecycleSettlementLeg, LifecycleDiagnostic>::failure(
                                {.event = event.envelope.key,
                                 .instrument_id = instrument,
                                 .issue = LifecyclePreparationIssue::ArithmeticOutOfRange});
                        }
                        const auto amount = Money::from_scaled_units(leg.amount.currency_id(),
                            *amount_units, leg.amount.decimal_places());
                        if (!amount) {
                            return Result<LifecycleSettlementLeg, LifecycleDiagnostic>::failure(
                                {.event = event.envelope.key,
                                 .instrument_id = instrument,
                                 .issue = LifecyclePreparationIssue::ArithmeticOutOfRange});
                        }
                        return Result<LifecycleSettlementLeg, LifecycleDiagnostic>::success(
                            LifecycleCashLeg{*amount});
                    }
                }, source_leg);
                if (!result) {
                    return Outcome::failure(std::move(result).error());
                }
                legs.push_back(std::move(result).value());
            }
            return Outcome::success(std::move(legs));
        }

        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> prepare_position_outcome(
            const InstrumentLifecycleEvent& event, const InstrumentId instrument,
            const CommonInstrumentTerms& common, const OptionInstrumentTerms& terms,
            const PortfolioLedger& ledger, const Quantity contracts,
            const PositionSide expected_side, const MarketTimestamp settlement_at,
            const std::vector<LifecycleSettlementLeg>& supplied_legs) {
            using Outcome = Result<Proposal, LifecycleDiagnostic>;
            if (common.quantity_decimal_places > max_quantity_decimal_places) {
                return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }
            auto reduction = reduce_position(event, instrument, ledger, contracts,
                                             expected_side, common.quantity_decimal_places);
            if (!reduction) {
                return Outcome::failure(std::move(reduction).error());
            }
            std::vector<LifecycleSettlementLeg> legs;
            if (terms.settlement_type == OptionSettlementType::Cash) {
                legs = supplied_legs;
                if (legs.empty() || std::ranges::any_of(legs, [&](const auto& leg) {
                        const auto* cash = std::get_if<LifecycleCashLeg>(&leg);
                        return !cash || cash->amount.currency_id() != terms.settlement_currency;
                    })) {
                    return fail(event, instrument, LifecyclePreparationIssue::MissingRequiredInput);
                }
            } else if (terms.settlement_type == OptionSettlementType::Physical) {
                const auto prepared = deliverable_legs(event, instrument, common, terms, contracts,
                    expected_side == PositionSide::Short);
                if (!prepared) {
                    return Outcome::failure(std::move(prepared).error());
                }
                legs = std::move(prepared).value();
                if (!supplied_legs.empty() && supplied_legs != legs) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
            } else {
                return fail(event, instrument, LifecyclePreparationIssue::MissingRequiredInput);
            }
            std::erase_if(legs, [](const LifecycleSettlementLeg& leg) {
                const auto* cash = std::get_if<LifecycleCashLeg>(&leg);
                return cash && cash->amount.scaled_units() == 0;
            });
            if (legs.empty() && terms.settlement_type == OptionSettlementType::Physical) {
                return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }
            LifecyclePostingPlan plan;
            plan.positions.push_back(std::move(reduction).value());
            if (!legs.empty()) {
                plan.obligations.emplace_back(CreateLifecycleObligation{
                    .id = event.envelope.key, .due_at = settlement_at, .legs = std::move(legs)});
            }
            return Outcome::success(Proposal{std::move(plan)});
        }

        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> prepare_expiration(
            const InstrumentLifecycleEvent& event, const InstrumentId instrument,
            const CommonInstrumentTerms& common, const OptionInstrumentTerms& terms,
            const PortfolioLedger& ledger, const OptionExpirationEvent& expiry) {
            using Outcome = Result<Proposal, LifecycleDiagnostic>;
            if (expiry.outcome == OptionExpirationEvent::Outcome::Unresolved) {
                return fail(event, instrument, LifecyclePreparationIssue::UnresolvedExpirationOutcome);
            }
            if (event.envelope.effective_at != terms.expires_at ||
                expiry.settlement_at < event.envelope.effective_at) {
                return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }
            const auto current = ledger.position(instrument);
            if (!current || current->quantity().scaled_units() == 0) {
                return fail(event, instrument, LifecyclePreparationIssue::MissingPosition);
            }
            if (expiry.outcome == OptionExpirationEvent::Outcome::Worthless) {
                if (!expiry.due_legs.empty()) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                const auto reduction = reduce_position(event, instrument, ledger, expiry.contracts,
                    current->side(), common.quantity_decimal_places);
                if (!reduction) {
                    return Outcome::failure(std::move(reduction).error());
                }
                LifecyclePostingPlan plan;
                plan.positions.push_back(reduction.value());
                return Outcome::success(Proposal{std::move(plan)});
            }
            if (expiry.outcome == OptionExpirationEvent::Outcome::Exercised) {
                if (event.envelope.effective_at > terms.exercise_cutoff ||
                    (terms.exercise_style == OptionExerciseStyle::European &&
                     event.envelope.effective_at != terms.exercise_cutoff) ||
                    terms.exercise_style == OptionExerciseStyle::Bermudan ||
                    terms.exercise_style == OptionExerciseStyle::AdapterDefined) {
                    return fail(event, instrument, LifecyclePreparationIssue::InvalidEventData);
                }
                return prepare_position_outcome(event, instrument, common, terms, ledger,
                    expiry.contracts, PositionSide::Long, expiry.settlement_at, expiry.due_legs);
            }
            if (expiry.outcome == OptionExpirationEvent::Outcome::Assigned) {
                return prepare_position_outcome(event, instrument, common, terms, ledger,
                    expiry.contracts, PositionSide::Short, expiry.settlement_at, expiry.due_legs);
            }
            if (expiry.outcome != OptionExpirationEvent::Outcome::CashSettled ||
                terms.settlement_type != OptionSettlementType::Cash || expiry.due_legs.empty() ||
                std::ranges::any_of(expiry.due_legs, [&](const auto& leg) {
                    const auto* cash = std::get_if<LifecycleCashLeg>(&leg);
                    return !cash || cash->amount.currency_id() != terms.settlement_currency;
                })) {
                return fail(event, instrument, LifecyclePreparationIssue::MissingRequiredInput);
            }
            const auto reduction = reduce_position(event, instrument, ledger, expiry.contracts,
                current->side(), common.quantity_decimal_places);
            if (!reduction) {
                return Outcome::failure(std::move(reduction).error());
            }
            LifecyclePostingPlan plan;
            plan.positions.push_back(reduction.value());
            auto legs = expiry.due_legs;
            std::erase_if(legs, [](const LifecycleSettlementLeg& leg) {
                const auto* cash = std::get_if<LifecycleCashLeg>(&leg);
                return cash && cash->amount.scaled_units() == 0;
            });
            if (!legs.empty()) {
                plan.obligations.emplace_back(CreateLifecycleObligation{
                    .id = event.envelope.key, .due_at = expiry.settlement_at, .legs = std::move(legs)});
            }
            return Outcome::success(Proposal{std::move(plan)});
        }
    };

}  // namespace orvyquant

#endif
