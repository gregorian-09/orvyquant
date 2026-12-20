#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/orders/portfolio_allocator.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

namespace {

    using namespace orvyquant;
    namespace test_support = orvyquant::test_support;

    constexpr CurrencyId usd_id{840};
    constexpr InstrumentId instrument_a{11};
    constexpr InstrumentId instrument_b{12};
    constexpr auto owner = test_support::must_have_value(TargetOwner::portfolio(PortfolioId{7}));
    constexpr auto set_key = test_support::must_have_value(
            PortfolioTargetSetKey::make(IntentProducerId{2}, owner, PortfolioTargetSetId{3}));
    constexpr auto revision = test_support::must_have_value(IntentRevision::from_value(1));
    constexpr auto zero = MarketTimestamp{};
    constexpr auto ten = MarketTimestamp{std::chrono::nanoseconds{10}};
    constexpr auto timing = test_support::must_have_value(
            TargetIntentTiming::make(IntentTimes{.known_at = zero, .effective_at = zero}, ten));

    constexpr PortfolioWeight weight(const std::int64_t numerator, const std::uint64_t denominator) {
        return test_support::must_have_value(PortfolioWeight::make(
                PortfolioWeightRatio{.numerator = numerator, .denominator = denominator}));
    }

    constexpr Money money(const CurrencyId currency, const std::int64_t units) {
        return test_support::must_have_value(Money::from_scaled_units(currency, units, 2));
    }

    PortfolioTargetSet make_target_set() {
        return test_support::must_have_value(PortfolioTargetSet::make(
                set_key, revision, timing,
                {InstrumentPortfolioTarget{.instrument_id = instrument_a, .amount = weight(3, 5)},
                 InstrumentPortfolioTarget{.instrument_id = instrument_b, .amount = weight(3, 10)},
                 CashPortfolioTarget{.currency_id = usd_id, .amount = weight(1, 10)}}));
    }

    struct Snapshot {
        MarketTimestamp time;
        [[nodiscard]] constexpr MarketTimestamp as_of() const noexcept { return time; }
    };

