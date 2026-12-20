#ifndef ORVYQUANT_DOMAIN_PORTFOLIO_TARGET_SET_HPP
#define ORVYQUANT_DOMAIN_PORTFOLIO_TARGET_SET_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/orders/order_intent.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>
#include <ranges>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// Failure while constructing or validating a portfolio target allocation.
    enum class PortfolioTargetSetError : std::uint8_t {
        InvalidIdentity,    ///< The set key contains a reserved zero ID.
        InvalidRevision,    ///< The set revision is zero.
        InvalidTiming,      ///< Availability, effective time, or expiry is invalid.
        EmptyTargetSet,     ///< A set must contain at least one allocation component.
        InvalidWeight,      ///< A weight denominator is zero.
        InvalidComponent,   ///< An instrument or currency ID is zero.
        CurrencyMismatch,   ///< Cash value currency differs from its declared currency.
        DuplicateComponent, ///< The same instrument or cash currency appears more than once.
    };

    /// Named numerator and denominator fields avoid positional ratio mistakes.
    struct PortfolioWeightRatio {
        std::int64_t numerator;
        std::uint64_t denominator;

        friend constexpr bool operator==(const PortfolioWeightRatio &,
                                         const PortfolioWeightRatio &) noexcept = default;
    };

    /// Exact signed fraction used to express a portfolio allocation weight.
    class PortfolioWeight {
    public:
        /**
         * @brief Creates a signed weight without floating-point conversion.
         * @param ratio Signed numerator and positive denominator.
         * @return The exact ratio, or `InvalidWeight` when the denominator is zero.
         *
         * Weights need not sum to one and may represent leverage or short
         * exposure. The ratio is reduced to lowest terms for stable equality.
         * A selected allocator defines portfolio-level normalization and meaning.
         */
        [[nodiscard]] static constexpr Result<PortfolioWeight, PortfolioTargetSetError> make(
                PortfolioWeightRatio ratio) noexcept;

        [[nodiscard]] constexpr std::int64_t numerator() const noexcept { return numerator_; }
        [[nodiscard]] constexpr std::uint64_t denominator() const noexcept { return denominator_; }

        friend constexpr bool operator==(PortfolioWeight, PortfolioWeight) noexcept = default;

    private:
        explicit constexpr PortfolioWeight(const PortfolioWeightRatio ratio) noexcept
            : numerator_{ratio.numerator}, denominator_{ratio.denominator} {}

        std::int64_t numerator_;
        std::uint64_t denominator_;
    };

    [[nodiscard]] constexpr Result<PortfolioWeight, PortfolioTargetSetError> PortfolioWeight::make(
            PortfolioWeightRatio ratio) noexcept {
        if (ratio.denominator == 0) {
            return Result<PortfolioWeight, PortfolioTargetSetError>::failure(
                    PortfolioTargetSetError::InvalidWeight);
        }
        if (ratio.numerator == 0) {
            return Result<PortfolioWeight, PortfolioTargetSetError>::success(
                    PortfolioWeight{PortfolioWeightRatio{.numerator = 0, .denominator = 1}});
        }
        const auto magnitude = ratio.numerator < 0
                                       ? static_cast<std::uint64_t>(-(ratio.numerator + 1)) + 1U
                                       : static_cast<std::uint64_t>(ratio.numerator);
        const auto divisor = std::gcd(magnitude, ratio.denominator);
        if (divisor == (std::uint64_t{1} << 63)) {
            ratio.numerator = -1;
        } else {
            ratio.numerator /= static_cast<std::int64_t>(divisor);
        }
        ratio.denominator /= divisor;
        return Result<PortfolioWeight, PortfolioTargetSetError>::success(
                PortfolioWeight{ratio});
    }

    /// Desired allocation for one instrument, as a weight or currency value.
    struct InstrumentPortfolioTarget {
        InstrumentId instrument_id;                  ///< Instrument whose target exposure is allocated.
        std::variant<PortfolioWeight, Money> amount; ///< Weight or explicit monetary exposure target.

        friend bool operator==(const InstrumentPortfolioTarget &,
                               const InstrumentPortfolioTarget &) noexcept = default;
    };

    /// Desired retained cash for one currency, as a weight or explicit amount.
    struct CashPortfolioTarget {
        CurrencyId currency_id;                      ///< Currency in which the retained cash target is expressed.
        std::variant<PortfolioWeight, Money> amount; ///< Weight or currency-denominated cash target.

        friend bool operator==(const CashPortfolioTarget &, const CashPortfolioTarget &) noexcept = default;
    };

    /// One instrument or cash component of a portfolio target set.
    using PortfolioTargetComponent = std::variant<InstrumentPortfolioTarget, CashPortfolioTarget>;

    /**
     * @brief Versioned group of instrument and cash allocation targets.
     *
     * This value carries desired weights or monetary values; it does not
     * calculate instrument quantities. A selected allocator interprets each
     * component using one immutable, point-in-time decision snapshot.
     */
    class PortfolioTargetSet {
    public:
        /**
         * @brief Builds a validated portfolio target set.
         * @param key Producer- and owner-scoped persistent set identity.
         * @param revision Positive revision within `key`.
         * @param timing Knowledge, effective, and optional expiry times.
         * @param components Unique instrument and cash targets; input order is preserved.
         * @return The set or a structural validation error.
         * @throws std::bad_alloc If storing the components cannot allocate.
         */
        [[nodiscard]] static Result<PortfolioTargetSet, PortfolioTargetSetError> make(
                const PortfolioTargetSetKey &key, const IntentRevision revision,
                const TargetIntentTiming &timing, std::vector<PortfolioTargetComponent> components) {
            using Outcome = Result<PortfolioTargetSet, PortfolioTargetSetError>;
            if (key.producer == IntentProducerId{} || key.owner.value() == 0 ||
                key.target == PortfolioTargetSetId{}) {
                return Outcome::failure(PortfolioTargetSetError::InvalidIdentity);
            }
            if (revision.value() == 0) {
                return Outcome::failure(PortfolioTargetSetError::InvalidRevision);
            }
            if (timing.times.effective_at < timing.times.known_at ||
                (timing.expires_at && *timing.expires_at <= timing.times.effective_at)) {
                return Outcome::failure(PortfolioTargetSetError::InvalidTiming);
            }
            if (components.empty()) {
                return Outcome::failure(PortfolioTargetSetError::EmptyTargetSet);
            }
            if (const auto error = validate_components(components)) {
                return Outcome::failure(*error);
            }
            return Outcome::success(PortfolioTargetSet{key, revision, timing, std::move(components)});
        }

        [[nodiscard]] const PortfolioTargetSetKey &key() const noexcept { return key_; }
        [[nodiscard]] IntentRevision revision() const noexcept { return revision_; }
        [[nodiscard]] const TargetIntentTiming &timing() const noexcept { return timing_; }
        [[nodiscard]] const std::vector<PortfolioTargetComponent> &components() const noexcept {
            return components_;
        }

        friend bool operator==(const PortfolioTargetSet &, const PortfolioTargetSet &) noexcept = default;

    private:
        PortfolioTargetSet(const PortfolioTargetSetKey &key, const IntentRevision revision,
                           const TargetIntentTiming &timing,
                           std::vector<PortfolioTargetComponent> components) noexcept
            : key_{key}, revision_{revision}, timing_{timing}, components_{std::move(components)} {}

        [[nodiscard]] static std::optional<PortfolioTargetSetError> validate_components(
                const std::vector<PortfolioTargetComponent> &components) {
            for (std::size_t index = 0; index < components.size(); ++index) {
                const auto error = std::visit(
                        [](const auto &component) -> std::optional<PortfolioTargetSetError> {
                            using Component = std::remove_cvref_t<decltype(component)>;
                            if constexpr (std::same_as<Component, InstrumentPortfolioTarget>) {
                                if (component.instrument_id == InstrumentId{}) {
                                    return PortfolioTargetSetError::InvalidComponent;
                                }
                                return valid_amount(component.amount);
                            } else {
                                if (component.currency_id == CurrencyId{}) {
                                    return PortfolioTargetSetError::InvalidComponent;
                                }
                                if (const auto *value = std::get_if<Money>(&component.amount);
                                    value != nullptr && value->currency_id() != component.currency_id) {
                                    return PortfolioTargetSetError::CurrencyMismatch;
                                }
                                return valid_amount(component.amount);
                            }
                        },
                        components[index]);
                if (error) {
                    return error;
                }
                for (std::size_t previous = 0; previous < index; ++previous) {
                    const bool duplicate = std::visit(
                            [&components, previous](const auto &current) {
                                using Component = std::remove_cvref_t<decltype(current)>;
                                const auto *earlier = std::get_if<Component>(&components[previous]);
                                if (earlier == nullptr) {
                                    return false;
                                }
                                if constexpr (std::same_as<Component, InstrumentPortfolioTarget>) {
                                    return current.instrument_id == earlier->instrument_id;
                                } else {
                                    return current.currency_id == earlier->currency_id;
                                }
                            },
                            components[index]);
                    if (duplicate) {
                        return PortfolioTargetSetError::DuplicateComponent;
                    }
                }
            }
            return std::nullopt;
        }

        [[nodiscard]] static std::optional<PortfolioTargetSetError> valid_amount(
                const std::variant<PortfolioWeight, Money> &amount) {
            return std::visit(
                    [](const auto &value) {
                        using Value = std::remove_cvref_t<decltype(value)>;
                        if constexpr (std::same_as<Value, PortfolioWeight>) {
                            if (value.denominator() == 0) {
                                return std::optional{PortfolioTargetSetError::InvalidWeight};
                            }
                        }
                        return std::optional<PortfolioTargetSetError>{};
                    },
                    amount);
        }

        PortfolioTargetSetKey key_;
        IntentRevision revision_;
        TargetIntentTiming timing_;
        std::vector<PortfolioTargetComponent> components_;
    };

    static_assert(sizeof(PortfolioWeight) == 16);
    static_assert(sizeof(PortfolioWeightRatio) == 16);
    static_assert(std::is_trivially_copyable_v<PortfolioWeightRatio>);
    static_assert(std::is_trivially_copyable_v<PortfolioWeight>);
    static_assert(std::is_trivially_copyable_v<InstrumentPortfolioTarget>);
    static_assert(std::is_trivially_copyable_v<CashPortfolioTarget>);

} // namespace orvyquant

#endif
