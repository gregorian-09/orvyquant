#include <algorithm>
#include <utility>

#include "orvyquant/engine/headers/engine.hpp"

namespace orvyquant {

    std::optional<DepthSnapshotView> DepthBooksView::find(const DepthBookKey key) const {
        const auto book = books_.find(key);
        if (book == books_.end()) {
            return std::nullopt;
        }
        return book->second.view();
    }

    RiskSubmissionResult ExecutionReplayContext::submit(
            const OrderSubmissionId key, const OrderRequest &request) const {
        return state_.submit(key, request, now_, replay_);
    }

    RiskSubmissionResult ExecutionReplayContext::submit_reserved(
            const OrderSubmissionId key, const OrderRequest &request,
            const std::span<const Money> reserve_amounts,
            const CapitalReservationRemainderPolicy remainder_policy) const {
        return state_.submit(key, request, now_, replay_, std::nullopt,
                             OrderLifecycleFeeKind::Accepted, nullptr, false,
                             reserve_amounts, remainder_policy);
    }

    Result<TargetOrderAdmissionReceipt, TargetOrderAdmissionError>
    ExecutionReplayContext::submit_target_candidate(
            const TargetOrderCandidate &candidate, const ExecutionProfileId run_profile,
            const OrderSubmissionId child_submission_id,
            const std::span<const Money> reserve_amounts,
            const CapitalReservationRemainderPolicy remainder_policy) const {
        using Outcome = Result<TargetOrderAdmissionReceipt, TargetOrderAdmissionError>;
        const auto &target_key = candidate.target_key();
        if (target_key.producer == IntentProducerId{} || target_key.owner.value() == 0 ||
            target_key.target == PositionTargetId{} || candidate.revision().value() == 0) {
            return Outcome::failure(TargetOrderAdmissionFailure::InvalidTargetIdentity);
        }
        if (child_submission_id.sequence == 0 ||
            child_submission_id.submitter == OrderSubmitterId{}) {
            return Outcome::failure(TargetOrderAdmissionFailure::InvalidChildSubmissionId);
        }
        if (run_profile.value() == 0 || candidate.execution_profile() != run_profile) {
            return Outcome::failure(TargetOrderAdmissionFailure::ExecutionProfileMismatch);
        }
        if (!state_.select_or_validate_target_execution_profile(run_profile)) {
            return Outcome::failure(TargetOrderAdmissionFailure::ExecutionProfileMismatch);
        }
        const auto registration = state_.register_target_submission(
                child_submission_id, target_key, candidate.revision());
        if (registration == detail::ExecutionReplayState::TargetSourceRegistration::Conflict) {
            return Outcome::failure(TargetOrderAdmissionFailure::ChildSubmissionIdentityConflict);
        }
        if (registration == detail::ExecutionReplayState::TargetSourceRegistration::AllocationFailure) {
            return Outcome::failure(TargetOrderAdmissionFailure::AllocationFailure);
        }

        auto result = state_.submit(
                child_submission_id, candidate.request(), now_, replay_, std::nullopt,
                OrderLifecycleFeeKind::Accepted, nullptr, false, reserve_amounts,
                remainder_policy, RiskCandidateSource{target_key});
        if (!result) {
            if (registration == detail::ExecutionReplayState::TargetSourceRegistration::Inserted) {
                state_.rollback_target_submission(child_submission_id);
            }
            return Outcome::failure(TargetOrderAdmissionError{std::move(result).error()});
        }
        auto admission = std::move(result).value();
        std::optional<TargetChildOrderLink> child_link;
        if (admission.order_id) {
            if (registration == detail::ExecutionReplayState::TargetSourceRegistration::Inserted &&
                !admission.is_new) {
                state_.rollback_target_submission(child_submission_id);
                return Outcome::failure(
                        TargetOrderAdmissionFailure::ChildSubmissionIdentityConflict);
            }
            std::optional<TargetOrderCandidate> accepted_candidate;
            if (admission.decision.disposition == RiskGateDisposition::Reduced) {
                if (!admission.decision.maximum_quantity) {
                    return Outcome::failure(TargetOrderAdmissionFailure::InvalidAcceptedQuantity);
                }
                accepted_candidate = candidate.with_quantity(*admission.decision.maximum_quantity);
                if (!accepted_candidate) {
                    return Outcome::failure(TargetOrderAdmissionFailure::InvalidAcceptedQuantity);
                }
            } else {
                accepted_candidate.emplace(candidate);
            }
            const OrderSubmissionReceipt order_receipt{
                    .order_id = admission.order_id,
                    .is_new = admission.is_new,
            };
            const auto linked = TargetChildOrderLink::from_submission(
                    *accepted_candidate, child_submission_id, order_receipt);
            if (!linked) {
                return Outcome::failure(
                        TargetOrderAdmissionFailure::InvalidTargetIdentity);
            }
            child_link.emplace(linked.value());
        } else if (registration == detail::ExecutionReplayState::TargetSourceRegistration::Inserted) {
            state_.rollback_target_submission(child_submission_id);
        }
        return Outcome::success(TargetOrderAdmissionReceipt{
                .admission = std::move(admission),
                .child_link = child_link,
        });
    }

    Result<OrderRequest, OrderSubmissionError>
    detail::ExecutionReplayState::prepare_batch_request(
            const OrderRequest &request, const MarketTimestamp now) const {
        using Outcome = Result<OrderRequest, OrderSubmissionError>;
        const InstrumentTermsRevision *revision = nullptr;
        if (terms_catalog_ != nullptr) {
            const auto found = terms_catalog_->find(request.instrument_id(), now, now);
            if (!found) {
                return Outcome::failure(OrderSubmissionError::MissingInstrumentTerms);
            }
            revision = found.value();
        }
        if (validate_order_ == nullptr) {
            return Outcome::success(request);
        }
        const auto validated = validate_order_(validation_policy_, request, revision, now);
        if (!validated) {
            const auto reason = [&] {
                switch (validated.error()) {
                case OrderValidationError::PriceOffTick:
                    return OrderSubmissionError::PriceOffTick;
                case OrderValidationError::QuantityOffIncrement:
                    return OrderSubmissionError::QuantityOffIncrement;
                case OrderValidationError::MissingInstrumentTerms:
                    return OrderSubmissionError::MissingInstrumentTerms;
                case OrderValidationError::InvalidEffectiveRequest:
                    return OrderSubmissionError::InvalidEffectiveRequest;
                case OrderValidationError::PolicyRejected:
                    return OrderSubmissionError::OrderValidationRejected;
                }
                return OrderSubmissionError::OrderValidationRejected;
            }();
            return Outcome::failure(reason);
        }
        const auto &effective = validated.value();
        if (effective.instrument_id() != request.instrument_id() ||
            effective.side() != request.side() || effective.type() != request.type() ||
            effective.stop_trigger_source() != request.stop_trigger_source() ||
            effective.trailing_offset() != request.trailing_offset() ||
            effective.validity() != request.validity() ||
            effective.reduce_only() != request.reduce_only()) {
            return Outcome::failure(OrderSubmissionError::InvalidEffectiveRequest);
        }
        return Outcome::success(effective);
    }

    std::optional<RiskSubmissionResult>
    detail::ExecutionReplayState::retry_batch_submission(
            const OrderSubmissionId key, const OrderRequest &request,
            const IntentTimes &timing) const {
        auto canonical_key = key;
        if (const auto alias = batch_intent_aliases_.find(key);
            alias != batch_intent_aliases_.end()) {
            if (alias->second.timing != timing) {
                return RiskSubmissionResult::failure(OrderSubmissionError::ConflictingRequest);
            }
            canonical_key = alias->second.canonical_key;
        }
        const auto prior = orders_.retry_decision(canonical_key, request);
        if (!prior) {
            return std::nullopt;
        }
        if (!*prior) {
            return RiskSubmissionResult::failure(prior->error());
        }
        const auto stored_decision = risk_decisions_.find(canonical_key);
        const auto decision = stored_decision != risk_decisions_.end()
                                      ? stored_decision->second
                                      : RiskSubmissionDecision{};
        return RiskSubmissionResult::success(
                RiskSubmissionReceipt{prior->value(), decision});
    }

    RiskSubmissionResult detail::ExecutionReplayState::submit_batch_intent(
            const DirectOrderIntent &representative,
            const std::span<const DirectOrderIntent> coalesced_sources,
            const MarketTimestamp now, const ReplayContext &replay,
            const std::span<const Money> reserve_amounts,
            const CapitalReservationRemainderPolicy remainder_policy) {
        std::map<OrderSubmissionId, BatchIntentAlias> staged_aliases;
        for (const auto &source : coalesced_sources) {
            staged_aliases.emplace(
                    source.submission_id,
                    BatchIntentAlias{.canonical_key = representative.submission_id,
                                     .timing = source.timing});
        }
        batch_preflighting_ = false;
        RiskSubmissionResult result = [&] {
            try {
                return submit(representative.submission_id, representative.request, now, replay,
                              std::nullopt, OrderLifecycleFeeKind::Accepted, nullptr, false,
                              reserve_amounts, remainder_policy);
            } catch (...) {
                batch_preflighting_ = true;
                throw;
            }
        }();
        batch_preflighting_ = true;
        if (orders_.retry_decision(representative.submission_id,
                                   representative.request)) {
            batch_intent_aliases_.merge(staged_aliases);
        }
        return result;
    }

    Result<void, OrderGroupError> ExecutionReplayContext::create_oco_group(
            const OcoGroupDefinition definition) const {
        return state_.create_oco_group(definition);
    }

    RiskSubmissionResult ExecutionReplayContext::submit_oco_member(
            const OrderGroupId group_id, const OrderSubmissionId key, const OrderRequest &request) const {
        return state_.submit_oco_member(group_id, key, request, now_, replay_);
    }

    RiskSubmissionResult ExecutionReplayContext::submit_oco_member_reserved(
            const OrderGroupId group_id, const OrderSubmissionId key, const OrderRequest &request,
            const std::span<const Money> reserve_amounts,
            const CapitalReservationRemainderPolicy remainder_policy) const {
        return state_.submit_oco_member(group_id, key, request, now_, replay_, false,
                                        reserve_amounts, remainder_policy);
    }

    Result<void, OrderBracketError> ExecutionReplayContext::create_bracket(
            const BracketDefinition &definition) const {
        return state_.create_bracket(definition, now_, replay_, {});
    }

