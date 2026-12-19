#ifndef ORVYQUANT_DOMAIN_INSTRUMENT_HPP
#define ORVYQUANT_DOMAIN_INSTRUMENT_HPP

#include "orvyquant/domain/headers/pricing/price.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>

namespace orvyquant {

    /**
     * @brief Identifies an instrument within the catalog used by a simulation.
     *
     * Input adapters must map observations of the same instrument to the same
     * ID and assign distinct IDs to distinct instruments within that catalog.
     */
    enum class InstrumentId : std::uint32_t {};

    /// Broad asset classification for instrument metadata.
    enum class AssetClass : std::uint8_t { Forex,
                                           Stock,
                                           Option,
                                           Future,
                                           Other };

    /// An owning display symbol with inline storage and a byte-count limit.
    class Symbol {
    public:
        static constexpr std::size_t max_size = 32;

        /**
         * @brief Copies the supplied bytes into inline storage.
         * @param text Symbol bytes. Empty input yields an empty symbol.
         * @return The symbol, or `std::nullopt` if `text` exceeds `max_size`.
         */
        [[nodiscard]] static constexpr std::optional<Symbol> parse(const std::string_view text) noexcept {
            if (text.size() > max_size) {
                return std::nullopt;
            }

            Symbol symbol;
            std::ranges::copy(text, symbol.bytes_.begin());
            symbol.size_ = static_cast<std::uint8_t>(text.size());
            return symbol;
        }

        /// Borrows the stored bytes. The view must stay within this symbol's lifetime.
        [[nodiscard]] constexpr std::string_view view() const & noexcept {
            return {bytes_.data(), size_};
        }

        [[nodiscard]] std::string_view view() const && = delete;

    private:
        std::array<char, max_size> bytes_{};
        std::uint8_t size_{};
    };

    /// Basic metadata associated with an `InstrumentId` by the caller.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): every Instrument supplies a valid PriceScale.
    struct Instrument {
        Symbol symbol;                             ///< Display symbol. Several instruments may share it.
        AssetClass asset_class{AssetClass::Other}; ///< Asset classification.
        PriceScale price_scale;                    ///< Scale used by prices for this instrument.
    };

    static_assert(sizeof(InstrumentId) == 4);
    static_assert(std::is_trivially_copyable_v<InstrumentId>);
    static_assert(sizeof(AssetClass) == 1);
    static_assert(sizeof(Symbol) == 33);
    static_assert(std::is_trivially_copyable_v<Symbol>);
    static_assert(sizeof(Instrument) == 35);
    static_assert(std::is_trivially_copyable_v<Instrument>);

} // namespace orvyquant

#endif
