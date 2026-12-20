#include "orvyquant/domain/headers/accounting/capital_reservation_book.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
    } catch (...) {
        std::fputs("Capital reservation test threw unexpectedly\n", stderr);
        return 1;
    }
    return 0;
}
