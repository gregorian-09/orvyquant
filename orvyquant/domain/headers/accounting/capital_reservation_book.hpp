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
        InvalidOrder,           ///< The reservation must belong to an accepted, nonzero order ID.
        MutationInProgress,     ///< Another reservation transaction is active.
        NegativeAmount,         ///< Reservations cannot be negative.
        DuplicateCurrency,      ///< An order can hold at most one reserve per currency.
        AmountOutOfRange,       ///< Proportional reserve update could not be represented.
        InvalidRemainderPolicy, ///< An unsupported reserve remainder policy was supplied.
        AllocationFailure,      ///< Staging storage could not be allocated.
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
        struct ReservationEntry {
            ReservationEntry() = default;
            ReservationEntry(std::vector<Money> values,
                             const CapitalReservationRemainderPolicy policy) noexcept
                : amounts{std::move(values)}, remainder_policy{policy} {}

            std::vector<Money> amounts;
            CapitalReservationRemainderPolicy remainder_policy{
                    CapitalReservationRemainderPolicy::ProportionalToOpenQuantity};
        };

        using Entries = std::map<OrderId, ReservationEntry>;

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
                    std::swap(found->second, replacement_);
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
                           const Action action) noexcept
                : owner_{owner}, order_id_{order_id}, action_{action} {}

            PreparedChange(CapitalReservationBook *owner, const OrderId order_id,
                           const Action action, ReservationEntry replacement,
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
            ReservationEntry replacement_;
            Entries::node_type insertion_;
        };

        /**
         * @brief Atomic no-allocation reservation transition for fills or terminal orders.
         * @note Borrows its originating book and must be destroyed before that book.
         */
        class PreparedReservationTransition {
        public:
            PreparedReservationTransition(const PreparedReservationTransition &) = delete;
            PreparedReservationTransition &operator=(const PreparedReservationTransition &) = delete;
            PreparedReservationTransition &operator=(PreparedReservationTransition &&) = delete;

            PreparedReservationTransition(PreparedReservationTransition &&other) noexcept
                : owner_{std::exchange(other.owner_, nullptr)},
                  order_ids_{std::move(other.order_ids_)},
                  scale_order_id_{other.scale_order_id_},
                  prior_open_quantity_{other.prior_open_quantity_},
                  remaining_open_quantity_{other.remaining_open_quantity_} {}

            ~PreparedReservationTransition() { rollback(); }

            /// Applies a scaled reserve and releases terminal orders without allocation.
            void commit() noexcept {
                if (owner_ == nullptr) {
                    return;
                }
                for (const auto order_id : order_ids_) {
                    owner_->entries_.erase(order_id);
                }
                if (scale_order_id_ != OrderId{}) {
                    const auto found = owner_->entries_.find(scale_order_id_);
                    if (found == owner_->entries_.end()) {
                        std::terminate();
                    }
                    for (auto &amount : found->second.amounts) {
                        const auto scaled = CapitalReservationBook::proportional_remaining(
                                amount.scaled_units(), remaining_open_quantity_,
                                prior_open_quantity_);
                        if (!scaled) {
                            std::terminate();
                        }
                        const auto updated = Money::from_scaled_units(
                                amount.currency_id(), *scaled, amount.decimal_places());
                        if (!updated) {
                            std::terminate();
                        }
                        amount = *updated;
                    }
                }
                owner_->mutation_active_ = false;
                owner_ = nullptr;
            }

        private:
            friend class CapitalReservationBook;

            PreparedReservationTransition(CapitalReservationBook *owner,
                                          std::vector<OrderId> order_ids,
                                          const OrderId scale_order_id = {},
                                          const std::pair<std::uint64_t, std::uint64_t>
                                                  open_quantities = {}) noexcept
                : owner_{owner}, order_ids_{std::move(order_ids)},
                  scale_order_id_{scale_order_id},
                  prior_open_quantity_{open_quantities.first},
                  remaining_open_quantity_{open_quantities.second} {}

            void rollback() noexcept {
                if (owner_ != nullptr) {
                    owner_->mutation_active_ = false;
                    owner_ = nullptr;
                }
            }

            CapitalReservationBook *owner_{};
            std::vector<OrderId> order_ids_;
            OrderId scale_order_id_{};
            std::uint64_t prior_open_quantity_{};
            std::uint64_t remaining_open_quantity_{};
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

        [[nodiscard]] static constexpr bool valid_remainder_policy(
                const CapitalReservationRemainderPolicy policy) noexcept {
            return policy == CapitalReservationRemainderPolicy::ProportionalToOpenQuantity ||
                   policy == CapitalReservationRemainderPolicy::RetainUntilTerminal;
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
                const OrderId order_id, const std::span<const Money> amounts,
                const CapitalReservationRemainderPolicy remainder_policy =
                        CapitalReservationRemainderPolicy::ProportionalToOpenQuantity) {
            using Outcome = Result<PreparedChange, CapitalReservationError>;
            if (order_id == OrderId{}) {
                return Outcome::failure(CapitalReservationError::InvalidOrder);
            }
            if (!valid_remainder_policy(remainder_policy)) {
                return Outcome::failure(CapitalReservationError::InvalidRemainderPolicy);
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
                ReservationEntry staged_entry{std::move(replacement), remainder_policy};
                if (existing != entries_.end()) {
                    return Outcome::success(PreparedChange{
                            this, order_id, PreparedChange::Action::Replace,
                            std::move(staged_entry)});
                }

                Entries staged;
                staged.emplace(order_id, std::move(staged_entry));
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
         * @brief Stages a partial-fill reserve update and related terminal releases.
         * @param order_id Order receiving the fill.
         * @param prior_open_quantity Open units before the committed fill.
         * @param remaining_open_quantity Open units after the fill.
         * @param terminal_order_ids Orders closed by this fill, including `order_id` if terminal.
         * @return A transaction, or a validation, arithmetic, reentry, or allocation error.
         * @note Proportional amounts round upward. Abandoning the transaction rolls back all changes.
         */
        [[nodiscard]] Result<PreparedReservationTransition, CapitalReservationError>
        prepare_fill_transition(const OrderId order_id, const std::uint64_t prior_open_quantity,
                                const std::uint64_t remaining_open_quantity,
                                const std::span<const OrderId> terminal_order_ids) {
            using Outcome = Result<PreparedReservationTransition, CapitalReservationError>;
            if (order_id == OrderId{} || prior_open_quantity == 0 ||
                remaining_open_quantity > prior_open_quantity) {
                return Outcome::failure(CapitalReservationError::InvalidOrder);
            }
            if (mutation_active_) {
                return Outcome::failure(CapitalReservationError::MutationInProgress);
            }
            mutation_active_ = true;
            try {
                std::vector<OrderId> staged_releases;
                staged_releases.reserve(terminal_order_ids.size());
                for (const auto terminal_id : terminal_order_ids) {
                    if (terminal_id == OrderId{}) {
                        mutation_active_ = false;
                        return Outcome::failure(CapitalReservationError::InvalidOrder);
                    }
                    if (entries_.contains(terminal_id)) {
                        staged_releases.push_back(terminal_id);
                    }
                }
                std::ranges::sort(staged_releases);
                staged_releases.erase(std::ranges::unique(staged_releases).begin(),
                                      staged_releases.end());

                auto scale_order_id = OrderId{};
                const auto existing = entries_.find(order_id);
                if (remaining_open_quantity != 0 && existing != entries_.end() &&
                    existing->second.remainder_policy ==
                            CapitalReservationRemainderPolicy::ProportionalToOpenQuantity &&
                    !std::ranges::binary_search(staged_releases, order_id)) {
                    for (const auto amount : existing->second.amounts) {
                        const auto scaled = proportional_remaining(
                                amount.scaled_units(), remaining_open_quantity,
                                prior_open_quantity);
                        if (!scaled) {
                            mutation_active_ = false;
                            return Outcome::failure(CapitalReservationError::AmountOutOfRange);
                        }
                    }
                    scale_order_id = order_id;
                }
                return Outcome::success(PreparedReservationTransition{
                        this, std::move(staged_releases), scale_order_id, {prior_open_quantity, remaining_open_quantity}});
            } catch (const std::bad_alloc &) {
                mutation_active_ = false;
                return Outcome::failure(CapitalReservationError::AllocationFailure);
            } catch (const std::length_error &) {
                mutation_active_ = false;
                return Outcome::failure(CapitalReservationError::AllocationFailure);
            }
        }

        /**
         * @brief Stages release of every listed order as one atomic transition.
         * @param order_ids Terminal accepted orders whose reserves should be released.
         * @return A prepared batch; abandoning it leaves all reservations intact.
         */
        [[nodiscard]] Result<PreparedReservationTransition, CapitalReservationError>
        prepare_release_many(const std::span<const OrderId> order_ids) {
            using Outcome = Result<PreparedReservationTransition, CapitalReservationError>;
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
                return Outcome::success(PreparedReservationTransition{this, std::move(staged)});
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
                                           : std::span<const Money>{found->second.amounts};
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
                for (const auto amount : amounts.amounts) {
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
                if (amounts.amounts.size() > std::numeric_limits<std::size_t>::max() - count) {
                    throw std::length_error("Capital reservation snapshot is too large");
                }
                count += amounts.amounts.size();
            }
            std::vector<CapitalReservation> result;
            result.reserve(count);
            for (const auto &[order_id, amounts] : entries_) {
                for (const auto amount : amounts.amounts) {
                    result.push_back(CapitalReservation{.order_id = order_id, .amount = amount});
                }
            }
            return result;
        }

        [[nodiscard]] std::size_t order_count() const noexcept { return entries_.size(); }
        [[nodiscard]] bool mutation_active() const noexcept { return mutation_active_; }

    private:
        [[nodiscard]] static std::optional<std::int64_t> proportional_remaining(
                const std::int64_t amount, const std::uint64_t remaining,
                const std::uint64_t prior) noexcept {
            if (amount < 0 || prior == 0 || remaining > prior) {
                return std::nullopt;
            }
            if (remaining == 0 || amount == 0) {
                return 0;
            }

            // Compute ceil(amount * remaining / prior) by binary long division.
            // The quotient never exceeds `amount`, avoiding a potentially
            // overflowing intermediate product on every standard platform.
            const auto numerator = static_cast<std::uint64_t>(amount);
            std::uint64_t quotient = 0;
            std::uint64_t remainder = 0;
            for (int bit = 63; bit >= 0; --bit) {
                unsigned int digit = 0;
                if (remainder >= prior - remainder) {
                    remainder -= prior - remainder;
                    digit = 1;
                } else {
                    remainder += remainder;
                }
                if (((numerator >> static_cast<unsigned int>(bit)) & 1U) != 0U) {
                    if (remainder >= prior - remaining) {
                        remainder -= prior - remaining;
                        ++digit;
                    } else {
                        remainder += remaining;
                    }
                }
                if (quotient > (std::numeric_limits<std::uint64_t>::max() - digit) / 2U) {
                    return std::nullopt;
                }
                quotient = (quotient * 2U) + digit;
            }
            if (remainder != 0) {
                ++quotient;
            }
            if (quotient > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                return std::nullopt;
            }
            return static_cast<std::int64_t>(quotient);
        }

        Entries entries_;
        bool mutation_active_{false};
    };

} // namespace orvyquant

#endif