    Result<void, OrderBracketError> ExecutionReplayContext::create_bracket_reserved(
            const BracketDefinition &definition,
            const std::span<const OrderCapitalReservationProposal> reservations) const {
        using Outcome = Result<void, OrderBracketError>;
        bool first_seen = false;
        bool second_seen = false;
        for (const auto &proposal : reservations) {
            if (const auto error = CapitalReservationBook::validate_amounts(proposal.amounts)) {
                return Outcome::failure(*error);
            }
            if (!CapitalReservationBook::valid_remainder_policy(proposal.remainder_policy)) {
                return Outcome::failure(CapitalReservationError::InvalidRemainderPolicy);
            }
            if (proposal.submission_id == definition.first_exit_key && !first_seen) {
                first_seen = true;
            } else if (proposal.submission_id == definition.second_exit_key && !second_seen) {
                second_seen = true;
            } else {
                return Outcome::failure(OrderBracketIssue::InvalidChildren);
            }
        }
        return state_.create_bracket(definition, now_, replay_, reservations);
    }

    Result<OrderCancelReceipt, OrderCancelError> ExecutionReplayContext::cancel(
            const OrderCancelRequestId request_id, const OrderId order_id) const {
        return state_.cancel(request_id, order_id, now_, replay_);
    }

    Result<OrderReplaceReceipt, RiskAwareOrderReplaceError> ExecutionReplayContext::replace(
            const OrderCancelRequestId cancel_id, const OrderSubmissionId submission_id,
            const OrderId old_order_id, const OrderRequest &requested_total) const {
        return replace_reserved(cancel_id, submission_id, old_order_id, requested_total, {});
    }

    Result<OrderReplaceReceipt, RiskAwareOrderReplaceError>
    ExecutionReplayContext::replace_reserved(
            const OrderCancelRequestId cancel_id, const OrderSubmissionId submission_id,
            const OrderId old_order_id, const OrderRequest &requested_total,
            const std::span<const Money> reserve_amounts,
            const CapitalReservationRemainderPolicy remainder_policy) const {
        using Outcome = Result<OrderReplaceReceipt, RiskAwareOrderReplaceError>;
        if (!CapitalReservationBook::valid_remainder_policy(remainder_policy)) {
            return Outcome::failure(CapitalReservationError::InvalidRemainderPolicy);
        }
        const auto previous = state_.registered_order(old_order_id);
        if (!previous) {
            return Outcome::failure(OrderCancelError::UnknownOrder);
        }
        const auto old_request = previous->request();
        if (requested_total.instrument_id() != old_request.instrument_id()) {
            return Outcome::failure(OrderReplaceFailure::InstrumentMismatch);
        }
        if (requested_total.side() != old_request.side()) {
            return Outcome::failure(OrderReplaceFailure::SideMismatch);
        }

        const auto canceled = state_.cancel(
                cancel_id, old_order_id, now_, replay_, OrderClosureReason::Replacement);
        if (!canceled) {
            return Outcome::failure(canceled.error());
        }
        if (canceled.value().result == OrderCancelResult::TooLateToCancel) {
            return Outcome::failure(OrderReplaceFailure::TooLateToCancel);
        }
        if (canceled.value().result == OrderCancelResult::Pending) {
            return Outcome::failure(OrderReplaceFailure::CancellationPending);
        }

        const auto filled = previous->filled_quantity();
        std::optional<OrderSubmissionReceipt> replacement;
        if (requested_total.quantity().scaled_units() > filled.scaled_units()) {
            const auto residual = requested_total.quantity().checked_subtract(filled);
            if (!residual) {
                return Outcome::failure(OrderReplaceFailure::InvalidQuantity);
            }
            const auto adjusted = requested_total.with_quantity(*residual);
            if (!adjusted) {
                return Outcome::failure(OrderReplaceFailure::InvalidQuantity);
            }
            const auto lifecycle_before = state_.registered_order(old_order_id);
            const auto submitted = state_.submit(submission_id, *adjusted, now_, replay_, std::nullopt,
                                                 OrderLifecycleFeeKind::Replaced,
                                                 lifecycle_before ? std::addressof(*lifecycle_before) : nullptr,
                                                 false, reserve_amounts, remainder_policy);
            if (!submitted) {
                return Outcome::failure(std::visit(
                        [](const auto &error) -> RiskAwareOrderReplaceError { return error; },
                        submitted.error()));
            }
            replacement = OrderSubmissionReceipt{.order_id = submitted.value().order_id,
                                                 .is_new = submitted.value().is_new};
        }
        return Outcome::success(OrderReplaceReceipt{
                .cancellation = canceled.value(),
                .replacement = replacement,
                .filled_before_replace = filled,
                .replaced_order = old_order_id,
        });
    }

    std::optional<WorkingOrder> ExecutionReplayContext::order(const OrderId id) const noexcept {
        return state_.order(id);
    }

    std::optional<OrderRequest> ExecutionReplayContext::original_request(const OrderId id) const noexcept {
        return state_.original_request(id);
    }

    std::optional<Money> ExecutionReplayContext::cash(const CurrencyId currency_id) const noexcept {
        return state_.cash(currency_id);
    }

    std::optional<Position> ExecutionReplayContext::position(const InstrumentId instrument_id) const noexcept {
        return state_.position(instrument_id);
    }

    namespace detail {

        Result<void, DepthReplayError> DepthReplayState::deliver(const ReplayEvent &event) {
            using Outcome = Result<void, DepthReplayError>;
            const auto *frame = std::get_if<DepthFrame>(&event.payload());
            if (frame == nullptr) {
                return Outcome::success();
            }

            const auto reject = [&](const auto issue) {
                return Outcome::failure(DepthReplayDiagnostic{event.available_at(), frame->book, issue});
            };
            const auto found = books_.find(frame->book);
            if (const auto *snapshot = std::get_if<DepthSnapshotView>(&frame->observation)) {
                DepthBook initial;
                auto &book = found == books_.end() ? initial : found->second;
                if (const auto applied = book.replace_snapshot(*snapshot); !applied) {
                    return reject(applied.error());
                }
                if (found == books_.end()) {
                    books_.emplace(frame->book, std::move(initial));
                }
            } else {
                if (found == books_.end()) {
                    return reject(DepthReplayFailure::MissingSnapshot);
                }
                const auto updates = std::get<std::span<const DepthUpdate>>(frame->observation);
                if (const auto applied = found->second.apply_frame(updates); !applied) {
                    return reject(applied.error());
                }
            }
            return Outcome::success();
        }

        RiskSubmissionResult ExecutionReplayState::submit(
                const OrderSubmissionId key, const OrderRequest &original_request, const MarketTimestamp now,
                const ReplayContext &replay, const std::optional<OrderGroupId> group_id,
                const OrderLifecycleFeeKind lifecycle_kind, const WorkingOrder *lifecycle_before,
                const bool defer_lifecycle_fee, const std::span<const Money> reserve_amounts,
                const CapitalReservationRemainderPolicy remainder_policy,
                const std::optional<RiskCandidateSource> candidate_source) {
            using Outcome = RiskSubmissionResult;
            if (const auto alias = batch_intent_aliases_.find(key);
                alias != batch_intent_aliases_.end()) {
                auto retry = retry_batch_submission(key, original_request, alias->second.timing);
                if (!retry) {
                    return Outcome::failure(OrderSubmissionError::InProgress);
                }
                return std::move(retry).value();
            }
            if (const auto prior = orders_.retry_decision(key, original_request)) {
                if (!*prior) {
                    return Outcome::failure(prior->error());
                }
                const auto stored_decision = risk_decisions_.find(key);
                const auto decision = stored_decision != risk_decisions_.end()
                                              ? stored_decision->second
                                              : RiskSubmissionDecision{};
                return Outcome::success(RiskSubmissionReceipt{prior->value(), decision});
            }
            if (submitting_ || batch_preflighting_) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }
            const BooleanFlagReset guard{submitting_};

            const auto reject_submission = [&](const OrderRequest &request,
                                               const OrderSubmissionError reason) -> Outcome {
                const auto rejected = orders_.reject(key, request, reason, &original_request);
                if (!rejected && rejected.error() == reason) {
                    const OrderLifecycleFeeEvent transition{
                            .id = {.kind = OrderLifecycleFeeKind::Rejected, .source = key, .order_id = std::nullopt},
                            .request = request,
                            .before = nullptr,
                            .after = nullptr,
                            .requested_at = now,
                            .effective_at = now,
                            .closure_reason = OrderClosureReason::None,
                    };
                    const auto finalize = [] noexcept {};
                    if (const auto fees = commit_lifecycle_transition(transition, replay, finalize);
                        !fees) {
                        static_cast<void>(orders_.rollback_latest_submission(key));
                        return Outcome::failure(OrderSubmissionError::LifecycleFeePostingFailed);
                    }
                }
                if (!rejected) {
                    return Outcome::failure(rejected.error());
                }
                return Outcome::success(
                        RiskSubmissionReceipt{rejected.value(), RiskSubmissionDecision{}});
            };

