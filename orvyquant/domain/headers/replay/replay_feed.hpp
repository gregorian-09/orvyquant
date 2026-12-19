#ifndef ORVYQUANT_DOMAIN_REPLAY_FEED_HPP
#define ORVYQUANT_DOMAIN_REPLAY_FEED_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace orvyquant {

    class ReplayEvent;

    /// Position of a historical event within the run's declared feed list.
    class ReplayFeedId {
    public:
        constexpr ReplayFeedId() noexcept = default;
        constexpr explicit ReplayFeedId(const std::uint32_t value) noexcept : value_{value} {}

        [[nodiscard]] constexpr std::uint32_t value() const noexcept { return value_; }
        friend constexpr auto operator<=>(ReplayFeedId, ReplayFeedId) noexcept = default;

    private:
        std::uint32_t value_{};
    };

    /// Identifies the source row that supplied one merged historical event.
    struct ReplayFeedPosition {
        ReplayFeedId feed;
        std::uint64_t row{}; ///< Zero-based row position within the feed.
        friend constexpr auto operator<=>(const ReplayFeedPosition &, const ReplayFeedPosition &) noexcept = default;
    };

    /// Feed identity and source row offered to a custom same-time ordering policy.
    struct ReplayFeedHead {
        ReplayFeedPosition position{};
    };

    /// Why a declared multi-feed merge stopped.
    enum class ReplayFeedMergeIssue : std::uint8_t {
        AvailabilityRegression,      ///< A feed's next event precedes its previous row.
        AmbiguousTie,                ///< The selected policy rejected equal-time feed heads.
        InvalidPolicyChoice,         ///< A custom policy selected a feed outside the tied heads.
        RowSequenceExhausted,        ///< A feed contains more rows than its row index can represent.
        ProcessingSequenceExhausted, ///< The run-local delivery counter cannot represent another event.
    };

    /// Identifies an invalid feed ordering decision or input row.
    struct ReplayFeedMergeDiagnostic {
        ReplayFeedMergeIssue issue{};
        MarketTimestamp available_at;
        std::optional<ReplayFeedPosition> source;
        std::size_t competing_feeds{};
    };

    /**
     * @brief Immutable ordering metadata for one event delivered during a replay run.
     *
     * The feed-order span is borrowed for the run's duration. Historical events
     * carry a source position; simulator-generated events do not. The sequence
     * is zero-based and follows scheduler processing order, not callback
     * notification order. A market callback may be postponed until same-time
     * generated reports have been delivered, so their callbacks can appear
     * before the callback for the observation that caused them.
     */
    struct ReplayDispatchMetadata {
        std::span<const ReplayFeedId> declared_feed_order;
        std::optional<ReplayFeedPosition> source;
        std::uint64_t processing_sequence{};
    };

} // namespace orvyquant

#endif
