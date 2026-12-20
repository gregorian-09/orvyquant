#ifndef ORVYQUANT_DOMAIN_ACCOUNTING_CAPITAL_RESERVATION_BOOK_HPP
#define ORVYQUANT_DOMAIN_ACCOUNTING_CAPITAL_RESERVATION_BOOK_HPP

#include "orvyquant/domain/headers/accounting/capital_policy.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <new>
#include <ranges>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Errors reported while preparing an order's capital reservation.
    enum class CapitalReservationError : std::uint8_t {
        InvalidOrder,       ///< The reservation must belong to an accepted, nonzero order ID.
        MutationInProgress, ///< Another reservation transaction is active.
        NegativeAmount,     ///< Reservations cannot be negative.
        DuplicateCurrency,  ///< An order can hold at most one reserve per currency.
        AllocationFailure,  ///< Staging storage could not be allocated.
    };

    /**
     * @brief Owns committed working-order reserves and stages replace/release transitions.
     *
     * Use one book on the replay owner thread; it is not thread-safe. A
     * prepared transition holds a mutation guard and rolls back when destroyed
     * without commit. Every prepared transition borrows this book and must be
     * destroyed before the book. Empty replacement input releases the order's reserve.
     */
    class CapitalReservationBook {
        using Entries = std::map<OrderId, std::vector<Money>>;

    public:
        /**
         * @brief Move-only staged change that borrows its originating reservation book.
         * @note The book must outlive this object. Do not return, store, or move
         *       a prepared change beyond the book's lifetime.
         */
        class PreparedChange {
        public:
            PreparedChange(const PreparedChange &) = delete;
            PreparedChange &operator=(const PreparedChange &) = delete;
            PreparedChange &operator=(PreparedChange &&) = delete;

            PreparedChange(PreparedChange &&other) noexcept
                : owner_{std::exchange(other.owner_, nullptr)}, order_id_{other.order_id_},
                  action_{other.action_}, replacement_{std::move(other.replacement_)},
                  insertion_{std::move(other.insertion_)} {}

            ~PreparedChange() { rollback(); }

            /// Commits the staged replacement or release without allocation.
            void commit() noexcept {
                if (owner_ == nullptr) {
                    return;
                }
                if (action_ == Action::Insert) {
                    static_cast<void>(owner_->entries_.insert(std::move(insertion_)));
                } else if (action_ == Action::Replace) {
                    const auto found = owner_->entries_.find(order_id_);
                    if (found == owner_->entries_.end()) {
                        std::terminate();
                    }
                    found->second.swap(replacement_);
                } else if (action_ == Action::Erase) {
                    owner_->entries_.erase(order_id_);
                }
                owner_->mutation_active_ = false;
                owner_ = nullptr;
            }

        private:
            friend class CapitalReservationBook;

            enum class Action : std::uint8_t { Noop,
                                               Insert,
                                               Replace,
                                               Erase };

            PreparedChange(CapitalReservationBook *owner, const OrderId order_id,
                           const Action action, std::vector<Money> replacement = {},
                           Entries::node_type insertion = {}) noexcept
                : owner_{owner}, order_id_{order_id}, action_{action},
                  replacement_{std::move(replacement)}, insertion_{std::move(insertion)} {}

            void rollback() noexcept {
                if (owner_ != nullptr) {
                    owner_->mutation_active_ = false;
                    owner_ = nullptr;
                }
            }

            CapitalReservationBook *owner_{};
            OrderId order_id_{};
            Action action_{Action::Noop};
            std::vector<Money> replacement_;
            Entries::node_type insertion_;
        };

        /**
         * @brief Atomic no-allocation release of multiple terminal orders.
         * @note Borrows its originating book and must be destroyed before that book.
         */
        class PreparedReleaseBatch {
        public:
            PreparedReleaseBatch(const PreparedReleaseBatch &) = delete;
            PreparedReleaseBatch &operator=(const PreparedReleaseBatch &) = delete;
            PreparedReleaseBatch &operator=(PreparedReleaseBatch &&) = delete;

            PreparedReleaseBatch(PreparedReleaseBatch &&other) noexcept
                : owner_{std::exchange(other.owner_, nullptr)},
                  order_ids_{std::move(other.order_ids_)} {}

            ~PreparedReleaseBatch() { rollback(); }

            /// Releases all staged orders without allocation.
            void commit() noexcept {
                if (owner_ == nullptr) {
                    return;
                }
                for (const auto order_id : order_ids_) {
                    owner_->entries_.erase(order_id);
                }
                owner_->mutation_active_ = false;
                owner_ = nullptr;
            }

        private:
            friend class CapitalReservationBook;

            PreparedReleaseBatch(CapitalReservationBook *owner,
                                 std::vector<OrderId> order_ids) noexcept
                : owner_{owner}, order_ids_{std::move(order_ids)} {}

            void rollback() noexcept {
                if (owner_ != nullptr) {
                    owner_->mutation_active_ = false;
                    owner_ = nullptr;
                }
            }

            CapitalReservationBook *owner_{};
            std::vector<OrderId> order_ids_;
        };

        CapitalReservationBook() = default;
        CapitalReservationBook(const CapitalReservationBook &) = delete;
        CapitalReservationBook &operator=(const CapitalReservationBook &) = delete;
        CapitalReservationBook(CapitalReservationBook &&) = delete;
        CapitalReservationBook &operator=(CapitalReservationBook &&) = delete;
        ~CapitalReservationBook() = default;

        /**
         * @brief Validates a reserve proposal without allocating or changing state.
         * @param amounts Per-currency reserves proposed for one accepted order.
         * @return A proposal error, or `std::nullopt` when the input is valid.
         */
        [[nodiscard]] static std::optional<CapitalReservationError> validate_amounts(
                const std::span<const Money> amounts) noexcept {
            for (auto current = amounts.begin(); current != amounts.end(); ++current) {
                if (current->scaled_units() < 0) {
                    return CapitalReservationError::NegativeAmount;
                }
                for (auto previous = amounts.begin(); previous != current; ++previous) {
                    if (previous->currency_id() == current->currency_id()) {
                        return CapitalReservationError::DuplicateCurrency;
                    }
                }
            }
            return std::nullopt;
        }

        /**
         * @brief Stages the exact reserves held by one order after a transition.
         * @param order_id Accepted order whose reserve changes.
         * @param amounts Nonnegative per-currency amounts; empty releases the reserve.
         * @return A transaction or an input, reentry, or allocation error.
         * @throws No exception; allocation failures are returned as an error.
         *
         * Amounts are retained in currency-ID order. A repeated identical
         * proposal is idempotent; destruction without commit preserves state.
         * The returned transaction must not outlive this book.
         */
        [[nodiscard]] Result<PreparedChange, CapitalReservationError> prepare_replace(
                const OrderId order_id, const std::span<const Money> amounts) {
            using Outcome = Result<PreparedChange, CapitalReservationError>;
            if (order_id == OrderId{}) {
                return Outcome::failure(CapitalReservationError::InvalidOrder);
            }
            if (mutation_active_) {
                return Outcome::failure(CapitalReservationError::MutationInProgress);
            }
            mutation_active_ = true;
            const auto fail = [&](const CapitalReservationError error) {
                mutation_active_ = false;
                return Outcome::failure(error);
            };
            try {
                std::vector<Money> replacement;
                replacement.reserve(amounts.size());
                for (const auto amount : amounts) {
                    if (amount.scaled_units() < 0) {
                        return fail(CapitalReservationError::NegativeAmount);
                    }
                    replacement.push_back(amount);
                }
                std::ranges::sort(replacement, {}, &Money::currency_id);
                if (std::ranges::adjacent_find(replacement, [](const Money left, const Money right) {
                        return left.currency_id() == right.currency_id();
                    }) != replacement.end()) {
                    return fail(CapitalReservationError::DuplicateCurrency);
                }

                const auto existing = entries_.find(order_id);
                if (replacement.empty()) {
                    const auto action = existing == entries_.end()
                                                ? PreparedChange::Action::Noop
                                                : PreparedChange::Action::Erase;
                    return Outcome::success(PreparedChange{this, order_id, action});
                }
                if (existing != entries_.end()) {
                    return Outcome::success(PreparedChange{
                            this, order_id, PreparedChange::Action::Replace,
                            std::move(replacement)});
                }

                Entries staged;
                staged.emplace(order_id, std::move(replacement));
                auto insertion = staged.extract(staged.begin());
                return Outcome::success(PreparedChange{
                        this, order_id, PreparedChange::Action::Insert, {}, std::move(insertion)});
            } catch (const std::bad_alloc &) {
                return fail(CapitalReservationError::AllocationFailure);
            } catch (const std::length_error &) {
                return fail(CapitalReservationError::AllocationFailure);
            }
        }

        /**
         * @brief Stages release of every listed order as one atomic transition.
         * @param order_ids Terminal accepted orders whose reserves should be released.
         * @return A prepared batch; abandoning it leaves all reservations intact.
         */
        [[nodiscard]] Result<PreparedReleaseBatch, CapitalReservationError>
        prepare_release_many(const std::span<const OrderId> order_ids) {
            using Outcome = Result<PreparedReleaseBatch, CapitalReservationError>;
            if (mutation_active_) {
                return Outcome::failure(CapitalReservationError::MutationInProgress);
            }
            mutation_active_ = true;
            try {
                std::vector<OrderId> staged;
                staged.reserve(order_ids.size());
                for (const auto order_id : order_ids) {
                    if (order_id == OrderId{}) {
                        mutation_active_ = false;
                        return Outcome::failure(CapitalReservationError::InvalidOrder);
                    }
                    if (entries_.contains(order_id)) {
                        staged.push_back(order_id);
                    }
                }
                std::ranges::sort(staged);
                staged.erase(std::ranges::unique(staged).begin(), staged.end());
                return Outcome::success(PreparedReleaseBatch{this, std::move(staged)});
            } catch (const std::bad_alloc &) {
                mutation_active_ = false;
                return Outcome::failure(CapitalReservationError::AllocationFailure);
            } catch (const std::length_error &) {
                mutation_active_ = false;
                return Outcome::failure(CapitalReservationError::AllocationFailure);
            }
        }

        /// Returns one order's committed reserves, borrowed until its next committed change.
        [[nodiscard]] std::span<const Money> for_order(const OrderId order_id) const noexcept {
            const auto found = entries_.find(order_id);
            return found == entries_.end() ? std::span<const Money>{}
                                           : std::span<const Money>{found->second};
        }

        /**
         * @brief Visits committed per-currency reserves in order and currency order.
         * @tparam Visitor Non-throwing callback receiving an immutable reservation row.
         * @param visitor Callback invoked once per committed currency reserve.
         */
        template <typename Visitor>
            requires std::is_nothrow_invocable_v<Visitor &, const CapitalReservation &>
        void visit(Visitor &visitor) const noexcept {
            for (const auto &[order_id, amounts] : entries_) {
                for (const auto amount : amounts) {
                    std::invoke(visitor, CapitalReservation{.order_id = order_id,
                                                            .amount = amount});
                }
            }
        }

        /**
         * @brief Copies committed reserves into the flat format used by capital snapshots.
         * @return Reservations sorted by order ID, then currency ID.
         * @throws std::bad_alloc If the snapshot cannot be allocated.
         * @throws std::length_error If the total entry count is not representable.
         */
        [[nodiscard]] std::vector<CapitalReservation> snapshot() const {
            std::size_t count = 0;
            for (const auto &[order_id, amounts] : entries_) {
                static_cast<void>(order_id);
                if (amounts.size() > std::numeric_limits<std::size_t>::max() - count) {
                    throw std::length_error("Capital reservation snapshot is too large");
                }
                count += amounts.size();
            }
            std::vector<CapitalReservation> result;
            result.reserve(count);
            for (const auto &[order_id, amounts] : entries_) {
                for (const auto amount : amounts) {
                    result.push_back(CapitalReservation{.order_id = order_id, .amount = amount});
                }
            }
            return result;
        }

        [[nodiscard]] std::size_t order_count() const noexcept { return entries_.size(); }
        [[nodiscard]] bool mutation_active() const noexcept { return mutation_active_; }

    private:
        Entries entries_;
        bool mutation_active_{false};
    };

} // namespace orvyquant

#endif
