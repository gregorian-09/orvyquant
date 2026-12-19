#include "orvyquant/domain/headers/market_data/depth_book.hpp"

#include <algorithm>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace orvyquant {
    namespace {

        class MutationGuard {
        public:
            explicit MutationGuard(const DepthBook &book) noexcept : book_{book} {
                active_ = this;
            }
            MutationGuard(const MutationGuard &) = delete;
            MutationGuard &operator=(const MutationGuard &) = delete;
            MutationGuard(MutationGuard &&) = delete;
            MutationGuard &operator=(MutationGuard &&) = delete;
            ~MutationGuard() { active_ = previous_; }

            static bool active(const DepthBook &book) noexcept {
                for (auto *guard = active_; guard != nullptr; guard = guard->previous_) {
                    if (&guard->book_ == &book) {
                        return true;
                    }
                }
                return false;
            }

        private:
            static inline thread_local MutationGuard *volatile active_ = nullptr;
            const DepthBook &book_;
            MutationGuard *const previous_{active_};
        };

        constexpr auto level_price = [](const DepthLevel &level) {
            return level.price.scaled_units();
        };

        bool has_zero_size(const std::span<const DepthLevel> levels) {
            return std::ranges::any_of(levels, [](const DepthLevel &level) {
                return level.displayed_size.scaled_units() == 0;
            });
        }

        template <typename Order>
        bool is_strictly_ordered(const std::span<const DepthLevel> levels, Order order) {
            const auto out_of_order = std::ranges::adjacent_find(
                    levels, [order](auto first, auto second) { return !order(first, second); }, level_price);
            return out_of_order == levels.end();
        }

        template <typename Order>
        void apply_update(std::vector<DepthLevel> &levels, const DepthUpdate &update, Order order) {
            const auto units = update.price().scaled_units();
            const auto position = std::ranges::lower_bound(levels, units, order, level_price);
            const bool exists = position != levels.end() && level_price(*position) == units;

            if (update.removes_level()) {
                if (exists) {
                    levels.erase(position);
                }
            } else if (exists) {
                position->displayed_size = update.displayed_size();
            } else {
                levels.insert(position, DepthLevel{
                                                .price = update.price(),
                                                .displayed_size = update.displayed_size(),
                                        });
            }
        }

        template <typename Order>
        std::optional<std::vector<DepthLevel>> stage_side(const std::vector<DepthLevel> &levels,
                                                          const std::span<const DepthUpdate> updates, const BookSide side, Order order) {
            auto spare = levels.capacity() - levels.size();
            if (updates.size() <= spare) {
                return std::nullopt;
            }
            for (const auto &update : updates) {
                if (update.side() != side || update.removes_level() ||
                    std::ranges::binary_search(levels, update.price().scaled_units(), order, level_price)) {
                    continue;
                }
                if (spare != 0) {
                    --spare;
                    continue;
                }

                // Let actual live levels determine growth, including repeated prices.
                auto replacement = levels;
                for (const auto &change : updates) {
                    if (change.side() == side) {
                        apply_update(replacement, change, order);
                    }
                }
                return replacement;
            }
            return std::nullopt;
        }

    } // namespace

    Result<void, DepthSnapshotError> DepthBook::replace_snapshot(const DepthSnapshotView &snapshot) {
        using Outcome = Result<void, DepthSnapshotError>;
        if (MutationGuard::active(*this)) {
            return Outcome::failure(DepthSnapshotError::MutationInProgress);
        }
        const MutationGuard guard{*this};
        if (has_zero_size(snapshot.bids) || has_zero_size(snapshot.asks)) {
            return Outcome::failure(DepthSnapshotError::ZeroSize);
        }
        if (!is_strictly_ordered(snapshot.bids, std::ranges::greater{})) {
            return Outcome::failure(DepthSnapshotError::InvalidBidOrder);
        }
        if (!is_strictly_ordered(snapshot.asks, std::ranges::less{})) {
            return Outcome::failure(DepthSnapshotError::InvalidAskOrder);
        }

        // Copy both sides before changing either, including when the view aliases this book.
        std::vector<DepthLevel> bids(snapshot.bids.begin(), snapshot.bids.end());
        std::vector<DepthLevel> asks(snapshot.asks.begin(), snapshot.asks.end());
        bids_.swap(bids);
        asks_.swap(asks);
        return Outcome::success();
    }

    void DepthBook::apply(const DepthUpdate &update) {
        if (MutationGuard::active(*this)) {
            throw std::logic_error{"Depth book mutation is already in progress"};
        }
        const MutationGuard guard{*this};
        switch (update.side()) {
        case BookSide::Bid:
            apply_update(bids_, update, std::ranges::greater{});
            break;
        case BookSide::Ask:
            apply_update(asks_, update, std::ranges::less{});
            break;
        }
    }

    Result<void, DepthUpdateError> DepthBook::apply_frame(const std::span<const DepthUpdate> updates) {
        using Outcome = Result<void, DepthUpdateError>;
        if (MutationGuard::active(*this)) {
            return Outcome::failure(DepthUpdateError::MutationInProgress);
        }
        const MutationGuard guard{*this};
        if (std::ranges::any_of(updates, [](const DepthUpdate &update) {
                return update.side() != BookSide::Bid && update.side() != BookSide::Ask;
            })) {
            return Outcome::failure(DepthUpdateError::InvalidSide);
        }

        // Stage any side that might grow before changing either live side.
        auto bid_stage = stage_side(bids_, updates, BookSide::Bid, std::ranges::greater{});
        auto ask_stage = stage_side(asks_, updates, BookSide::Ask, std::ranges::less{});
        for (const auto &update : updates) {
            if (!bid_stage && update.side() == BookSide::Bid) {
                apply_update(bids_, update, std::ranges::greater{});
            } else if (!ask_stage && update.side() == BookSide::Ask) {
                apply_update(asks_, update, std::ranges::less{});
            }
        }
        if (bid_stage) {
            bids_.swap(*bid_stage);
        }
        if (ask_stage) {
            asks_.swap(*ask_stage);
        }
        return Outcome::success();
    }

    DepthSnapshotView DepthBook::view() const & noexcept {
        return {.bids = bids_, .asks = asks_};
    }

    TopOfBook DepthBook::top_of_book() const noexcept {
        return view().top_of_book();
    }

} // namespace orvyquant
