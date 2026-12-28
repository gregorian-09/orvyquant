#ifndef ORVYQUANT_ENGINE_BUILT_IN_INSTRUMENT_LIFECYCLE_MODEL_HPP
#define ORVYQUANT_ENGINE_BUILT_IN_INSTRUMENT_LIFECYCLE_MODEL_HPP

#include "orvyquant/engine/headers/lifecycle_models/futures_lifecycle_model.hpp"
#include "orvyquant/engine/headers/lifecycle_models/fx_lifecycle_model.hpp"
#include "orvyquant/engine/headers/lifecycle_models/option_lifecycle_model.hpp"
#include "orvyquant/engine/headers/lifecycle_models/stock_lifecycle_model.hpp"

namespace orvyquant {

    /// Routes the built-in stock, futures, option, and FX models from each event's point-in-time terms.
    class BuiltInInstrumentLifecycleModel {
    public:
        using Proposal = InstrumentLifecycleProposal;

        /// Selects the matching built-in family behavior without storing per-event state.
        [[nodiscard]] static Result<Proposal, LifecycleDiagnostic> prepare(
            const InstrumentLifecycleEvent& event, const InstrumentTermsRevision& terms,
            const PortfolioLedger& ledger) {
            return std::visit([&]<typename Family>(const Family&) -> Result<Proposal, LifecycleDiagnostic> {
                if constexpr (std::is_same_v<Family, StockInstrumentTerms>) {
                    return StockLifecycleModel::prepare(event, terms, ledger);
                } else if constexpr (std::is_same_v<Family, FuturesInstrumentTerms>) {
                    return FuturesLifecycleModel::prepare(event, terms, ledger);
                } else if constexpr (std::is_same_v<Family, OptionInstrumentTerms>) {
                    return OptionLifecycleModel::prepare(event, terms, ledger);
                } else if constexpr (std::is_same_v<Family, DeliverableSpotTerms> ||
                                     std::is_same_v<Family, RollingSpotTerms> ||
                                     std::is_same_v<Family, NonDeliverableForwardTerms>) {
                    return FxLifecycleModel::prepare(event, terms, ledger);
                } else {
                    return Result<Proposal, LifecycleDiagnostic>::failure(
                        {.event = event.envelope.key,
                         .instrument_id = terms.terms.instrument_id,
                         .issue = LifecyclePreparationIssue::UnsupportedPayload});
                }
            }, terms.family_terms);
        }

        /// The built-in family models retain no staged state.
        static void commit([[maybe_unused]] const Proposal &proposal) noexcept {}
    };

}  // namespace orvyquant

#endif
