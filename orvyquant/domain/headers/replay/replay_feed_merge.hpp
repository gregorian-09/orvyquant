#ifndef ORVYQUANT_DOMAIN_REPLAY_FEED_MERGE_HPP
#define ORVYQUANT_DOMAIN_REPLAY_FEED_MERGE_HPP

#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"
#include "orvyquant/domain/headers/replay/replay_feed.hpp"

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

namespace orvyquant {

    /// Selects the first feed in the declared order for otherwise ambiguous ties.
    struct DeclaredReplayFeedPriority {
        [[nodiscard]] std::optional<ReplayFeedId> operator()(
                const std::span<const ReplayFeedHead> tied_heads) const noexcept {
            if (tied_heads.empty()) {
                return std::nullopt;
            }
            return tied_heads.front().position.feed;
        }
    };

    /// Stops when two or more feeds have indistinguishable availability times.
    struct RejectAmbiguousReplayFeedOrder {
        [[nodiscard]] std::optional<ReplayFeedId> operator()(
                const std::span<const ReplayFeedHead> tied_heads) const noexcept {
            if (tied_heads.size() != 1) {
                return std::nullopt;
            }
            return tied_heads.front().position.feed;
        }
    };

    /// A custom policy chooses one of the currently tied feed heads, or rejects the tie.
    template <typename Policy>
    concept ReplayFeedOrderingPolicy = requires(Policy &policy, std::span<const ReplayFeedHead> tied_heads) {
        { std::invoke(policy, tied_heads) } -> std::same_as<std::optional<ReplayFeedId>>;
    };

    /// A proxy that keeps feed provenance beside a borrowed replay event.
    class ReplayFeedEventProxy {
    public:
        /**
         * @brief Borrows an event and records its historical feed row.
         * @param event Event owned by the merge cursor.
         * @param position Feed ID and zero-based source row.
         */
        ReplayFeedEventProxy(const ReplayEvent &event, const ReplayFeedPosition position) noexcept
            : event_{&event}, position_{position} {}

        /// Returns the borrowed event; it remains valid until the merge iterator advances.
        [[nodiscard]] const ReplayEvent &get() const noexcept { return *event_; }

        /// Returns the source row associated with the borrowed event.
        [[nodiscard]] ReplayFeedPosition source_position() const noexcept { return position_; }

        operator const ReplayEvent &() const & noexcept { return *event_; }
        operator const ReplayEvent &() const && noexcept { return *event_; }

    private:
        const ReplayEvent *event_;
        ReplayFeedPosition position_;
    };

    namespace detail {

        template <ReplayEventRange Range>
        class ReplayFeedCursor {
        public:
            using Iterator = std::ranges::iterator_t<Range>;
            using Sentinel = std::ranges::sentinel_t<Range>;

            ReplayFeedCursor(Range &range, const ReplayFeedId id)
                : iterator_{std::ranges::begin(range)}, sentinel_{std::ranges::end(range)}, id_{id} {}

            [[nodiscard]] bool initialize(std::optional<ReplayFeedMergeDiagnostic> &error) {
                if (iterator_ == sentinel_) {
                    return true;
                }
                return load_next(std::nullopt, error);
            }

            [[nodiscard]] bool advance(std::optional<ReplayFeedMergeDiagnostic> &error) {
                if (!current_) {
                    error = ReplayFeedMergeDiagnostic{
                            .issue = ReplayFeedMergeIssue::AvailabilityRegression,
                            .available_at = MarketTimestamp{},
                            .source = position(),
                            .competing_feeds = 0};
                    return false;
                }
                const auto previous_time = current_->available_at();
                ++iterator_;
                if (iterator_ == sentinel_) {
                    current_.reset();
                    return true;
                }
                if (row_ == std::numeric_limits<std::uint64_t>::max()) {
                    error = ReplayFeedMergeDiagnostic{
                            .issue = ReplayFeedMergeIssue::RowSequenceExhausted, .available_at = previous_time, .source = ReplayFeedPosition{.feed = id_, .row = row_}, .competing_feeds = 0};
                    current_.reset();
                    return false;
                }
                ++row_;
                return load_next(previous_time, error);
            }