    struct HandWorkedAllocator {
        [[nodiscard]] static Result<PortfolioAllocationResult, PortfolioAllocationError> allocate(
                const PortfolioTargetSet &target_set, const Snapshot &snapshot) {
            (void)snapshot;
            const auto a = test_support::must_have_value(PositionTarget::make(
                    instrument_a, PositionSide::Long,
                    test_support::must_have_value(Quantity::from_scaled_units(60))));
            const auto b = test_support::must_have_value(PositionTarget::make(
                    instrument_b, PositionSide::Long,
                    test_support::must_have_value(Quantity::from_scaled_units(60))));
            return Result<PortfolioAllocationResult, PortfolioAllocationError>::success(
                    PortfolioAllocationResult{
                            .source_key = target_set.key(),
                            .source_revision = target_set.revision(),
                            .positions = {a, b},
                            .cash_targets = {PortfolioCashAllocation{
                                    .currency_id = usd_id, .target_amount = money(usd_id, 100'000)}},
                    });
        }
    };

    struct DiagnosticAllocator {
        PortfolioAllocationError diagnostic;

        [[nodiscard]] Result<PortfolioAllocationResult, PortfolioAllocationError> allocate(
                const PortfolioTargetSet &target_set, const Snapshot &snapshot) const {
            (void)target_set;
            (void)snapshot;
            return Result<PortfolioAllocationResult, PortfolioAllocationError>::failure(diagnostic);
        }
    };

    struct NeverCalledAllocator {
        [[nodiscard]] static Result<PortfolioAllocationResult, PortfolioAllocationError> allocate(
                const PortfolioTargetSet &target_set, const Snapshot &snapshot) {
            (void)target_set;
            (void)snapshot;
            return Result<PortfolioAllocationResult, PortfolioAllocationError>::failure(
                    PortfolioAllocationError::UnsupportedTarget);
        }
    };

    static_assert(PortfolioDecisionSnapshot<Snapshot>);
    static_assert(PortfolioTargetAllocator<HandWorkedAllocator, Snapshot>);
    static_assert(PortfolioTargetAllocator<DiagnosticAllocator, Snapshot>);

    template <typename Value>
    bool has_error(const Result<Value, PortfolioAllocationError> &result,
                   const PortfolioAllocationError expected) noexcept {
        if (result) {
            return false;
        }
        try {
            return result.error() == expected;
        } catch (...) {
            return false;
        }
    }

    /** @brief Validates one custom allocation against the source set and preserves its identity. */
    bool accepts_a_complete_hand_worked_allocation() {
        const auto target_set = make_target_set();
        const auto allocation = allocate_portfolio_targets(
                HandWorkedAllocator{}, target_set, Snapshot{zero});
        return allocation && allocation.value().source_key == set_key &&
               allocation.value().source_revision == revision &&
               allocation.value().positions.size() == 2 &&
               allocation.value().cash_targets.size() == 1 &&
               allocation.value().cash_targets.front().target_amount == money(usd_id, 100'000);
    }

    /** @brief Rejects not-yet-known, not-yet-effective, and expired sets before policy invocation. */
    bool enforces_target_visibility_and_expiry() {
        const auto target_set = make_target_set();
        const auto too_early = allocate_portfolio_targets(
                NeverCalledAllocator{}, target_set,
                Snapshot{MarketTimestamp{std::chrono::nanoseconds{-1}}});
        const auto expired = allocate_portfolio_targets(NeverCalledAllocator{}, target_set, Snapshot{ten});
        return has_error(too_early, PortfolioAllocationError::TargetNotAvailable) &&
               has_error(expired, PortfolioAllocationError::TargetNotAvailable);
    }

    /** @brief Preserves missing valuation, FX, and exposure diagnostics from user allocators. */
    bool propagates_missing_input_diagnostics() {
        const auto target_set = make_target_set();
        const auto missing_valuation = allocate_portfolio_targets(
                DiagnosticAllocator{.diagnostic = PortfolioAllocationError::AllocationUnavailable},
                target_set, Snapshot{zero});
        const auto missing_fx = allocate_portfolio_targets(
                DiagnosticAllocator{.diagnostic = PortfolioAllocationError::MissingFxConversion},
                target_set, Snapshot{zero});
        const auto missing_exposure = allocate_portfolio_targets(
                DiagnosticAllocator{.diagnostic = PortfolioAllocationError::MissingExposureModel},
                target_set, Snapshot{zero});
        return has_error(missing_valuation, PortfolioAllocationError::AllocationUnavailable) &&
               has_error(missing_fx, PortfolioAllocationError::MissingFxConversion) &&
               has_error(missing_exposure, PortfolioAllocationError::MissingExposureModel);
    }

    /** @brief Rejects duplicate output targets, unrelated instruments, and wrong cash currencies. */
    bool rejects_invalid_allocator_output() {
        const auto target_set = make_target_set();
        const auto a = test_support::must_have_value(PositionTarget::make(
                instrument_a, PositionSide::Long,
                test_support::must_have_value(Quantity::from_scaled_units(60))));
        const auto b = test_support::must_have_value(PositionTarget::make(
                instrument_b, PositionSide::Long,
                test_support::must_have_value(Quantity::from_scaled_units(60))));
        const auto duplicate = PortfolioAllocationResult{
                .source_key = set_key,
                .source_revision = revision,
                .positions = {a, a},
                .cash_targets = {PortfolioCashAllocation{
                        .currency_id = usd_id, .target_amount = money(usd_id, 100'000)}},
        };
        const auto unrelated = test_support::must_have_value(PositionTarget::make(
                InstrumentId{13}, PositionSide::Long,
                test_support::must_have_value(Quantity::from_scaled_units(1))));
        const auto wrong_instrument = PortfolioAllocationResult{
                .source_key = set_key,
                .source_revision = revision,
                .positions = {a, unrelated},
                .cash_targets = {PortfolioCashAllocation{
                        .currency_id = usd_id, .target_amount = money(usd_id, 100'000)}},
        };
        const auto wrong_cash = PortfolioAllocationResult{
                .source_key = set_key,
                .source_revision = revision,
                .positions = {a, b},
                .cash_targets = {PortfolioCashAllocation{
                        .currency_id = usd_id, .target_amount = money(CurrencyId{978}, 100'000)}},
        };
        return has_error(validate_portfolio_allocation(target_set, duplicate),
                         PortfolioAllocationError::DuplicateAllocatedTarget) &&
               has_error(validate_portfolio_allocation(target_set, wrong_instrument),
                         PortfolioAllocationError::MismatchedAllocation) &&
               has_error(validate_portfolio_allocation(target_set, wrong_cash),
                         PortfolioAllocationError::MismatchedAllocation);
    }

    /** @brief Rejects stale allocation output and invalid position direction. */
    bool rejects_wrong_source_revision_and_invalid_position() {
        const auto target_set = make_target_set();
        const auto invalid_position = PositionTarget{
                .instrument_id = instrument_a,
                .direction = PositionSide::Flat,
                .magnitude = test_support::must_have_value(Quantity::from_scaled_units(1)),
        };
        const auto valid_b = test_support::must_have_value(PositionTarget::make(
                instrument_b, PositionSide::Long,
                test_support::must_have_value(Quantity::from_scaled_units(60))));
        const auto wrong_revision = PortfolioAllocationResult{
                .source_key = set_key,
                .source_revision = test_support::must_have_value(IntentRevision::from_value(2)),
                .positions = {},
                .cash_targets = {},
        };
        const auto invalid_side = PortfolioAllocationResult{
                .source_key = set_key,
                .source_revision = revision,
                .positions = {invalid_position, valid_b},
                .cash_targets = {PortfolioCashAllocation{
                        .currency_id = usd_id, .target_amount = money(usd_id, 100'000)}},
        };
        return has_error(validate_portfolio_allocation(target_set, wrong_revision),
                         PortfolioAllocationError::MismatchedAllocation) &&
               has_error(validate_portfolio_allocation(target_set, invalid_side),
                         PortfolioAllocationError::MismatchedAllocation);
    }

} // namespace

int main() {
    try {
        return accepts_a_complete_hand_worked_allocation() &&
                               enforces_target_visibility_and_expiry() &&
                               propagates_missing_input_diagnostics() &&
                               rejects_invalid_allocator_output() &&
                               rejects_wrong_source_revision_and_invalid_position()
                       ? 0
                       : 1;
    } catch (...) {
        return 1;
    }
}