            const InstrumentTermsRevision *revision = nullptr;
            if (terms_catalog_ != nullptr) {
                const auto found = terms_catalog_->find(original_request.instrument_id(), now, now);
                if (!found) {
                    return reject_submission(original_request,
                                             OrderSubmissionError::MissingInstrumentTerms);
                }
                revision = found.value();
            }
            auto effective = original_request;
            if (validate_order_ != nullptr) {
                const auto validated = validate_order_(validation_policy_, original_request, revision, now);
                if (!validated) {
                    const auto reason = [&] {
                        switch (validated.error()) {
                        case OrderValidationError::PriceOffTick:
                            return OrderSubmissionError::PriceOffTick;
                        case OrderValidationError::QuantityOffIncrement:
                            return OrderSubmissionError::QuantityOffIncrement;
                        case OrderValidationError::MissingInstrumentTerms:
                            return OrderSubmissionError::MissingInstrumentTerms;
                        case OrderValidationError::InvalidEffectiveRequest:
                            return OrderSubmissionError::InvalidEffectiveRequest;
                        case OrderValidationError::PolicyRejected:
                            return OrderSubmissionError::OrderValidationRejected;
                        }
                        return OrderSubmissionError::OrderValidationRejected;
                    }();
                    return reject_submission(original_request, reason);
                }
                effective = validated.value();
            }
            const auto invalid_adjustment = [&] {
                return effective.instrument_id() != original_request.instrument_id() ||
                       effective.side() != original_request.side() ||
                       effective.type() != original_request.type() ||
                       effective.stop_trigger_source() != original_request.stop_trigger_source() ||
                       effective.trailing_offset() != original_request.trailing_offset() ||
                       effective.validity() != original_request.validity() ||
                       effective.reduce_only() != original_request.reduce_only();
            };
            if (invalid_adjustment()) {
                return reject_submission(original_request,
                                         OrderSubmissionError::InvalidEffectiveRequest);
            }
            const auto assessed_risk = evaluate_hard_risk(
                    RiskCandidate{
                            .source = candidate_source.value_or(RiskCandidateSource{key}),
                            .request = effective},
                    now);
            if (!assessed_risk) {
                return Outcome::failure(assessed_risk.error());
            }
            auto risk_decision = std::move(assessed_risk).value();
            if (risk_decision.disposition == RiskGateDisposition::Rejected) {
                if (risk_decision.maximum_quantity || risk_decision.diagnostics.empty()) {
                    return Outcome::failure(HardRiskGateError::InvalidAssessment);
                }
                return Outcome::failure(std::move(risk_decision));
            }
            if (risk_decision.disposition == RiskGateDisposition::Reduced) {
                if (!risk_decision.maximum_quantity || risk_decision.diagnostics.empty() ||
                    risk_decision.maximum_quantity->scaled_units() == 0 ||
                    risk_decision.maximum_quantity->scaled_units() >=
                            effective.quantity().scaled_units()) {
                    return Outcome::failure(HardRiskGateError::InvalidAssessment);
                }
                const auto reduced = effective.with_quantity(*risk_decision.maximum_quantity);
                if (!reduced) {
                    return Outcome::failure(HardRiskGateError::InvalidAssessment);
                }
                effective = *reduced;
                if (validate_order_ != nullptr) {
                    const auto validated = validate_order_(validation_policy_, effective, revision, now);
                    if (!validated) {
                        const auto reason = [&] {
                            switch (validated.error()) {
                            case OrderValidationError::PriceOffTick:
                                return OrderSubmissionError::PriceOffTick;
                            case OrderValidationError::QuantityOffIncrement:
                                return OrderSubmissionError::QuantityOffIncrement;
                            case OrderValidationError::MissingInstrumentTerms:
                                return OrderSubmissionError::MissingInstrumentTerms;
                            case OrderValidationError::InvalidEffectiveRequest:
                                return OrderSubmissionError::InvalidEffectiveRequest;
                            case OrderValidationError::PolicyRejected:
                                return OrderSubmissionError::OrderValidationRejected;
                            }
                            return OrderSubmissionError::OrderValidationRejected;
                        }();
                        return reject_submission(original_request, reason);
                    }
                    effective = validated.value();
                }
                if (effective.quantity().scaled_units() >
                    risk_decision.maximum_quantity->scaled_units()) {
                    return Outcome::failure(HardRiskGateError::InvalidAssessment);
                }
            } else if (risk_decision.disposition == RiskGateDisposition::Allowed) {
                if (risk_decision.maximum_quantity || !risk_decision.diagnostics.empty()) {
                    return Outcome::failure(HardRiskGateError::InvalidAssessment);
                }
            } else {
                return Outcome::failure(HardRiskGateError::InvalidAssessment);
            }
            const auto &request = effective;
            const auto timing = resolve_order_effective_at_ == nullptr
                                        ? Result<MarketTimestamp, OrderEligibilityError>::success(now)
                                        : resolve_order_effective_at_(order_eligibility_model_, now,
                                                                      request);
            if (!timing) {
                return reject_submission(request,
                                         OrderSubmissionError::OrderEligibilityTimeInvalid);
            }
            const auto order_effective_at = timing.value();
            if (order_effective_at < now) {
                return reject_submission(request,
                                         OrderSubmissionError::OrderEligibilityTimeInvalid);
            }
            const auto admit = [](const OrderRequest &) { return true; };
            bool contingent = false;
            if (group_id) {
                const auto group = oco_groups_.find(*group_id);
                if (group == oco_groups_.end()) {
                    return reject_submission(request, OrderSubmissionError::UnknownOrderGroup);
                }
                const auto &definition = group->second.definition;
                contingent = definition.deferred_activation;
                if (request.instrument_id() != definition.instrument_id || request.side() != definition.side ||
                    request.reduce_only() != definition.reduce_only ||
                    request.quantity().scaled_units() > definition.maximum_fill.scaled_units()) {
                    return reject_submission(request, OrderSubmissionError::InvalidOrderGroupMember);
                }
                if (group->second.filled.scaled_units() >= definition.maximum_fill.scaled_units()) {
                    return reject_submission(request, OrderSubmissionError::OrderGroupCapacityReached);
                }
            } else if (request.reduce_only()) {
                if (const auto reason = reduce_only_admission_error(request)) {
                    return reject_submission(request, *reason);
                }
            }
            if (request.time_in_force() == TimeInForce::Unresolved) {
                return reject_submission(request, OrderSubmissionError::UnresolvedTimeInForce);
            }
            std::optional<MarketTimestamp> resolved_expiry;
            if (request.time_in_force() == TimeInForce::GoodTillDate) {
                const auto expiry = request.expires_at();
                if (!expiry || *expiry <= order_effective_at) {
                    return reject_submission(request, OrderSubmissionError::InvalidExpiry);
                }
            } else if (request.time_in_force() == TimeInForce::Day) {
                if (!session_calendar_) {
                    return reject_submission(request, OrderSubmissionError::MissingSessionCalendar);
                }
                const auto session = session_calendar_.session_at(request.instrument_id(), now);
                if (!session || session->session_key == 0 || session->opens_at > now ||
                    order_effective_at >= session->closes_at ||
                    session->closes_at <= session->opens_at) {
                    return reject_submission(request, OrderSubmissionError::OutsideActiveSession);
                }
                resolved_expiry = session->closes_at;
            }
            if (is_one_shot(request.time_in_force()) &&
                ((time_in_force_support_ == nullptr) ||
                 !time_in_force_support_(execution_policy_, request) ||
                 (queue_working_orders_ && (execution_attempt_ == nullptr)))) {
                return reject_submission(request, OrderSubmissionError::UnsupportedTimeInForce);
            }
            if (!orders_.before_instrument_cutoff(request.instrument_id(), order_effective_at)) {
                return reject_submission(request, OrderSubmissionError::InstrumentClosed);
            }
            if (request.is_stop()) {
                const auto source = request.stop_trigger_source();
                std::optional<ReplayDataCapability> capability;
                if (source.has_value()) {
                    switch (source.value()) {
                    case StopTriggerSource::TradePrice:
                        capability = ReplayDataCapability::TradePrints;
                        break;
                    case StopTriggerSource::ExecutableQuote:
                        capability = ReplayDataCapability::TopOfBookQuotes;
                        break;
                    case StopTriggerSource::CompletedBarRange:
                        capability = ReplayDataCapability::CompletedBars;
                        break;
                    case StopTriggerSource::Custom:
                        break;
                    }
                }
                if (source == StopTriggerSource::Custom && (custom_trigger_policy_ != nullptr) &&
                    (custom_trigger_capabilities_ != nullptr)) {
                    capability = custom_trigger_capabilities_(custom_trigger_policy_, request);
                }
                if (!capability || *capability == ReplayDataCapability::None ||
                    !capabilities_.includes(request.instrument_id(), *capability)) {
                    return reject_submission(request, OrderSubmissionError::MissingTriggerCapability);
                }
                if (!queue_working_orders_) {
                    return reject_submission(request, OrderSubmissionError::UnsupportedOrderType);
                }
            }
            const bool risk_was_reduced =
                    risk_decision.disposition == RiskGateDisposition::Reduced;
            auto submission_decision = RiskSubmissionDecision{std::move(risk_decision)};
            std::map<OrderSubmissionId, RiskSubmissionDecision> staged_risk_decision;
            if (risk_was_reduced) {
                staged_risk_decision.emplace(key, submission_decision);
            }
            const auto expiry = resolved_expiry ? resolved_expiry : request.expires_at();
            auto pending_entry = pending_.end();
            bool pending_reserved = false;
            bool expiry_reserved = false;
            bool eligibility_reserved = false;
            bool timing_reserved = false;
            bool opportunity_reserved = false;
            bool arrival_tracking_reserved = false;
            std::optional<OrderId> admitted_id;
            std::optional<ReplayEvent> arrival_wake;
            const auto rollback_admission = [&] noexcept {
                if (admitted_id) {
                    const auto ordinal = std::to_underlying(*admitted_id);
                    if (ordinal != 0 && ordinal == eligibility_barriers_.size()) {
                        eligibility_barriers_.pop_back();
                    }
                    if (ordinal != 0 && ordinal == order_timings_.size()) {
                        order_timings_.pop_back();
                    }
                    if (ordinal != 0 && ordinal == missed_execution_opportunities_.size()) {
                        missed_execution_opportunities_.pop_back();
                    }
                    if (ordinal != 0 && ordinal == pending_arrival_active_.size()) {
                        if (pending_arrival_active_.at(pending_arrival_active_.size() - 1U) != 0U) {
                            --active_pending_arrivals_;
                        }
                        pending_arrival_active_.pop_back();
                    }
                    const auto arrival = std::ranges::find(
                            pending_arrivals_, *admitted_id, &PendingArrival::id);
                    if (arrival != pending_arrivals_.end()) {
                        pending_arrivals_.erase(arrival);
                        std::ranges::make_heap(pending_arrivals_, LaterArrival{});
                    }
                    if (auto pending = pending_.find(request.instrument_id()); pending != pending_.end()) {
                        const auto found = std::ranges::find(pending->second, *admitted_id, &PendingOrder::id);
                        if (found != pending->second.end()) {
                            pending->second.erase(found);
                        }
                        if (pending->second.empty()) {
                            pending_.erase(pending);
                        }
                    }
                    const auto expiring = std::ranges::find(expiry_heap_, *admitted_id, &ExpiringOrder::id);
                    if (expiring != expiry_heap_.end()) {
                        *expiring = expiry_heap_.at(expiry_heap_.size() - 1U);
                        expiry_heap_.pop_back();
                        std::ranges::make_heap(expiry_heap_, EarlierExpiry{});
                    }
                    static_cast<void>(orders_.rollback_latest_submission(key));
                    admitted_id.reset();
                    pending_reserved = false;
                    expiry_reserved = false;
                    eligibility_reserved = false;
                    timing_reserved = false;
                    opportunity_reserved = false;
                    arrival_tracking_reserved = false;
                } else {
                    if (eligibility_reserved) {
                        eligibility_barriers_.pop_back();
                        eligibility_reserved = false;
                    }
                    if (timing_reserved) {
                        order_timings_.pop_back();
                        timing_reserved = false;
                    }
                    if (opportunity_reserved) {
                        missed_execution_opportunities_.pop_back();
                        opportunity_reserved = false;
                    }
                    if (arrival_tracking_reserved) {
                        pending_arrival_active_.pop_back();
                        arrival_tracking_reserved = false;
                    }
                    if (pending_reserved) {
                        pending_entry->second.pop_back();
                        pending_reserved = false;
                        if (pending_entry->second.empty()) {
                            pending_.erase(pending_entry);
                        }
                    } else if (pending_entry != pending_.end() && pending_entry->second.empty()) {
                        pending_.erase(pending_entry);
                    }
                    if (expiry_reserved) {
                        expiry_heap_.pop_back();
                        expiry_reserved = false;
                    }
                }
            };
            try {
                if (std::to_underlying(orders_.last_accepted_id()) != eligibility_barriers_.size() ||
                    order_timings_.size() != eligibility_barriers_.size() ||
                    missed_execution_opportunities_.size() != eligibility_barriers_.size() ||
                    pending_arrival_active_.size() != eligibility_barriers_.size()) {
                    return Outcome::failure(OrderSubmissionError::InProgress);
                }
                eligibility_barriers_.push_back(std::numeric_limits<std::uint64_t>::max());
                eligibility_reserved = true;
                order_timings_.push_back(
                        OrderTiming{.effective_at = order_effective_at});
                timing_reserved = true;
                missed_execution_opportunities_.push_back(0U);
                opportunity_reserved = true;
                pending_arrival_active_.push_back(0U);
                arrival_tracking_reserved = true;
                // Allocate replay tracking before the registry publishes an accepted ID.
                if (queue_working_orders_) {
                    pending_entry = pending_.try_emplace(request.instrument_id()).first;
                    pending_entry->second.push_back({.accepted_at = now, .id = OrderId{}});
                    pending_reserved = true;
                }
                if (expiry) {
                    expiry_heap_.push_back({.expires_at = *expiry, .id = OrderId{}});
                    expiry_reserved = true;
                }

                const auto receipt = orders_.submit(key, request, admit, now, resolved_expiry,
                                                    contingent, &original_request);
                if (receipt && receipt.value().is_new && receipt.value().order_id) {
                    eligibility_reserved = false;
                    timing_reserved = false;
                    opportunity_reserved = false;
                    admitted_id = receipt.value().order_id;
                    const auto after = orders_.find(*receipt.value().order_id);
                    if (!after) {
                        rollback_admission();
                        return Outcome::failure(OrderSubmissionError::LifecycleFeePostingFailed);
                    }
                    auto report_delivery = stage_report_delivery();
                    const auto acknowledgement = OrderUpdate::from_order(
                            key, *after, order_effective_at);
                    const ReplayPayload acknowledgement_payload{acknowledgement};
                    const auto planned_acknowledgement = report_delivery.add(
                            acknowledgement_payload, OrderReportKind::Acknowledgement,
                            order_effective_at);
                    if (!planned_acknowledgement) {
                        rollback_admission();
                        return Outcome::failure(OrderSubmissionError::ReportDeliveryFailed);
                    }
                    const auto &acknowledgement_report =
                            report_delivery.at(planned_acknowledgement.value());
                    const std::array acknowledgement_timings{acknowledgement_report.timing};
                    auto acknowledgement_visibility = stage_order_update_visibility(
                            std::span<const OrderUpdate>{&acknowledgement, 1},
                            acknowledgement_timings,
                            [after](const OrderUpdate &) -> const WorkingOrder & {
                                return *after;
                            });
                    if (!queue_working_orders_ && order_effective_at > now) {
                        if (execution_policy_ != nullptr) {
                            pending_arrivals_.push_back(PendingArrival{
                                    .effective_at = order_effective_at,
                                    .id = *receipt.value().order_id,
                            });
                            std::ranges::push_heap(pending_arrivals_, LaterArrival{});
                        }
                        const ReplayPayload payload{ReplayControlEvent::order_arrival(
                                *receipt.value().order_id, order_effective_at)};
                        const auto wake = ReplayEvent::from_payload(payload, order_effective_at);
                        if (!wake) {
                            rollback_admission();
                            return Outcome::failure(
                                    OrderSubmissionError::OrderEligibilityTimeInvalid);
                        }
                        arrival_wake = *wake;
                        if (!replay.reserve_pending_additional(1)) {
                            rollback_admission();
                            return Outcome::failure(
                                    OrderSubmissionError::OrderEligibilityTimeInvalid);
                        }
                    }
                    auto fee_estimate = estimate_fee_reserve(*after, now);
                    if (!fee_estimate) {
                        rollback_admission();
                        return Outcome::failure(fee_estimate.error());
                    }
                    std::optional<CapitalReservationBook::PreparedChange> staged_reservation;
                    if (!reserve_amounts.empty() || !fee_estimate.value().empty()) {
                        auto reservation = reservations_.prepare_replace_components(
                                *receipt.value().order_id,
                                CapitalReservationBook::ReserveComponents{
                                        .capital = reserve_amounts,
                                        .fees = fee_estimate.value()},
                                remainder_policy);
                        if (!reservation) {
                            rollback_admission();
                            return Outcome::failure(reservation.error());
                        }
                        staged_reservation.emplace(std::move(reservation).value());
                    }
                    if (pending_reserved) {
                        pending_entry->second.back().id = *receipt.value().order_id;
                    }
                    if (expiry_reserved) {
                        expiry_heap_.at(expiry_heap_.size() - 1U).id =
                                *receipt.value().order_id;
                        std::ranges::push_heap(expiry_heap_, EarlierExpiry{});
                    }

                    if (!defer_lifecycle_fee) {
                        const OrderLifecycleFeeEvent transition{
                                .id = {.kind = lifecycle_kind, .source = key, .order_id = receipt.value().order_id},
                                .request = after->request(),
                                .before = lifecycle_before,
                                .after = std::addressof(*after),
                                .requested_at = now,
                                .effective_at = now,
                                .closure_reason = lifecycle_kind == OrderLifecycleFeeKind::Replaced
                                                          ? OrderClosureReason::Replacement
                                                          : OrderClosureReason::None,
                        };
                        const auto finalize = [&staged_reservation, &arrival_wake,
                                               &replay, &report_delivery,
                                               &acknowledgement_report,
                                               &acknowledgement_visibility] noexcept {
                            if (arrival_wake && !replay.schedule(*arrival_wake)) {
                                std::terminate();
                            }
                            if (!replay.schedule(acknowledgement_report.event)) {
                                std::terminate();
                            }
                            report_delivery.commit();
                            acknowledgement_visibility.commit();
                            if (staged_reservation) {
                                staged_reservation->commit();
                            }
                        };
                        if (const auto fees = commit_lifecycle_transition(
                                    transition, replay, finalize,
                                    1U + (arrival_wake ? 1U : 0U));
                            !fees) {
                            rollback_admission();
                            return Outcome::failure(OrderSubmissionError::LifecycleFeePostingFailed);
                        }
                    } else {
                        const auto reserved = replay.reserve_pending_additional(
                                1U + (arrival_wake ? 1U : 0U));
                        if (!reserved) {
                            rollback_admission();
                            return Outcome::failure(OrderSubmissionError::ReportDeliveryFailed);
                        }
                        if (staged_reservation) {
                            staged_reservation->commit();
                        }
                        if (arrival_wake && !replay.schedule(*arrival_wake)) {
                            std::terminate();
                        }
                        if (!replay.schedule(acknowledgement_report.event)) {
                            std::terminate();
                        }
                        report_delivery.commit();
                        acknowledgement_visibility.commit();
                    }
                    if (arrival_wake) {
                        const auto *control =
                                std::get_if<ReplayControlEvent>(&arrival_wake->payload());
                        const auto ordinal = control == nullptr
                                                     ? std::uint64_t{0}
                                                     : static_cast<std::uint64_t>(control->order_id());
                        if (ordinal == 0 || ordinal > pending_arrival_active_.size()) {
                            std::terminate();
                        }
                        auto &active = pending_arrival_active_.at(
                                static_cast<std::size_t>(ordinal - 1U));
                        if (active != 0U) {
                            std::terminate();
                        }
                        active = 1U;
                        ++active_pending_arrivals_;
                    }
                    arrival_tracking_reserved = false;
                    if (expiry_reserved) {
                        ++active_expiring_orders_;
                    }
                    admitted_id.reset();
                    pending_reserved = false;
                    expiry_reserved = false;
                } else {
                    eligibility_barriers_.pop_back();
                    eligibility_reserved = false;
                    order_timings_.pop_back();
                    timing_reserved = false;
                    missed_execution_opportunities_.pop_back();
                    opportunity_reserved = false;
                    pending_arrival_active_.pop_back();
                    arrival_tracking_reserved = false;
                    if (pending_reserved) {
                        pending_entry->second.pop_back();
                        pending_reserved = false;
                    }
                    if (expiry_reserved) {
                        expiry_heap_.pop_back();
                        expiry_reserved = false;
                    }
                    if (pending_entry != pending_.end() && pending_entry->second.empty()) {
                        pending_.erase(pending_entry);
                    }
                }
                if (receipt && receipt.value().is_new && receipt.value().order_id &&
                    !staged_risk_decision.empty()) {
                    risk_decisions_.insert(staged_risk_decision.extract(key));
                }
                if (!receipt) {
                    return Outcome::failure(RiskSubmissionError{receipt.error()});
                }
                return Outcome::success(
                        RiskSubmissionReceipt{receipt.value(), std::move(submission_decision)});
            } catch (...) {
                rollback_admission();
                throw;
            }
        }

