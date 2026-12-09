#ifndef ORVYQUANT_DOMAIN_DEPTH_FRAME_HPP
#define ORVYQUANT_DOMAIN_DEPTH_FRAME_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/market_data/depth_snapshot.hpp"
#include "orvyquant/domain/headers/market_data/depth_update.hpp"

#include <compare>
#include <cstdint>
#include <span>
#include <type_traits>
#include <variant>

namespace orvyquant {

    /// Adapter-assigned identity for a venue or book within an instrument.
    enum class BookId : std::uint32_t {};

    /// Identifies one historical book within a replay run.
    struct DepthBookKey {
        InstrumentId instrument_id{}; ///< Instrument using the replay catalog identity.
        BookId book_id{};              ///< Book using the adapter's mapping.

        friend constexpr auto operator<=>(const DepthBookKey&, const DepthBookKey&) = default;
    };

    /**
     * @brief One source snapshot or batch of absolute depth changes for one book.
     *
     * A snapshot replaces both sides. A batch applies changes in span order;
     * a later change to the same side and price takes precedence. All prices
     * and sizes use the instrument's conventions. The arrays are borrowed.
     * Keep them alive and unchanged through delivery of every copy of the
     * frame, including copies queued for later delivery.
     */
    struct DepthFrame {
        std::variant<DepthSnapshotView, std::span<const DepthUpdate>> observation;
        MarketTimestamp timestamp{}; ///< Source observation time in Unix epoch nanoseconds.
        DepthBookKey book{};          ///< Instrument and book to update.
    };

    static_assert(sizeof(DepthBookKey) == 8);
    static_assert(sizeof(DepthFrame) <= 56);
    static_assert(std::is_trivially_copyable_v<DepthBookKey>);
    static_assert(std::is_trivially_copyable_v<DepthFrame>);

}  // namespace orvyquant

#endif
