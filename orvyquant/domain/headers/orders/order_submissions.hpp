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
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace orvyquant {

    /// The original acceptance decision and whether this call recorded it.
    struct OrderSubmissionReceipt {
        std::optional<OrderId> order_id;  ///< Empty when the admission check rejected the request.
        bool is_new;                      ///< True on the call that records the outcome.
    };

    static_assert(sizeof(OrderSubmissionReceipt) <= 24);
    static_assert(std::is_trivially_copyable_v<OrderSubmissionReceipt>);

    enum class OrderSubmissionError : std::uint8_t {
        ConflictingRequest,  ///< The key already identifies different order instructions.
        InProgress,          ///< Admission is running and this key has no completed outcome.
        OrderIdsExhausted,    ///< No further accepted order IDs can be issued.
    };

    /// Indicates whether an execution changed the registered order.
    enum class FillApplication : std::uint8_t {
        Applied,         ///< This call applied the execution.
        AlreadyApplied,  ///< The same execution had already been applied.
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
            PreparedFill(const PreparedFill&) = delete;
            PreparedFill& operator=(const PreparedFill&) = delete;

            PreparedFill(PreparedFill&& other) noexcept
                : owner_{std::exchange(other.owner_, nullptr)}, order_index_{other.order_index_},
                  execution_id_{other.execution_id_}, application_{other.application_},
                  before_{other.before_}, after_{other.after_} {}

            PreparedFill& operator=(PreparedFill&&) = delete;

            ~PreparedFill() { rollback(); }

            [[nodiscard]] FillApplication application() const noexcept { return application_; }
            [[nodiscard]] const WorkingOrder& before() const noexcept { return *before_; }
            [[nodiscard]] const WorkingOrder& after() const noexcept { return *after_; }

            /// Commits the order snapshot. This operation cannot fail.
            void commit() noexcept {
                if (owner_) {
                    owner_->orders_[order_index_] = *after_;
                    owner_->fill_active_ = false;
                    owner_ = nullptr;
                }
            }

        private:
            friend class OrderSubmissions;

            PreparedFill(OrderSubmissions* owner, const std::size_t order_index,
                         const ExecutionId execution_id, const FillApplication application,
                         const WorkingOrder& before, const WorkingOrder& after) noexcept
                : owner_{owner}, order_index_{order_index}, execution_id_{execution_id},
                  application_{application}, before_{before}, after_{after} {}

            void rollback() noexcept {
                if (owner_) {
                    owner_->executions_.erase(execution_id_);
                    owner_->fill_active_ = false;
                    owner_ = nullptr;
                }
            }

            OrderSubmissions* owner_{};
            std::size_t order_index_{};
            ExecutionId execution_id_{};
            FillApplication application_{FillApplication::AlreadyApplied};
            std::optional<WorkingOrder> before_;
            std::optional<WorkingOrder> after_;
        };

        OrderSubmissions() = default;
        OrderSubmissions(const OrderSubmissions&) = delete;
        OrderSubmissions& operator=(const OrderSubmissions&) = delete;

        /**
         * @brief Checks a new request and records its outcome once.
         * @tparam Check A callable returning `bool` from a read-only request.
         * @param id The caller-assigned key for this submission and its retries.
         * @param request Instructions to submit.
         * @param check Read-only admission check. True accepts, false rejects.
         * @return A receipt or a submission error. A matching retry reuses the
         *         original decision and order ID and sets `is_new` to false.
         * @throws Any exception from the admission check or registry storage.
         *
         * Run order-creation effects for a new accepted receipt only. Failed
         * checks that throw or storage failures leave the key available for retry.
         * During an admission check, completed receipts remain readable.
         * Fresh submissions and matching retries of the active key return
         * `OrderSubmissionError::InProgress`. A rejection uses no `OrderId`.
         */
        template <typename Check>
            requires requires(Check& check, const OrderRequest& request) {
                { std::invoke(check, request) } -> std::same_as<bool>;
            }
        [[nodiscard]] Result<OrderSubmissionReceipt, OrderSubmissionError> submit(
            const OrderSubmissionId id, const OrderRequest& request, Check&& check) {
            using Outcome = Result<OrderSubmissionReceipt, OrderSubmissionError>;
            if (fill_active_) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }
            const auto position = submissions_.lower_bound(id);
            if (position != submissions_.end() && position->first == id) {
                const auto& submission = position->second;
                if (!same_request(submission.request, request)) {
                    return Outcome::failure(OrderSubmissionError::ConflictingRequest);
                }
                if (active_key_ == id) {
                    return Outcome::failure(OrderSubmissionError::InProgress);
                }
                return Outcome::success({submission.order_id, false});
            }
            if (active_key_) {
                return Outcome::failure(OrderSubmissionError::InProgress);
            }

            const auto entry = submissions_.emplace_hint(position, id, Submission{request});
            auto& submission = entry->second;
            active_key_ = id;
            try {
                if (std::invoke(check, std::as_const(submission.request))) {
                    if (std::cmp_greater_equal(orders_.size(), std::numeric_limits<std::uint64_t>::max())) {
                        active_key_.reset();
                        submissions_.erase(entry);
                        return Outcome::failure(OrderSubmissionError::OrderIdsExhausted);
                    }
                    const auto next_id = OrderId{static_cast<std::uint64_t>(orders_.size()) + 1};
                    orders_.push_back(WorkingOrder::from_accepted(next_id, submission.request));
                    submission.order_id = next_id;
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
        [[nodiscard]] Result<FillApplication, ApplyFillError> apply_fill(const Fill& fill);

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
        [[nodiscard]] Result<PreparedFill, ApplyFillError> prepare_fill(const Fill& fill);

        /**
         * @brief Reports the current outcome for a submission.
         * @param id Original submission key.
         * @param effective_at Effective time supplied by the simulation in Unix-epoch nanoseconds.
         * @return The current accepted order snapshot or rejection. An unknown or
         *         still-pending submission returns `std::nullopt`.
         */
        [[nodiscard]] std::optional<OrderUpdate> order_update(
            OrderSubmissionId id, MarketTimestamp effective_at) const noexcept;

        /// Returns a snapshot of an accepted order, or an empty value for an unknown ID.
        [[nodiscard]] std::optional<WorkingOrder> find(const OrderId id) const noexcept {
            if (const auto index = order_index(id)) {
                return orders_[*index];
            }
            return std::nullopt;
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

    private:
        [[nodiscard]] std::optional<std::size_t> order_index(const OrderId id) const noexcept {
            const auto number = static_cast<std::uint64_t>(id);
            if (number == 0 || std::cmp_greater(number, orders_.size())) {
                return std::nullopt;
            }
            return static_cast<std::size_t>(number - 1);
        }

        struct Submission {
            OrderRequest request;
            std::optional<OrderId> order_id{};
        };

        [[nodiscard]] static bool same_request(const OrderRequest& left,
                                               const OrderRequest& right) noexcept {
            if (left.instrument_id() != right.instrument_id() || left.side() != right.side() ||
                left.quantity().scaled_units() != right.quantity().scaled_units() ||
                left.type() != right.type()) {
                return false;
            }
            const auto left_limit = left.limit_price();
            return !left_limit || left_limit->scaled_units() == right.limit_price()->scaled_units();
        }

        std::map<OrderSubmissionId, Submission> submissions_;
        std::vector<WorkingOrder> orders_;
        std::unordered_map<ExecutionId, Fill> executions_;
        std::optional<OrderSubmissionId> active_key_;
        bool fill_active_{false};
    };

}  // namespace orvyquant

#endif