            [[nodiscard]] bool has_event() const noexcept { return current_.has_value(); }
            [[nodiscard]] const ReplayEvent &event() const noexcept {
                if (!current_) {
                    std::terminate();
                }
                return *current_;
            }
            [[nodiscard]] ReplayFeedPosition position() const noexcept { return ReplayFeedPosition{.feed = id_, .row = row_}; }

        private:
            [[nodiscard]] bool load_next(const std::optional<MarketTimestamp> previous_time,
                                         std::optional<ReplayFeedMergeDiagnostic> &error) {
                auto &&entry = *iterator_;
                const ReplayEvent &event = std::forward<decltype(entry)>(entry);
                if (previous_time && event.available_at() < *previous_time) {
                    error = ReplayFeedMergeDiagnostic{
                            ReplayFeedMergeIssue::AvailabilityRegression, event.available_at(), position(), 0};
                    return false;
                }
                current_ = event;
                return true;
            }

            Iterator iterator_;
            Sentinel sentinel_;
            ReplayFeedId id_;
            std::uint64_t row_{};
            std::optional<ReplayEvent> current_;
        };

    } // namespace detail

    /**
     * @brief Lazily merges several ordered feeds by availability time.
     * @tparam Policy Selects among equal-time feed heads.
     * @tparam Ranges Single-pass ranges containing `ReplayEvent` values.
     *
     * Each range is one declared feed, identified by its zero-based argument
     * position. The merge reads only one current event per feed, preserves row
     * order, and does not expose a feed's later row before the current event is
     * consumed. Its iterator is single-pass. Keep all ranges and any arrays
     * borrowed by `DepthFrame` payloads alive through replay.
     *
     * The selected policy receives only feed IDs and row positions tied at
     * the earliest current availability time. It cannot inspect event payloads.
     * Return one of their feed IDs, or `std::nullopt` to stop with an ambiguity
     * diagnostic. Policy exceptions propagate.
     */
    template <ReplayFeedOrderingPolicy Policy, ReplayEventRange... Ranges>
        requires(sizeof...(Ranges) > 0)
    class ReplayFeedMerge {
        static constexpr std::size_t feed_count_ = sizeof...(Ranges);
        static_assert(feed_count_ <= std::numeric_limits<std::uint32_t>::max());

    public:
        class Sentinel {};

        class Iterator {
        public:
            using iterator_concept = std::input_iterator_tag;
            using value_type = ReplayEvent;
            using difference_type = std::ptrdiff_t;

            Iterator() = default;
            explicit Iterator(ReplayFeedMerge &owner) noexcept : owner_{&owner} {}

            [[nodiscard]] ReplayFeedEventProxy operator*() const noexcept {
                return owner_->current_proxy();
            }

            Iterator &operator++() {
                owner_->advance();
                return *this;
            }

            void operator++(int) { ++*this; }

            friend bool operator==(const Iterator &iterator, Sentinel /*unused*/) noexcept {
                return !iterator.owner_ || iterator.owner_->at_end();
            }

            friend bool operator==(Sentinel sentinel, const Iterator &iterator) noexcept {
                return iterator == sentinel;
            }

        private:
            ReplayFeedMerge *owner_{};
        };

        explicit ReplayFeedMerge(Policy policy, Ranges &...ranges)
            : ReplayFeedMerge(std::move(policy), std::index_sequence_for<Ranges...>{}, ranges...) {}

        ReplayFeedMerge(const ReplayFeedMerge &) = delete;
        ReplayFeedMerge &operator=(const ReplayFeedMerge &) = delete;
        ReplayFeedMerge(ReplayFeedMerge &&) = delete;
        ReplayFeedMerge &operator=(ReplayFeedMerge &&) = delete;
        ~ReplayFeedMerge() = default;

        /// Initializes the feed heads and returns the single-pass merge iterator.
        [[nodiscard]] Iterator begin() {
            if (!started_) {
                started_ = true;
                initialize();
            }
            return Iterator{*this};
        }

