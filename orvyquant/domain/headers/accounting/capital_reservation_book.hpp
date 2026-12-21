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
        MissingReservation,     ///< A fee component cannot update an order without a reservation.
        MutationInProgress,     ///< Another reservation transaction is active.
        NegativeAmount,         ///< Reservations cannot be negative.
        DuplicateCurrency,      ///< An order can hold at most one reserve per currency.
        AmountOutOfRange,       ///< Proportional reserve update could not be represented.
        ScaleMismatch,          ///< Capital and fee components use different scales for one currency.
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
        struct OpenQuantities {
            std::uint64_t prior{};
            std::uint64_t remaining{};
        };

        struct ReservationEntry {
            ReservationEntry() = default;
            ReservationEntry(std::vector<Money> values, std::vector<Money> fees,
                             const CapitalReservationRemainderPolicy policy) noexcept
                : amounts{std::move(values)}, fee_amounts{std::move(fees)},
                  remainder_policy{policy} {}

            std::vector<Money> amounts;
            std::vector<Money> fee_amounts;
            CapitalReservationRemainderPolicy remainder_policy{
                    CapitalReservationRemainderPolicy::ProportionalToOpenQuantity};
        };

        using Entries = std::map<OrderId, ReservationEntry>;

    public:
        /** Named pair of nonnegative capital and fee reserve ranges. */
        struct ReserveComponents {
            std::span<const Money> capital; ///< Trade and other non-fee reserve.
            std::span<const Money> fees;    ///< Estimated unposted fee liability.
        };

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
                  update_order_id_{other.update_order_id_},
                  replacement_{std::move(other.replacement_)},
                  prior_open_quantity_{other.prior_open_quantity_},
                  remaining_open_quantity_{other.remaining_open_quantity_} {}

            ~PreparedReservationTransition() { rollback(); }

            /// Replaces staged reserve components and releases terminal orders without allocation.
            void commit() noexcept {
                if (owner_ == nullptr) {
                    return;
                }
                for (const auto order_id : order_ids_) {
                    owner_->entries_.erase(order_id);
                }
                if (replacement_) {
                    const auto found = owner_->entries_.find(update_order_id_);
                    if (found == owner_->entries_.end()) {
                        std::terminate();
                    }
                    std::swap(found->second, *replacement_);
                } else if (update_order_id_ != OrderId{}) {
                    const auto found = owner_->entries_.find(update_order_id_);
                    if (found == owner_->entries_.end()) {
                        std::terminate();
                    }
                    auto fee = found->second.fee_amounts.begin();
                    for (auto &amount : found->second.amounts) {
                        while (fee != found->second.fee_amounts.end() &&
                               fee->currency_id() < amount.currency_id()) {
                            ++fee;
                        }
                        const auto *fee_amount =
                                fee != found->second.fee_amounts.end() &&
                                                fee->currency_id() == amount.currency_id()
                                        ? &*fee
                                        : nullptr;
                        const auto updated =
                                CapitalReservationBook::scaled_total_amount_value(
                                        amount, fee_amount, remaining_open_quantity_,
                                        prior_open_quantity_);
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
                                          const OrderId update_order_id = {},
                                          std::optional<ReservationEntry> replacement = std::nullopt,
                                          const OpenQuantities open_quantities =
                                                  OpenQuantities{.prior = 0, .remaining = 0}) noexcept
                : owner_{owner}, order_ids_{std::move(order_ids)},
                  update_order_id_{update_order_id}, replacement_{std::move(replacement)},
                  prior_open_quantity_{open_quantities.prior},
                  remaining_open_quantity_{open_quantities.remaining} {}

            void rollback() noexcept {
                if (owner_ != nullptr) {
                    owner_->mutation_active_ = false;
                    owner_ = nullptr;
                }
            }

            CapitalReservationBook *owner_{};
            std::vector<OrderId> order_ids_;
            OrderId update_order_id_{};
            std::optional<ReservationEntry> replacement_;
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
         * @param remainder_policy Scaling behavior for this order's reserve after partial fills.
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
            return prepare_replace_components(
                    order_id, ReserveComponents{.capital = amounts, .fees = {}},
                    remainder_policy);
        }

        /**
         * @brief Stages capital and fee reserves as separate components for one order.
         * @param order_id Accepted order whose reserve changes.
         * @param components Nonnegative trade-capital and fee-liability amounts by currency.
         * @param remainder_policy Scaling rule for capital amounts after partial fills.
         * @return A transaction or an input, scale, reentry, arithmetic, or allocation error.
         * @note Public reservation views contain the checked sum of both components.
         *       Destruction without commit preserves the prior components.
         */
        [[nodiscard]] Result<PreparedChange, CapitalReservationError>
        prepare_replace_components(
                const OrderId order_id, const ReserveComponents &components,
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
                auto capital = normalize_amounts(components.capital);
                if (!capital) {
                    return fail(capital.error());
                }
                auto fees = normalize_amounts(components.fees);
                if (!fees) {
                    return fail(fees.error());
                }
                auto combined = fees.value().empty()
                                        ? Result<std::vector<Money>, CapitalReservationError>::success(
                                                  std::move(capital).value())
                                        : combine_amounts(capital.value(), fees.value());
                if (!combined) {
                    return fail(combined.error());
                }

                const auto existing = entries_.find(order_id);
                if (combined.value().empty()) {
                    const auto action = existing == entries_.end()
                                                ? PreparedChange::Action::Noop
                                                : PreparedChange::Action::Erase;
                    return Outcome::success(PreparedChange{this, order_id, action});
                }
                ReservationEntry staged_entry{std::move(combined).value(),
                                              std::move(fees).value(), remainder_policy};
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
         * @brief Stages reduction of a reserved fee by one posted positive charge.
         * @param order_id Order whose fee liability was posted.
         * @param posted_fee Positive charge being settled; rebates do not consume reserves.
         * @return A transaction preserving capital and releasing the settled fee amount.
         */
        [[nodiscard]] Result<PreparedChange, CapitalReservationError>
        prepare_fee_settlement(const OrderId order_id, const Money posted_fee) {
            using Outcome = Result<PreparedChange, CapitalReservationError>;
            if (order_id == OrderId{}) {
                return Outcome::failure(CapitalReservationError::InvalidOrder);
            }
            if (posted_fee.scaled_units() <= 0) {
                return Outcome::success(
                        PreparedChange{this, order_id, PreparedChange::Action::Noop});
            }
            if (mutation_active_) {
                return Outcome::failure(CapitalReservationError::MutationInProgress);
            }
            const auto existing = entries_.find(order_id);
            if (existing == entries_.end()) {
                return Outcome::success(
                        PreparedChange{this, order_id, PreparedChange::Action::Noop});
            }
            const auto fee = std::ranges::lower_bound(
                    existing->second.fee_amounts, posted_fee.currency_id(), {},
                    &Money::currency_id);
            if (fee == existing->second.fee_amounts.end() ||
                fee->currency_id() != posted_fee.currency_id()) {
                return Outcome::success(
                        PreparedChange{this, order_id, PreparedChange::Action::Noop});
            }
            if (fee->decimal_places() != posted_fee.decimal_places()) {
                return Outcome::failure(CapitalReservationError::ScaleMismatch);
            }

            mutation_active_ = true;
            const auto fail = [&](const CapitalReservationError error) {
                mutation_active_ = false;
                return Outcome::failure(error);
            };
            try {
                auto capital = capital_component(existing->second);
                if (!capital) {
                    return fail(capital.error());
                }
                auto fees = existing->second.fee_amounts;
                const auto staged_fee = std::ranges::lower_bound(
                        fees, posted_fee.currency_id(), {}, &Money::currency_id);
                if (posted_fee.scaled_units() >= staged_fee->scaled_units()) {
                    fees.erase(staged_fee);
                } else {
                    const auto remaining = staged_fee->checked_subtract(posted_fee);
                    if (!remaining) {
                        return fail(CapitalReservationError::AmountOutOfRange);
                    }
                    *staged_fee = *remaining;
                }
                auto combined = fees.empty()
                                        ? Result<std::vector<Money>, CapitalReservationError>::success(
                                                  std::move(capital).value())
                                        : combine_amounts(capital.value(), fees);
                if (!combined) {
                    return fail(combined.error());
                }
                if (combined.value().empty()) {
                    return Outcome::success(PreparedChange{
                            this, order_id, PreparedChange::Action::Erase});
                }
                ReservationEntry replacement{std::move(combined).value(), std::move(fees),
                                             existing->second.remainder_policy};
                return Outcome::success(PreparedChange{
                        this, order_id, PreparedChange::Action::Replace,
                        std::move(replacement)});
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
         * @param updated_fee_amounts New fee reserves, or `std::nullopt` to retain the current estimate.
         * @return A transaction, or a validation, arithmetic, reentry, or allocation error.
         * @note An empty fee range clears the fee component. Capital amounts scale
         *       proportionally and round upward; fee amounts are not scaled.
         *       Abandoning the transaction rolls back all changes.
         */
        [[nodiscard]] Result<PreparedReservationTransition, CapitalReservationError>
        prepare_fill_transition(const OrderId order_id, const std::uint64_t prior_open_quantity,
                                const std::uint64_t remaining_open_quantity,
                                const std::span<const OrderId> terminal_order_ids,
                                const std::optional<std::span<const Money>> &updated_fee_amounts =
                                        std::nullopt) {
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

                auto update_order_id = OrderId{};
                std::optional<ReservationEntry> replacement;
                const auto existing = entries_.find(order_id);
                if (updated_fee_amounts && !updated_fee_amounts->empty() &&
                    existing == entries_.end()) {
                    mutation_active_ = false;
                    return Outcome::failure(CapitalReservationError::MissingReservation);
                }
                const bool current_order_terminal =
                        std::ranges::binary_search(staged_releases, order_id);
                if (current_order_terminal && updated_fee_amounts &&
                    !updated_fee_amounts->empty() && existing != entries_.end()) {
                    auto fees = normalize_amounts(*updated_fee_amounts);
                    if (!fees) {
                        mutation_active_ = false;
                        return Outcome::failure(fees.error());
                    }
                    std::erase_if(fees.value(), [](const Money amount) {
                        return amount.scaled_units() == 0;
                    });
                    if (!fees.value().empty()) {
                        const auto release = std::ranges::lower_bound(staged_releases, order_id);
                        if (release != staged_releases.end() && *release == order_id) {
                            staged_releases.erase(release);
                        }
                        replacement.emplace(ReservationEntry{
                                fees.value(), fees.value(), existing->second.remainder_policy});
                        update_order_id = order_id;
                    }
                } else if (remaining_open_quantity != 0 && existing != entries_.end() &&
                           !current_order_terminal) {
                    const bool scale_capital =
                            existing->second.remainder_policy ==
                            CapitalReservationRemainderPolicy::ProportionalToOpenQuantity;
                    if (updated_fee_amounts) {
                        auto capital = capital_component(existing->second);
                        if (!capital) {
                            mutation_active_ = false;
                            return Outcome::failure(capital.error());
                        }
                        if (scale_capital) {
                            for (auto &amount : capital.value()) {
                                const auto scaled = proportional_remaining(
                                        amount.scaled_units(), remaining_open_quantity,
                                        prior_open_quantity);
                                if (!scaled) {
                                    mutation_active_ = false;
                                    return Outcome::failure(
                                            CapitalReservationError::AmountOutOfRange);
                                }
                                const auto updated = Money::from_scaled_units(
                                        amount.currency_id(), *scaled, amount.decimal_places());
                                if (!updated) {
                                    mutation_active_ = false;
                                    return Outcome::failure(
                                            CapitalReservationError::AmountOutOfRange);
                                }
                                amount = *updated;
                            }
                        }
                        auto fees = normalize_amounts(*updated_fee_amounts);
                        if (!fees) {
                            mutation_active_ = false;
                            return Outcome::failure(fees.error());
                        }
                        auto combined = fees.value().empty()
                                                ? Result<std::vector<Money>, CapitalReservationError>::success(
                                                          std::move(capital).value())
                                                : combine_amounts(capital.value(), fees.value());
                        if (!combined) {
                            mutation_active_ = false;
                            return Outcome::failure(combined.error());
                        }
                        if (combined.value().empty()) {
                            staged_releases.push_back(order_id);
                        } else {
                            replacement.emplace(ReservationEntry{
                                    std::move(combined).value(), std::move(fees).value(),
                                    existing->second.remainder_policy});
                            update_order_id = order_id;
                        }
                    } else if (scale_capital) {
                        for (const auto amount : existing->second.amounts) {
                            const auto fee = std::ranges::lower_bound(
                                    existing->second.fee_amounts, amount.currency_id(), {},
                                    &Money::currency_id);
                            const auto fee_amount =
                                    fee != existing->second.fee_amounts.end() &&
                                                    fee->currency_id() == amount.currency_id()
                                            ? std::optional{*fee}
                                            : std::nullopt;
                            const auto scaled = scaled_total_amount(
                                    amount, fee_amount, remaining_open_quantity,
                                    prior_open_quantity);
                            if (!scaled) {
                                mutation_active_ = false;
                                return Outcome::failure(scaled.error());
                            }
                        }
                        update_order_id = order_id;
                    }
                }
                return Outcome::success(PreparedReservationTransition{
                        this, std::move(staged_releases), update_order_id,
                        std::move(replacement),
                        OpenQuantities{.prior = prior_open_quantity,
                                       .remaining = remaining_open_quantity}});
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

        /// Returns the number of committed per-currency reservation rows.
        [[nodiscard]] std::size_t amount_count() const noexcept {
            auto count = std::size_t{};
            for (const auto &[order_id, amounts] : entries_) {
                static_cast<void>(order_id);
                count += amounts.amounts.size();
            }
            return count;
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
        [[nodiscard]] static Result<std::vector<Money>, CapitalReservationError>
        normalize_amounts(const std::span<const Money> amounts) {
            using Outcome = Result<std::vector<Money>, CapitalReservationError>;
            if (const auto invalid = validate_amounts(amounts)) {
                return Outcome::failure(*invalid);
            }
            std::vector<Money> normalized;
            normalized.reserve(amounts.size());
            for (const auto amount : amounts) {
                normalized.push_back(amount);
            }
            std::ranges::sort(normalized, {}, &Money::currency_id);
            return Outcome::success(std::move(normalized));
        }

        [[nodiscard]] static Result<std::vector<Money>, CapitalReservationError>
        combine_amounts(const std::span<const Money> capital,
                        const std::span<const Money> fees) {
            using Outcome = Result<std::vector<Money>, CapitalReservationError>;
            if (capital.size() > std::numeric_limits<std::size_t>::max() - fees.size()) {
                return Outcome::failure(CapitalReservationError::AllocationFailure);
            }
            std::vector<Money> combined;
            combined.reserve(capital.size() + fees.size());
            auto capital_value = capital.begin();
            auto fee_value = fees.begin();
            while (capital_value != capital.end() || fee_value != fees.end()) {
                if (fee_value == fees.end() ||
                    (capital_value != capital.end() &&
                     capital_value->currency_id() < fee_value->currency_id())) {
                    combined.push_back(*capital_value);
                    ++capital_value;
                    continue;
                }
                if (capital_value == capital.end() ||
                    fee_value->currency_id() < capital_value->currency_id()) {
                    combined.push_back(*fee_value);
                    ++fee_value;
                    continue;
                }
                if (capital_value->decimal_places() != fee_value->decimal_places()) {
                    return Outcome::failure(CapitalReservationError::ScaleMismatch);
                }
                const auto sum = capital_value->checked_add(*fee_value);
                if (!sum) {
                    return Outcome::failure(CapitalReservationError::AmountOutOfRange);
                }
                combined.push_back(*sum);
                ++capital_value;
                ++fee_value;
            }
            return Outcome::success(std::move(combined));
        }

        [[nodiscard]] static Result<std::vector<Money>, CapitalReservationError>
        capital_component(const ReservationEntry &entry) {
            using Outcome = Result<std::vector<Money>, CapitalReservationError>;
            std::vector<Money> capital;
            capital.reserve(entry.amounts.size());
            for (const auto total : entry.amounts) {
                const auto fee = std::ranges::lower_bound(
                        entry.fee_amounts, total.currency_id(), {}, &Money::currency_id);
                if (fee == entry.fee_amounts.end() || fee->currency_id() != total.currency_id()) {
                    capital.push_back(total);
                    continue;
                }
                if (fee->decimal_places() != total.decimal_places()) {
                    return Outcome::failure(CapitalReservationError::ScaleMismatch);
                }
                const auto remainder = total.checked_subtract(*fee);
                if (!remainder || remainder->scaled_units() < 0) {
                    return Outcome::failure(CapitalReservationError::AmountOutOfRange);
                }
                if (remainder->scaled_units() != 0) {
                    capital.push_back(*remainder);
                }
            }
            return Outcome::success(std::move(capital));
        }

        [[nodiscard]] static Result<Money, CapitalReservationError> scaled_total_amount(
                const Money total, const std::optional<Money> &fee,
                const std::uint64_t remaining, const std::uint64_t prior) noexcept {
            using Outcome = Result<Money, CapitalReservationError>;
            if (fee && fee->decimal_places() != total.decimal_places()) {
                return Outcome::failure(CapitalReservationError::ScaleMismatch);
            }
            const auto updated = scaled_total_amount_value(
                    total, fee ? &*fee : nullptr, remaining, prior);
            if (!updated) {
                return Outcome::failure(CapitalReservationError::AmountOutOfRange);
            }
            return Outcome::success(*updated);
        }

        [[nodiscard]] static std::optional<Money> scaled_total_amount_value(
                const Money total, const Money *fee, const std::uint64_t remaining,
                const std::uint64_t prior) noexcept {
            auto capital = total;
            if (fee != nullptr) {
                const auto remainder = total.checked_subtract(*fee);
                if (!remainder || remainder->scaled_units() < 0) {
                    return std::nullopt;
                }
                capital = *remainder;
            }
            const auto scaled = proportional_remaining(capital.scaled_units(), remaining, prior);
            if (!scaled) {
                return std::nullopt;
            }
            auto updated = Money::from_scaled_units(
                    capital.currency_id(), *scaled, capital.decimal_places());
            if (!updated) {
                return std::nullopt;
            }
            if (fee != nullptr) {
                updated = updated->checked_add(*fee);
                if (!updated) {
                    return std::nullopt;
                }
            }
            return updated;
        }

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
