#include "orvyquant/domain/headers/accounting/capital_reservation_book.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace {

    using namespace orvyquant;

    constexpr CurrencyId usd{1};
    constexpr CurrencyId eur{2};

    Money money(const CurrencyId currency, const std::int64_t units) {
        const auto result = Money::from_scaled_units(currency, units, 2);
        if (!result) {
            std::abort();
        }
        return *result;
    }

    bool reservation_is(const CapitalReservationBook &book, const OrderId order_id,
                        const Money expected) {
        const std::array amounts{expected};
        return std::ranges::equal(book.for_order(order_id), amounts);
    }
    template <typename Prepared>
    bool commit_prepared(Prepared prepared) {
        if (!prepared) {
            return false;
        }
        prepared.value().commit();
        return true;
    }
    /** @brief Commits, replaces, and releases per-order reservations deterministically. */
    bool committed_reservation_transitions_are_idempotent() {
        CapitalReservationBook book;
        const std::array initial{money(eur, 500), money(usd, 1'000)};
        auto staged = book.prepare_replace(OrderId{1}, initial);
        if (!staged || book.order_count() != 0 || !book.mutation_active()) {
            return false;
        }
        const auto reentrant = book.prepare_replace(OrderId{2}, initial);
        if (reentrant || reentrant.error() != CapitalReservationError::MutationInProgress) {
            return false;
        }
        staged.value().commit();

        const std::array replacement{money(usd, 700)};
        {
            auto rolled_back = book.prepare_replace(OrderId{1}, replacement);
            if (!rolled_back || book.for_order(OrderId{1}).size() != initial.size()) {
                return false;
            }
        }
        if (book.mutation_active() || book.for_order(OrderId{1}).size() != initial.size()) {
            return false;
        }

        auto update = book.prepare_replace(OrderId{1}, replacement);
        if (!update) {
            return false;
        }
        update.value().commit();
        auto retry = book.prepare_replace(OrderId{1}, replacement);
        if (!retry) {
            return false;
        }
        retry.value().commit();

        const auto flattened = book.snapshot();
        const bool replacement_committed =
                flattened.size() == 1 && flattened.at(0).order_id == OrderId{1} &&
                flattened.at(0).amount == replacement.at(0);
        if (!replacement_committed) {
            return false;
        }

        const auto zero = money(usd, 0);
        auto release = book.prepare_replace(OrderId{1}, std::span<const Money>{});
        if (!release || book.for_order(OrderId{1}).size() != replacement.size()) {
            return false;
        }
        release.value().commit();
        auto repeat_release = book.prepare_replace(OrderId{1}, std::span<const Money>{});
        if (!repeat_release) {
            return false;
        }
        repeat_release.value().commit();
        const auto released = book.snapshot();
        return book.order_count() == 0 && released.empty() && zero.scaled_units() == 0;
    }

    /** @brief Invalid proposals and abandoned releases preserve committed reservations. */
    bool invalid_or_abandoned_changes_leave_state_unchanged() {
        CapitalReservationBook book;
        const std::array initial{money(usd, 100)};
        auto staged = book.prepare_replace(OrderId{7}, initial);
        if (!staged) {
            return false;
        }
        staged.value().commit();
        const std::array other_order_reserve{money(usd, 25)};
        auto other_order = book.prepare_replace(OrderId{8}, other_order_reserve);
        if (!other_order) {
            return false;
        }
        other_order.value().commit();
        const auto negative = money(usd, -1);
        const std::array negative_amount{negative};
        const auto rejected_negative = book.prepare_replace(OrderId{7}, negative_amount);
        const std::array duplicate{money(usd, 1), money(usd, 2)};
        const auto rejected_duplicate = book.prepare_replace(OrderId{7}, duplicate);
        const auto rejected_order = book.prepare_replace(OrderId{}, initial);
        if (rejected_negative || rejected_duplicate || rejected_order ||
            rejected_negative.error() != CapitalReservationError::NegativeAmount ||
            rejected_duplicate.error() != CapitalReservationError::DuplicateCurrency ||
            rejected_order.error() != CapitalReservationError::InvalidOrder) {
            return false;
        }
        {
            auto release = book.prepare_replace(OrderId{7}, std::span<const Money>{});
            if (!release) {
                return false;
            }
        }
        const auto retained = book.snapshot();
        return !book.mutation_active() && retained.size() == 2 &&
               retained.at(0).order_id == OrderId{7} && retained.at(0).amount == initial.at(0) &&
               retained.at(1).order_id == OrderId{8} &&
               retained.at(1).amount == other_order_reserve.at(0) &&
               book.for_order(OrderId{7}).front() == initial.at(0);
    }

    /** @brief Batch release commits all terminal orders together and rolls back as a unit. */
    bool terminal_release_batches_are_atomic() {
        CapitalReservationBook book;
        const std::array first{money(usd, 100)};
        const std::array second{money(eur, 200)};
        auto first_reserve = book.prepare_replace(OrderId{1}, first);
        if (!first_reserve) {
            return false;
        }
        first_reserve.value().commit();
        auto second_reserve = book.prepare_replace(OrderId{2}, second);
        if (!second_reserve) {
            return false;
        }
        second_reserve.value().commit();

        const std::array duplicate_order_ids{OrderId{2}, OrderId{1}, OrderId{2}};
        {
            auto staged = book.prepare_release_many(duplicate_order_ids);
            if (!staged || book.order_count() != 2 || !book.mutation_active()) {
                return false;
            }
        }
        if (book.mutation_active() || book.order_count() != 2) {
            return false;
        }

        auto release = book.prepare_release_many(duplicate_order_ids);
        if (!release || book.order_count() != 2) {
            return false;
        }
        release.value().commit();
        const std::array invalid_order_ids{OrderId{}, OrderId{1}};
        const auto invalid = book.prepare_release_many(invalid_order_ids);
        return book.order_count() == 0 && !book.mutation_active() && !invalid &&
               invalid.error() == CapitalReservationError::InvalidOrder;
    }

    /** @brief Partial fills proportionally release reserves only when committed. */
    bool partial_fill_updates_are_atomic_and_conservative() {
        CapitalReservationBook book;
        const std::array initial{money(usd, 600'000)};
        if (!commit_prepared(book.prepare_replace(OrderId{11}, initial))) {
            return false;
        }
        {
            auto abandoned = book.prepare_fill_transition(OrderId{11}, 100, 70, {});
            if (!abandoned || !reservation_is(book, OrderId{11}, initial.at(0))) {
                return false;
            }
        }
        if (book.mutation_active() || !reservation_is(book, OrderId{11}, initial.at(0))) {
            return false;
        }
        auto first_fill = book.prepare_fill_transition(OrderId{11}, 100, 70, {});
        if (!first_fill || !reservation_is(book, OrderId{11}, initial.at(0))) {
            return false;
        }
        first_fill.value().commit();
        if (!reservation_is(book, OrderId{11}, money(usd, 420'000))) {
            return false;
        }
        if (!commit_prepared(book.prepare_fill_transition(OrderId{11}, 70, 20, {})) ||
            !reservation_is(book, OrderId{11}, money(usd, 120'000))) {
            return false;
        }
        // Rounding is upward: 5 scaled units * 3 / 4 is reserved as 4.
        const std::array fractional{money(usd, 5)};
        if (!commit_prepared(book.prepare_replace(OrderId{12}, fractional))) {
            return false;
        }
        if (!commit_prepared(book.prepare_fill_transition(OrderId{12}, 4, 3, {})) ||
            !reservation_is(book, OrderId{12}, money(usd, 4))) {
            return false;
        }
        const auto max_units = std::numeric_limits<std::int64_t>::max();
        const auto max_quantity = std::numeric_limits<std::uint64_t>::max();
        const std::array reserve{money(usd, max_units)};
        if (!commit_prepared(book.prepare_replace(OrderId{31}, reserve)) ||
            !commit_prepared(book.prepare_fill_transition(
                    OrderId{31}, max_quantity, max_quantity / 2U, {}))) {
            return false;
        }
        return reservation_is(book, OrderId{31}, money(usd, (max_units / 2) + 1));
    }

    /** @brief Scales capital only while replacing the fee component atomically. */
    bool fee_components_reconcile_with_partial_fill_reserves() {
        CapitalReservationBook book;
        const std::array capital{money(eur, 500), money(usd, 10'000)};
        const std::array initial_fees{money(usd, 500)};
        auto initial = book.prepare_replace_components(
                OrderId{41}, CapitalReservationBook::ReserveComponents{
                                     .capital = capital, .fees = initial_fees});
        if (!initial || book.order_count() != 0) {
            return false;
        }
        initial.value().commit();
        const std::array initial_total{money(usd, 10'500), money(eur, 500)};
        if (!std::ranges::equal(book.for_order(OrderId{41}), initial_total)) {
            return false;
        }

        const std::array updated_fees{money(usd, 300), money(eur, 100)};
        const std::optional<std::span<const Money>> fee_update{
                std::span<const Money>{updated_fees}};
        {
            auto abandoned = book.prepare_fill_transition(OrderId{41}, 10, 5, {}, fee_update);
            if (!abandoned ||
                !std::ranges::equal(book.for_order(OrderId{41}), initial_total)) {
                return false;
            }
        }
        if (book.mutation_active() ||
            !std::ranges::equal(book.for_order(OrderId{41}), initial_total)) {
            return false;
        }
        auto partial = book.prepare_fill_transition(OrderId{41}, 10, 5, {}, fee_update);
        if (!partial || !std::ranges::equal(book.for_order(OrderId{41}), initial_total)) {
            return false;
        }
        partial.value().commit();
        const std::array updated_total{money(usd, 5'300), money(eur, 350)};
        const auto snapshot = book.snapshot();
        if (!std::ranges::equal(book.for_order(OrderId{41}), updated_total) ||
            snapshot.size() != updated_total.size() ||
            snapshot.at(0).amount != updated_total.at(0) ||
            snapshot.at(1).amount != updated_total.at(1)) {
            return false;
        }

        const std::optional<std::span<const Money>> clear_fee_update{
                std::span<const Money>{}};
        auto clear_fee = book.prepare_fill_transition(OrderId{41}, 5, 3, {}, clear_fee_update);
        if (!clear_fee) {
            return false;
        }
        clear_fee.value().commit();
        const std::array capital_only{money(usd, 3'000), money(eur, 150)};
        if (!std::ranges::equal(book.for_order(OrderId{41}), capital_only)) {
            return false;
        }

        const std::array terminal{OrderId{41}};
        auto released = book.prepare_fill_transition(OrderId{41}, 3, 0, terminal,
                                                     std::span<const Money>{});
        if (!released || book.for_order(OrderId{41}).empty()) {
            return false;
        }
        released.value().commit();
        if (!book.for_order(OrderId{41}).empty() || book.order_count() != 0) {
            return false;
        }

        CapitalReservationBook fee_only_book;
        const std::array fee_only{money(eur, 125)};
        if (!commit_prepared(fee_only_book.prepare_replace_components(
                    OrderId{42}, CapitalReservationBook::ReserveComponents{
                                         .capital = {}, .fees = fee_only})) ||
            fee_only_book.for_order(OrderId{42}).size() != 1 || fee_only_book.order_count() != 1) {
            return false;
        }
        auto clear_fee_only = fee_only_book.prepare_fill_transition(
                OrderId{42}, 1, 1, {}, clear_fee_update);
        if (!clear_fee_only) {
            return false;
        }
        clear_fee_only.value().commit();
        return fee_only_book.for_order(OrderId{42}).empty() &&
               fee_only_book.order_count() == 0;
    }

    /** @brief Retained capital, component scales, and overflow checks preserve state. */
    bool fee_component_validation_and_retained_capital_are_safe() {
        CapitalReservationBook book;
        const std::array capital{money(usd, 10'000)};
        const std::array fees{money(usd, 500)};
        if (!commit_prepared(book.prepare_replace_components(
                    OrderId{51}, CapitalReservationBook::ReserveComponents{.capital = capital, .fees = fees},
                    CapitalReservationRemainderPolicy::RetainUntilTerminal))) {
            return false;
        }
        const std::array updated_fee{money(usd, 250)};
        const std::optional<std::span<const Money>> fee_update{
                std::span<const Money>{updated_fee}};
        auto partial = book.prepare_fill_transition(OrderId{51}, 10, 5, {}, fee_update);
        if (!partial) {
            return false;
        }
        partial.value().commit();
        if (!reservation_is(book, OrderId{51}, money(usd, 10'250))) {
            return false;
        }

        const auto scale_three = Money::from_scaled_units(usd, 1, 3);
        if (!scale_three) {
            return false;
        }
        const std::array mismatched_fee{scale_three.value()};
        const auto scale_mismatch = book.prepare_replace_components(
                OrderId{52}, CapitalReservationBook::ReserveComponents{
                                     .capital = capital, .fees = mismatched_fee});
        const std::array maximum_capital{money(usd, std::numeric_limits<std::int64_t>::max())};
        const std::array overflow_fee{money(usd, 1)};
        const auto overflow = book.prepare_replace_components(
                OrderId{53}, CapitalReservationBook::ReserveComponents{
                                     .capital = maximum_capital, .fees = overflow_fee});
        const std::array invalid_fees{money(usd, -1)};
        const auto negative = book.prepare_replace_components(
                OrderId{54}, CapitalReservationBook::ReserveComponents{
                                     .capital = capital, .fees = invalid_fees});
        const auto missing = book.prepare_fill_transition(OrderId{55}, 10, 5, {}, fee_update);
        const auto retained = book.snapshot();
        return !scale_mismatch &&
               scale_mismatch.error() == CapitalReservationError::ScaleMismatch && !overflow &&
               overflow.error() == CapitalReservationError::AmountOutOfRange && !negative &&
               negative.error() == CapitalReservationError::NegativeAmount &&
               !missing && missing.error() == CapitalReservationError::MissingReservation &&
               retained.size() == 1 && retained.at(0).amount == money(usd, 10'250);
    }
} // namespace

int main() {
    try {
        if (!committed_reservation_transitions_are_idempotent()) {
            std::fputs("Capital reservation commit or release behavior failed\n", stderr);
            return 1;
        }
        if (!invalid_or_abandoned_changes_leave_state_unchanged()) {
            std::fputs("Capital reservation rollback or validation failed\n", stderr);
            return 1;
        }
        if (!terminal_release_batches_are_atomic()) {
            std::fputs("Capital reservation batch release was not atomic\n", stderr);
            return 1;
        }
        if (!partial_fill_updates_are_atomic_and_conservative()) {
            std::fputs("Capital reservation partial-fill transition failed\n", stderr);
            return 1;
        }
        if (!fee_components_reconcile_with_partial_fill_reserves()) {
            std::fputs("Capital reservation fee component transition failed\n", stderr);
            return 1;
        }
        if (!fee_component_validation_and_retained_capital_are_safe()) {
            std::fputs("Capital reservation fee component validation failed\n", stderr);
            return 1;
        }
    } catch (...) {
        std::fputs("Capital reservation test threw unexpectedly\n", stderr);
        return 1;
    }
    return 0;
}
