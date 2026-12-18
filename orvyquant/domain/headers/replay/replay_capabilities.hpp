#ifndef ORVYQUANT_DOMAIN_REPLAY_CAPABILITIES_HPP
#define ORVYQUANT_DOMAIN_REPLAY_CAPABILITIES_HPP

#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <algorithm>
#include <cstdint>
#include <span>
#include <type_traits>

namespace orvyquant {

    /// Historical observation types a selected input source guarantees for an instrument.
    enum class ReplayDataCapability : std::uint8_t {
        None = 0,
        CompletedBars = 1U << 0U,
        TopOfBookQuotes = 1U << 1U,
        TradePrints = 1U << 2U,
        DepthBooks = 1U << 3U,
    };

    /**
     * @brief Type-safe set of historical feed capabilities.
     *
     * A separate mask type represents combined flags without casting an
     * invalid enumerator value back to `ReplayDataCapability`.
     */
    class ReplayDataCapabilitySet {
    public:
        constexpr ReplayDataCapabilitySet() noexcept = default;

        constexpr ReplayDataCapabilitySet(const ReplayDataCapability capability) noexcept
            : bits_{static_cast<std::uint8_t>(capability)} {}

        [[nodiscard]] constexpr bool includes(const ReplayDataCapability capability) const noexcept {
            const auto required = static_cast<std::uint8_t>(capability);
            return (bits_ & required) == required;
        }

        [[nodiscard]] constexpr bool includes_all(const ReplayDataCapabilitySet required) const noexcept {
            return (bits_ & required.bits_) == required.bits_;
        }

    private:
        constexpr ReplayDataCapabilitySet(const std::uint8_t bits) noexcept : bits_{bits} {}

        friend constexpr ReplayDataCapabilitySet operator|(
                ReplayDataCapability left, ReplayDataCapability right) noexcept;
        friend constexpr ReplayDataCapabilitySet operator|(
                ReplayDataCapabilitySet left, ReplayDataCapability right) noexcept;

        std::uint8_t bits_{};
    };

    [[nodiscard]] constexpr ReplayDataCapabilitySet operator|(
            const ReplayDataCapability left, const ReplayDataCapability right) noexcept {
        const auto bits = static_cast<std::uint8_t>(
                static_cast<std::uint8_t>(left) | static_cast<std::uint8_t>(right));
        return ReplayDataCapabilitySet{bits};
    }

    [[nodiscard]] constexpr ReplayDataCapabilitySet operator|(
            const ReplayDataCapabilitySet left, const ReplayDataCapability right) noexcept {
        const auto bits = static_cast<std::uint8_t>(
                left.bits_ | static_cast<std::uint8_t>(right));
        return ReplayDataCapabilitySet{bits};
    }

    /// Source-declared capabilities for one instrument in the run.
    struct InstrumentReplayCapabilities {
        InstrumentId instrument_id{};
        ReplayDataCapabilitySet mask{ReplayDataCapability::None};

        /// Tests whether this declaration includes one observation capability.
        [[nodiscard]] constexpr bool includes(const ReplayDataCapability capability) const noexcept {
            return mask.includes(capability);
        }

        /// Tests whether every bit in a combined capability requirement is present.
        [[nodiscard]] constexpr bool includes_all(const ReplayDataCapability required) const noexcept {
            return mask.includes(required);
        }

        /// Tests whether every requested capability flag is present.
        [[nodiscard]] constexpr bool includes_all(const ReplayDataCapabilitySet required) const noexcept {
            return mask.includes_all(required);
        }
    };

    /**
     * @brief Borrowed capability declarations supplied for one replay run.
     *
     * The engine uses these declarations to reject orders whose selected
     * trigger input is unavailable before assigning an order ID. Capabilities
     * describe the configured feed contract; they are not inferred by scanning
     * future events. Keep the declaration storage alive through replay.
     */
    class ReplayInputCapabilities {
    public:
        constexpr ReplayInputCapabilities() noexcept = default;

        explicit constexpr ReplayInputCapabilities(
                const std::span<const InstrumentReplayCapabilities> instruments) noexcept
            : instruments_{instruments} {}

        /// Returns whether the source declares the requested data for an instrument.
        [[nodiscard]] constexpr bool includes(const InstrumentId instrument_id,
                                              const ReplayDataCapability capability) const noexcept {
            return includes(instrument_id, ReplayDataCapabilitySet{capability});
        }

        /// Returns whether all requested flags were declared for an instrument.
        [[nodiscard]] constexpr bool includes(const InstrumentId instrument_id,
                                              const ReplayDataCapabilitySet required) const noexcept {
            return std::ranges::any_of(instruments_, [instrument_id, required](const auto &instrument) {
                return instrument.instrument_id == instrument_id && instrument.includes_all(required);
            });
        }

    private:
        std::span<const InstrumentReplayCapabilities> instruments_;
    };

    static_assert(sizeof(InstrumentReplayCapabilities) <= 8);
    static_assert(sizeof(ReplayDataCapabilitySet) == sizeof(std::uint8_t));
    static_assert(std::is_trivially_copyable_v<ReplayDataCapabilitySet>);
    static_assert(sizeof(ReplayInputCapabilities) == sizeof(std::span<const InstrumentReplayCapabilities>));

} // namespace orvyquant

#endif