        Result<void, OrderGroupError> ExecutionReplayState::create_oco_group(
                const OcoGroupDefinition definition) {
            using Outcome = Result<void, OrderGroupError>;
            if (definition.id == OrderGroupId{}) {
                return Outcome::failure(OrderGroupError::InvalidId);
            }
            if (definition.maximum_fill.scaled_units() == 0 ||
                (definition.side != OrderSide::Buy && definition.side != OrderSide::Sell)) {
                return Outcome::failure(OrderGroupError::InvalidCapacity);
            }
            if (const auto existing = oco_groups_.find(definition.id); existing != oco_groups_.end()) {
                return existing->second.definition == definition
                               ? Outcome::success()
                               : Outcome::failure(OrderGroupError::ConflictingDefinition);
            }
            if (definition.reduce_only && !definition.deferred_activation) {
                const auto market_request = OrderRequest::market(
                        definition.instrument_id, definition.side, definition.maximum_fill);
                if (!market_request) {
                    return Outcome::failure(OrderGroupError::InvalidCapacity);
                }
                const auto request = market_request->with_reduce_only();
                if (const auto error = reduce_only_admission_error(request)) {
                    switch (*error) {
                    case OrderSubmissionError::ReduceOnlyRequiresAccounting:
                    case OrderSubmissionError::ReduceOnlyPositionUnavailable:
                        return Outcome::failure(OrderGroupError::PositionUnavailable);
                    case OrderSubmissionError::ReduceOnlyWrongSide:
                        return Outcome::failure(OrderGroupError::WrongExitDirection);
                    case OrderSubmissionError::ReduceOnlyExceedsAvailable:
                        return Outcome::failure(OrderGroupError::InsufficientPosition);
                    default:
                        return Outcome::failure(OrderGroupError::MutationInProgress);
                    }
                }
            }
            const auto active_capacity = definition.deferred_activation ? Quantity{} : definition.maximum_fill;
            oco_groups_.emplace(definition.id,
                                OcoGroupState{.definition = definition, .filled = Quantity{}, .active_capacity = active_capacity, .members = {}, .first_member = OrderId{}});
            return Outcome::success();
        }

