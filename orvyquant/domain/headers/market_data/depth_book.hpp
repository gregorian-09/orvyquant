#ifndef ORVYQUANT_DOMAIN_DEPTH_BOOK_HPP
#define ORVYQUANT_DOMAIN_DEPTH_BOOK_HPP

#include "orvyquant/domain/headers/market_data/depth_snapshot.hpp"
#include "orvyquant/domain/headers/market_data/depth_update.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/market_data/top_of_book.hpp"

#include <cstdint>
#include <vector>

namespace orvyquant {

    /// Structural errors in a normalized Level 2 snapshot.
    enum class DepthSnapshotError : std::uint8_t {
        ZeroSize,        ///< A level has zero displayed size.
        InvalidBidOrder, ///< Bid prices are duplicated or out of descending order.
        InvalidAskOrder, ///< Ask prices are duplicated or out of ascending order.
    };

    /**
     * @brief Owns the observed Level 2 levels for one instrument and book.
     *
     * The caller routes observations for the same instrument, book, and scales
     * to this instance. Bids are stored best-first in descending price order
     * and asks in ascending order. Crossed prices remain observable through
     * `top_of_book()` for the quote-quality policy.
     */
    class DepthBook {
    public:
        /**
         * @brief Replaces both sides with a copy of the supplied snapshot.
         * @param snapshot The observed levels. It may borrow from this book.
         * @return Success or a structural error. Zero sizes are checked first,
         *         followed by bid order and ask order.
         * @post A rejected snapshot or allocation failure leaves the book unchanged.
         */
        [[nodiscard]] Result<void, DepthSnapshotError> replace_snapshot(DepthSnapshotView snapshot);

        /**
         * @brief Applies one absolute level update.
         * @param update The side, price, and new displayed size. A zero update
         *               for a missing level has no effect.
         * @pre The update's side is `BookSide::Bid` or `BookSide::Ask`.
         */
        void apply(DepthUpdate update);

        /**
         * @brief Borrows both book sides in best-price-first order.
         * @return A view valid until this book is mutated, moved from, or destroyed.
         */
        [[nodiscard]] DepthSnapshotView view() const & noexcept;
        [[nodiscard]] DepthSnapshotView view() const && = delete;

        /// Returns an owning copy of the best observed level on each side.
        [[nodiscard]] TopOfBook top_of_book() const noexcept;

    private:
        std::vector<DepthLevel> bids_;
        std::vector<DepthLevel> asks_;
    };

}  // namespace orvyquant

#endif
