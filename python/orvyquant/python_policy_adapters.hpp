#ifndef ORVYQUANT_PYTHON_POLICY_ADAPTERS_HPP
#define ORVYQUANT_PYTHON_POLICY_ADAPTERS_HPP

#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/variant.h>
#include <nanobind/stl/vector.h>

#include "orvyquant/engine/headers/engine.hpp"
#include "orvyquant/engine/headers/instrument_lifecycle_model.hpp"
#include "orvyquant/domain/headers/accounting/cost_basis.hpp"
#include "orvyquant/domain/headers/execution/next_quote_midpoint.hpp"
#include "orvyquant/domain/headers/results/trade_analysis.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

    namespace orvyquant_python_detail {

        namespace nb = nanobind;

        /** @brief Copies common point-in-time terms needed by a Python validator. */
        struct InstrumentTermsView {
            std::uint32_t instrument_id{};
            std::uint8_t asset_class{};
            std::uint32_t pricing_currency_id{};
            std::uint8_t price_decimal_places{};
            std::uint32_t quantity_unit_id{};
            std::uint8_t quantity_decimal_places{};
            std::optional<orvyquant::TickSize> tick_size;
            std::optional<orvyquant::Quantity> quantity_increment;
            std::uint64_t version{};
            orvyquant::MarketTimestamp known_at{};
            orvyquant::MarketTimestamp effective_at{};
        };

        /** @brief Python-safe copy of the order-acceptance cutoff passed to a fill policy. */
        class OrderAcceptanceCutoffView {
        public:
            explicit OrderAcceptanceCutoffView(const orvyquant::OrderAcceptanceCutoff cutoff) noexcept
                : cutoff_{cutoff} {}

            [[nodiscard]] bool includes(const std::uint64_t order_id) const noexcept {
                return order_id != 0 && cutoff_.includes(orvyquant::OrderId{order_id});
            }

        private:
            orvyquant::OrderAcceptanceCutoff cutoff_;
        };

        /** @brief Owned source metadata supplied to a Python stop-trigger policy. */
        struct StopTriggerMetadataView {
            std::vector<std::uint32_t> declared_feed_order;
            std::optional<std::uint32_t> source_feed_id;
            std::optional<std::uint64_t> source_row;
            std::uint64_t processing_sequence{};
        };

        /** @brief Adapts staged Python trigger proposals with native no-throw commit. */
        class StopTriggerPolicyAdapter {
        public:
            struct Proposal {
                orvyquant::StopTriggerDecision selected_decision;
                nb::object next_state;

                [[nodiscard]] orvyquant::StopTriggerDecision decision() const noexcept {
                    return selected_decision;
                }
            };

            explicit StopTriggerPolicyAdapter(nb::object policy) : policy_{std::move(policy)} {
                if (policy_.is_none()) {
                    return;
                }
                if (!nb::hasattr(policy_, "prepare") ||
                    PyCallable_Check(policy_.attr("prepare").ptr()) == 0 ||
                    !nb::hasattr(policy_, "required_capability")) {
                    throw nb::type_error(
                            "stop_trigger_policy must provide prepare() and required_capability");
                }
                required_capability_ = nb::cast<orvyquant::ReplayDataCapability>(
                        policy_.attr("required_capability"));
                if (!valid_capability(required_capability_)) {
                    throw nb::value_error("stop_trigger_policy.required_capability is invalid");
                }
                state_ = nb::hasattr(policy_, "initial_state")
                                 ? nb::borrow<nb::object>(policy_.attr("initial_state"))
                                 : nb::none();
            }

            [[nodiscard]] orvyquant::ReplayDataCapability
            required_capabilities(const orvyquant::OrderRequest &) const noexcept {
                return required_capability_;
            }

            [[nodiscard]] orvyquant::Result<Proposal, orvyquant::StopTriggerPolicyFailure>
            prepare(const orvyquant::WorkingOrder &order, const orvyquant::ReplayEvent &event,
                    const orvyquant::ReplayDispatchMetadata &metadata) {
                using Outcome =
                        orvyquant::Result<Proposal, orvyquant::StopTriggerPolicyFailure>;
                if (policy_.is_none()) {
                    return Outcome::failure(orvyquant::StopTriggerPolicyFailure::ModelFailure);
                }
                auto owned_order = order;
                auto owned_event = event;
                auto owned_metadata = metadata_view(metadata);
                auto copied_state = nb::module_::import_("copy").attr("deepcopy")(state_);
                const auto prepared = policy_.attr("prepare")(
                        nb::cast(std::move(owned_order)), nb::cast(std::move(owned_event)),
                        nb::cast(std::move(owned_metadata)), std::move(copied_state));
                if (prepared.is_none() || !nb::isinstance<nb::tuple>(prepared) ||
                    nb::len(prepared) != 2) {
                    return Outcome::failure(orvyquant::StopTriggerPolicyFailure::ModelFailure);
                }
                const auto values = nb::cast<nb::tuple>(prepared);
                return Outcome::success(Proposal{
                        .selected_decision = nb::cast<orvyquant::StopTriggerDecision>(values[0]),
                        .next_state = nb::borrow<nb::object>(values[1]),
                });
            }

            void commit(Proposal &&proposal) noexcept {
                static_assert(std::is_nothrow_swappable_v<nb::object>);
                std::swap(state_, proposal.next_state);
            }

        private:
            [[nodiscard]] static bool valid_capability(
                    const orvyquant::ReplayDataCapability capability) noexcept {
                switch (capability) {
                case orvyquant::ReplayDataCapability::None:
                case orvyquant::ReplayDataCapability::CompletedBars:
                case orvyquant::ReplayDataCapability::TopOfBookQuotes:
                case orvyquant::ReplayDataCapability::TradePrints:
                case orvyquant::ReplayDataCapability::DepthBooks:
                case orvyquant::ReplayDataCapability::MarketObservations:
                case orvyquant::ReplayDataCapability::BarOpenEvents:
                case orvyquant::ReplayDataCapability::InstrumentLifecycleEvents:
                    return true;
                }
                return false;
            }

            [[nodiscard]] static StopTriggerMetadataView metadata_view(
                    const orvyquant::ReplayDispatchMetadata &metadata) {
                StopTriggerMetadataView view{};
                view.declared_feed_order.reserve(metadata.declared_feed_order.size());
                for (const auto feed : metadata.declared_feed_order) {
                    view.declared_feed_order.push_back(feed.value());
                }
                if (metadata.source) {
                    view.source_feed_id = metadata.source->feed.value();
                    view.source_row = metadata.source->row;
                }
                view.processing_sequence = metadata.processing_sequence;
                return view;
            }

            nb::object policy_;
            nb::object state_{nb::none()};
            orvyquant::ReplayDataCapability required_capability_{
                    orvyquant::ReplayDataCapability::None};
        };

        /** @brief Adapts the pure custom L2 replenishment function to the native contract. */
        class DepthReplenishmentPolicyAdapter {
        public:
            explicit DepthReplenishmentPolicyAdapter(nb::object policy)
                : policy_{std::move(policy)} {
                if (PyCallable_Check(policy_.ptr()) == 0) {
                    throw nb::type_error("replenishment_policy must be callable");
                }
            }

            [[nodiscard]] orvyquant::Quantity operator()(
                    const orvyquant::DepthReplenishmentInput &input) const {
                return nb::cast<orvyquant::Quantity>(policy_(nb::cast(input)));
            }

        private:
            nb::object policy_;
        };

        /** @brief Converts a Python batch arbitration callback to the native no-throw contract. */
        class IntentArbitratorAdapter {
        public:
            explicit IntentArbitratorAdapter(nb::object policy) : policy_{std::move(policy)} {
                if (!nb::hasattr(policy_, "resolve") ||
                    PyCallable_Check(policy_.attr("resolve").ptr()) == 0) {
                    throw nb::type_error("arbitrator must provide callable resolve()");
                }
            }

            [[nodiscard]] orvyquant::Result<std::vector<std::size_t>,
                                            orvyquant::IntentArbitrationError>
            resolve(const std::span<const orvyquant::RiskCandidate> candidates,
                    const std::span<const orvyquant::IntentConflictPair> conflicts) const noexcept {
                using Outcome = orvyquant::Result<std::vector<std::size_t>,
                                                  orvyquant::IntentArbitrationError>;
                try {
                    const auto candidate_values = std::vector<orvyquant::RiskCandidate>{
                            candidates.begin(), candidates.end()};
                    const auto conflict_values = std::vector<orvyquant::IntentConflictPair>{
                            conflicts.begin(), conflicts.end()};
                    const auto selected = policy_.attr("resolve")(
                            nb::cast(candidate_values), nb::cast(conflict_values));
                    return Outcome::success(nb::cast<std::vector<std::size_t>>(selected));
                } catch (...) {
                    PyErr_Clear();
                    return Outcome::failure(orvyquant::IntentArbitrationError::PolicyFailure);
                }
            }

        private:
            nb::object policy_;
        };

        /** @brief Stages Python lifecycle state and publishes it after native accounting commits. */
        class InstrumentLifecycleModelAdapter {
        public:
            struct Proposal {
                orvyquant::InstrumentLifecycleProposal native;
                nb::object next_state;

                [[nodiscard]] const orvyquant::LifecyclePostingPlan &postings() const noexcept {
                    return native.postings();
                }
                [[nodiscard]] std::optional<orvyquant::InstrumentId>
                cancel_orders_for_instrument() const noexcept {
                    return native.cancel_orders_for_instrument();
                }
                [[nodiscard]] std::optional<orvyquant::InstrumentLifecycleCutoff>
                trading_cutoff() const noexcept {
                    return native.trading_cutoff();
                }
            };

            explicit InstrumentLifecycleModelAdapter(nb::object policy)
                : policy_{std::move(policy)} {
                if (!nb::hasattr(policy_, "prepare") ||
                    PyCallable_Check(policy_.attr("prepare").ptr()) == 0) {
                    throw nb::type_error("lifecycle_model must provide callable prepare()");
                }
                state_ = nb::hasattr(policy_, "initial_state")
                                 ? nb::borrow<nb::object>(policy_.attr("initial_state"))
                                 : nb::none();
            }

            [[nodiscard]] orvyquant::Result<Proposal, orvyquant::LifecycleDiagnostic>
            prepare(const orvyquant::InstrumentLifecycleEvent &event,
                    const orvyquant::InstrumentTermsRevision &terms,
                    const orvyquant::PortfolioLedger &ledger) const {
                using Outcome = orvyquant::Result<Proposal, orvyquant::LifecycleDiagnostic>;
                try {
                    const auto next_input = nb::module_::import_("copy").attr("deepcopy")(state_);
                    const auto prepared = policy_.attr("prepare")(
                            nb::cast(event), terms_view(terms), ledger_snapshot(ledger), next_input);
                    if (!nb::isinstance<nb::tuple>(prepared) || nb::len(prepared) != 2) {
                        return Outcome::failure(diagnostic(event));
                    }
                    const auto values = nb::cast<nb::tuple>(prepared);
                    auto native = nb::cast<orvyquant::InstrumentLifecycleProposal>(
                            values.attr("__getitem__")(0));
                    auto next_state = values.attr("__getitem__")(1);
                    return Outcome::success(Proposal{
                            .native = std::move(native),
                            .next_state = std::move(next_state),
                    });
                } catch (...) {
                    PyErr_Clear();
                    return Outcome::failure(diagnostic(event));
                }
            }

            void commit(Proposal &&proposal) noexcept {
                static_assert(std::is_nothrow_move_assignable_v<nb::object>);
                state_ = std::move(proposal.next_state);
            }

        private:
            template <typename Value>
            static void dict_set(nb::dict &target, const char *key, Value &&value) {
                target.attr("__setitem__")(key, std::forward<Value>(value));
            }

            [[nodiscard]] static orvyquant::LifecycleDiagnostic diagnostic(
                    const orvyquant::InstrumentLifecycleEvent &event) noexcept {
                return orvyquant::LifecycleDiagnostic{
                        .event = event.envelope.key,
                        .instrument_id = event.envelope.terms_instrument_id,
                        .issue = orvyquant::LifecyclePreparationIssue::InvalidEventData,
                };
            }

            [[nodiscard]] static nb::dict terms_view(
                    const orvyquant::InstrumentTermsRevision &revision) {
                auto output = nb::dict();
                dict_set(output, "instrument_id",
                         static_cast<std::uint32_t>(revision.terms.instrument_id));
                dict_set(output, "asset_class",
                         static_cast<std::uint8_t>(revision.terms.asset_class));
                dict_set(output, "pricing_currency_id",
                         static_cast<std::uint32_t>(revision.terms.pricing_currency_id));
                dict_set(output, "price_scale", nb::cast(revision.terms.price_scale));
                dict_set(output, "quantity_unit_id",
                         static_cast<std::uint32_t>(revision.terms.quantity_unit_id));
                dict_set(output, "quantity_decimal_places",
                         revision.terms.quantity_decimal_places);
                dict_set(output, "version", revision.version);
                dict_set(output, "known_at", nb::cast(revision.known_at));
                dict_set(output, "effective_at", nb::cast(revision.effective_at));
                std::visit([&]<typename Family>(const Family &family) {
                    if constexpr (std::same_as<Family, orvyquant::CustomInstrumentTerms>) {
                        dict_set(output, "family_key", family.family_key);
                        dict_set(output, "normalized_metadata", family.normalized_metadata);
                    }
                },
                           revision.family_terms);
                return output;
            }

            [[nodiscard]] static nb::dict ledger_snapshot(
                    const orvyquant::PortfolioLedger &ledger) {
                auto output = nb::dict();
                auto cash = nb::list();
                auto positions = nb::list();
                if (!ledger.visit_cash_balances([&cash](const auto &currency, const auto &amount) {
                        cash.append(nb::make_tuple(static_cast<std::uint32_t>(currency),
                                                   nb::cast(amount)));
                    }) ||
                    !ledger.visit_positions([&positions](const auto &instrument,
                                                         const auto &position) {
                        positions.append(nb::make_tuple(static_cast<std::uint32_t>(instrument),
                                                        nb::cast(position)));
                    })) {
                    throw std::runtime_error("lifecycle ledger snapshot is unavailable");
                }
                dict_set(output, "cash", std::move(cash));
                dict_set(output, "positions", std::move(positions));
                return output;
            }

            nb::object policy_;
            mutable nb::object state_{nb::none()};
        };

        /** @brief Adapts Python cost-basis state through a native no-throw commit. */
        class TransactionalCostBasisModelAdapter {
        public:
            struct Proposal {
                nb::object next_state;
                std::uint64_t version{};
            };

            using proposal_type = Proposal;

            explicit TransactionalCostBasisModelAdapter(nb::object model)
                : model_{std::move(model)} {
                if (!nb::hasattr(model_, "prepare") ||
                    PyCallable_Check(model_.attr("prepare").ptr()) == 0) {
                    throw nb::type_error("cost_basis_model must provide callable prepare()");
                }
                auto initial = nb::hasattr(model_, "initial_state")
                                       ? nb::borrow<nb::object>(model_.attr("initial_state"))
                                       : nb::none();
                state_ = copy_state(initial);
            }

            [[nodiscard]] orvyquant::Result<Proposal, orvyquant::CostBasisError> prepare(
                    const orvyquant::CostBasisInput &input) {
                using Outcome = orvyquant::Result<Proposal, orvyquant::CostBasisError>;
                if (version_ == std::numeric_limits<std::uint64_t>::max()) {
                    return Outcome::failure(orvyquant::CostBasisError::StaleProposal);
                }
                try {
                    auto next = model_.attr("prepare")(
                            nb::cast(input), copy_state(state_));
                    next = copy_state(next);
                    return Outcome::success(Proposal{
                            .next_state = std::move(next),
                            .version = version_});
                } catch (...) {
                    PyErr_Clear();
                    return Outcome::failure(
                            orvyquant::CostBasisError::InvalidPolicyProposal);
                }
            }

            [[nodiscard]] bool ready(const Proposal &proposal) const noexcept {
                return proposal.version == version_ &&
                       version_ != std::numeric_limits<std::uint64_t>::max();
            }

            [[nodiscard]] bool commit(Proposal &&proposal) noexcept {
                if (!ready(proposal)) {
                    return false;
                }
                static_assert(std::is_nothrow_swappable_v<nb::object>);
                std::swap(state_, proposal.next_state);
                ++version_;
                return true;
            }

            [[nodiscard]] nb::object state_snapshot() const {
                return copy_state(state_);
            }

        private:
            [[nodiscard]] static nb::object copy_state(const nb::object &state) {
                return nb::module_::import_("copy").attr("deepcopy")(state);
            }

            nb::object model_;
            nb::object state_{nb::none()};
            std::uint64_t version_{};
        };

        /** @brief Calls a Python family model against an immutable captured run. */
        class TradeRealizationModelAdapter {
        public:
            TradeRealizationModelAdapter(nb::object model, nb::object run)
                : model_{std::move(model)}, run_{std::move(run)} {
                if (!nb::hasattr(model_, "realize") ||
                    PyCallable_Check(model_.attr("realize").ptr()) == 0) {
                    throw nb::type_error("realization_model must provide callable realize()");
                }
            }

            [[nodiscard]] orvyquant::Result<orvyquant::TradeRealizationSeries,
                                            orvyquant::TradeRealizationError>
            realize(const orvyquant::RunResultView<> &) const {
                using Outcome = orvyquant::Result<orvyquant::TradeRealizationSeries,
                                                  orvyquant::TradeRealizationError>;
                try {
                    return Outcome::success(nb::cast<orvyquant::TradeRealizationSeries>(
                            model_.attr("realize")(run_)));
                } catch (...) {
                    PyErr_Clear();
                    return Outcome::failure(orvyquant::TradeRealizationError::InvalidRunFacts);
                }
            }

        private:
            nb::object model_;
            nb::object run_;
        };

        /** @brief Adapts a custom grouping result while preserving native validation. */
        class TradeGroupingModelAdapter {
        public:
            TradeGroupingModelAdapter(nb::object model, nb::object run)
                : model_{std::move(model)}, run_{std::move(run)} {
                if (!nb::hasattr(model_, "group") ||
                    PyCallable_Check(model_.attr("group").ptr()) == 0) {
                    throw nb::type_error("grouping_model must provide callable group()");
                }
            }

            [[nodiscard]] orvyquant::Result<orvyquant::TradeOutcomeSeries,
                                            orvyquant::TradeGroupingError>
            group(const orvyquant::RunResultView<> &,
                  const orvyquant::TradeRealizationSeries &realizations) const {
                using Outcome = orvyquant::Result<orvyquant::TradeOutcomeSeries,
                                                  orvyquant::TradeGroupingError>;
                try {
                    return Outcome::success(nb::cast<orvyquant::TradeOutcomeSeries>(
                            model_.attr("group")(run_, nb::cast(realizations))));
                } catch (...) {
                    PyErr_Clear();
                    return Outcome::failure(orvyquant::TradeGroupingError::InvalidRealizationSeries);
                }
            }

        private:
            nb::object model_;
            nb::object run_;
        };

        /** @brief Adapts custom fee/cost attribution and returns native typed allocations. */
        class TradeCostAllocationModelAdapter {
        public:
            TradeCostAllocationModelAdapter(nb::object model, nb::object run)
                : model_{std::move(model)}, run_{std::move(run)} {
                if (!nb::hasattr(model_, "allocate") ||
                    PyCallable_Check(model_.attr("allocate").ptr()) == 0) {
                    throw nb::type_error("cost_allocation_model must provide callable allocate()");
                }
            }

            [[nodiscard]] orvyquant::Result<orvyquant::TradeCostAllocationSeries,
                                            orvyquant::TradeCostAllocationError>
            allocate(const orvyquant::RunResultView<> &,
                     const orvyquant::TradeOutcomeSeries &outcomes) const {
                using Outcome = orvyquant::Result<orvyquant::TradeCostAllocationSeries,
                                                  orvyquant::TradeCostAllocationError>;
                try {
                    return Outcome::success(nb::cast<orvyquant::TradeCostAllocationSeries>(
                            model_.attr("allocate")(run_, nb::cast(outcomes))));
                } catch (...) {
                    PyErr_Clear();
                    return Outcome::failure(
                            orvyquant::TradeCostAllocationError::InvalidAllocationPolicy);
                }
            }

        private:
            nb::object model_;
            nb::object run_;
        };

        /** @brief Runs the generic native lifecycle model or a staged Python model. */
        template <typename Callback>
        auto with_python_lifecycle_model(nb::object policy, Callback &&callback) {
            if (policy.is_none()) {
                orvyquant::BuiltInInstrumentLifecycleModel model;
                return std::invoke(std::forward<Callback>(callback), model);
            }
            InstrumentLifecycleModelAdapter model{std::move(policy)};
            return std::invoke(std::forward<Callback>(callback), model);
        }

        /** @brief Resolves a midpoint tick from Python or an immutable tick table. */
        class MidpointTickLookupAdapter {
        public:
            using Entry = std::pair<orvyquant::InstrumentId, orvyquant::TickSize>;

            MidpointTickLookupAdapter(nb::object callback, std::vector<Entry> entries)
                : callback_{std::move(callback)}, entries_{std::move(entries)} {
                if (!callback_.is_none() && PyCallable_Check(callback_.ptr()) == 0) {
                    throw nb::type_error("tick_lookup must be callable or None");
                }
                std::ranges::sort(entries_, {}, &Entry::first);
                const auto duplicate = std::ranges::adjacent_find(
                        entries_, {}, [](const Entry &entry) { return entry.first; });
                if (duplicate != entries_.end()) {
                    throw nb::value_error("tick_sizes contains a duplicate instrument_id");
                }
                if (!callback_.is_none() && !entries_.empty()) {
                    throw nb::value_error(
                            "tick_sizes must be empty when tick_lookup is provided");
                }
            }

            [[nodiscard]] std::optional<orvyquant::TickSize>
            operator()(const orvyquant::InstrumentId instrument_id) const {
                if (!callback_.is_none()) {
                    const auto result = callback_(nb::cast(static_cast<std::uint32_t>(instrument_id)));
                    if (result.is_none()) {
                        return std::nullopt;
                    }
                    return nb::cast<orvyquant::TickSize>(result);
                }
                const auto found = std::ranges::lower_bound(
                        entries_, instrument_id, {}, &Entry::first);
                if (found == entries_.end() || found->first != instrument_id) {
                    return std::nullopt;
                }
                return found->second;
            }

        private:
            nb::object callback_;
            std::vector<Entry> entries_;
        };

        /** @brief Estimates a shared midpoint fill budget through Python or native rules. */
        class MidpointSizeModelAdapter {
        public:
            MidpointSizeModelAdapter(nb::object callback,
                                     const orvyquant::MidpointSizeRules rules)
                : callback_{std::move(callback)}, rules_{rules} {
                if (!callback_.is_none() && PyCallable_Check(callback_.ptr()) == 0) {
                    throw nb::type_error("size_model must be callable or None");
                }
            }

            [[nodiscard]] std::optional<orvyquant::Quantity>
            operator()(const std::optional<orvyquant::Quantity> &bid,
                       const std::optional<orvyquant::Quantity> &ask) const {
                if (callback_.is_none()) {
                    return rules_(bid, ask);
                }
                const auto result = callback_(nb::cast(bid), nb::cast(ask));
                if (result.is_none()) {
                    return std::nullopt;
                }
                return nb::cast<orvyquant::Quantity>(result);
            }

        private:
            nb::object callback_;
            orvyquant::MidpointSizeRules rules_;
        };

        /** @brief Produces an owned view of the common terms active at one instant. */
        inline InstrumentTermsView terms_view(const orvyquant::InstrumentTermsRevision &revision,
                                              const orvyquant::MarketTimestamp at) {
            InstrumentTermsView view{
                    .instrument_id = static_cast<std::uint32_t>(revision.terms.instrument_id),
                    .asset_class = static_cast<std::uint8_t>(revision.terms.asset_class),
                    .pricing_currency_id = static_cast<std::uint32_t>(revision.terms.pricing_currency_id),
                    .price_decimal_places = static_cast<std::uint8_t>(
                            revision.terms.price_scale.decimal_places()),
                    .quantity_unit_id = static_cast<std::uint32_t>(revision.terms.quantity_unit_id),
                    .quantity_decimal_places = revision.terms.quantity_decimal_places,
                    .version = revision.version,
                    .known_at = revision.known_at,
                    .effective_at = revision.effective_at,
            };
            if (const auto *rules = revision.terms.rules_at(at); rules != nullptr) {
                view.tick_size = rules->tick_size;
                view.quantity_increment = rules->quantity_increment;
            }
            return view;
        }

        /** @brief Adapts a callable Python policy to C++ fill-proposal semantics. */
        class ExecutionPolicyAdapter {
        public:
            explicit ExecutionPolicyAdapter(nb::object policy, nb::object stop_trigger_policy)
                : policy_{std::move(policy)},
                  stop_trigger_{std::move(stop_trigger_policy)} {
                if (PyCallable_Check(policy_.ptr()) == 0) {
                    throw nb::type_error("execution_policy must be callable");
                }
                if (nb::hasattr(policy_, "on_fill_applied") &&
                    PyCallable_Check(policy_.attr("on_fill_applied").ptr()) == 0) {
                    throw nb::type_error("on_fill_applied must be callable when provided");
                }
            }

            [[nodiscard]] std::optional<orvyquant::Fill> operator()(
                    const orvyquant::ReplayEvent &event, const orvyquant::WorkingOrder &order,
                    const orvyquant::MarketTimestamp accepted_at,
                    const orvyquant::OrderAcceptanceCutoff cutoff,
                    const orvyquant::ExecutionId execution_id) const {
                auto owned_event = event;
                auto owned_order = order;
                auto owned_accepted_at = accepted_at;
                OrderAcceptanceCutoffView owned_cutoff{cutoff};
                const auto result = policy_(nb::cast(std::move(owned_event)),
                                            nb::cast(std::move(owned_order)),
                                            nb::cast(std::move(owned_accepted_at)),
                                            nb::cast(std::move(owned_cutoff)),
                                            static_cast<std::uint64_t>(execution_id));
                return optional_fill(result);
            }

            void on_fill_applied(const orvyquant::Fill &fill) const {
                if (nb::hasattr(policy_, "on_fill_applied")) {
                    auto owned_fill = fill;
                    policy_.attr("on_fill_applied")(nb::cast(std::move(owned_fill)));
                }
            }

            [[nodiscard]] StopTriggerPolicyAdapter &stop_trigger_policy() noexcept {
                return stop_trigger_;
            }

        private:
            [[nodiscard]] static std::optional<orvyquant::Fill> optional_fill(const nb::handle result) {
                if (result.is_none()) {
                    return std::nullopt;
                }
                return nb::cast<orvyquant::Fill>(result);
            }

            nb::object policy_;
            StopTriggerPolicyAdapter stop_trigger_;
        };

        /** @brief Adapts a Python quote-arrival policy without event matching. */
        class OrderArrivalExecutionPolicyAdapter {
        public:
            explicit OrderArrivalExecutionPolicyAdapter(nb::object policy,
                                                        nb::object stop_trigger_policy)
                : policy_{std::move(policy)},
                  stop_trigger_{std::move(stop_trigger_policy)} {
                if (!nb::hasattr(policy_, "on_order_arrival") ||
                    PyCallable_Check(policy_.attr("on_order_arrival").ptr()) == 0) {
                    throw nb::type_error(
                            "arrival execution_policy must provide callable on_order_arrival()");
                }
                if (nb::hasattr(policy_, "on_fill_applied") &&
                    PyCallable_Check(policy_.attr("on_fill_applied").ptr()) == 0) {
                    throw nb::type_error("on_fill_applied must be callable when provided");
                }
            }

            [[nodiscard]] std::optional<orvyquant::Fill> on_order_arrival(
                    const orvyquant::QuoteEvent &quote, const orvyquant::WorkingOrder &order,
                    const orvyquant::MarketTimestamp now,
                    const orvyquant::ExecutionId execution_id) const {
                auto owned_quote = quote;
                auto owned_order = order;
                auto owned_now = now;
                const auto result = policy_.attr("on_order_arrival")(
                        nb::cast(std::move(owned_quote)), nb::cast(std::move(owned_order)),
                        nb::cast(std::move(owned_now)),
                        static_cast<std::uint64_t>(execution_id));
                if (result.is_none()) {
                    return std::nullopt;
                }
                return nb::cast<orvyquant::Fill>(result);
            }

            void on_fill_applied(const orvyquant::Fill &fill) const {
                if (nb::hasattr(policy_, "on_fill_applied")) {
                    auto owned_fill = fill;
                    policy_.attr("on_fill_applied")(nb::cast(std::move(owned_fill)));
                }
            }

            [[nodiscard]] StopTriggerPolicyAdapter &stop_trigger_policy() noexcept {
                return stop_trigger_;
            }

        private:
            nb::object policy_;
            StopTriggerPolicyAdapter stop_trigger_;
        };

        /** @brief Adapts validation callbacks without allowing them to mutate orders. */
        class OrderValidationPolicyAdapter {
        public:
            explicit OrderValidationPolicyAdapter(nb::object policy) : policy_{std::move(policy)} {
                if (!policy_.is_none() &&
                    (!nb::hasattr(policy_, "validate") ||
                     PyCallable_Check(policy_.attr("validate").ptr()) == 0)) {
                    throw nb::type_error("order_validation_policy must provide callable validate()");
                }
            }

            [[nodiscard]] orvyquant::Result<orvyquant::OrderRequest,
                                            orvyquant::OrderValidationError>
            validate(const orvyquant::OrderRequest &request,
                     const orvyquant::InstrumentTermsRevision *terms,
                     const orvyquant::MarketTimestamp at) const {
                using Outcome = orvyquant::Result<orvyquant::OrderRequest,
                                                  orvyquant::OrderValidationError>;
                if (policy_.is_none()) {
                    return Outcome::success(request);
                }
                auto owned_request = request;
                auto owned_at = at;
                nb::object terms_arg = nb::none();
                if (terms != nullptr) {
                    terms_arg = nb::cast(terms_view(*terms, at));
                }
                const auto result = policy_.attr("validate")(
                        nb::cast(std::move(owned_request)), std::move(terms_arg),
                        nb::cast(std::move(owned_at)));
                if (result.is_none()) {
                    return Outcome::failure(orvyquant::OrderValidationError::PolicyRejected);
                }
                return Outcome::success(nb::cast<orvyquant::OrderRequest>(result));
            }

        private:
            nb::object policy_;
        };

        /** @brief Lifetime token for an admission-time read-only Python risk view. */
        struct RiskSnapshotState {
            const orvyquant::ExecutionRiskSnapshot *snapshot{};
            bool active{true};
        };

        /** @brief Invalidates retained risk views after the policy callback returns. */
        class RiskSnapshotScope {
        public:
            explicit RiskSnapshotScope(std::shared_ptr<RiskSnapshotState> state) noexcept
                : state_{std::move(state)} {}

            RiskSnapshotScope(const RiskSnapshotScope &) = delete;
            RiskSnapshotScope &operator=(const RiskSnapshotScope &) = delete;
            RiskSnapshotScope(RiskSnapshotScope &&) = delete;
            RiskSnapshotScope &operator=(RiskSnapshotScope &&) = delete;

            ~RiskSnapshotScope() {
                if (state_) {
                    state_->active = false;
                    state_->snapshot = nullptr;
                }
            }

        private:
            std::shared_ptr<RiskSnapshotState> state_;
        };

        /** @brief Read-only Python handle for one hard-risk callback. */
        class RiskSnapshotView {
        public:
            explicit RiskSnapshotView(std::shared_ptr<RiskSnapshotState> state) noexcept
                : state_{std::move(state)} {}

            [[nodiscard]] orvyquant::MarketTimestamp as_of() const {
                return checked().as_of();
            }

            [[nodiscard]] std::optional<orvyquant::Money> cash(const std::uint32_t currency_id) const {
                return checked().cash(orvyquant::CurrencyId{currency_id});
            }

            [[nodiscard]] std::optional<orvyquant::Position> position(
                    const std::uint32_t instrument_id) const {
                return checked().position(orvyquant::InstrumentId{instrument_id});
            }

            [[nodiscard]] std::optional<orvyquant::WorkingOrder> order(
                    const std::uint64_t order_id) const {
                return checked().order(orvyquant::OrderId{order_id});
            }

        private:
            [[nodiscard]] const orvyquant::ExecutionRiskSnapshot &checked() const {
                if (!state_ || !state_->active || state_->snapshot == nullptr) {
                    throw std::runtime_error("risk snapshot is no longer active");
                }
                return *state_->snapshot;
            }

            std::shared_ptr<RiskSnapshotState> state_;
        };

        /** @brief Adapts a Python risk gate to the native validated decision path. */
        class HardRiskGateAdapter {
        public:
            explicit HardRiskGateAdapter(nb::object policy) : policy_{std::move(policy)} {
                if (!policy_.is_none() &&
                    (!nb::hasattr(policy_, "evaluate") ||
                     PyCallable_Check(policy_.attr("evaluate").ptr()) == 0)) {
                    throw nb::type_error("hard_risk_gate must provide callable evaluate()");
                }
            }

            [[nodiscard]] orvyquant::Result<orvyquant::RiskGateDecision,
                                            orvyquant::HardRiskGateError>
            evaluate(const orvyquant::RiskCandidate &candidate,
                     const orvyquant::ExecutionRiskSnapshot &snapshot) const {
                using Outcome = orvyquant::Result<orvyquant::RiskGateDecision,
                                                  orvyquant::HardRiskGateError>;
                if (policy_.is_none()) {
                    return Outcome::success(orvyquant::RiskGateDecision{
                            .disposition = orvyquant::RiskGateDisposition::Allowed,
                            .maximum_quantity = std::nullopt,
                            .diagnostics = {},
                    });
                }
                auto state = std::make_shared<RiskSnapshotState>();
                state->snapshot = &snapshot;
                const RiskSnapshotScope scope{state};
                auto owned_candidate = candidate;
                const auto result = policy_.attr("evaluate")(
                        nb::cast(std::move(owned_candidate)), nb::cast(RiskSnapshotView{state}));
                return Outcome::success(nb::cast<orvyquant::RiskGateDecision>(result));
            }

        private:
            nb::object policy_;
        };

        /** @brief Owned snapshot and candidate data for one execution-capital callback. */
        struct CapitalExecutionSnapshotView {
            orvyquant::MarketTimestamp as_of{};
            std::vector<orvyquant::Money> settled_cash;
            std::vector<orvyquant::Position> positions;
            std::vector<orvyquant::CapitalReservation> reserves;
        };

        struct CapitalExecutionCandidateView {
            orvyquant::Fill fill;
            orvyquant::CashPosting trade_cash;
            std::vector<orvyquant::FeePosting> fees;
            std::optional<InstrumentTermsView> instrument_terms;
        };

        /** @brief Adapts Python capital decisions while leaving commit to the ledger. */
        class CapitalExecutionPolicyAdapter {
        public:
            explicit CapitalExecutionPolicyAdapter(nb::object policy) : policy_{std::move(policy)} {
                if (!policy_.is_none() &&
                    (!nb::hasattr(policy_, "evaluate_execution") ||
                     PyCallable_Check(policy_.attr("evaluate_execution").ptr()) == 0)) {
                    throw nb::type_error("capital_execution_policy must provide callable evaluate_execution()");
                }
            }

            [[nodiscard]] orvyquant::CapitalExecutionResult evaluate_execution(
                    const orvyquant::CapitalExecutionSnapshot &snapshot,
                    const orvyquant::CapitalExecutionCandidate &candidate) const {
                using Outcome = orvyquant::CapitalExecutionResult;
                if (policy_.is_none()) {
                    return Outcome::success(orvyquant::CapitalExecutionDecision::accept());
                }
                CapitalExecutionSnapshotView snapshot_copy{
                        .as_of = snapshot.as_of,
                        .settled_cash = {snapshot.settled_cash.begin(), snapshot.settled_cash.end()},
                        .positions = {snapshot.positions.begin(), snapshot.positions.end()},
                        .reserves = {snapshot.reserves.begin(), snapshot.reserves.end()},
                };
                CapitalExecutionCandidateView candidate_copy{
                        .fill = candidate.fill,
                        .trade_cash = candidate.trade_cash,
                        .fees = {candidate.fees.begin(), candidate.fees.end()},
                };
                if (candidate.instrument_terms != nullptr) {
                    candidate_copy.instrument_terms = terms_view(*candidate.instrument_terms,
                                                                 snapshot.as_of);
                }
                const auto result = policy_.attr("evaluate_execution")(
                        nb::cast(std::move(snapshot_copy)), nb::cast(std::move(candidate_copy)));
                if (result.is_none()) {
                    return Outcome::failure(orvyquant::CapitalPolicyDiagnostic{
                            .error = orvyquant::CapitalPolicyError::InvalidProposal,
                            .as_of = snapshot.as_of,
                            .instrument_id = candidate.fill.instrument_id(),
                            .currency_id = std::nullopt,
                    });
                }
                return Outcome::success(nb::cast<orvyquant::CapitalExecutionDecision>(result));
            }

        private:
            nb::object policy_;
        };

        /** @brief Converts Python order and cancellation timing callbacks to checked C++ results. */
        class OrderEligibilityPolicyAdapter {
        public:
            explicit OrderEligibilityPolicyAdapter(nb::object policy) : policy_{std::move(policy)} {
                if (!policy_.is_none() &&
                    (!nb::hasattr(policy_, "order_effective_at") ||
                     PyCallable_Check(policy_.attr("order_effective_at").ptr()) == 0)) {
                    throw nb::type_error("order_eligibility must provide callable order_effective_at()");
                }
                if (!policy_.is_none() && nb::hasattr(policy_, "cancellation_effective_at") &&
                    PyCallable_Check(policy_.attr("cancellation_effective_at").ptr()) == 0) {
                    throw nb::type_error("cancellation_effective_at must be callable when provided");
                }
            }

            [[nodiscard]] orvyquant::Result<orvyquant::MarketTimestamp,
                                            orvyquant::OrderEligibilityError>
            order_effective_at(const orvyquant::MarketTimestamp decision_ready_at,
                               const orvyquant::OrderRequest &request) const noexcept {
                if (policy_.is_none()) {
                    return orvyquant::ZeroLatencyOrderEligibility::order_effective_at(
                            decision_ready_at, request);
                }
                return resolve("order_effective_at", decision_ready_at, request);
            }

            [[nodiscard]] orvyquant::Result<orvyquant::MarketTimestamp,
                                            orvyquant::OrderEligibilityError>
            cancellation_effective_at(const orvyquant::MarketTimestamp decision_ready_at,
                                      const orvyquant::OrderRequest &request) const noexcept {
                if (policy_.is_none() || !nb::hasattr(policy_, "cancellation_effective_at")) {
                    return order_effective_at(decision_ready_at, request);
                }
                return resolve("cancellation_effective_at", decision_ready_at, request);
            }

        private:
            [[nodiscard]] orvyquant::Result<orvyquant::MarketTimestamp,
                                            orvyquant::OrderEligibilityError>
            resolve(const char *method, const orvyquant::MarketTimestamp decision_ready_at,
                    const orvyquant::OrderRequest &request) const noexcept {
                using Outcome = orvyquant::Result<orvyquant::MarketTimestamp,
                                                  orvyquant::OrderEligibilityError>;
                try {
                    auto owned_request = request;
                    auto owned_ready_at = decision_ready_at;
                    const auto result = policy_.attr(method)(nb::cast(std::move(owned_ready_at)),
                                                             nb::cast(std::move(owned_request)));
                    if (result.is_none()) {
                        return Outcome::failure(
                                orvyquant::OrderEligibilityError::TimestampOutOfRange);
                    }
                    const auto effective_at = nb::cast<orvyquant::MarketTimestamp>(result);
                    if (effective_at < decision_ready_at) {
                        return Outcome::failure(
                                orvyquant::OrderEligibilityError::RetroactiveEffectiveTime);
                    }
                    return Outcome::success(effective_at);
                } catch (...) {
                    PyErr_Clear();
                    return Outcome::failure(orvyquant::OrderEligibilityError::TimestampOutOfRange);
                }
            }

            nb::object policy_;
        };

        /** @brief Python-safe report-delivery decision with checked integer durations. */
        struct ReportDeliveryPlan {
            std::int64_t delay_nanoseconds{};
            std::optional<std::uint64_t> ordered_stream;
            std::optional<std::uint32_t> route;
            std::uint32_t profile_id{};
            std::uint32_t profile_version{};
        };

        /** @brief Adapts one Python report-delivery plan to the typed replay scheduler. */
        class ReportDeliveryPolicyAdapter {
        public:
            explicit ReportDeliveryPolicyAdapter(nb::object policy) : policy_{std::move(policy)} {
                if (!policy_.is_none() &&
                    (!nb::hasattr(policy_, "plan") ||
                     PyCallable_Check(policy_.attr("plan").ptr()) == 0)) {
                    throw nb::type_error("report_delivery must provide callable plan()");
                }
            }

            [[nodiscard]] orvyquant::Result<orvyquant::ReportDeliveryDecision,
                                            orvyquant::ReportDeliveryPolicyError>
            plan(const orvyquant::ReportDeliveryRequest &request) const {
                using Outcome = orvyquant::Result<orvyquant::ReportDeliveryDecision,
                                                  orvyquant::ReportDeliveryPolicyError>;
                if (policy_.is_none()) {
                    return orvyquant::ImmediateReportDeliveryPolicy::plan(request);
                }
                auto owned_request = request;
                const auto result = policy_.attr("plan")(nb::cast(std::move(owned_request)));
                if (result.is_none()) {
                    return Outcome::failure(orvyquant::ReportDeliveryPolicyError::Rejected);
                }
                const auto decision = nb::cast<ReportDeliveryPlan>(result);
                if (decision.delay_nanoseconds < 0) {
                    return Outcome::failure(orvyquant::ReportDeliveryPolicyError::Rejected);
                }
                const auto delay = orvyquant::LatencyDuration::from_nanoseconds(
                        decision.delay_nanoseconds);
                if (!delay) {
                    return Outcome::failure(orvyquant::ReportDeliveryPolicyError::Rejected);
                }
                orvyquant::ReportDeliveryDecision native{
                        .delay = *delay,
                        .profile_id = orvyquant::LatencyProfileId{decision.profile_id},
                        .profile_version = decision.profile_version,
                };
                if (decision.ordered_stream) {
                    native.ordered_stream = orvyquant::ReportStreamId::from_value(
                            *decision.ordered_stream);
                    if (!native.ordered_stream) {
                        return Outcome::failure(orvyquant::ReportDeliveryPolicyError::Rejected);
                    }
                }
                if (decision.route) {
                    native.route = orvyquant::ReportRouteId::from_value(*decision.route);
                    if (!native.route) {
                        return Outcome::failure(orvyquant::ReportDeliveryPolicyError::Rejected);
                    }
                }
                return Outcome::success(native);
            }

        private:
            nb::object policy_;
        };

    } // namespace orvyquant_python_detail

} // namespace

#endif
