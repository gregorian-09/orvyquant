#ifndef ORVYQUANT_ENGINE_STOCK_LIFECYCLE_MODEL_HPP
#define ORVYQUANT_ENGINE_STOCK_LIFECYCLE_MODEL_HPP

#include "orvyquant/engine/headers/instrument_lifecycle_model.hpp"

namespace orvyquant {

    /// Built-in stock split and cash-distribution behavior approved for the initial profile.
    class StockLifecycleModel {
    public:
        using Proposal = InstrumentLifecycleProposal;

        /**
         * @brief Prepares a split, distribution entitlement, or payment.
         * @param event Normalized source event with an eligible-position snapshot where required.
         * @param terms Effective stock terms.
         * @param ledger Read-only positions, cash, and outstanding receivables.
         * @return Side-effect-free posting plan or a diagnostic requiring user input.
         */
        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> prepare(
            const InstrumentLifecycleEvent& event, const InstrumentTermsRevision& terms,
            const PortfolioLedger& ledger) {
            using Outcome = Result<Proposal, LifecycleDiagnostic>;
            const auto instrument = single_instrument(event);
            if (!instrument || *instrument != terms.terms.instrument_id ||
                !std::holds_alternative<StockInstrumentTerms>(terms.family_terms) ||
                terms.terms.asset_class != AssetClass::Stock ||
                terms.terms.quantity_decimal_places > max_quantity_decimal_places) {
                return failure(event, instrument, LifecyclePreparationIssue::WrongInstrumentFamily);
            }
            if (event.envelope.action != LifecycleRevisionAction::Original) {
                return failure(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }

            if (const auto* split = std::get_if<StockSplitEvent>(&event.payload)) {
                return prepare_split(event, *instrument, terms.terms, *split, ledger);
            }
            if (const auto* entitlement = std::get_if<CashDistributionEntitlementEvent>(&event.payload)) {
                return prepare_entitlement(event, *instrument, terms.terms, *entitlement);
            }
            if (const auto* payment = std::get_if<CashDistributionPaymentEvent>(&event.payload)) {
                const auto* entitlement = ledger.lifecycle_event(payment->entitlement);
                if (entitlement == nullptr || entitlement->envelope.terms_instrument_id != *instrument ||
                    !std::holds_alternative<CashDistributionEntitlementEvent>(entitlement->payload) ||
                    !ledger.receivable(payment->entitlement)) {
                    return failure(event, instrument, LifecyclePreparationIssue::MissingLifecycleReference);
                }
                LifecyclePostingPlan plan;
                plan.receivables.emplace_back(PayLifecycleReceivable{payment->entitlement});
                return Outcome::success(Proposal{std::move(plan)});
            }
            return failure(event, instrument, LifecyclePreparationIssue::UnsupportedPayload);
        }

        /// This built-in model has no private state to commit.
        static void commit([[maybe_unused]] const Proposal &proposal) noexcept {}

    private:
        [[nodiscard]] static std::optional<InstrumentId> single_instrument(
            const InstrumentLifecycleEvent& event) noexcept {
            if (std::ranges::find(event.envelope.affected_instruments,
                                  event.envelope.terms_instrument_id) ==
                event.envelope.affected_instruments.end()) {
                return std::nullopt;
            }
            return event.envelope.terms_instrument_id;
        }

        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> failure(
            const InstrumentLifecycleEvent& event, const std::optional<InstrumentId> instrument,
            const LifecyclePreparationIssue issue) {
            return Result<Proposal, LifecycleDiagnostic>::failure(
                LifecycleDiagnostic{.event = event.envelope.key,
                                    .instrument_id = instrument,
                                    .issue = issue});
        }

        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> prepare_split(
            const InstrumentLifecycleEvent& event, const InstrumentId instrument,
            const CommonInstrumentTerms& terms, const StockSplitEvent& split,
            const PortfolioLedger& ledger) {
            using Outcome = Result<Proposal, LifecycleDiagnostic>;
            if (split.new_units_numerator == 0 || split.old_units_denominator == 0) {
                return failure(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }
            if (split.cash_in_lieu_price_per_whole_unit &&
                (split.cash_in_lieu_price_per_whole_unit->scaled_units() <= 0 ||
                 split.cash_in_lieu_price_per_whole_unit->currency_id() != terms.pricing_currency_id)) {
                return failure(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }
            LifecyclePostingPlan plan;
            const auto position = ledger.position(instrument);
            if (position && position->quantity().scaled_units() != 0) {
                const auto transformed = detail::checked_unsigned_product_divide(
                    position->quantity().scaled_units(), split.new_units_numerator,
                    split.old_units_denominator);
                if (!transformed) {
                    return failure(event, instrument, LifecyclePreparationIssue::ArithmeticOutOfRange);
                }
                if (transformed->remainder != 0) {
                    if (!split.cash_in_lieu_price_per_whole_unit) {
                        return failure(event, instrument,
                            LifecyclePreparationIssue::UnresolvedFractionalQuantity);
                    }
                    std::uint64_t units_per_whole = 1;
                    for (std::uint8_t place = 0; place < terms.quantity_decimal_places; ++place) {
                        units_per_whole *= 10;
                    }
                    if (split.old_units_denominator >
                        std::numeric_limits<std::uint64_t>::max() / units_per_whole) {
                        return failure(event, instrument, LifecyclePreparationIssue::ArithmeticOutOfRange);
                    }
                    const auto fractional_divisor = split.old_units_denominator * units_per_whole;
                    const auto cash_units = checked_amount_for_ratio(
                        split.cash_in_lieu_price_per_whole_unit->scaled_units(), transformed->remainder,
                        fractional_divisor, position->side() == PositionSide::Short,
                        split.cash_in_lieu_rounding);
                    if (!cash_units) {
                        return failure(event, instrument, LifecyclePreparationIssue::ArithmeticOutOfRange);
                    }
                    const auto amount = Money::from_scaled_units(
                        split.cash_in_lieu_price_per_whole_unit->currency_id(), *cash_units,
                        split.cash_in_lieu_price_per_whole_unit->decimal_places());
                    if (!amount) {
                        return failure(event, instrument, LifecyclePreparationIssue::ArithmeticOutOfRange);
                    }
                    if (amount->scaled_units() != 0) {
                        plan.cash.push_back({*amount});
                    }
                }

                const auto current = position->quantity().scaled_units();
                if (current != transformed->quotient) {
                    const auto delta = current < transformed->quotient
                        ? transformed->quotient - current : current - transformed->quotient;
                    const bool grows = current < transformed->quotient;
                    auto direction = position->side();
                    if (!grows) {
                        direction = position->side() == PositionSide::Long
                                            ? PositionSide::Short
                                            : PositionSide::Long;
                    }
                    const auto quantity = Quantity::from_scaled_units(delta);
                    if (!quantity || direction == PositionSide::Flat) {
                        return failure(event, instrument, LifecyclePreparationIssue::ArithmeticOutOfRange);
                    }
                    plan.positions.push_back({instrument, direction, *quantity});
                }
            }
            return Outcome::success(Proposal{std::move(plan), instrument});
        }

        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> prepare_entitlement(
            const InstrumentLifecycleEvent& event, const InstrumentId instrument,
            const CommonInstrumentTerms& terms, const CashDistributionEntitlementEvent& entitlement) {
            using Outcome = Result<Proposal, LifecycleDiagnostic>;
            if (entitlement.quantity_decimal_places != terms.quantity_decimal_places ||
                entitlement.eligible_position.decimal_places != terms.quantity_decimal_places ||
                (entitlement.eligible_position.negative && entitlement.eligible_position.scaled_units == 0) ||
                entitlement.payable_at < event.envelope.effective_at) {
                return failure(event, instrument, LifecyclePreparationIssue::InvalidEventData);
            }
            const auto amount_units = checked_amount_for_quantity(
                entitlement.amount_per_whole_unit.scaled_units(),
                entitlement.eligible_position.scaled_units,
                entitlement.quantity_decimal_places,
                entitlement.eligible_position.negative, entitlement.rounding);
            if (!amount_units) {
                return failure(event, instrument, LifecyclePreparationIssue::ArithmeticOutOfRange);
            }
            const auto amount = Money::from_scaled_units(
                entitlement.amount_per_whole_unit.currency_id(), *amount_units,
                entitlement.amount_per_whole_unit.decimal_places());
            if (!amount) {
                return failure(event, instrument, LifecyclePreparationIssue::ArithmeticOutOfRange);
            }
            LifecyclePostingPlan plan;
            plan.receivables.emplace_back(CreateLifecycleReceivable{
                .id = event.envelope.key,
                .amount = *amount,
                .due_at = entitlement.payable_at});
            return Outcome::success(Proposal{std::move(plan)});
        }
    };

}  // namespace orvyquant

#endif