        /// Returns the end sentinel for this single-pass view.
        [[nodiscard]] Sentinel end() const noexcept { return {}; }

        /// Returns the zero-based feed order declared by the range arguments.
        [[nodiscard]] std::span<const ReplayFeedId> declared_feed_order() const noexcept {
            return feed_order_;
        }

        /// Returns the first feed-order error encountered, if any.
        [[nodiscard]] const std::optional<ReplayFeedMergeDiagnostic> &merge_error() const noexcept {
            return error_;
        }

        [[nodiscard]] bool at_end() const noexcept { return !selected_.has_value() || error_.has_value(); }

    private:
        template <std::size_t... Indices>
        ReplayFeedMerge(Policy policy, std::index_sequence<Indices...> /*unused*/, Ranges &...ranges)
            : policy_{std::move(policy)},
              cursors_{detail::ReplayFeedCursor<Ranges>{ranges, ReplayFeedId{static_cast<std::uint32_t>(Indices)}}...},
              feed_order_{ReplayFeedId{static_cast<std::uint32_t>(Indices)}...} {}

        void initialize() {
            initialize_cursors(std::index_sequence_for<Ranges...>{});
            if (!error_) {
                select_next();
            }
        }

        template <std::size_t... Indices>
        void initialize_cursors(std::index_sequence<Indices...> /*unused*/) {
            bool valid = true;
            ((valid = valid && std::get<Indices>(cursors_).initialize(error_)), ...);
            if (!valid) {
                selected_.reset();
            }
        }

        template <std::size_t Index = 0>
        [[nodiscard]] bool advance_cursor(const std::size_t selected) {
            if constexpr (Index == feed_count_) {
                return false;
            } else if (selected == Index) {
                return std::get<Index>(cursors_).advance(error_);
            } else {
                return advance_cursor<Index + 1>(selected);
            }
        }

        template <std::size_t Index>
        void consider_head(std::optional<MarketTimestamp> &next_time) {
            const auto &cursor = std::get<Index>(cursors_);
            if (!cursor.has_event()) {
                return;
            }
            const auto at = cursor.event().available_at();
            if (!next_time || at < *next_time) {
                next_time = at;
                tied_count_ = 0;
            }
            if (at == *next_time) {
                tied_heads_.at(tied_count_++) = ReplayFeedHead{cursor.position()};
            }
        }

        template <std::size_t... Indices>
        void collect_heads(std::optional<MarketTimestamp> &next_time, std::index_sequence<Indices...> /*unused*/) {
            (consider_head<Indices>(next_time), ...);
        }

        void select_next() {
            tied_count_ = 0;
            selected_.reset();
            selected_event_ = nullptr;
            std::optional<MarketTimestamp> next_time;
            collect_heads(next_time, std::index_sequence_for<Ranges...>{});
            if (tied_count_ == 0 || !next_time) {
                return;
            }

            std::optional<ReplayFeedId> choice;
            if (tied_count_ == 1) {
                choice = tied_heads_[0].position.feed;
            } else {
                choice = std::invoke(policy_, std::span<const ReplayFeedHead>{tied_heads_.data(), tied_count_});
            }
            if (!choice) {
                error_ = ReplayFeedMergeDiagnostic{
                        ReplayFeedMergeIssue::AmbiguousTie, *next_time,
                        tied_heads_[0].position, tied_count_};
                return;
            }
            const std::span<const ReplayFeedHead> tied_span{tied_heads_.data(), tied_count_};
            const auto chosen = std::ranges::find_if(
                    tied_span,
                    [choice](const ReplayFeedHead &head) { return head.position.feed == *choice; });
            if (chosen == tied_span.end()) {
                error_ = ReplayFeedMergeDiagnostic{
                        ReplayFeedMergeIssue::InvalidPolicyChoice, *next_time,
                        tied_heads_[0].position, tied_count_};
                return;
            }
            selected_ = *choice;
            selected_position_ = chosen->position;
            selected_event_ = event_for_feed(choice->value());
            if (selected_event_ == nullptr) {
                error_ = ReplayFeedMergeDiagnostic{
                        .issue = ReplayFeedMergeIssue::InvalidPolicyChoice, .available_at = *next_time, .source = selected_position_, .competing_feeds = tied_count_};
                selected_.reset();
            }
        }