        RiskSubmissionResult ExecutionReplayState::submit_oco_member(
                const OrderGroupId group_id, const OrderSubmissionId key, const OrderRequest &request,
                const MarketTimestamp now, const ReplayContext &replay,
                const bool defer_lifecycle_fee, const std::span<const Money> reserve_amounts,
                const CapitalReservationRemainderPolicy remainder_policy) {
            using Outcome = RiskSubmissionResult;
            if (const auto accepted = orders_.accepted_order(key)) {
                const auto membership = order_groups_.find(*accepted);
                if (membership == order_groups_.end() || membership->second != group_id) {
                    return Outcome::failure(OrderSubmissionError::InvalidOrderGroupMember);
                }
                return submit(key, request, now, replay, group_id,
                              OrderLifecycleFeeKind::Accepted, nullptr, defer_lifecycle_fee,
                              reserve_amounts, remainder_policy);
            }
            if (const auto prior = orders_.retry_decision(key, request)) {
                if (!*prior) {
                    return Outcome::failure(RiskSubmissionError{prior->error()});
                }
                return Outcome::success(RiskSubmissionReceipt{
                        prior->value(),
                        RiskSubmissionDecision{},
                });
            }
            const auto reject_submission = [&](const OrderSubmissionError reason) -> Outcome {
                const auto rejected = orders_.reject(key, request, reason);
                if (!rejected && rejected.error() == reason) {
                    const OrderLifecycleFeeEvent transition{
                            .id = {.kind = OrderLifecycleFeeKind::Rejected, .source = key, .order_id = std::nullopt},
                            .request = request,
                            .before = nullptr,
                            .after = nullptr,
                            .requested_at = now,
                            .effective_at = now,
                            .closure_reason = OrderClosureReason::None,
                    };
                    const auto finalize = [] noexcept {};
                    if (const auto fees = commit_lifecycle_transition(transition, replay, finalize);
                        !fees) {
                        static_cast<void>(orders_.rollback_latest_submission(key));
                        return Outcome::failure(OrderSubmissionError::LifecycleFeePostingFailed);
                    }
                }
                if (!rejected) {
                    return Outcome::failure(RiskSubmissionError{rejected.error()});
                }
                return Outcome::success(RiskSubmissionReceipt{
                        rejected.value(),
                        RiskSubmissionDecision{},
                });
            };
            const auto group = oco_groups_.find(group_id);
            if (group == oco_groups_.end()) {
                return reject_submission(OrderSubmissionError::UnknownOrderGroup);
            }
            const auto &definition = group->second.definition;
            if (request.instrument_id() != definition.instrument_id || request.side() != definition.side ||
                request.reduce_only() != definition.reduce_only ||
                request.quantity().scaled_units() > definition.maximum_fill.scaled_units()) {
                return reject_submission(OrderSubmissionError::InvalidOrderGroupMember);
            }
            if (group->second.filled.scaled_units() >= definition.maximum_fill.scaled_units()) {
                return reject_submission(OrderSubmissionError::OrderGroupCapacityReached);
            }

            if (definition.reduce_only && !definition.deferred_activation) {
                Quantity open_members{};
                for (const auto member : group->second.members) {
                    const auto existing = orders_.find(member);
                    if (!existing || is_terminal(existing->status())) {
                        continue;
                    }
                    const auto total = open_members.checked_add(existing->open_quantity());
                    if (!total) {
                        return reject_submission(OrderSubmissionError::ReduceOnlyExceedsAvailable);
                    }
                    open_members = *total;
                }
                const auto remaining = definition.maximum_fill.checked_subtract(group->second.filled);
                if (!remaining) {
                    return reject_submission(OrderSubmissionError::OrderGroupCapacityReached);
                }
                const auto current_units = open_members.scaled_units() < remaining->scaled_units()
                                                   ? open_members.scaled_units()
                                                   : remaining->scaled_units();
                const auto possible_total = open_members.checked_add(request.quantity());
                if (!possible_total) {
                    return reject_submission(OrderSubmissionError::ReduceOnlyExceedsAvailable);
                }
                const auto next_units = possible_total->scaled_units() < remaining->scaled_units()
                                                ? possible_total->scaled_units()
                                                : remaining->scaled_units();
                const auto additional = next_units - current_units;
                if (additional != 0) {
                    const auto additional_quantity = Quantity::from_scaled_units(additional);
                    if (!additional_quantity) {
                        return reject_submission(OrderSubmissionError::OrderGroupCapacityReached);
                    }
                    const auto market_request = OrderRequest::market(
                            definition.instrument_id, definition.side, *additional_quantity);
                    if (!market_request) {
                        return reject_submission(OrderSubmissionError::OrderGroupCapacityReached);
                    }
                    const auto additional_request = market_request->with_reduce_only();
                    if (const auto error = reduce_only_admission_error(additional_request)) {
                        return reject_submission(*error);
                    }
                }
            }

            if (group->second.members.size() == group->second.members.max_size()) {
                return reject_submission(OrderSubmissionError::OrderIdsExhausted);
            }
            group->second.members.reserve(group->second.members.size() + 1);
            const auto last = std::to_underlying(orders_.last_accepted_id());
            if (last == std::numeric_limits<std::uint64_t>::max()) {
                return reject_submission(OrderSubmissionError::OrderIdsExhausted);
            }
            const auto expected_id = OrderId{last + 1};
            const auto [membership, inserted] = order_groups_.try_emplace(expected_id, group_id);
            if (!inserted) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }
            try {
                auto receipt = submit(key, request, now, replay, group_id,
                                      OrderLifecycleFeeKind::Accepted, nullptr, defer_lifecycle_fee,
                                      reserve_amounts, remainder_policy);
                if (!receipt.has_value()) {
                    order_groups_.erase(membership);
                    return receipt;
                }
                const auto &receipt_value = receipt.value();
                if (!receipt_value.is_new || !receipt_value.order_id.has_value()) {
                    order_groups_.erase(membership);
                    if (receipt_value.order_id.has_value()) {
                        const auto existing = order_groups_.find(receipt_value.order_id.value());
                        if (existing == order_groups_.end() || existing->second != group_id) {
                            return Outcome::failure(OrderSubmissionError::InvalidOrderGroupMember);
                        }
                    }
                    return receipt;
                }
                const auto accepted_id = receipt_value.order_id.value();
                if (accepted_id != expected_id) {
                    order_groups_.erase(membership);
                    return Outcome::failure(OrderSubmissionError::InvalidOrderGroupMember);
                }
                group->second.members.push_back(expected_id);
                if (group->second.first_member == OrderId{}) {
                    group->second.first_member = expected_id;
                }
                return receipt;
            } catch (...) {
                order_groups_.erase(expected_id);
                throw;
            }
        }

        Result<void, OrderBracketError> ExecutionReplayState::create_bracket(
                const BracketDefinition &definition, const MarketTimestamp now,
                const ReplayContext &replay,
                const std::span<const OrderCapitalReservationProposal> reservations) {
            using Outcome = Result<void, OrderBracketError>;
            const auto bracket_error = [](const RiskSubmissionError &error) {
                return std::visit(
                        [](const auto &issue) -> OrderBracketError { return issue; }, error);
            };
            if (const auto existing = bracket_definitions_.find(definition.id);
                existing != bracket_definitions_.end()) {
                return existing->second == definition
                               ? Outcome::success()
                               : Outcome::failure(OrderBracketIssue::ConflictingDefinition);
            }
            if (ledger_ == nullptr) {
                return Outcome::failure(OrderGroupError::PositionUnavailable);
            }
            const auto parent = orders_.find(definition.parent_order_id);
            if (!parent || is_terminal(parent->status()) || parent->status() == OrderStatus::Contingent ||
                parent->request().reduce_only() || parent->filled_quantity().scaled_units() != 0 ||
                bracket_groups_by_parent_.contains(definition.parent_order_id)) {
                return Outcome::failure(bracket_groups_by_parent_.contains(definition.parent_order_id)
                                                ? OrderBracketIssue::ParentAlreadyBracketed
                                                : OrderBracketIssue::InvalidParent);
            }
            const auto parent_key = orders_.submission_id(definition.parent_order_id);
            const auto &parent_request = parent->request();
            const auto expected_exit_side = parent_request.side() == OrderSide::Buy
                                                    ? OrderSide::Sell
                                                    : OrderSide::Buy;
            const auto valid_exit = [&](const OrderRequest &request) noexcept {
                return request.instrument_id() == parent_request.instrument_id() &&
                       request.side() == expected_exit_side && request.reduce_only() &&
                       request.quantity() == parent_request.quantity();
            };
            if (!parent_key || *parent_key == definition.first_exit_key ||
                *parent_key == definition.second_exit_key ||
                definition.first_exit_key == definition.second_exit_key ||
                !valid_exit(definition.first_exit) || !valid_exit(definition.second_exit)) {
                return Outcome::failure(OrderBracketIssue::InvalidChildren);
            }
            if (bracket_parents_by_group_.contains(definition.id)) {
                return Outcome::failure(OrderBracketIssue::ConflictingDefinition);
            }
            if (orders_.retry_decision(definition.first_exit_key, definition.first_exit) ||
                orders_.retry_decision(definition.second_exit_key, definition.second_exit)) {
                return Outcome::failure(OrderBracketIssue::InvalidChildren);
            }
            const auto reserve_for = [&reservations](const OrderSubmissionId key) noexcept {
                const auto proposal = std::ranges::find(reservations, key,
                                                        &OrderCapitalReservationProposal::submission_id);
                return proposal == reservations.end() ? std::span<const Money>{}
                                                      : proposal->amounts;
            };
            const auto remainder_policy_for = [&reservations](
                                                      const OrderSubmissionId key) noexcept {
                const auto proposal = std::ranges::find(
                        reservations, key, &OrderCapitalReservationProposal::submission_id);
                return proposal == reservations.end()
                               ? CapitalReservationRemainderPolicy::ProportionalToOpenQuantity
                               : proposal->remainder_policy;
            };

            // Allocate the final relationship nodes before accepting either child.
            std::map<OrderId, OrderGroupId> staged_parent_link;
            std::map<OrderGroupId, OrderId> staged_group_link;
            std::map<OrderGroupId, BracketDefinition> staged_definition;
            staged_parent_link.emplace(definition.parent_order_id, definition.id);
            staged_group_link.emplace(definition.id, definition.parent_order_id);
            staged_definition.emplace(definition.id, definition);

            const OcoGroupDefinition group_definition{
                    .id = definition.id,
                    .instrument_id = parent_request.instrument_id(),
                    .side = expected_exit_side,
                    .maximum_fill = parent_request.quantity(),
                    .reduce_only = true,
                    .deferred_activation = true,
            };
            if (const auto declared = create_oco_group(group_definition); !declared) {
                return Outcome::failure(declared.error());
            }
            const auto rollback_child = [&](const OrderSubmissionId key,
                                            const std::optional<OrderId> id) noexcept {
                if (id) {
                    const auto order = orders_.find(*id);
                    if (!order) {
                        return false;
                    }
                    const auto ordinal = std::to_underlying(*id);
                    if (ordinal == 0 || ordinal != eligibility_barriers_.size() ||
                        ordinal != order_timings_.size() ||
                        ordinal != missed_execution_opportunities_.size() ||
                        ordinal != pending_arrival_active_.size()) {
                        return false;
                    }
                    const auto pending_updates = pending_order_updates_.find(key);
                    if (pending_updates == pending_order_updates_.end()) {
                        return false;
                    }
                    const auto staged_updates = std::ranges::count_if(
                            pending_updates->second,
                            [id](const PendingOrderUpdate &update) noexcept {
                                return update.report.order_id() == id;
                            });
                    const auto visible = visible_orders_.find(*id);
                    if (staged_updates != 1 || visible == visible_orders_.end() ||
                        visible->second.pending_reports == 0) {
                        return false;
                    }
                    const auto withdrawn = replay.remove_pending_if(
                            [key, id](const ReplayEvent &event) noexcept {
                                const auto *update =
                                        std::get_if<OrderUpdate>(&event.payload());
                                return update != nullptr &&
                                       update->submission_id() == key &&
                                       update->order_id() == id;
                            });
                    if (!withdrawn || withdrawn.value() != 1U) {
                        return false;
                    }
                    std::erase_if(pending_updates->second,
                                  [id](const PendingOrderUpdate &update) noexcept {
                                      return update.report.order_id() == id;
                                  });
                    if (pending_updates->second.empty()) {
                        pending_order_updates_.erase(pending_updates);
                    }
                    visible_orders_.erase(visible);
                    retire_pending_arrival(*id);
                    pending_arrival_active_.pop_back();
                    eligibility_barriers_.pop_back();
                    order_timings_.pop_back();
                    missed_execution_opportunities_.pop_back();
                    const auto arrival = std::ranges::find(
                            pending_arrivals_, *id, &PendingArrival::id);
                    if (arrival != pending_arrivals_.end()) {
                        *arrival = pending_arrivals_.at(pending_arrivals_.size() - 1U);
                        pending_arrivals_.pop_back();
                        std::ranges::make_heap(pending_arrivals_, LaterArrival{});
                    }
                    if (const auto pending = pending_.find(order->request().instrument_id());
                        pending != pending_.end()) {
                        const auto position = std::ranges::find(pending->second, *id, &PendingOrder::id);
                        if (position != pending->second.end()) {
                            pending->second.erase(position);
                        }
                        if (pending->second.empty()) {
                            pending_.erase(pending);
                        }
                    }
                    const auto expiry = std::ranges::find(expiry_heap_, *id, &ExpiringOrder::id);
                    if (expiry != expiry_heap_.end()) {
                        *expiry = expiry_heap_.at(expiry_heap_.size() - 1U);
                        expiry_heap_.pop_back();
                        if (active_expiring_orders_ == 0) {
                            std::terminate();
                        }
                        --active_expiring_orders_;
                        std::ranges::make_heap(expiry_heap_, EarlierExpiry{});
                    }
                    order_groups_.erase(*id);
                    auto released = reservations_.prepare_replace(*id, {});
                    if (!released) {
                        return false;
                    }
                    released.value().commit();
                }
                const auto rolled_back = orders_.rollback_latest_submission(key);
                if (rolled_back) {
                    risk_decisions_.erase(key);
                }
                return rolled_back;
            };
            const auto first = submit_oco_member(
                    definition.id, definition.first_exit_key, definition.first_exit, now, replay, true,
                    reserve_for(definition.first_exit_key),
                    remainder_policy_for(definition.first_exit_key));
            if (!first) {
                static_cast<void>(rollback_child(definition.first_exit_key, std::nullopt));
                oco_groups_.erase(definition.id);
                return Outcome::failure(bracket_error(first.error()));
            }
            const auto first_id = first.value().order_id;
            const auto second = submit_oco_member(
                    definition.id, definition.second_exit_key, definition.second_exit, now, replay, true,
                    reserve_for(definition.second_exit_key),
                    remainder_policy_for(definition.second_exit_key));
            if (!second) {
                static_cast<void>(rollback_child(definition.second_exit_key, std::nullopt));
                static_cast<void>(rollback_child(definition.first_exit_key, first_id));
                oco_groups_.erase(definition.id);
                return Outcome::failure(bracket_error(second.error()));
            }
            const auto second_id = second.value().order_id;
            const auto first_order = first_id ? orders_.find(*first_id) : std::nullopt;
            const auto second_order = second_id ? orders_.find(*second_id) : std::nullopt;
            if (!first_id || !second_id || !first_order || !second_order) {
                static_cast<void>(rollback_child(definition.second_exit_key, second_id));
                static_cast<void>(rollback_child(definition.first_exit_key, first_id));
                oco_groups_.erase(definition.id);
                return Outcome::failure(OrderBracketIssue::InvalidChildren);
            }
            const std::array transitions{
                    OrderLifecycleFeeEvent{
                            .id = {.kind = OrderLifecycleFeeKind::Accepted, .source = definition.first_exit_key, .order_id = first_id},
                            .request = first_order->request(),
                            .before = nullptr,
                            .after = std::addressof(*first_order),
                            .requested_at = now,
                            .effective_at = now,
                            .closure_reason = OrderClosureReason::None,
                    },
                    OrderLifecycleFeeEvent{
                            .id = {.kind = OrderLifecycleFeeKind::Accepted, .source = definition.second_exit_key, .order_id = second_id},
                            .request = second_order->request(),
                            .before = nullptr,
                            .after = std::addressof(*second_order),
                            .requested_at = now,
                            .effective_at = now,
                            .closure_reason = OrderClosureReason::None,
                    },
            };
            const auto finalize = [&] noexcept {
                static_cast<void>(bracket_groups_by_parent_.insert(
                        staged_parent_link.extract(staged_parent_link.begin())));
                static_cast<void>(bracket_parents_by_group_.insert(
                        staged_group_link.extract(staged_group_link.begin())));
                static_cast<void>(bracket_definitions_.insert(
                        staged_definition.extract(staged_definition.begin())));
            };
            try {
                if (const auto fees = commit_lifecycle_transitions(transitions, replay, finalize);
                    !fees) {
                    static_cast<void>(rollback_child(definition.second_exit_key, second_id));
                    static_cast<void>(rollback_child(definition.first_exit_key, first_id));
                    oco_groups_.erase(definition.id);
                    return Outcome::failure(OrderSubmissionError::LifecycleFeePostingFailed);
                }
            } catch (...) {
                static_cast<void>(rollback_child(definition.second_exit_key, second_id));
                static_cast<void>(rollback_child(definition.first_exit_key, first_id));
                oco_groups_.erase(definition.id);
                throw;
            }
            return Outcome::success();
        }

        std::optional<OrderSubmissionError> ExecutionReplayState::reduce_only_admission_error(
                const OrderRequest &request) const noexcept {
            if (ledger_ == nullptr) {
                return OrderSubmissionError::ReduceOnlyRequiresAccounting;
            }
            const auto current = ledger_->position(request.instrument_id());
            if (!current || current->side() == PositionSide::Flat) {
                return OrderSubmissionError::ReduceOnlyPositionUnavailable;
            }
            const bool closes_position =
                    (current->side() == PositionSide::Long && request.side() == OrderSide::Sell) ||
                    (current->side() == PositionSide::Short && request.side() == OrderSide::Buy);
            if (!closes_position) {
                return OrderSubmissionError::ReduceOnlyWrongSide;
            }

            Quantity reserved{};
            bool reservation_overflow = false;
            orders_.visit_live_reduce_only_orders(
                    request.instrument_id(), request.side(), std::nullopt,
                    [&](const WorkingOrder &order) {
                        if (reservation_overflow || order_groups_.contains(order.id())) {
                            return;
                        }
                        const auto total = reserved.checked_add(order.open_quantity());
                        if (!total) {
                            reservation_overflow = true;
                            return;
                        }
                        reserved = *total;
                    });
            if (reservation_overflow) {
                return OrderSubmissionError::ReduceOnlyExceedsAvailable;
            }
            for (const auto &[id, group] : oco_groups_) {
                static_cast<void>(id);
                const auto &definition = group.definition;
                if (!definition.reduce_only || definition.instrument_id != request.instrument_id() ||
                    definition.side != request.side()) {
                    continue;
                }
                if (group.active_capacity.scaled_units() == 0) {
                    continue;
                }
                Quantity open_members{};
                bool active = false;
                for (const auto member : group.members) {
                    const auto order = orders_.find(member);
                    if (!order || is_terminal(order->status())) {
                        continue;
                    }
                    active = true;
                    const auto total_open = open_members.checked_add(order->open_quantity());
                    if (!total_open) {
                        return OrderSubmissionError::ReduceOnlyExceedsAvailable;
                    }
                    open_members = *total_open;
                }
                if (!active) {
                    continue;
                }
                const auto remaining = group.active_capacity.checked_subtract(group.filled);
                if (!remaining) {
                    return OrderSubmissionError::ReduceOnlyExceedsAvailable;
                }
                const auto group_reservation = open_members.scaled_units() < remaining->scaled_units()
                                                       ? open_members
                                                       : *remaining;
                const auto total = reserved.checked_add(group_reservation);
                if (!total) {
                    return OrderSubmissionError::ReduceOnlyExceedsAvailable;
                }
                reserved = *total;
            }
            const auto available = current->quantity().checked_subtract(reserved);
            if (!available || request.quantity().scaled_units() > available->scaled_units()) {
                return OrderSubmissionError::ReduceOnlyExceedsAvailable;
            }
            return std::nullopt;
        }

        ExecutionReplayState::ReduceOnlyCapacity ExecutionReplayState::reduce_only_capacity(
                const WorkingOrder &order) const noexcept {
            const auto &request = order.request();
            if (!request.reduce_only()) {
                if (const auto membership = order_groups_.find(order.id()); membership != order_groups_.end()) {
                    const auto group = oco_groups_.find(membership->second);
                    if (group == oco_groups_.end()) {
                        return {.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
                    }
                    const auto remaining = group->second.active_capacity.checked_subtract(
                            group->second.filled);
                    if (!remaining) {
                        return {.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
                    }
                    const auto units = remaining->scaled_units() < order.open_quantity().scaled_units()
                                               ? remaining->scaled_units()
                                               : order.open_quantity().scaled_units();
                    const auto capacity = Quantity::from_scaled_units(units);
                    return capacity ? ReduceOnlyCapacity{.position_can_be_reduced = true, .valid = true, .quantity = *capacity}
                                    : ReduceOnlyCapacity{.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
                }
                return {.position_can_be_reduced = true, .valid = true, .quantity = order.open_quantity()};
            }
            if (ledger_ == nullptr) {
                return {.position_can_be_reduced = false, .valid = true, .quantity = Quantity{}};
            }
            const auto current = ledger_->position(request.instrument_id());
            if (!current || current->side() == PositionSide::Flat) {
                return {.position_can_be_reduced = false, .valid = true, .quantity = Quantity{}};
            }
            const bool closes_position =
                    (current->side() == PositionSide::Long && request.side() == OrderSide::Sell) ||
                    (current->side() == PositionSide::Short && request.side() == OrderSide::Buy);
            if (!closes_position) {
                return {.position_can_be_reduced = false, .valid = true, .quantity = Quantity{}};
            }

            Quantity reserved{};
            const auto order_group = order_groups_.find(order.id());
            bool reservation_overflow = false;
            orders_.visit_live_reduce_only_orders(
                    request.instrument_id(), request.side(), order.id(),
                    [&](const WorkingOrder &earlier) {
                        if (reservation_overflow || order_groups_.contains(earlier.id())) {
                            return;
                        }
                        const auto total = reserved.checked_add(earlier.open_quantity());
                        if (!total) {
                            reservation_overflow = true;
                            return;
                        }
                        reserved = *total;
                    });
            if (reservation_overflow) {
                return {.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
            }
            for (const auto &[group_id, group] : oco_groups_) {
                if ((order_group != order_groups_.end() && order_group->second == group_id) ||
                    !group.definition.reduce_only || group.definition.instrument_id != request.instrument_id() ||
                    group.definition.side != request.side() || group.first_member == OrderId{} ||
                    group.first_member >= order.id()) {
                    continue;
                }
                Quantity open_members{};
                bool active = false;
                for (const auto member : group.members) {
                    const auto earlier = orders_.find(member);
                    if (!earlier || is_terminal(earlier->status())) {
                        continue;
                    }
                    active = true;
                    const auto total_open = open_members.checked_add(earlier->open_quantity());
                    if (!total_open) {
                        return {.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
                    }
                    open_members = *total_open;
                }
                if (!active) {
                    continue;
                }
                const auto remaining = group.active_capacity.checked_subtract(group.filled);
                if (!remaining) {
                    return {.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
                }
                const auto group_reservation = open_members.scaled_units() < remaining->scaled_units()
                                                       ? open_members
                                                       : *remaining;
                const auto total = reserved.checked_add(group_reservation);
                if (!total) {
                    return {.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
                }
                reserved = *total;
            }
            const auto available = current->quantity().checked_subtract(reserved);
            if (!available) {
                return {.position_can_be_reduced = true, .valid = true, .quantity = Quantity{}};
            }
            auto available_units = available->scaled_units();
            if (order_group != order_groups_.end()) {
                const auto group = oco_groups_.find(order_group->second);
                if (group == oco_groups_.end()) {
                    return {.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
                }
                const auto group_remaining = group->second.active_capacity.checked_subtract(
                        group->second.filled);
                if (!group_remaining) {
                    return {.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
                }
                available_units = std::min(group_remaining->scaled_units(), available_units);
            }
            const auto open_units = order.open_quantity().scaled_units();
            const auto units = available_units < open_units ? available_units : open_units;
            const auto capped = Quantity::from_scaled_units(units);
            return capped ? ReduceOnlyCapacity{.position_can_be_reduced = true, .valid = true, .quantity = *capped}
                          : ReduceOnlyCapacity{.position_can_be_reduced = true, .valid = false, .quantity = Quantity{}};
        }

        Result<OrderCancelReceipt, OrderCancelError> ExecutionReplayState::cancel(
                const OrderCancelRequestId request_id, const OrderId order_id,
                const MarketTimestamp now, const ReplayContext &replay,
                const OrderClosureReason closure_reason) {
            using Outcome = Result<OrderCancelReceipt, OrderCancelError>;
            if (canceling_) {
                return Outcome::failure(OrderCancelError::MutationInProgress);
            }
            const BooleanFlagReset guard{canceling_};

            if (const auto existing = cancel_requests_.find(request_id); existing != cancel_requests_.end()) {
                if (existing->second.order_id != order_id) {
                    return Outcome::failure(OrderCancelError::ConflictingRequest);
                }
                auto receipt = existing->second.receipt;
                receipt.is_new = false;
                return Outcome::success(receipt);
            }

            const auto before = orders_.find(order_id);
            if (!before) {
                return Outcome::failure(OrderCancelError::UnknownOrder);
            }
            if (!is_terminal(before->status()) &&
                before->status() != OrderStatus::PendingCancel) {
                const auto timing = resolve_cancellation_effective_at_ == nullptr
                                            ? Result<MarketTimestamp, OrderEligibilityError>::success(now)
                                            : resolve_cancellation_effective_at_(
                                                      order_eligibility_model_, now,
                                                      before->request());
                if (!timing || timing.value() < now) {
                    return Outcome::failure(OrderCancelError::EligibilityTimeInvalid);
                }
                if (timing.value() > now) {
                    const OrderCancelReceipt receipt{
                            .request_id = request_id,
                            .order_id = order_id,
                            .result = OrderCancelResult::Pending,
                            .is_new = true,
                    };
                    const auto decision = cancel_requests_.emplace(
                                                                  request_id,
                                                                  CancelDecision{.order_id = order_id,
                                                                                 .receipt = receipt,
                                                                                 .requested_at = now,
                                                                                 .effective_at = timing.value(),
                                                                                 .closure_reason = closure_reason})
                                                  .first;
                    try {
                        auto staged = orders_.prepare_cancel_request(order_id, now);
                        if (!staged || !staged.value().update()) {
                            cancel_requests_.erase(decision);
                            return Outcome::failure(OrderCancelError::MutationInProgress);
                        }
                        auto pending = std::move(staged).value();
                        const auto pending_update = pending.update();
                        if (!pending_update) {
                            cancel_requests_.erase(decision);
                            return Outcome::failure(OrderCancelError::MutationInProgress);
                        }
                        const auto &update_value = pending_update.value();
                        auto report_delivery = stage_report_delivery();
                        const ReplayPayload update_payload{update_value};
                        const auto planned_update = report_delivery.add(
                                update_payload, OrderReportKind::OrderState, now);
                        if (!planned_update) {
                            cancel_requests_.erase(decision);
                            return Outcome::failure(OrderCancelError::SchedulingRejected);
                        }
                        const auto &update = report_delivery.at(planned_update.value());
                        const std::array report_timings{update.timing};
                        auto update_visibility = stage_order_update_visibility(
                                std::span<const OrderUpdate>{&update_value, 1},
                                report_timings,
                                [&pending](const OrderUpdate &) -> const WorkingOrder & {
                                    return pending.after();
                                });
                        const ReplayPayload wake_payload{
                                ReplayControlEvent::cancellation_effectiveness(
                                        request_id, order_id, timing.value())};
                        const auto wake = ReplayEvent::from_payload(
                                wake_payload, timing.value());
                        if (!wake) {
                            cancel_requests_.erase(decision);
                            return Outcome::failure(OrderCancelError::SchedulingRejected);
                        }
                        const OrderLifecycleFeeEvent requested{
                                .id = {.kind = OrderLifecycleFeeKind::CancellationRequested,
                                       .source = request_id,
                                       .order_id = order_id},
                                .request = before->request(),
                                .before = std::addressof(*before),
                                .after = std::addressof(pending.after()),
                                .requested_at = now,
                                .effective_at = now,
                                .closure_reason = closure_reason,
                        };
                        const auto finalize = [&]() noexcept {
                            if (!replay.schedule(update.event) || !replay.schedule(*wake)) {
                                std::terminate();
                            }
                            report_delivery.commit();
                            pending.commit();
                            update_visibility.commit();
                        };
                        const auto committed = commit_lifecycle_transition(
                                requested, replay, finalize, 2);
                        if (!committed) {
                            cancel_requests_.erase(decision);
                            return Outcome::failure(
                                    std::holds_alternative<ReplayScheduleError>(committed.error())
                                            ? OrderCancelError::SchedulingRejected
                                            : OrderCancelError::LifecycleFeePostingFailed);
                        }
                        return Outcome::success(receipt);
                    } catch (...) {
                        cancel_requests_.erase(decision);
                        throw;
                    }
                }
            }
            const bool already_pending = before->status() == OrderStatus::PendingCancel;
            auto result = is_terminal(before->status()) || already_pending
                                  ? OrderCancelResult::TooLateToCancel
                                  : OrderCancelResult::Canceled;
            OrderCancelReceipt receipt{.request_id = request_id, .order_id = order_id, .result = result, .is_new = true};
            const auto decision = cancel_requests_.emplace(
                                                          request_id, CancelDecision{.order_id = order_id, .receipt = receipt, .requested_at = now, .effective_at = now, .closure_reason = closure_reason})
                                          .first;
            try {
                std::optional<OrderSubmissions::PreparedOrderClosure> prepared;
                if (result == OrderCancelResult::Canceled) {
                    auto staged = orders_.prepare_close_order(
                            order_id, false, closure_reason, now);
                    if (!staged) {
                        cancel_requests_.erase(decision);
                        return Outcome::failure(OrderCancelError::MutationInProgress);
                    }
                    prepared.emplace(std::move(staged).value());
                    if (!prepared->update()) {
                        result = OrderCancelResult::TooLateToCancel;
                        receipt = OrderCancelReceipt{.request_id = request_id, .order_id = order_id, .result = result, .is_new = true};
                        decision->second.receipt = receipt;
                    }
                }

                const auto report = OrderCancelReport::from_order(
                        request_id, result, prepared ? prepared->after() : *before, now, now);
                auto report_delivery = stage_report_delivery();
                const ReplayPayload report_payload{report};
                const auto planned_report = report_delivery.add(
                        report_payload, OrderReportKind::Cancellation, now);
                if (!planned_report) {
                    cancel_requests_.erase(decision);
                    return Outcome::failure(OrderCancelError::SchedulingRejected);
                }
                const auto &scheduled_report = report_delivery.at(planned_report.value());
                std::optional<CancelVisibilityStage> cancellation_visibility;
                if (result == OrderCancelResult::Canceled && prepared) {
                    cancellation_visibility.emplace(stage_cancel_visibility(*before));
                }
                std::optional<CapitalReservationBook::PreparedReservationTransition>
                        reservation_release;
                if (result == OrderCancelResult::Canceled &&
                    !reservations_.for_order(order_id).empty()) {
                    const std::array order_ids{order_id};
                    auto staged_release = reservations_.prepare_release_many(order_ids);
                    if (!staged_release) {
                        cancel_requests_.erase(decision);
                        return Outcome::failure(OrderCancelError::ReservationFailed);
                    }
                    reservation_release.emplace(std::move(staged_release).value());
                }
                const OrderLifecycleFeeEvent requested{
                        .id = {.kind = OrderLifecycleFeeKind::CancellationRequested, .source = request_id, .order_id = order_id},
                        .request = before->request(),
                        .before = std::addressof(*before),
                        .after = std::addressof(*before),
                        .requested_at = now,
                        .effective_at = now,
                        .closure_reason = closure_reason,
                };
                const OrderLifecycleFeeEvent effective{
                        .id = {.kind = OrderLifecycleFeeKind::CancellationEffective, .source = request_id, .order_id = order_id},
                        .request = before->request(),
                        .before = std::addressof(*before),
                        .after = std::addressof(prepared ? prepared->after() : *before),
                        .requested_at = now,
                        .effective_at = now,
                        .closure_reason = prepared ? prepared->after().closure_reason()
                                                   : before->closure_reason(),
                };
                const std::array transitions{requested, effective};
                const auto finalize = [&] noexcept {
                    if (!replay.schedule(scheduled_report.event)) {
                        std::terminate();
                    }
                    report_delivery.commit();
                    decision->second.report_timing = scheduled_report.timing;
                    decision->second.reported_order_state =
                            prepared ? prepared->after() : *before;
                    decision->second.report_pending_state =
                            cancellation_visibility.has_value();
                    if (result == OrderCancelResult::Canceled && prepared) {
                        prepared->commit();
                        if (reservation_release) {
                            reservation_release->commit();
                        }
                        retire_terminal_order(order_id);
                        cancellation_visibility->commit();
                    }
                };
                const auto committed = result == OrderCancelResult::Canceled
                                               ? commit_lifecycle_transitions(transitions, replay, finalize, 1)
                                               : commit_lifecycle_transition(requested, replay, finalize, 1);
                if (!committed) {
                    cancel_requests_.erase(decision);
                    return Outcome::failure(
                            std::holds_alternative<ReplayScheduleError>(committed.error())
                                    ? OrderCancelError::SchedulingRejected
                                    : OrderCancelError::LifecycleFeePostingFailed);
                }
                return Outcome::success(receipt);
            } catch (...) {
                cancel_requests_.erase(decision);
                throw;
            }
        }

        void ExecutionReplayState::expire_standing_quotes(const MarketTimestamp now) {
            if (!standing_quote_age_.has_value() || !standing_quotes_.has_value()) {
                return;
            }
            while (!standing_by_observation_.empty()) {
                const auto oldest = standing_by_observation_.begin();
                const auto &[observed, instrument] = *oldest;
                if (quote_age_within(observed, now, standing_quote_age_.value())) {
                    return;
                }
                standing_quotes_.value().erase(instrument);
                standing_by_observation_.erase(oldest);
            }
        }

        void ExecutionReplayState::update_standing_quote(
                const QuoteEvent &quote, const MarketTimestamp now, const bool usable) {
            if (!standing_quotes_.has_value()) {
                return;
            }
            auto &cache = standing_quotes_.value();
            const auto instrument = quote.instrument_id;
            const auto previous = cache.find(instrument);
            if (!usable || (standing_quote_age_.has_value() &&
                            !quote_age_within(quote.timestamp, now, standing_quote_age_.value()))) {
                if (previous != cache.end()) {
                    standing_by_observation_.erase({previous->second.timestamp, instrument});
                    cache.erase(previous);
                }
                return;
            }
            if (standing_quote_age_.has_value() && previous != cache.end() &&
                previous->second.timestamp != quote.timestamp) {
                // Reuse the index node when an instrument receives a new observation.
                auto entry = standing_by_observation_.extract({previous->second.timestamp, instrument});
                if (entry.empty()) {
                    return;
                }
                entry.value().first = quote.timestamp;
                standing_by_observation_.insert(std::move(entry));
            }
            if (!standing_quote_age_.has_value() || previous != cache.end()) {
                cache.insert_or_assign(instrument, quote);
                return;
            }
            const auto entry = cache.emplace(instrument, quote).first;
            try {
                standing_by_observation_.emplace(quote.timestamp, instrument);
            } catch (...) {
                cache.erase(entry);
                throw;
            }
        }

        std::optional<InstrumentId> ExecutionReplayState::observed_instrument(const ReplayEvent &event) {
            return std::visit([]<typename Payload>(const Payload &payload) -> std::optional<InstrumentId> {
                if constexpr (std::same_as<Payload, BarEvent>) {
                    return payload.instrument_id();
                } else if constexpr (std::same_as<Payload, MarketEvent> ||
                                     std::same_as<Payload, BarOpenEvent> ||
                                     std::same_as<Payload, QuoteEvent> ||
                                     std::same_as<Payload, TradePrintEvent>) {
                    return payload.instrument_id;
                } else {
                    return std::nullopt;
                }
            },
                              event.payload());
        }

        Result<void, ExecutionReplayError> ExecutionReplayState::apply(
                const Fill &fill, const WorkingOrder &order, const ExecutionId execution,
                const MarketTimestamp now, const ReplayContext &replay,
                const OrderClosureReason cancel_reason) {
            using Outcome = Result<void, ExecutionReplayError>;
            auto effective_cancel_reason = cancel_reason;
            const auto request = order.request();
            const auto limit = request.limit_price();
            const auto price = fill.price().scaled_units();
            if (fill.execution_id() != execution || fill.executed_at() != now ||
                fill.order_id() != order.id() || fill.instrument_id() != request.instrument_id() ||
                fill.side() != request.side() ||
                (request.is_stop() && !order.is_triggered()) ||
                fill.quantity().scaled_units() > order.open_quantity().scaled_units() ||
                (limit && (request.side() == OrderSide::Buy ? price > limit->scaled_units()
                                                            : price < limit->scaled_units()))) {
                return Outcome::failure(ExecutionReplayFailure::InvalidFill);
            }
            if (request.reduce_only()) {
                const auto capacity = reduce_only_capacity(order);
                if (!capacity.position_can_be_reduced || !capacity.valid ||
                    fill.quantity().scaled_units() > capacity.quantity.scaled_units()) {
                    return Outcome::failure(ApplyFillError::ReduceOnlyViolation);
                }
            }
            auto *group_state = static_cast<OcoGroupState *>(nullptr);
            auto group_filled_after = Quantity{};
            std::span<const OrderId> group_members;
            if (const auto membership = order_groups_.find(order.id()); membership != order_groups_.end()) {
                const auto group = oco_groups_.find(membership->second);
                if (group == oco_groups_.end()) {
                    return Outcome::failure(ApplyFillError::OrderGroupCapacityExceeded);
                }
                group_state = &group->second;
                const auto total = group_state->filled.checked_add(fill.quantity());
                if (!total || total->scaled_units() >
                                      group_state->definition.maximum_fill.scaled_units()) {
                    return Outcome::failure(ApplyFillError::OrderGroupCapacityExceeded);
                }
                group_filled_after = *total;
                if (total->scaled_units() == group_state->definition.maximum_fill.scaled_units()) {
                    group_members = group_state->members;
                    if (order.open_quantity().scaled_units() > fill.quantity().scaled_units()) {
                        effective_cancel_reason = OrderClosureReason::OcoGroup;
                    }
                }
            }

            auto prepared = orders_.prepare_fill(
                    fill, effective_cancel_reason != OrderClosureReason::None, effective_cancel_reason,
                    group_members, OrderClosureReason::OcoGroup);
            if (!prepared) {
                return Outcome::failure(prepared.error());
            }
            auto &staged = prepared.value();
            if (staged.application() == FillApplication::AlreadyApplied) {
                return Outcome::success();
            }
            auto report_delivery = stage_report_delivery();
            const ReplayPayload fill_payload{fill};
            const auto planned_fill = report_delivery.add(
                    fill_payload, OrderReportKind::Execution, now);
            if (!planned_fill) {
                return Outcome::failure(planned_fill.error());
            }
            const auto &fill_report = report_delivery.at(planned_fill.value());
            std::vector<ReportDeliveryTiming> closure_report_timings;
            closure_report_timings.reserve(staged.closure_reports().size());
            for (const auto &update : staged.closure_reports()) {
                const ReplayPayload update_payload{update};
                const auto planned_update = report_delivery.add(
                        update_payload, OrderReportKind::OrderState, now);
                if (!planned_update) {
                    return Outcome::failure(planned_update.error());
                }
                closure_report_timings.push_back(
                        report_delivery.at(planned_update.value()).timing);
            }
            auto order_visibility = stage_order_update_visibility(
                    staged.closure_reports(),
                    closure_report_timings,
                    [&staged](const OrderUpdate &update) -> const WorkingOrder & {
                        const auto id = update.order_id();
                        const auto *after = id ? staged.after_order(*id) : nullptr;
                        if (after == nullptr) {
                            throw std::logic_error(
                                    "Staged order report has no post-transition state");
                        }
                        return *after;
                    });
            const auto reserved_reports =
                    replay.reserve_pending_additional(report_delivery.size());
            if (!reserved_reports) {
                return Outcome::failure(reserved_reports.error());
            }
            if (const auto queued = replay.schedule(fill_report.event); !queued) {
                return Outcome::failure(queued.error());
            }
            for (std::size_t index = 0; index < closure_report_timings.size(); ++index) {
                if (const auto queued =
                            replay.schedule(report_delivery.at(index + 1U).event);
                    !queued) {
                    return Outcome::failure(queued.error());
                }
            }
            std::vector<OrderId> reserved_terminal_orders;
            const auto stage_terminal_reserve = [&](const WorkingOrder &terminal) {
                if (is_terminal(terminal.status()) &&
                    !reservations_.for_order(terminal.id()).empty()) {
                    reserved_terminal_orders.push_back(terminal.id());
                }
            };
            stage_terminal_reserve(staged.after());
            for (const auto &update : staged.closure_reports()) {
                if (const auto id = update.order_id()) {
                    if (const auto *after = staged.after_order(*id)) {
                        stage_terminal_reserve(*after);
                    }
                }
            }
            std::optional<CapitalReservationBook::PreparedReservationTransition>
                    staged_reservation_releases;
            if (!reserved_terminal_orders.empty() ||
                !reservations_.for_order(staged.after().id()).empty()) {
                auto releases = reservations_.prepare_fill_transition(
                        staged.after().id(),
                        staged.before().open_quantity().scaled_units(),
                        staged.after().open_quantity().scaled_units(),
                        reserved_terminal_orders);
                if (!releases) {
                    return Outcome::failure(ExecutionReplayFailure::CapitalReservationFailed);
                }
                staged_reservation_releases.emplace(std::move(releases).value());
            }
            auto visibility = stage_visibility(fill, staged.before(), staged.after(), {},
                                               std::nullopt, fill_report.timing);
            if (staged_reservation_releases) {
                staged_reservation_releases->commit();
            }
            staged.commit();
            report_delivery.commit();
            if (is_terminal(staged.after().status())) {
                retire_terminal_order(staged.after().id());
            }
            for (const auto &update : staged.closure_reports()) {
                if (const auto id = update.order_id()) {
                    if (*id != staged.after().id()) {
                        retire_terminal_order(*id);
                    }
                }
            }
            if (group_state != nullptr) {
                group_state->filled = group_filled_after;
            }
            order_visibility.commit();
            visibility.commit();
            return Outcome::success();
        }

    } // namespace detail

} // namespace orvyquant
