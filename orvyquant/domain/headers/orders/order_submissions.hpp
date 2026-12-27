#ifndef ORVYQUANT_DOMAIN_ORDER_SUBMISSIONS_HPP
#define ORVYQUANT_DOMAIN_ORDER_SUBMISSIONS_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/execution_id.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_request.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"
#include "orvyquant/domain/headers/orders/order_update.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace orvyquant {

    /// The original acceptance decision and whether this call recorded it.
    struct OrderSubmissionReceipt {
        std::optional<OrderId> order_id; ///< Empty when the admission check rejected the request.
        bool is_new;                     ///< True on the call that records the outcome.
    };

    static_assert(sizeof(OrderSubmissionReceipt) <= 24);
    static_assert(std::is_trivially_copyable_v<OrderSubmissionReceipt>);

    enum class OrderSubmissionError : std::uint8_t {
        ConflictingRequest,            ///< The key already identifies different order instructions.
        InProgress,                    ///< Admission is running and this key has no completed outcome.
        OrderIdsExhausted,             ///< No further accepted order IDs can be issued.
        UnsupportedOrderType,          ///< The selected execution profile cannot implement this request type.
        MissingTriggerCapability,      ///< Declared input lacks the selected stop trigger source.
        UnresolvedTimeInForce,         ///< No explicit or configured validity instruction was selected.
        InvalidExpiry,                 ///< The explicit expiry is not later than effective acceptance.
        MissingSessionCalendar,        ///< DAY validity has no resolved session close.
        OutsideActiveSession,          ///< DAY order working time is outside its configured session.
        UnsupportedTimeInForce,        ///< The selected execution profile cannot enforce this instruction.
        ReduceOnlyRequiresAccounting,  ///< No portfolio position is available to enforce reduce-only.
        ReduceOnlyPositionUnavailable, ///< The instrument has no open position to reduce.
        ReduceOnlyWrongSide,           ///< The request direction would add to, rather than reduce, exposure.
        ReduceOnlyExceedsAvailable,    ///< Existing reduce-only reservations leave insufficient exposure.
        UnknownOrderGroup,             ///< No OCO definition has the requested group ID.
        InvalidOrderGroupMember,       ///< Member instrument, side, or exit mode disagrees with its group.
        OrderGroupCapacityReached,     ///< The OCO group has no remaining cumulative fill capacity.
        PriceOffTick,                  ///< An order price violates the active instrument tick rule.
        QuantityOffIncrement,          ///< Order quantity violates the active instrument increment.
        MissingInstrumentTerms,        ///< Configured validation has no active point-in-time terms.
        InvalidEffectiveRequest,       ///< A custom validator changed non-adjustable order identity.
        OrderValidationRejected,       ///< A custom request-validation policy rejected the request.
        InstrumentClosed,              ///< The instrument's configured lifecycle cutoff has passed.
        LifecycleFeePostingFailed,     ///< Lifecycle fee accounting rejected this admission.
        OrderEligibilityTimeInvalid,   ///< The configured order-path model could not resolve a usable effective time.
        ReportDeliveryFailed,          ///< The acknowledgement report could not be scheduled.
    };

    /// Indicates whether an execution changed the registered order.
    enum class FillApplication : std::uint8_t {
        Applied,        ///< This call applied the execution.
        AlreadyApplied, ///< The same execution had already been applied.
    };

    /**
     * @brief Owns accepted orders, submission outcomes, and applied fills for one run.
     *
     * The simulation state owner calls this registry on its run thread. Every
     * submission key remains reserved for the run after a decision is recorded.
     * Staged fill transactions reserve execution IDs and reject concurrent
     * order mutations until they commit or roll back.
     */
    class OrderSubmissions {
    public:
        /**
         * @brief A staged order update that rolls back unless explicitly committed.
         *
         * The registry must outlive this object. While it is active, order
         * mutations are rejected. The execution record is reserved during
         * staging so allocation happens before downstream accounting commits.
         */
        class PreparedFill {
        public:
            PreparedFill(const PreparedFill &) = delete;
            PreparedFill &operator=(const PreparedFill &) = delete;

            PreparedFill(PreparedFill &&other) noexcept
                : owner_{std::exchange(other.owner_, nullptr)}, order_index_{other.order_index_},
                  execution_id_{other.execution_id_}, application_{other.application_},
                  before_{other.before_}, after_{other.after_},
                  additional_updates_{std::move(other.additional_updates_)},
                  closure_reports_{std::move(other.closure_reports_)} {}

            PreparedFill &operator=(PreparedFill &&) = delete;

            ~PreparedFill() { rollback(); }

            [[nodiscard]] FillApplication application() const noexcept { return application_; }
            [[nodiscard]] const WorkingOrder &before() const noexcept { return before_; }
            [[nodiscard]] const WorkingOrder &after() const noexcept { return after_; }
            [[nodiscard]] std::span<const OrderUpdate> closure_reports() const noexcept {
                return closure_reports_;
            }

            /**
             * @brief Finds the staged post-transition state for an order report.
             * @param id Order whose report snapshot is needed.
             * @return Borrowed staged state, or null if this fill did not update that order.
             */
            [[nodiscard]] const WorkingOrder *after_order(const OrderId id) const noexcept {
                if (owner_ == nullptr) {
                    return nullptr;
                }
                if (after_.id() == id) {
                    return std::addressof(after_);
                }
                for (const auto &[index, after] : additional_updates_) {
                    if (owner_->orders_[index].id() == id) {
                        return std::addressof(after);
                    }
                }
                return nullptr;
            }

            /**
             * @brief Visits staged companion-order transitions while their old states remain intact.
             * @param handler Receives the submission ID and borrowed before/after order snapshots.
             *
             * The visitor runs only while this fill transaction is active. The
             * registry rejects concurrent order mutation until `commit()` or
             * rollback-on-destruction.
             */
            template <typename Handler>
                requires std::invocable<Handler &, const OrderSubmissionId &,
                                        const WorkingOrder &, const WorkingOrder &>
            // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): this visitor may run repeatedly and is intentionally invoked as an lvalue.
            void for_each_additional_transition(Handler &&handler) const {
                if (!owner_) {
                    return;
                }
                for (const auto &[index, after] : additional_updates_) {
                    std::invoke(handler, owner_->order_submission_ids_[index],
                                owner_->orders_[index], after);
                }
            }

            /// Commits the order snapshot. This operation cannot fail.
            void commit() noexcept {
                if (owner_ != nullptr) {
                    owner_->retire_reduce_only_order(after_);
                    owner_->orders_[order_index_] = after_;
                    for (const auto &[index, updated] : additional_updates_) {
                        owner_->retire_reduce_only_order(updated);
                        owner_->orders_[index] = updated;
                    }
                    owner_->fill_active_ = false;
                    owner_ = nullptr;
                }
            }

        private:
            friend class OrderSubmissions;

            PreparedFill(OrderSubmissions *owner, const std::size_t order_index,
                         const ExecutionId execution_id, const FillApplication application,
                         const WorkingOrder &before, const WorkingOrder &after, // NOLINT(bugprone-easily-swappable-parameters): before/after snapshots are ordered transition states.
                         std::vector<std::pair<std::size_t, WorkingOrder>> additional_updates = {},
                         std::vector<OrderUpdate> closure_reports = {}) noexcept
                : owner_{owner}, order_index_{order_index}, execution_id_{execution_id},
                  application_{application}, before_{before}, after_{after},
                  additional_updates_{std::move(additional_updates)},
                  closure_reports_{std::move(closure_reports)} {}

            void rollback() noexcept {
                if (owner_ != nullptr) {
                    owner_->executions_.erase(execution_id_);
                    owner_->fill_active_ = false;
                    owner_ = nullptr;
                }
            }

            OrderSubmissions *owner_{};
            std::size_t order_index_{};
            ExecutionId execution_id_{};
            FillApplication application_{FillApplication::AlreadyApplied};
            WorkingOrder before_;
            WorkingOrder after_;
            std::vector<std::pair<std::size_t, WorkingOrder>> additional_updates_;
            std::vector<OrderUpdate> closure_reports_;
        };

        /**
         * @brief Stages instrument lifecycle cancellations and rolls back unless committed.
         *
         * While active, order mutations are rejected. Its snapshots are
         * committed without allocation after the associated lifecycle ledger
         * transaction succeeds.
         */
        class PreparedInstrumentCancellation {
        public:
            PreparedInstrumentCancellation(const PreparedInstrumentCancellation &) = delete;
            PreparedInstrumentCancellation &operator=(const PreparedInstrumentCancellation &) = delete;

            PreparedInstrumentCancellation(PreparedInstrumentCancellation &&other) noexcept
                : owner_{std::exchange(other.owner_, nullptr)}, updates_{std::move(other.updates_)},
                  staged_cutoff_{std::move(other.staged_cutoff_)} {}

            PreparedInstrumentCancellation &operator=(PreparedInstrumentCancellation &&) = delete;

            ~PreparedInstrumentCancellation() { rollback(); }

            [[nodiscard]] std::size_t size() const noexcept { return updates_.size(); }

            /// Commits every staged cancellation without allocation or failure.
            void commit() noexcept {
                if (owner_ == nullptr) {
                    return;
                }
                for (const auto &[index, order] : updates_) {
                    owner_->retire_reduce_only_order(order);
                    owner_->orders_[index] = order;
                }
                if (!staged_cutoff_.empty()) {
                    auto node = staged_cutoff_.extract(staged_cutoff_.begin());
                    const auto existing = owner_->instrument_cutoffs_.find(node.key());
                    if (existing == owner_->instrument_cutoffs_.end()) {
                        owner_->instrument_cutoffs_.insert(std::move(node));
                    } else if (node.mapped() < existing->second) {
                        existing->second = node.mapped();
                    }
                }
                owner_->fill_active_ = false;
                owner_ = nullptr;
            }

        private:
            friend class OrderSubmissions;

            PreparedInstrumentCancellation(OrderSubmissions *owner,
                                           std::vector<std::pair<std::size_t, WorkingOrder>> updates,
                                           std::map<InstrumentId, MarketTimestamp> staged_cutoff) noexcept
                : owner_{owner}, updates_{std::move(updates)},
                  staged_cutoff_{std::move(staged_cutoff)} {}

            void rollback() noexcept {
                if (owner_ != nullptr) {
                    owner_->fill_active_ = false;
                    owner_ = nullptr;
                }
            }

            OrderSubmissions *owner_{};
            std::vector<std::pair<std::size_t, WorkingOrder>> updates_;
            std::map<InstrumentId, MarketTimestamp> staged_cutoff_;
        };

        /**
         * @brief Stages a single cancellation or expiry with its report snapshot.
         *
         * The report is queued before `commit()`. Destroying an uncommitted
         * object leaves the order unchanged and releases the mutation guard.
         */
        class PreparedOrderClosure {
        public:
            PreparedOrderClosure(const PreparedOrderClosure &) = delete;
            PreparedOrderClosure &operator=(const PreparedOrderClosure &) = delete;

            PreparedOrderClosure(PreparedOrderClosure &&other) noexcept
                : owner_{std::exchange(other.owner_, nullptr)}, index_{other.index_},
                  after_{other.after_}, update_{other.update_} {}

            PreparedOrderClosure &operator=(PreparedOrderClosure &&) = delete;
            ~PreparedOrderClosure() { rollback(); }

            [[nodiscard]] const std::optional<OrderUpdate> &update() const noexcept { return update_; }
            [[nodiscard]] const WorkingOrder &after() const noexcept { return after_; }

            void commit() noexcept {
                if (owner_ != nullptr) {
                    owner_->retire_reduce_only_order(after_);
                    owner_->orders_[index_] = after_;
                    owner_->fill_active_ = false;
                    owner_ = nullptr;
                }
            }

        private:
            friend class OrderSubmissions;

            PreparedOrderClosure(OrderSubmissions *owner, const std::size_t index,
                                 const WorkingOrder &after, const std::optional<OrderUpdate> update) noexcept
                : owner_{owner}, index_{index}, after_{after}, update_{update} {}

            void rollback() noexcept {
                if (owner_ != nullptr) {
                    owner_->fill_active_ = false;
                    owner_ = nullptr;
                }
            }

            OrderSubmissions *owner_{};
            std::size_t index_{};
            WorkingOrder after_;
            std::optional<OrderUpdate> update_;
        };

        OrderSubmissions() = default;
        OrderSubmissions(const OrderSubmissions &) = delete;
        OrderSubmissions &operator=(const OrderSubmissions &) = delete;
        OrderSubmissions(OrderSubmissions &&) = delete;
        OrderSubmissions &operator=(OrderSubmissions &&) = delete;
        ~OrderSubmissions() = default;

        /**
         * @brief Checks a new request and records its outcome once.
         * @tparam Check A callable returning `bool` from a read-only request.
         * @param id The caller-assigned key for this submission and its retries.
         * @param request Instructions to submit.
         * @param check Read-only admission check. True accepts, false rejects.
         * @param accepted_at Optional simulated acceptance time; instrument cutoffs reject
         *                    requests at or after their effective time. Omitting the time
         *                    conservatively rejects new requests after a cutoff.
         * @param resolved_expiry Session close resolved for an accepted DAY order.
         * @return A receipt or a submission error. A matching retry reuses the
         *         original decision and order ID and sets `is_new` to false.
         * @throws Any exception from the admission check or registry storage.
         *
         * Run order-creation effects for a new accepted receipt only. Failed
         * checks that throw or storage failures leave the key available for retry.
         * During an admission check, completed receipts remain readable.
         * Fresh submissions and matching retries of the active key return
         * `OrderSubmissionError::InProgress`. A rejection uses no `OrderId`.
         * @param original_request Original caller request when `request` is an
         *                         explicitly adjusted effective request.
         */
        template <typename Check>
            requires requires(Check &check, const OrderRequest &request) {
                { std::invoke(check, request) } -> std::same_as<bool>;
            }
        [[nodiscard]] Result<OrderSubmissionReceipt, OrderSubmissionError> submit(
                const OrderSubmissionId id, const OrderRequest &request, Check &&check, // NOLINT(cppcoreguidelines-missing-std-forward): admission callables are intentionally invoked as lvalues.
                const std::optional<MarketTimestamp> accepted_at = std::nullopt,
                const std::optional<MarketTimestamp> resolved_expiry = std::nullopt,
                const bool contingent = false,
                const OrderRequest *original_request = nullptr) {
            using Outcome = Result<OrderSubmissionReceipt, OrderSubmissionError>;
            const auto &source_request = original_request != nullptr ? *original_request : request;
            if (fill_active_) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }
            const auto position = submissions_.lower_bound(id);
            if (position != submissions_.end() && position->first == id) {
                const auto &submission = position->second;
                if (!same_request(submission.original_request, source_request)) {
                    return Outcome::failure(OrderSubmissionError::ConflictingRequest);
                }
                if (active_key_ == id) {
                    return Outcome::failure(OrderSubmissionError::InProgress);
                }
                if (submission.rejection_error) {
                    return Outcome::failure(*submission.rejection_error);
                }
                return Outcome::success({submission.order_id, false});
            }
            if (active_key_) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }

            if (request.time_in_force() == TimeInForce::Unresolved) {
                return reject(id, source_request, OrderSubmissionError::UnresolvedTimeInForce);
            }
            if (request.time_in_force() == TimeInForce::GoodTillDate &&
                accepted_at && request.expires_at() <= accepted_at) {
                return reject(id, source_request, OrderSubmissionError::InvalidExpiry);
            }
            if (request.time_in_force() == TimeInForce::Day && !resolved_expiry) {
                return reject(id, source_request, OrderSubmissionError::MissingSessionCalendar);
            }
            if (request.time_in_force() == TimeInForce::Day && accepted_at &&
                resolved_expiry.value_or(MarketTimestamp{}) <= *accepted_at) {
                return reject(id, source_request, OrderSubmissionError::OutsideActiveSession);
            }
            if (request.time_in_force() != TimeInForce::Day && resolved_expiry) {
                return reject(id, source_request, OrderSubmissionError::InvalidExpiry);
            }

            const auto entry = submissions_.emplace_hint(position, id,
                                                         Submission{.request = request, .original_request = source_request, .order_id = std::nullopt, .rejection_error = std::nullopt, .accepted_at = std::nullopt});
            auto &submission = entry->second;
            active_key_ = id;
            try {
                const auto cutoff = instrument_cutoffs_.find(submission.request.instrument_id());
                const bool before_cutoff = cutoff == instrument_cutoffs_.end() ||
                                           (accepted_at && *accepted_at < cutoff->second);
                if (before_cutoff && std::invoke(check, std::as_const(submission.request))) {
                    if (std::cmp_greater_equal(orders_.size(), std::numeric_limits<std::uint64_t>::max())) {
                        active_key_.reset();
                        submissions_.erase(entry);
                        return Outcome::failure(OrderSubmissionError::OrderIdsExhausted);
                    }
                    const auto next_id = OrderId{static_cast<std::uint64_t>(orders_.size()) + 1};
                    order_submission_ids_.push_back(id);
                    try {
                        const auto accepted_request = resolved_expiry
                                                              ? submission.request.with_resolved_day_expiry(*resolved_expiry)
                                                              : submission.request;
                        const auto accepted_order =
                                WorkingOrder::from_accepted(next_id, accepted_request, contingent);
                        orders_.push_back(accepted_order);
                        try {
                            if (live_order_index_enabled_) {
                                live_order_ids_.insert(next_id);
                            }
                            index_reduce_only_order(accepted_order);
                        } catch (...) {
                            live_order_ids_.erase(next_id);
                            orders_.pop_back();
                            throw;
                        }
                    } catch (...) {
                        order_submission_ids_.pop_back();
                        throw;
                    }
                    submission.order_id = next_id;
                    submission.accepted_at = accepted_at;
                }
                active_key_.reset();
                return Outcome::success({submission.order_id, true});
            } catch (...) {
                active_key_.reset();
                submissions_.erase(entry);
                throw;
            }
        }

        /**
         * @brief Records a deterministic pre-admission rejection for retry-safe reporting.
         * @param id Caller-assigned submission key.
         * @param request Instructions associated with the key.
         * @param reason Stable preflight diagnostic to return on exact retries.
         * @param original_request Original caller request when `request` is adjusted.
         * @return The recorded error, or a key conflict/in-progress result.
         * @throws std::bad_alloc If the rejection record cannot be stored.
         */
        [[nodiscard]] Result<OrderSubmissionReceipt, OrderSubmissionError> reject(
                const OrderSubmissionId id, const OrderRequest &request,
                const OrderSubmissionError reason,
                const OrderRequest *original_request = nullptr) {
            using Outcome = Result<OrderSubmissionReceipt, OrderSubmissionError>;
            const auto &source_request = original_request != nullptr ? *original_request : request;
            if (fill_active_ || active_key_) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }
            const auto position = submissions_.lower_bound(id);
            if (position != submissions_.end() && position->first == id) {
                auto &submission = position->second;
                if (!same_request(submission.original_request, source_request)) {
                    return Outcome::failure(OrderSubmissionError::ConflictingRequest);
                }
                if (submission.rejection_error) {
                    return Outcome::failure(*submission.rejection_error);
                }
                return Outcome::success({submission.order_id, false});
            }
            auto entry = submissions_.emplace_hint(position, id,
                                                   Submission{.request = request,
                                                              .original_request = source_request,
                                                              .order_id = std::nullopt,
                                                              .rejection_error = std::nullopt,
                                                              .accepted_at = std::nullopt});
            entry->second.rejection_error = reason;
            return Outcome::failure(reason);
        }

        /**
         * @brief Replays a completed decision without rerunning admission policies.
         * @param id Caller-assigned submission key.
         * @param original_request Request supplied on the original call.
         * @return Empty for a new key, or the stable prior receipt/error.
         *         Different instructions under a known key return a conflict.
         */
        [[nodiscard]] std::optional<Result<OrderSubmissionReceipt, OrderSubmissionError>>
        retry_decision(const OrderSubmissionId id, const OrderRequest &original_request) const {
            using Outcome = Result<OrderSubmissionReceipt, OrderSubmissionError>;
            const auto position = submissions_.find(id);
            if (position == submissions_.end()) {
                return std::nullopt;
            }
            const auto &submission = position->second;
            if (!same_request(submission.original_request, original_request)) {
                return Outcome::failure(OrderSubmissionError::ConflictingRequest);
            }
            if (active_key_ == id || fill_active_) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }
            if (submission.rejection_error) {
                return Outcome::failure(*submission.rejection_error);
            }
            return Outcome::success({submission.order_id, false});
        }

        /**
         * @brief Rolls back the latest admission made by a larger engine transaction.
         * @param id Submission key reserved by that transaction.
         * @return True when a latest accepted order or its uncommitted rejection was removed.
         *
         * This operation is restricted to the most recently assigned order so
         * rollback never renumbers an order that another transition observed.
         */
        [[nodiscard]] bool rollback_latest_submission(const OrderSubmissionId id) noexcept {
            if (fill_active_ || active_key_) {
                return false;
            }
            const auto found = submissions_.find(id);
            if (found == submissions_.end()) {
                return false;
            }
            if (found->second.order_id) {
                const auto ordinal = static_cast<std::uint64_t>(*found->second.order_id);
                if (ordinal != orders_.size() || order_submission_ids_.empty() ||
                    order_submission_ids_.back() != id) {
                    return false;
                }
                unindex_reduce_only_order(orders_.back());
                live_order_ids_.erase(orders_.back().id());
                orders_.pop_back();
                order_submission_ids_.pop_back();
            }
            submissions_.erase(found);
            return true;
        }

        /**
         * @brief Applies an execution to its registered order at most once per run.
         * @param fill Execution with a stable ID and the order's price, quantity, and time conventions.
         * @return `Applied` for a new execution, `AlreadyApplied` for an exact retry,
         *         or an error. A retry can succeed after the order closes.
         * @pre The execution model has checked price and timing for the original execution.
         * @throws std::bad_alloc If execution storage cannot be allocated.
         *
         * A conflicting ID or failed application leaves the order and execution history
         * unchanged. Publish downstream effects only for `Applied`.
         */
        [[nodiscard]] Result<FillApplication, ApplyFillError> apply_fill(const Fill &fill);

        /**
         * @brief Reserves a fill and stages the resulting order state.
         * @param fill New execution to validate and stage.
         * @return A rollback-on-destruction transaction, or an application error.
         * @throws std::bad_alloc If reserving execution history fails.
         *
         * Call `commit()` only after downstream accounting succeeds. An exact
         * retry returns an inactive `AlreadyApplied` transaction and changes
         * no state. While a new transaction is active, mutations are rejected.
         */
        [[nodiscard]] Result<PreparedFill, ApplyFillError> prepare_fill(
                const Fill &fill, bool cancel_remainder = false,
                OrderClosureReason remainder_reason = OrderClosureReason::TimeInForce,
                std::span<const OrderId> cancel_orders = {},
                OrderClosureReason sibling_reason = OrderClosureReason::RiskPolicy,
                std::span<const OrderId> activate_orders = {},
                std::optional<OrderId> additional_cancel_order = std::nullopt,
                std::span<const OrderId> resize_orders = {},
                std::optional<Quantity> resized_open_quantity = std::nullopt);

        /**
         * @brief Stages cancellation of all open orders in an instrument.
         * @param instrument_id Instrument affected by the lifecycle event.
         * @param cutoff Optional effective time that permanently closes the instrument to orders.
         * @param reason Auditable closure reason recorded on canceled orders.
         * @return A transaction that can commit or roll back the order updates.
         * @throws std::bad_alloc If snapshots cannot be staged.
         */
        [[nodiscard]] Result<PreparedInstrumentCancellation, ApplyFillError>
        prepare_cancel_instrument(const InstrumentId instrument_id,
                                  const std::optional<MarketTimestamp> cutoff = std::nullopt,
                                  const OrderClosureReason reason = OrderClosureReason::CorporateAction) {
            using Outcome = Result<PreparedInstrumentCancellation, ApplyFillError>;
            if (active_key_ || fill_active_) {
                return Outcome::failure(ApplyFillError::AdmissionInProgress);
            }
            fill_active_ = true;
            try {
                std::size_t count = 0;
                for (const auto &order : orders_) {
                    if (order.request().instrument_id() == instrument_id && !is_terminal(order.status())) {
                        ++count;
                    }
                }
                std::vector<std::pair<std::size_t, WorkingOrder>> updates;
                updates.reserve(count);
                std::map<InstrumentId, MarketTimestamp> staged_cutoff;
                if (cutoff) {
                    staged_cutoff.emplace(instrument_id, *cutoff);
                }
                for (std::size_t index = 0; index < orders_.size(); ++index) {
                    if (orders_[index].request().instrument_id() != instrument_id ||
                        is_terminal(orders_[index].status())) {
                        continue;
                    }
                    auto canceled = orders_[index];
                    (void)canceled.cancel(reason);
                    updates.emplace_back(index, canceled);
                }
                return Outcome::success(PreparedInstrumentCancellation{
                        this, std::move(updates), std::move(staged_cutoff)});
            } catch (...) {
                fill_active_ = false;
                throw;
            }
        }

        /**
         * @brief Prepares one order cancellation or expiry for an effective time.
         * @param id Accepted order to close.
         * @param expire True expires the order; false cancels it.
         * @param reason Auditable closure reason.
         * @param effective_at Effective simulated timestamp recorded in the report.
         * @return A rollback-on-destruction transition and an optional report.
         */
        [[nodiscard]] Result<PreparedOrderClosure, ApplyFillError> prepare_close_order(
                const OrderId id, const bool expire, const OrderClosureReason reason,
                const MarketTimestamp effective_at) noexcept {
            using Outcome = Result<PreparedOrderClosure, ApplyFillError>;
            if (active_key_ || fill_active_) {
                return Outcome::failure(ApplyFillError::AdmissionInProgress);
            }
            const auto index = order_index(id);
            if (!index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            auto after = orders_[*index];
            if (is_terminal(after.status()) ||
                !(expire ? after.expire(reason) : after.cancel(reason))) {
                return Outcome::success(PreparedOrderClosure{nullptr, *index, after, std::nullopt});
            }
            const auto update = OrderUpdate::from_order(order_submission_ids_[*index], after, effective_at);
            fill_active_ = true;
            return Outcome::success(PreparedOrderClosure{this, *index, after, update});
        }

        /**
         * @brief Stages a live order's transition to `PendingCancel`.
         * @param id Accepted order receiving a cancellation request.
         * @param requested_at Time the request enters the replay state.
         * @return A rollback-on-destruction transition and its pending-state update.
         * @note The order remains eligible for fills until a separate effective
         *       cancellation closes it.
         */
        [[nodiscard]] Result<PreparedOrderClosure, ApplyFillError>
        prepare_cancel_request(const OrderId id, const MarketTimestamp requested_at) noexcept {
            using Outcome = Result<PreparedOrderClosure, ApplyFillError>;
            if (active_key_ || fill_active_) {
                return Outcome::failure(ApplyFillError::AdmissionInProgress);
            }
            const auto index = order_index(id);
            if (!index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            auto after = orders_[*index];
            if (!after.request_cancel()) {
                return Outcome::success(
                        PreparedOrderClosure{nullptr, *index, after, std::nullopt});
            }
            const auto update = OrderUpdate::from_order(
                    order_submission_ids_.at(*index), after, requested_at);
            fill_active_ = true;
            return Outcome::success(PreparedOrderClosure{this, *index, after, update});
        }

        /**
         * @brief Stages one stop activation so its fee, report, and order state can commit together.
         * @param id Accepted stop order to activate.
         * @param evidence Trigger observation and exact effective time.
         * @return A rollback-on-destruction transition or an order-state error.
         */
        [[nodiscard]] Result<PreparedOrderClosure, ApplyFillError> prepare_stop_activation(
                const OrderId id, const StopTriggerEvidence evidence) noexcept {
            using Outcome = Result<PreparedOrderClosure, ApplyFillError>;
            if (active_key_ || fill_active_) {
                return Outcome::failure(ApplyFillError::AdmissionInProgress);
            }
            const auto index = order_index(id);
            if (!index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            auto after = orders_[*index];
            if (const auto activated = after.activate_stop(evidence); !activated) {
                return Outcome::failure(activated.error());
            }
            const auto update = OrderUpdate::from_order(
                    order_submission_ids_[*index], after, evidence.triggered_at);
            fill_active_ = true;
            return Outcome::success(PreparedOrderClosure{this, *index, after, update});
        }

        /**
         * @brief Reports the current outcome for a submission.
         * @param id Original submission key.
         * @param effective_at Effective time supplied by the simulation in Unix-epoch nanoseconds.
         * @return The current accepted order snapshot or rejection. An unknown or
         *         still-pending submission returns `std::nullopt`.
         */
        [[nodiscard]] std::optional<OrderUpdate> order_update(
                OrderSubmissionId id, MarketTimestamp effective_at) const noexcept;

        /// Returns the submission key associated with an accepted order.
        [[nodiscard]] std::optional<OrderSubmissionId> submission_id(const OrderId id) const noexcept {
            const auto index = order_index(id);
            return index ? std::optional{order_submission_ids_[*index]} : std::nullopt;
        }

        /// Returns the accepted order for an exact submission key, if it has one.
        [[nodiscard]] std::optional<OrderId> accepted_order(
                const OrderSubmissionId id) const noexcept {
            const auto found = submissions_.find(id);
            return found == submissions_.end() ? std::nullopt : found->second.order_id;
        }

        /// Returns a snapshot of an accepted order, or an empty value for an unknown ID.
        [[nodiscard]] std::optional<WorkingOrder> find(const OrderId id) const noexcept {
            if (const auto index = order_index(id)) {
                return orders_[*index];
            }
            return std::nullopt;
        }

        /**
         * @brief Enables a live-order index before risk evaluation starts.
         * @throws std::bad_alloc If an existing live order cannot be indexed.
         */
        void enable_live_order_index() {
            if (live_order_index_enabled_) {
                return;
            }
            for (const auto &order : orders_) {
                if (!is_terminal(order.status())) {
                    live_order_ids_.insert(order.id());
                }
            }
            live_order_index_enabled_ = true;
        }

        /**
         * @brief Visits every accepted order in order-ID sequence.
         * @tparam Visitor Non-mutating callable receiving submission key and order state.
         * @param visitor Called for live and terminal orders in acceptance order.
         *
         * The visitor must not mutate this registry. A result snapshot owns
         * copies if it needs them after the callback returns.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const OrderSubmissionId &, const WorkingOrder &>
        void visit_orders(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            for (std::size_t index = 0; index < orders_.size(); ++index) {
                std::invoke(visitor, order_submission_ids_.at(index), orders_.at(index));
            }
        }

        /**
         * @brief Visits accepted orders with their recorded acceptance time.
         * @tparam Visitor Non-mutating callable receiving key, order, and optional acceptance time.
         * @param visitor Called once per accepted order in acceptance order.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const OrderSubmissionId &, const WorkingOrder &,
                                    const std::optional<MarketTimestamp> &>
        void visit_orders_with_acceptance(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            for (std::size_t index = 0; index < orders_.size(); ++index) {
                const auto &submission_id = order_submission_ids_.at(index);
                const auto submission = submissions_.find(submission_id);
                if (submission == submissions_.end()) {
                    continue;
                }
                std::invoke(visitor, submission_id, orders_.at(index), submission->second.accepted_at);
            }
        }

        /**
         * @brief Visits live orders in acceptance order without scanning closed history.
         * @tparam Visitor Non-mutating callable receiving submission identity and order.
         * @param visitor Called once for each nonterminal order.
         *
         * This method allocates no memory after `enable_live_order_index()`.
         * The visitor must not mutate this registry.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const OrderSubmissionId &, const WorkingOrder &>
        void visit_live_orders(Visitor &&visitor) const { // NOLINT(cppcoreguidelines-missing-std-forward): visitor is reused as an lvalue.
            if (live_order_index_enabled_) {
                for (const auto id : live_order_ids_) {
                    const auto index = order_index(id);
                    if (index) {
                        std::invoke(visitor, order_submission_ids_.at(*index), orders_.at(*index));
                    }
                }
                return;
            }
            for (std::size_t index = 0; index < orders_.size(); ++index) {
                if (!is_terminal(orders_.at(index).status())) {
                    std::invoke(visitor, order_submission_ids_.at(index), orders_.at(index));
                }
            }
        }

        /**
         * @brief Visits live reduce-only orders in acceptance order for one instrument and side.
         * @param instrument_id Instrument whose closing orders are requested.
         * @param side Closing direction to match.
         * @param before_order_id Optional exclusive order-ID cutoff for a prior-reservation query.
         * @param visitor Read-only handler invoked once for each matching live order.
         *
         * Orders are removed from this index when a fill, cancellation, expiry,
         * or lifecycle transition closes them. The visitor must not mutate this
         * registry while it is running.
         */
        template <typename Visitor>
            requires std::invocable<Visitor &, const WorkingOrder &>
        void visit_live_reduce_only_orders(const InstrumentId instrument_id,
                                           const OrderSide side,
                                           const std::optional<OrderId> before_order_id,
                                           Visitor visitor) const {
            const auto found = reduce_only_orders_.find({instrument_id, side});
            if (found == reduce_only_orders_.end()) {
                return;
            }
            const auto &ids = found->second;
            const auto end = before_order_id ? ids.lower_bound(*before_order_id) : ids.end();
            for (auto current = ids.begin(); current != end; ++current) {
                const auto index = order_index(*current);
                if (index) {
                    std::invoke(visitor, orders_[*index]);
                }
            }
        }

        /**
         * @brief Returns original caller instructions retained for an accepted order.
         * @param id Accepted order identifier.
         * @return The unadjusted request, or empty when the ID is unknown.
         */
        [[nodiscard]] std::optional<OrderRequest> original_request(const OrderId id) const noexcept {
            const auto index = order_index(id);
            if (!index) {
                return std::nullopt;
            }
            const auto submission = submissions_.find(order_submission_ids_[*index]);
            return submission == submissions_.end()
                           ? std::nullopt
                           : std::optional{submission->second.original_request};
        }

        /**
         * @brief Records the qualifying observation that activates a stop order.
         * @param id Accepted stop order to activate.
         * @param evidence Observation source, trigger value, and availability time.
         * @return Success, or an error with no order mutation.
         *
         * This is called by the replay owner after trigger evaluation and before
         * the strategy sees the qualifying observation. It does not execute the order.
         */
        [[nodiscard]] Result<void, ApplyFillError> activate_stop(
                const OrderId id, const StopTriggerEvidence evidence) noexcept {
            using Outcome = Result<void, ApplyFillError>;
            if (fill_active_) {
                return Outcome::failure(ApplyFillError::AdmissionInProgress);
            }
            const auto index = order_index(id);
            if (!index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            auto updated = orders_[*index];
            if (const auto activated = updated.activate_stop(evidence); !activated) {
                return activated;
            }
            orders_[*index] = updated;
            return Outcome::success();
        }

        /**
         * @brief Commits one eligible price into a trailing order's watermark.
         * @param id Accepted trailing stop order.
         * @param observed_price Price selected by the order's trigger source.
         * @return The committed watermark change, or an error without mutation.
         */
        [[nodiscard]] Result<TrailingReferenceChange, ApplyFillError> observe_trailing_price(
                const OrderId id, const Price observed_price) noexcept {
            using Outcome = Result<TrailingReferenceChange, ApplyFillError>;
            if (active_key_ || fill_active_) {
                return Outcome::failure(ApplyFillError::AdmissionInProgress);
            }
            const auto index = order_index(id);
            if (!index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            auto updated = orders_[*index];
            const auto change = updated.observe_trailing_price(observed_price);
            if (change == TrailingReferenceChange::Invalid) {
                return Outcome::failure(ApplyFillError::InvalidTrailingReference);
            }
            if (change != TrailingReferenceChange::Unchanged) {
                orders_[*index] = updated;
            }
            return Outcome::success(change);
        }

        /**
         * @brief Captures the IDs accepted by this registry so far.
         * @return A cutoff that excludes any later acceptance, even at the same timestamp.
         *
         * Capture before exposing a market observation to strategy code when
         * testing which orders were eligible to trade against that observation.
         */
        [[nodiscard]] OrderAcceptanceCutoff acceptance_cutoff() const noexcept {
            return OrderAcceptanceCutoff{last_accepted_id()};
        }

        /// Returns the latest accepted order ID, or zero before the first acceptance.
        [[nodiscard]] OrderId last_accepted_id() const noexcept {
            return OrderId{static_cast<std::uint64_t>(orders_.size())};
        }

        /// Returns whether an instrument remains open at the supplied acceptance time.
        [[nodiscard]] bool before_instrument_cutoff(
                const InstrumentId instrument_id, const MarketTimestamp accepted_at) const noexcept {
            const auto cutoff = instrument_cutoffs_.find(instrument_id);
            return cutoff == instrument_cutoffs_.end() || accepted_at < cutoff->second;
        }

    private:
        using ReduceOnlyIndexKey = std::pair<InstrumentId, OrderSide>;

        void index_reduce_only_order(const WorkingOrder &order) {
            if (!order.request().reduce_only()) {
                return;
            }
            const ReduceOnlyIndexKey key{order.request().instrument_id(), order.request().side()};
            const auto [position, inserted] = reduce_only_orders_.try_emplace(key);
            try {
                position->second.insert(order.id());
            } catch (...) {
                if (inserted && position->second.empty()) {
                    reduce_only_orders_.erase(position);
                }
                throw;
            }
        }

        void retire_reduce_only_order(const WorkingOrder &order) noexcept {
            if (!is_terminal(order.status())) {
                return;
            }
            live_order_ids_.erase(order.id());
            unindex_reduce_only_order(order);
        }

        void unindex_reduce_only_order(const WorkingOrder &order) noexcept {
            if (!order.request().reduce_only()) {
                return;
            }
            const ReduceOnlyIndexKey key{order.request().instrument_id(), order.request().side()};
            const auto found = reduce_only_orders_.find(key);
            if (found == reduce_only_orders_.end()) {
                return;
            }
            found->second.erase(order.id());
            if (found->second.empty()) {
                reduce_only_orders_.erase(found);
            }
        }

        [[nodiscard]] std::optional<std::size_t> order_index(const OrderId id) const noexcept {
            const auto number = static_cast<std::uint64_t>(id);
            if (number == 0 || std::cmp_greater(number, orders_.size())) {
                return std::nullopt;
            }
            return static_cast<std::size_t>(number - 1);
        }

        struct Submission {
            OrderRequest request;
            OrderRequest original_request;
            std::optional<OrderId> order_id;
            std::optional<OrderSubmissionError> rejection_error;
            std::optional<MarketTimestamp> accepted_at;
        };

        [[nodiscard]] static bool same_request(const OrderRequest &left,
                                               const OrderRequest &right) noexcept {
            if (left.instrument_id() != right.instrument_id() || left.side() != right.side() ||
                left.quantity().scaled_units() != right.quantity().scaled_units() ||
                left.type() != right.type()) {
                return false;
            }
            const auto left_limit = left.limit_price();
            const auto right_limit = right.limit_price();
            const auto left_stop = left.stop_price();
            const auto right_stop = right.stop_price();
            return left_limit == right_limit && left_stop == right_stop &&
                   left.stop_trigger_source() == right.stop_trigger_source() &&
                   left.trailing_offset() == right.trailing_offset() &&
                   left.validity() == right.validity() &&
                   left.reduce_only() == right.reduce_only();
        }

        std::map<OrderSubmissionId, Submission> submissions_;
        std::map<InstrumentId, MarketTimestamp> instrument_cutoffs_;
        std::vector<WorkingOrder> orders_;
        std::vector<OrderSubmissionId> order_submission_ids_;
        std::map<ReduceOnlyIndexKey, std::set<OrderId>> reduce_only_orders_;
        std::set<OrderId> live_order_ids_;
        bool live_order_index_enabled_{};
        std::unordered_map<ExecutionId, Fill> executions_;
        std::optional<OrderSubmissionId> active_key_;
        bool fill_active_{false};
    };

} // namespace orvyquant

#endif