        void advance() {
            if (at_end()) {
                return;
            }
            if (!selected_) {
                return;
            }
            if (!advance_cursor(selected_->value())) {
                if (!error_) {
                    error_ = ReplayFeedMergeDiagnostic{
                            .issue = ReplayFeedMergeIssue::AvailabilityRegression,
                            .available_at = (selected_event_ != nullptr) ? selected_event_->available_at() : MarketTimestamp{},
                            .source = selected_position_,
                            .competing_feeds = 0};
                }
                selected_.reset();
                selected_event_ = nullptr;
                return;
            }
            if (!error_) {
                select_next();
            }
        }

        [[nodiscard]] ReplayFeedEventProxy current_proxy() const noexcept {
            return ReplayFeedEventProxy{*selected_event_, selected_position_};
        }

        template <std::size_t Index = 0>
        [[nodiscard]] const ReplayEvent *event_for_feed(const std::uint32_t feed) const noexcept {
            if constexpr (Index == feed_count_) {
                return nullptr;
            } else if (feed == Index) {
                const auto &cursor = std::get<Index>(cursors_);
                return cursor.has_event() ? &cursor.event() : nullptr;
            } else {
                return event_for_feed<Index + 1>(feed);
            }
        }

        Policy policy_;
        std::tuple<detail::ReplayFeedCursor<Ranges>...> cursors_;
        std::array<ReplayFeedId, feed_count_> feed_order_;
        std::array<ReplayFeedHead, feed_count_> tied_heads_{};
        ReplayFeedPosition selected_position_{};
        const ReplayEvent *selected_event_{};
        std::size_t tied_count_{};
        std::optional<ReplayFeedId> selected_;
        std::optional<ReplayFeedMergeDiagnostic> error_;
        bool started_{};
    };

    /**
     * @brief Merges ordered feeds using their argument order for equal-time heads.
     * @param ranges Nondecreasing single-pass ranges of `ReplayEvent` values.
     * @return A lazy single-pass feed range; keep every input range alive while consuming it.
     */
    template <ReplayEventRange... Ranges>
        requires(sizeof...(Ranges) > 0)
    [[nodiscard]] auto merge_replay_feeds(Ranges &...ranges) {
        return ReplayFeedMerge<DeclaredReplayFeedPriority, Ranges...>{DeclaredReplayFeedPriority{}, ranges...};
    }

    /**
     * @brief Merges ordered feeds using a custom same-time tie policy.
     * @param policy Chooses one current head among the earliest tied feeds.
     * @param ranges Nondecreasing single-pass ranges of `ReplayEvent` values.
     * @return A lazy single-pass feed range; a rejected tie is available through `merge_error()`.
     */
    template <ReplayFeedOrderingPolicy Policy, ReplayEventRange... Ranges>
        requires(sizeof...(Ranges) > 0)
    [[nodiscard]] auto merge_replay_feeds(Policy policy, Ranges &...ranges) {
        return ReplayFeedMerge<Policy, Ranges...>{std::move(policy), ranges...};
    }

    template <typename Range>
    concept ReplayFeedMergeRange = requires(Range &range) {
        { range.declared_feed_order() } -> std::same_as<std::span<const ReplayFeedId>>;
        { range.merge_error() } -> std::same_as<const std::optional<ReplayFeedMergeDiagnostic> &>;
    };

} // namespace orvyquant

namespace std {

    template <template <class> class TQual, template <class> class UQual>
    struct basic_common_reference<orvyquant::ReplayFeedEventProxy, orvyquant::ReplayEvent, TQual,
                                  UQual> {
        using type = const orvyquant::ReplayEvent &;
    };

    template <template <class> class TQual, template <class> class UQual>
    struct basic_common_reference<orvyquant::ReplayEvent, orvyquant::ReplayFeedEventProxy, TQual,
                                  UQual> {
        using type = const orvyquant::ReplayEvent &;
    };

} // namespace std

#endif
