#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_ALLOCATOR_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_ALLOCATOR_HPP

#include "orvyquant/domain/headers/orders/portfolio_target_set.hpp"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /// Diagnostics returned when a portfolio target set cannot be allocated.
    enum class PortfolioAllocationError : std::uint8_t {
        AllocationUnavailable,    ///< Required valuation data is absent or incomplete.
        MissingFxConversion,      ///< A required point-in-time currency conversion is unavailable.
        MissingExposureModel,     ///< No instrument model converts value to position quantity.
        UnsupportedTarget,        ///< The configured allocator cannot interpret a target component.
        TargetNotAvailable,       ///< The set is not known and effective at the snapshot time, or has expired.
        MismatchedAllocation,     ///< Output identity or components do not correspond to the input set.
        DuplicateAllocatedTarget, ///< The allocator returned duplicate instrument or cash targets.
    };

    /// A realized cash allocation returned by a portfolio allocator.
    struct PortfolioCashAllocation {
        CurrencyId currency_id; ///< Currency of the resolved cash target.
        Money target_amount;    ///< Allocator-resolved amount in that currency.
    };

    /// Allocation output retains its source set revision for audit and retry handling.
    struct PortfolioAllocationResult {
        PortfolioTargetSetKey source_key;                  ///< Target set that produced this allocation.
        IntentRevision source_revision;                    ///< Revision used for allocation.
        std::vector<PositionTarget> positions;             ///< Desired per-instrument positions.
        std::vector<PortfolioCashAllocation> cash_targets; ///< Resolved cash targets by currency.
    };

    /**
     * @brief Checks that an allocation contains one valid output per requested component.
     * @param target_set Versioned input being allocated.
     * @param allocation Policy output to validate before use.
     * @return Success when source identity, instrument targets, and cash currencies match.
     */
    [[nodiscard]] inline Result<void, PortfolioAllocationError> validate_portfolio_allocation(
            const PortfolioTargetSet &target_set, const PortfolioAllocationResult &allocation) {
        using Outcome = Result<void, PortfolioAllocationError>;
        if (allocation.source_key != target_set.key() || allocation.source_revision != target_set.revision()) {
            return Outcome::failure(PortfolioAllocationError::MismatchedAllocation);
        }

        std::size_t expected_positions{};
        std::size_t expected_cash{};
        for (const auto &component : target_set.components()) {
            expected_positions += std::holds_alternative<InstrumentPortfolioTarget>(component) ? 1U : 0U;
            expected_cash += std::holds_alternative<CashPortfolioTarget>(component) ? 1U : 0U;
        }
        if (allocation.positions.size() != expected_positions || allocation.cash_targets.size() != expected_cash) {
            return Outcome::failure(PortfolioAllocationError::MismatchedAllocation);
        }

        for (std::size_t index = 0; index < allocation.positions.size(); ++index) {
            const auto &position = allocation.positions.at(index);
            const bool valid_direction = position.direction == PositionSide::Flat ||
                                         position.direction == PositionSide::Long ||
                                         position.direction == PositionSide::Short;
            const bool valid_magnitude = position.direction == PositionSide::Flat
                                                 ? position.magnitude.scaled_units() == 0
                                                 : position.magnitude.scaled_units() != 0;
            const bool requested = std::ranges::any_of(target_set.components(), [&position](const auto &component) {
                const auto *instrument_target = std::get_if<InstrumentPortfolioTarget>(&component);
                return instrument_target != nullptr &&
                       instrument_target->instrument_id == position.instrument_id;
            });
            bool duplicate{};
            for (std::size_t earlier = 0; earlier < index; ++earlier) {
                duplicate = duplicate ||
                            allocation.positions.at(earlier).instrument_id == position.instrument_id;
            }
            if (!requested || !valid_direction || !valid_magnitude) {
                return Outcome::failure(PortfolioAllocationError::MismatchedAllocation);
            }
            if (duplicate) {
                return Outcome::failure(PortfolioAllocationError::DuplicateAllocatedTarget);
            }
        }

        for (std::size_t index = 0; index < allocation.cash_targets.size(); ++index) {
            const auto &cash = allocation.cash_targets.at(index);
            const bool requested = std::ranges::any_of(target_set.components(), [&cash](const auto &component) {
                const auto *cash_target = std::get_if<CashPortfolioTarget>(&component);
                return cash_target != nullptr && cash_target->currency_id == cash.currency_id;
            });
            bool duplicate{};
            for (std::size_t earlier = 0; earlier < index; ++earlier) {
                duplicate = duplicate || allocation.cash_targets.at(earlier).currency_id == cash.currency_id;
            }
            if (!requested || cash.target_amount.currency_id() != cash.currency_id) {
                return Outcome::failure(PortfolioAllocationError::MismatchedAllocation);
            }
            if (duplicate) {
                return Outcome::failure(PortfolioAllocationError::DuplicateAllocatedTarget);
            }
        }
        return Outcome::success();
    }

    /**
     * @brief Invokes an allocator only when the target is visible, then validates its proposal.
     * @tparam Allocator Policy satisfying `PortfolioTargetAllocator`.
     * @tparam Snapshot Caller-defined immutable point-in-time allocation inputs.
     * @param allocator User-selected allocation policy.
     * @param target_set Versioned instrument and cash allocation objectives.
     * @param snapshot Decision snapshot whose `as_of()` time bounds eligible inputs.
     * @return A structurally valid proposal or a typed availability/allocation diagnostic.
     */
    template <typename Allocator, typename Snapshot>
        requires requires(const Allocator &allocator, const PortfolioTargetSet &target_set,
                          const Snapshot &snapshot) {
            { snapshot.as_of() } -> std::same_as<MarketTimestamp>;
            { allocator.allocate(target_set, snapshot) }
              -> std::same_as<Result<PortfolioAllocationResult, PortfolioAllocationError>>;
        }
    [[nodiscard]] Result<PortfolioAllocationResult, PortfolioAllocationError> allocate_portfolio_targets(
            const Allocator &allocator, const PortfolioTargetSet &target_set, const Snapshot &snapshot) {
        using Outcome = Result<PortfolioAllocationResult, PortfolioAllocationError>;
        const auto as_of = snapshot.as_of();
        if (as_of < target_set.timing().times.known_at ||
            as_of < target_set.timing().times.effective_at ||
            (target_set.timing().expires_at && as_of >= *target_set.timing().expires_at)) {
            return Outcome::failure(PortfolioAllocationError::TargetNotAvailable);
        }

        auto proposed = allocator.allocate(target_set, snapshot);
        if (!proposed) {
            return Outcome::failure(proposed.error());
        }
        const auto valid = validate_portfolio_allocation(target_set, proposed.value());
        if (!valid) {
            return Outcome::failure(valid.error());
        }
        return Outcome::success(std::move(proposed).value());
    }

    static_assert(sizeof(PortfolioAllocationError) == 1);
    static_assert(std::is_trivially_copyable_v<PortfolioCashAllocation>);

} // namespace orvyquant

#endif
