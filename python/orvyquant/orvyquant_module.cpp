#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/variant.h>
#include <nanobind/stl/vector.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "orvyquant/domain/headers/accounting/cash_posting.hpp"
#include "orvyquant/domain/headers/accounting/fee_model_event.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/execution/depth_replenishment.hpp"
#include "orvyquant/domain/headers/execution/next_bar_open.hpp"
#include "orvyquant/domain/headers/execution/next_quote_at_touch.hpp"
#include "orvyquant/domain/headers/execution/next_quote_midpoint.hpp"
#include "orvyquant/domain/headers/execution/next_trade_print.hpp"
#include "orvyquant/domain/headers/pricing/decimal_price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/market_data/bar_event.hpp"
#include "orvyquant/domain/headers/market_data/bar_open_event.hpp"
#include "orvyquant/domain/headers/market_data/ohlc_bar.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"
#include "orvyquant/domain/headers/orders/order_intent.hpp"
#include "orvyquant/domain/headers/orders/intent_arbitration.hpp"
#include "orvyquant/domain/headers/orders/intent_coalescing.hpp"
#include "orvyquant/domain/headers/orders/order_group.hpp"
#include "orvyquant/domain/headers/orders/target_order_template.hpp"
#include "orvyquant/domain/headers/orders/trailing_stop_offset.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"
#include "orvyquant/domain/headers/replay/replay_feed_merge.hpp"
#include "orvyquant/domain/headers/instruments/tick_size.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"
#include "orvyquant/domain/headers/results/observation_schedule.hpp"
#include "orvyquant/domain/headers/results/portfolio_return_series.hpp"
#include "orvyquant/domain/headers/results/experiment_selection.hpp"
#include "orvyquant/domain/headers/results/cscv_pbo.hpp"
#include "orvyquant/domain/headers/results/run_metric_evaluation.hpp"
#include "orvyquant/domain/headers/results/run_result_report.hpp"
#include "orvyquant/engine/headers/engine.hpp"
#include "orvyquant/engine/headers/depth_accounting_replay.hpp"
#include "orvyquant/engine/headers/lifecycle_models/built_in_instrument_lifecycle_model.hpp"
#include "python_policy_adapters.hpp"

namespace nb = nanobind;
namespace policy_detail = orvyquant_python_detail;

namespace {

    /**
     * @brief Validates a Python decimal scale before calling the domain factory.
     * @param decimal_places Integer count of digits after the decimal point.
     * @return A scale in the inclusive range 0 through 18.
     * @throws TypeError If the input is not an integer or is a boolean.
     * @throws ValueError If the input is outside the supported range.
     */
    orvyquant::PriceScale make_price_scale(const nb::handle decimal_places) {
        if (!nb::isinstance<nb::int_>(decimal_places) ||
            nb::isinstance<nb::bool_>(decimal_places)) {
            throw nb::type_error("decimal_places must be an integer, not a boolean");
        }

        const auto places = PyLong_AsLongLong(decimal_places.ptr());
        if (places == -1 && PyErr_Occurred() != nullptr) {
            PyErr_Clear();
            throw nb::value_error("decimal_places must be between 0 and 18");
        }
        if (places < 0 || places > orvyquant::PriceScale::max_decimal_places) {
            throw nb::value_error("decimal_places must be between 0 and 18");
        }
        const auto scale = orvyquant::PriceScale::from_decimal_places(places);
        if (!scale) {
            throw nb::value_error("decimal_places must be between 0 and 18");
        }
        return *scale;
    }

    const char *error_message(const orvyquant::DecimalPriceError error) noexcept {
        switch (error) {
        case orvyquant::DecimalPriceError::InvalidSyntax:
            return "invalid decimal price syntax";
        case orvyquant::DecimalPriceError::ExcessPrecision:
            return "decimal price exceeds the requested scale";
        case orvyquant::DecimalPriceError::OutOfRange:
            return "decimal price is outside the signed 64-bit range";
        }
        return "unknown decimal price error";
    }

    /** @brief Raises Python's RuntimeError while preserving nanobind exception translation. */
    [[noreturn]] void raise_runtime_error(const char *message) {
        PyErr_SetString(PyExc_RuntimeError, message);
        throw nb::python_error();
    }

    /** @brief Sets a Python mapping entry without using unchecked subscript access. */
    template <typename Value>
    void set_python_dict_item(nb::dict &target, const char *key, Value &&value) {
        target.attr("__setitem__")(key, std::forward<Value>(value));
    }

    /**
     * @brief Converts a Python integer to signed units without narrowing overflow.
     * @param value Integer input; Python booleans are rejected.
     * @return The signed 64-bit value.
     * @throws TypeError If `value` is a boolean.
     * @throws OverflowError If `value` is outside the signed 64-bit range.
     */
    std::int64_t checked_python_integer(const nb::handle value) {
        if (nb::isinstance<nb::bool_>(value)) {
            throw nb::type_error("integer value must not be a boolean");
        }
        const auto units = PyLong_AsLongLong(value.ptr());
        if (units == -1 && PyErr_Occurred() != nullptr) {
            throw nb::python_error();
        }
        return units;
    }

    /**
     * @brief Converts a nonnegative Python integer to unsigned quantity units.
     * @param value Integer input; Python booleans are rejected.
     * @return The unsigned 64-bit value.
     * @throws TypeError If `value` is a boolean.
     * @throws ValueError If `value` is negative.
     * @throws OverflowError If `value` exceeds the unsigned 64-bit range.
     */
    std::uint64_t checked_python_unsigned_integer(const nb::int_ &value) {
        if (nb::isinstance<nb::bool_>(value)) {
            throw nb::type_error("integer value must not be a boolean");
        }
        const nb::int_ zero{0};
        const auto is_negative = PyObject_RichCompareBool(value.ptr(), zero.ptr(), Py_LT);
        if (is_negative < 0) {
            throw nb::python_error();
        }
        if (is_negative > 0) {
            throw nb::value_error("integer value must be nonnegative");
        }
        const auto units = PyLong_AsUnsignedLongLong(value.ptr());
        if (units == std::numeric_limits<std::uint64_t>::max() &&
            PyErr_Occurred() != nullptr) {
            throw nb::python_error();
        }
        return units;
    }

    /// @brief Validates an integer against the `InstrumentId` unsigned 32-bit representation.
    std::uint32_t instrument_id_value(const nb::int_ &value) {
        const auto id = checked_python_unsigned_integer(value);
        if (id > std::numeric_limits<std::uint32_t>::max()) {
            throw nb::value_error("instrument_id must fit an unsigned 32-bit value");
        }
        return static_cast<std::uint32_t>(id);
    }

    /** @brief Validates an adapter-assigned book identity against its 32-bit representation. */
    std::uint32_t book_id_value(const nb::int_ &value) {
        const auto id = checked_python_unsigned_integer(value);
        if (id > std::numeric_limits<std::uint32_t>::max()) {
            throw nb::value_error("book_id must fit an unsigned 32-bit value");
        }
        return static_cast<std::uint32_t>(id);
    }

    /** @brief Interprets signed Unix-epoch nanoseconds as a market timestamp. */
    orvyquant::MarketTimestamp timestamp_from_nanoseconds(const nb::int_ &value) {
        const auto count = checked_python_integer(value);
        return orvyquant::MarketTimestamp{std::chrono::nanoseconds{count}};
    }

    /** @brief Constructs a quantity after validating its full unsigned unit range. */
    orvyquant::Quantity quantity_from_scaled_units(const nb::int_ &value) {
        const auto units = checked_python_unsigned_integer(value);
        const auto quantity = orvyquant::Quantity::from_scaled_units(units);
        if (!quantity) {
            throw nb::value_error("quantity units are outside the unsigned 64-bit range");
        }
        return *quantity;
    }

    /** @brief Returns the signed nanosecond count since the Unix epoch. */
    std::int64_t timestamp_nanoseconds(const orvyquant::MarketTimestamp &timestamp) noexcept {
        return timestamp.time_since_epoch().count();
    }

    /** @brief Uses the domain factory to reject empty or reversed intervals. */
    orvyquant::BarInterval make_bar_interval(const orvyquant::MarketTimestamp &start,
                                             const orvyquant::MarketTimestamp &end) {
        const auto interval = orvyquant::BarInterval::from_bounds(start, end);
        if (!interval) {
            throw nb::value_error("bar interval end must be after its start");
        }
        return *interval;
    }

    /** @brief Creates a completed bar event only when the bar is available at its end. */
    orvyquant::BarEvent make_bar_event(const nb::int_ &instrument_id,
                                       const orvyquant::BarInterval &interval,
                                       const orvyquant::MarketTimestamp &available_at,
                                       const orvyquant::OhlcBar &bar) {
        const auto event = orvyquant::BarEvent::from_observation(
                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, interval,
                available_at, bar);
        if (!event) {
            throw nb::value_error("completed bar is not available by its interval end");
        }
        return *event;
    }

    /** @brief Applies core source-availability validation to a replay payload. */
    orvyquant::ReplayEvent make_replay_event(const orvyquant::ReplayPayload &payload,
                                             const orvyquant::MarketTimestamp available_at) {
        const auto event = orvyquant::ReplayEvent::from_payload(payload, available_at);
        if (!event) {
            throw nb::value_error("replay event is unavailable before its source time");
        }
        return *event;
    }

    /**
     * @brief Owns replay envelopes and backing arrays for Python-provided L2 data.
     * @note DepthFrame spans refer to private heap-owned vectors. This feed is
     *       non-copyable and exposes no mutation of those vectors after append.
     */
    class PythonReplayFeed {
    public:
        class Sentinel {};

        class Iterator {
        public:
            using iterator_concept = std::input_iterator_tag;
            using value_type = orvyquant::ReplayEvent;
            using difference_type = std::ptrdiff_t;

            Iterator() = default;
            Iterator(const PythonReplayFeed &owner, const bool selected) noexcept
                : owner_{std::addressof(owner)}, selected_{selected} {}

            [[nodiscard]] orvyquant::ReplayFeedEventProxy operator*() const {
                return owner_->current_proxy();
            }

            [[nodiscard]] bool reached_end() const noexcept {
                return !owner_ || !selected_ || owner_->at_end();
            }

            Iterator &operator++() {
                owner_->advance();
                selected_ = !owner_->at_end();
                return *this;
            }

            void operator++(int) { ++*this; }

            friend bool operator==(const Iterator &iterator, Sentinel /*unused*/) noexcept {
                return iterator.reached_end();
            }

            friend bool operator==(Sentinel sentinel, const Iterator &iterator) noexcept {
                return iterator == sentinel;
            }

        private:
            const PythonReplayFeed *owner_{};
            bool selected_{};
        };

        PythonReplayFeed() = default;
        PythonReplayFeed(const PythonReplayFeed &) = delete;
        PythonReplayFeed &operator=(const PythonReplayFeed &) = delete;
        PythonReplayFeed(PythonReplayFeed &&) noexcept = default;
        PythonReplayFeed &operator=(PythonReplayFeed &&) noexcept = default;
        ~PythonReplayFeed() = default;

        /** @brief Acquires exclusive iteration for one synchronous replay call. */
        [[nodiscard]] bool try_begin_replay() const noexcept {
            if (std::exchange(replay_active_, true)) {
                return false;
            }
            if (!merged_) {
                return true;
            }
            std::size_t locked = 0;
            for (const auto *const source : source_feeds_) {
                if (!source->try_begin_replay()) {
                    for (std::size_t index = 0; index < locked; ++index) {
                        source_feeds_.at(index)->end_replay();
                    }
                    replay_active_ = false;
                    return false;
                }
                ++locked;
            }
            return true;
        }

        /** @brief Releases the read lock after replay and all Python hooks finish. */
        void end_replay() const noexcept {
            if (merged_) {
                for (const auto *const source : source_feeds_) {
                    source->end_replay();
                }
            }
            replay_active_ = false;
        }

        /**
         * @brief Appends one validated replay envelope without borrowed depth data.
         * @throws nanobind::value_error for a depth envelope, which must be copied
         *         through one of the owned depth append methods.
         */
        void append(const orvyquant::ReplayEvent &event) {
            ensure_mutable();
            if (std::holds_alternative<orvyquant::DepthFrame>(event.payload())) {
                throw nb::value_error(
                        "depth frames must be copied with append_depth_snapshot or "
                        "append_depth_updates");
            }
            append_event(event);
        }

        /** @brief Registers and schedules both visibility phases of a lifecycle record.
         * @param event Normalized event with source identity and two-time metadata.
         * @return Stable handle; exact retries reuse the handle and do not duplicate events.
         * @throws nanobind::value_error when the source event violates its lifecycle contract.
         * Both replay events are reserved before the sidecar store changes, so vector
         * growth cannot leave a registered record without its scheduled phases.
         */
        [[nodiscard]] orvyquant::LifecycleEventHandle append_lifecycle_event(
                orvyquant::InstrumentLifecycleEvent event) {
            ensure_mutable();
            if (events_.size() > events_.max_size() - 2U) {
                throw nb::value_error("replay feed cannot hold both lifecycle phases");
            }
            events_.reserve(events_.size() + 2U);
            const auto inserted = lifecycle_store_.insert(std::move(event));
            if (!inserted) {
                throw nb::value_error("lifecycle event violates the source identity contract");
            }
            const auto receipt = inserted.value();
            if (!receipt.is_new) {
                return receipt.handle;
            }
            const auto announcement = lifecycle_store_.announcement(receipt.handle);
            const auto effective = lifecycle_store_.effective(receipt.handle);
            if (!announcement || !effective) {
                throw nb::value_error("registered lifecycle event could not be scheduled");
            }
            const auto announcement_payload = orvyquant::ReplayPayload{announcement.value()};
            const auto effective_payload = orvyquant::ReplayPayload{effective.value()};
            const auto announcement_event = orvyquant::ReplayEvent::from_payload(
                    announcement_payload, announcement.value().available_at);
            const auto effective_event = orvyquant::ReplayEvent::from_payload(
                    effective_payload, effective.value().available_at);
            if (!announcement_event || !effective_event) {
                throw nb::value_error("lifecycle event has invalid replay availability times");
            }
            events_.push_back(*announcement_event);
            events_.push_back(*effective_event);
            return receipt.handle;
        }

        /** @brief Borrows the run-owned sidecar needed to resolve lifecycle handles. */
        [[nodiscard]] orvyquant::InstrumentLifecycleEventStore &lifecycle_event_store() const noexcept {
            return lifecycle_store_;
        }

        /**
         * @brief Appends an L2 snapshot while retaining its borrowed level arrays.
         * @param timestamp Source timestamp of the book observation.
         * @param available_at Earliest replay delivery time; must not precede timestamp.
         * @param instrument_id Catalog identity associated with the book.
         * @param book_id Adapter-assigned book or venue identity.
         * @param bids Best-price-first bid levels in descending price order.
         * @param asks Best-price-first ask levels in ascending price order.
         */
        void append_depth_snapshot(
                const orvyquant::MarketTimestamp timestamp,
                const std::uint32_t instrument_id,
                const orvyquant::MarketTimestamp available_at,
                const std::uint32_t book_id,
                std::vector<orvyquant::DepthLevel> bids,
                std::vector<orvyquant::DepthLevel> asks) {
            ensure_mutable();
            auto storage = std::make_unique<DepthSnapshotStorage>(
                    DepthSnapshotStorage{.bids = std::move(bids), .asks = std::move(asks)});
            const orvyquant::DepthSnapshotView snapshot{
                    .bids = std::span<const orvyquant::DepthLevel>{storage->bids},
                    .asks = std::span<const orvyquant::DepthLevel>{storage->asks}};
            const orvyquant::DepthFrame frame{
                    .observation = snapshot,
                    .timestamp = timestamp,
                    .book = {.instrument_id = orvyquant::InstrumentId{instrument_id},
                             .book_id = orvyquant::BookId{book_id}}};
            append_owned_depth(orvyquant::ReplayPayload{frame}, available_at,
                               std::move(storage));
        }

        /**
         * @brief Appends an absolute L2 update batch with owned update storage.
         * @param timestamp Source timestamp of the update batch.
         * @param available_at Earliest replay delivery time; must not precede timestamp.
         * @param instrument_id Catalog identity associated with the book.
         * @param book_id Adapter-assigned book or venue identity.
         * @param updates Absolute level changes in source order.
         */
        void append_depth_updates(
                const orvyquant::MarketTimestamp timestamp,
                const std::uint32_t instrument_id,
                const orvyquant::MarketTimestamp available_at,
                const std::uint32_t book_id,
                std::vector<orvyquant::DepthUpdate> updates) {
            ensure_mutable();
            auto storage = std::make_unique<std::vector<orvyquant::DepthUpdate>>(
                    std::move(updates));
            const std::span<const orvyquant::DepthUpdate> update_view{*storage};
            const orvyquant::DepthFrame frame{
                    .observation = update_view,
                    .timestamp = timestamp,
                    .book = {.instrument_id = orvyquant::InstrumentId{instrument_id},
                             .book_id = orvyquant::BookId{book_id}}};
            append_owned_updates(orvyquant::ReplayPayload{frame}, available_at,
                                 std::move(storage));
        }

        /** @brief Returns the number of envelopes currently owned by the feed. */
        [[nodiscard]] std::size_t size() const noexcept {
            if (!merged_) {
                return events_.size();
            }
            std::size_t total = 0;
            for (const auto *const source : source_feeds_) {
                const auto source_size = source->size();
                if (source_size > std::numeric_limits<std::size_t>::max() - total) {
                    return std::numeric_limits<std::size_t>::max();
                }
                total += source_size;
            }
            return total;
        }

        /** @brief Begins read-only event iteration with source-row metadata. */
        [[nodiscard]] Iterator begin() const {
            if (merged_) {
                initialize_merge();
            } else {
                direct_row_ = 0;
                direct_selected_ = !events_.empty();
            }
            return Iterator{*this, !at_end()};
        }

        /** @brief Ends read-only event iteration. */
        [[nodiscard]] Sentinel end() const noexcept { return {}; }

        /** @brief Returns feed identities in their declared priority order. */
        [[nodiscard]] std::span<const orvyquant::ReplayFeedId>
        declared_feed_order() const noexcept {
            return declared_feed_order_;
        }

        /** @brief Returns a merge error produced while selecting a tied feed head. */
        [[nodiscard]] const std::optional<orvyquant::ReplayFeedMergeDiagnostic> &
        merge_error() const noexcept {
            return merge_error_;
        }

    private:
        struct DepthSnapshotStorage {
            std::vector<orvyquant::DepthLevel> bids;
            std::vector<orvyquant::DepthLevel> asks;
        };

        PythonReplayFeed(std::vector<nb::object> source_owners,
                         std::vector<const PythonReplayFeed *> source_feeds,
                         nb::object tie_policy,
                         std::vector<orvyquant::ReplayFeedId> declared_feed_order)
            : declared_feed_order_{std::move(declared_feed_order)},
              source_owners_{std::move(source_owners)},
              source_feeds_{std::move(source_feeds)}, tie_policy_{std::move(tie_policy)},
              merged_{true} {}

        void append_event(const orvyquant::ReplayEvent &event) { events_.push_back(event); }

        void ensure_mutable() const {
            if (replay_active_ || sealed_as_source_ || merged_) {
                throw nb::value_error("a replay feed cannot be changed while replay is active or merged");
            }
        }

        void append_owned_depth(const orvyquant::ReplayPayload &payload,
                                const orvyquant::MarketTimestamp available_at,
                                std::unique_ptr<DepthSnapshotStorage> storage) {
            const auto event = make_replay_event(payload, available_at);
            depth_snapshots_.push_back(std::move(storage));
            try {
                events_.push_back(event);
            } catch (...) {
                depth_snapshots_.pop_back();
                throw;
            }
        }

        void append_owned_updates(
                const orvyquant::ReplayPayload &payload,
                const orvyquant::MarketTimestamp available_at,
                std::unique_ptr<std::vector<orvyquant::DepthUpdate>> storage) {
            const auto event = make_replay_event(payload, available_at);
            depth_updates_.push_back(std::move(storage));
            try {
                events_.push_back(event);
            } catch (...) {
                depth_updates_.pop_back();
                throw;
            }
        }

        void initialize_merge() const {
            merge_rows_.assign(source_feeds_.size(), 0);
            merge_previous_times_.assign(source_feeds_.size(), std::nullopt);
            merge_error_.reset();
            selected_feed_.reset();
            select_next();
        }

        void select_next() const {
            std::optional<orvyquant::MarketTimestamp> earliest;
            std::vector<std::size_t> tied;
            for (std::size_t index = 0; index < source_feeds_.size(); ++index) {
                const auto row = merge_rows_.at(index);
                if (row >= source_feeds_.at(index)->events_.size()) {
                    continue;
                }
                const auto available = source_feeds_.at(index)->events_.at(row).available_at();
                if (!earliest || available < *earliest) {
                    earliest = available;
                    tied.clear();
                    tied.push_back(index);
                } else if (available == *earliest) {
                    tied.push_back(index);
                }
            }
            if (tied.empty()) {
                selected_feed_.reset();
                return;
            }

            auto selected = tied.front();
            if (tied.size() > 1 && !tie_policy_.is_none()) {
                auto heads = nb::list();
                for (const auto index : tied) {
                    heads.append(nb::make_tuple(
                            static_cast<std::uint32_t>(index),
                            static_cast<std::uint64_t>(merge_rows_.at(index))));
                }
                const auto choice = tie_policy_(heads);
                if (choice.is_none()) {
                    merge_error_ = orvyquant::ReplayFeedMergeDiagnostic{
                            .issue = orvyquant::ReplayFeedMergeIssue::AmbiguousTie,
                            .available_at = *earliest,
                            .source = std::nullopt,
                            .competing_feeds = tied.size()};
                    selected_feed_.reset();
                    return;
                }
                if (!nb::isinstance<nb::int_>(choice) || nb::isinstance<nb::bool_>(choice)) {
                    merge_error_ = orvyquant::ReplayFeedMergeDiagnostic{
                            .issue = orvyquant::ReplayFeedMergeIssue::InvalidPolicyChoice,
                            .available_at = *earliest,
                            .source = std::nullopt,
                            .competing_feeds = tied.size()};
                    selected_feed_.reset();
                    return;
                }
                const auto choice_value = PyLong_AsUnsignedLongLong(choice.ptr());
                if (PyErr_Occurred() != nullptr) {
                    PyErr_Clear();
                    merge_error_ = orvyquant::ReplayFeedMergeDiagnostic{
                            .issue = orvyquant::ReplayFeedMergeIssue::InvalidPolicyChoice,
                            .available_at = *earliest,
                            .source = std::nullopt,
                            .competing_feeds = tied.size()};
                    selected_feed_.reset();
                    return;
                }
                if (choice_value > std::numeric_limits<std::uint32_t>::max()) {
                    merge_error_ = orvyquant::ReplayFeedMergeDiagnostic{
                            .issue = orvyquant::ReplayFeedMergeIssue::InvalidPolicyChoice,
                            .available_at = *earliest,
                            .source = std::nullopt,
                            .competing_feeds = tied.size()};
                    selected_feed_.reset();
                    return;
                }
                const auto selected_index = static_cast<std::size_t>(choice_value);
                const auto found = std::ranges::find(tied, selected_index);
                if (found == tied.end()) {
                    merge_error_ = orvyquant::ReplayFeedMergeDiagnostic{
                            .issue = orvyquant::ReplayFeedMergeIssue::InvalidPolicyChoice,
                            .available_at = *earliest,
                            .source = std::nullopt,
                            .competing_feeds = tied.size()};
                    selected_feed_.reset();
                    return;
                }
                selected = *found;
            }
            selected_feed_ = selected;
        }

        void advance() const {
            if (merged_) {
                if (!selected_feed_) {
                    return;
                }
                const auto selected = *selected_feed_;
                const auto row = merge_rows_.at(selected);
                const auto available = source_feeds_.at(selected)->events_.at(row).available_at();
                merge_previous_times_.at(selected) = available;
                ++merge_rows_.at(selected);
                if (merge_rows_.at(selected) < source_feeds_.at(selected)->events_.size()) {
                    const auto next_time = source_feeds_.at(selected)
                                                   ->events_.at(merge_rows_.at(selected))
                                                   .available_at();
                    if (next_time < available) {
                        merge_error_ = orvyquant::ReplayFeedMergeDiagnostic{
                                .issue = orvyquant::ReplayFeedMergeIssue::AvailabilityRegression,
                                .available_at = next_time,
                                .source = orvyquant::ReplayFeedPosition{
                                        .feed = orvyquant::ReplayFeedId{
                                                static_cast<std::uint32_t>(selected)},
                                        .row = static_cast<std::uint64_t>(merge_rows_.at(selected))},
                                .competing_feeds = 0};
                        selected_feed_.reset();
                        return;
                    }
                }
                select_next();
                return;
            }
            if (direct_selected_ && direct_row_ < events_.size()) {
                ++direct_row_;
                direct_selected_ = direct_row_ < events_.size();
            }
        }

        [[nodiscard]] bool at_end() const noexcept {
            return merged_ ? !selected_feed_.has_value() || merge_error_.has_value()
                           : !direct_selected_;
        }

        [[nodiscard]] orvyquant::ReplayFeedEventProxy current_proxy() const {
            if (merged_) {
                const auto selected = *selected_feed_;
                const auto row = merge_rows_.at(selected);
                const auto &source_event = source_feeds_.at(selected)->events_.at(row);
                if (const auto *lifecycle =
                            std::get_if<orvyquant::LifecycleReplayEvent>(&source_event.payload())) {
                    auto remapped_payload = orvyquant::ReplayPayload{source_event.payload()};
                    auto &remapped_lifecycle =
                            std::get<orvyquant::LifecycleReplayEvent>(remapped_payload);
                    const auto &handle_map = lifecycle_handle_maps_.at(selected);
                    remapped_lifecycle.handle =
                            lifecycle->handle.value > 0 &&
                                            lifecycle->handle.value <= handle_map.size()
                                    ? handle_map.at(static_cast<std::size_t>(
                                              lifecycle->handle.value - 1U))
                                    : orvyquant::LifecycleEventHandle{0};
                    const auto remapped = orvyquant::ReplayEvent::from_payload(
                            remapped_payload, source_event.available_at());
                    if (remapped) {
                        remapped_event_ = *remapped;
                        return orvyquant::ReplayFeedEventProxy{
                                *remapped_event_,
                                {.feed = orvyquant::ReplayFeedId{static_cast<std::uint32_t>(selected)},
                                 .row = static_cast<std::uint64_t>(row)}};
                    }
                }
                remapped_event_.reset();
                return orvyquant::ReplayFeedEventProxy{
                        source_event,
                        {.feed = orvyquant::ReplayFeedId{static_cast<std::uint32_t>(selected)},
                         .row = static_cast<std::uint64_t>(row)}};
            }
            return orvyquant::ReplayFeedEventProxy{
                    events_.at(direct_row_),
                    {.feed = orvyquant::ReplayFeedId{0},
                     .row = static_cast<std::uint64_t>(direct_row_)}};
        }

        std::vector<std::unique_ptr<DepthSnapshotStorage>> depth_snapshots_;
        std::vector<std::unique_ptr<std::vector<orvyquant::DepthUpdate>>> depth_updates_;
        std::vector<orvyquant::ReplayEvent> events_;
        std::vector<orvyquant::ReplayFeedId> declared_feed_order_{orvyquant::ReplayFeedId{0}};
        std::vector<nb::object> source_owners_;
        std::vector<const PythonReplayFeed *> source_feeds_;
        nb::object tie_policy_;
        mutable std::vector<std::size_t> merge_rows_;
        mutable std::vector<std::optional<orvyquant::MarketTimestamp>> merge_previous_times_;
        mutable std::optional<std::size_t> selected_feed_;
        mutable std::optional<orvyquant::ReplayFeedMergeDiagnostic> merge_error_;
        mutable std::optional<orvyquant::ReplayEvent> remapped_event_;
        mutable bool replay_active_{false};
        mutable bool sealed_as_source_{};
        bool merged_{};
        mutable std::size_t direct_row_{};
        mutable bool direct_selected_{};
        mutable orvyquant::InstrumentLifecycleEventStore lifecycle_store_;
        std::vector<std::vector<orvyquant::LifecycleEventHandle>> lifecycle_handle_maps_;

        friend PythonReplayFeed merge_python_replay_feeds(const nb::iterable &, nb::object);
    };

    /**
     * @brief Creates a lazy, availability-ordered feed from owned Python feeds.
     * @param feeds Iterable of distinct, unmerged ReplayFeed objects.
     * @param tie_policy Optional callable receiving tied `(feed_id, row)` pairs.
     * @return A feed whose cursor selects one eligible source head at a time.
     * @throws nanobind::type_error for non-feed elements or a non-callable policy.
     * @throws nanobind::value_error for fewer than two feeds or a feed already in use.
     */
    PythonReplayFeed merge_python_replay_feeds(const nb::iterable &feeds,
                                               nb::object tie_policy) {
        if (!tie_policy.is_none() && PyCallable_Check(tie_policy.ptr()) == 0) {
            throw nb::type_error("tie_policy must be callable or None");
        }

        std::vector<nb::object> source_owners;
        std::vector<const PythonReplayFeed *> source_feeds;
        for (const nb::handle item : feeds) {
            if (!nb::isinstance<PythonReplayFeed>(item)) {
                throw nb::type_error("feeds must contain only ReplayFeed objects");
            }
            auto *const source = nb::cast<PythonReplayFeed *>(item);
            if (source->merged_ || source->sealed_as_source_ || source->replay_active_) {
                throw nb::value_error("a replay feed can be merged only once while idle");
            }
            if (std::ranges::find(source_feeds, source) != source_feeds.end()) {
                throw nb::value_error("a replay feed cannot appear twice in one merge");
            }
            source_owners.push_back(nb::borrow<nb::object>(item));
            source_feeds.push_back(source);
        }
        if (source_feeds.size() < 2) {
            throw nb::value_error("merge_replay_feeds requires at least two feeds");
        }
        if (source_feeds.size() > std::numeric_limits<std::uint32_t>::max()) {
            throw nb::value_error("feed count exceeds the ReplayFeedId range");
        }

        std::vector<orvyquant::ReplayFeedId> declared_feed_order;
        declared_feed_order.reserve(source_feeds.size());
        for (std::size_t index = 0; index < source_feeds.size(); ++index) {
            declared_feed_order.emplace_back(static_cast<std::uint32_t>(index));
        }
        PythonReplayFeed merged{std::move(source_owners), std::move(source_feeds),
                                std::move(tie_policy), std::move(declared_feed_order)};
        merged.lifecycle_handle_maps_.reserve(merged.source_feeds_.size());
        for (const auto *const source : merged.source_feeds_) {
            auto handle_map = std::vector<orvyquant::LifecycleEventHandle>{};
            handle_map.reserve(source->lifecycle_store_.records().size());
            for (const auto &record : source->lifecycle_store_.records()) {
                const auto inserted = merged.lifecycle_store_.insert(record);
                if (!inserted) {
                    throw nb::value_error("a source feed contains an invalid lifecycle record");
                }
                handle_map.push_back(inserted.value().handle);
            }
            merged.lifecycle_handle_maps_.push_back(std::move(handle_map));
        }
        for (const auto *const source : merged.source_feeds_) {
            source->sealed_as_source_ = true;
        }
        return merged;
    }

    /** @brief Holds a Python feed stable while its borrowed replay iterators are active. */
    template <typename Events>
    class PythonReplayRangeGuard {
    public:
        explicit PythonReplayRangeGuard(const Events &events) noexcept : events_{&events} {
            if constexpr (requires { events.try_begin_replay(); }) {
                acquired_ = events.try_begin_replay();
            }
        }

        PythonReplayRangeGuard(const PythonReplayRangeGuard &) = delete;
        PythonReplayRangeGuard &operator=(const PythonReplayRangeGuard &) = delete;
        PythonReplayRangeGuard(PythonReplayRangeGuard &&) = delete;
        PythonReplayRangeGuard &operator=(PythonReplayRangeGuard &&) = delete;

        ~PythonReplayRangeGuard() {
            if constexpr (requires { events_->end_replay(); }) {
                if (acquired_) {
                    events_->end_replay();
                }
            }
        }

        /** @brief Returns whether this invocation owns the feed iteration lock. */
        [[nodiscard]] bool acquired() const noexcept { return acquired_; }

    private:
        const Events *events_;
        bool acquired_{true};
    };

    /** @brief Selects a feed-owned lifecycle store or an empty store for vector replay. */
    template <typename Events>
    orvyquant::InstrumentLifecycleEventStore &lifecycle_store_for(
            const Events &events, orvyquant::InstrumentLifecycleEventStore &fallback) noexcept {
        if constexpr (requires { events.lifecycle_event_store(); }) {
            return events.lifecycle_event_store();
        } else {
            return fallback;
        }
    }

    /** @brief Copies one depth envelope into Python-owned scalar collections. */
    nb::dict depth_frame_values(const orvyquant::ReplayEvent &event) {
        const auto *frame = std::get_if<orvyquant::DepthFrame>(&event.payload());
        if (frame == nullptr) {
            throw nb::value_error("replay event does not contain a depth frame");
        }

        nb::dict result;
        set_python_dict_item(result, "instrument_id",
                             static_cast<std::uint32_t>(frame->book.instrument_id));
        set_python_dict_item(result, "book_id",
                             static_cast<std::uint32_t>(frame->book.book_id));
        set_python_dict_item(result, "timestamp", nb::cast(frame->timestamp));
        if (const auto *snapshot =
                    std::get_if<orvyquant::DepthSnapshotView>(&frame->observation)) {
            nb::list bids;
            for (const auto &level : snapshot->bids) {
                bids.append(nb::make_tuple(level.price.scaled_units(),
                                           level.displayed_size.scaled_units()));
            }
            nb::list asks;
            for (const auto &level : snapshot->asks) {
                asks.append(nb::make_tuple(level.price.scaled_units(),
                                           level.displayed_size.scaled_units()));
            }
            set_python_dict_item(result, "kind", "snapshot");
            set_python_dict_item(result, "bids", std::move(bids));
            set_python_dict_item(result, "asks", std::move(asks));
        } else if (const auto *updates =
                           std::get_if<std::span<const orvyquant::DepthUpdate>>(
                                   &frame->observation)) {
            nb::list values;
            for (const auto &update : *updates) {
                const auto *const side = update.side() == orvyquant::BookSide::Bid ? "bid" : "ask";
                values.append(nb::make_tuple(side, update.price().scaled_units(),
                                             update.displayed_size().scaled_units()));
            }
            set_python_dict_item(result, "kind", "updates");
            set_python_dict_item(result, "updates", std::move(values));
        } else {
            throw nb::value_error("depth frame contains an invalid observation");
        }
        return result;
    }

    /** @brief Parses decimal text using the caller's explicit price scale. */
    orvyquant::Price parse_price(const nb::str &text, const orvyquant::PriceScale scale) {
        Py_ssize_t text_size{};
        const char *const utf8 = PyUnicode_AsUTF8AndSize(text.ptr(), &text_size);
        if (utf8 == nullptr) {
            throw nb::python_error();
        }
        const auto decimal_text = std::string_view{utf8, static_cast<std::size_t>(text_size)};
        auto result = orvyquant::parse_decimal_price(decimal_text, scale);
        if (!result) {
            throw nb::value_error(error_message(result.error()));
        }
        return result.value();
    }

    /** @brief Converts a Python currency ID to its checked domain representation. */
    orvyquant::CurrencyId currency_id_value(const nb::int_ &value) {
        const auto id = checked_python_unsigned_integer(value);
        if (id > std::numeric_limits<std::uint32_t>::max()) {
            throw nb::value_error("currency_id must fit an unsigned 32-bit value");
        }
        return orvyquant::CurrencyId{static_cast<std::uint32_t>(id)};
    }

    /** @brief Constructs exact money only when currency, signed units, and scale are valid. */
    orvyquant::Money make_money(const nb::int_ &currency_id, const nb::int_ &units,
                                const nb::int_ &decimal_places) {
        const auto scale = checked_python_integer(decimal_places);
        const auto money = orvyquant::Money::from_scaled_units(
                currency_id_value(currency_id), checked_python_integer(units), scale);
        if (!money) {
            throw nb::value_error("money units or decimal scale are out of range");
        }
        return *money;
    }

    /** @brief Links one Python-authored cash movement to its execution. */
    orvyquant::CashPosting make_execution_cash_posting(
            const orvyquant::Money &amount, const nb::int_ &execution_id,
            const orvyquant::MarketTimestamp posting_time) {
        const auto id = checked_python_unsigned_integer(execution_id);
        if (id == 0) {
            throw nb::value_error("execution_id must be positive");
        }
        return orvyquant::CashPosting{.amount = amount,
                                      .source = orvyquant::ExecutionId{id},
                                      .posting_time = posting_time};
    }

    /** @brief Links a Python-authored fee to one accepted order. */
    orvyquant::FeePosting make_order_fee_posting(
            const orvyquant::Money &amount, const orvyquant::MarketTimestamp posting_time,
            const nb::int_ &order_id, const nb::int_ &category_id) {
        const auto order = checked_python_unsigned_integer(order_id);
        const auto category = checked_python_unsigned_integer(category_id);
        if (order == 0 || category > std::numeric_limits<std::uint32_t>::max()) {
            throw nb::value_error("order_id must be positive and category_id must fit uint32");
        }
        return orvyquant::FeePosting{
                .amount = amount,
                .posting_time = posting_time,
                .attribution = orvyquant::OrderId{order},
                .category_id = orvyquant::FeeCategoryId{static_cast<std::uint32_t>(category)}};
    }

    /** @brief Invokes a pure Python cash model during fill preparation. */
    class PythonCashPostingModel {
    public:
        explicit PythonCashPostingModel(nb::object callback) : callback_{std::move(callback)} {
            if (PyCallable_Check(callback_.ptr()) == 0) {
                throw nb::type_error("cash_posting_model must be callable");
            }
        }

        [[nodiscard]] orvyquant::CashPosting operator()(
                const orvyquant::Fill &fill, const orvyquant::WorkingOrder &before,
                const orvyquant::WorkingOrder &after) const {
            auto owned_fill = fill;
            auto owned_before = before;
            auto owned_after = after;
            return nb::cast<orvyquant::CashPosting>(
                    callback_(nb::cast(std::move(owned_fill)),
                              nb::cast(std::move(owned_before)),
                              nb::cast(std::move(owned_after))));
        }

    private:
        nb::object callback_;
    };

    /**
     * @brief Adapts a stateless Python fee callback to the transactional C++ fee contract.
     * @note `prepare()` must be deterministic and must not mutate policy state. The
     *       adapter's no-throw `commit()` intentionally has no Python callback.
     */
    class PythonFeePostingModel {
    public:
        struct Proposal {
            std::vector<orvyquant::FeePosting> fees;

            [[nodiscard]] const std::vector<orvyquant::FeePosting> &postings() const noexcept {
                return fees;
            }
        };

        explicit PythonFeePostingModel(nb::object callback) : callback_{std::move(callback)} {
            if (PyCallable_Check(callback_.ptr()) == 0) {
                throw nb::type_error("fee_model must be callable");
            }
        }

        [[nodiscard]] Proposal prepare(const orvyquant::FeeModelEvent &event) const {
            auto owned_fill = event.fill;
            auto owned_before = event.order_before;
            auto owned_after = event.order_after;
            const auto result = callback_(nb::cast(std::move(owned_fill)),
                                          nb::cast(std::move(owned_before)),
                                          nb::cast(std::move(owned_after)));
            if (result.is_none()) {
                return {};
            }
            return Proposal{.fees = nb::cast<std::vector<orvyquant::FeePosting>>(result)};
        }

        static void commit(Proposal && /*unused*/) noexcept {}

    private:
        nb::object callback_;
    };

    /** @brief Adapts a Python order callback to an instrument-local L2 book route. */
    class PythonDepthOrderRouter {
    public:
        explicit PythonDepthOrderRouter(nb::object callback) : callback_{std::move(callback)} {
            if (PyCallable_Check(callback_.ptr()) == 0) {
                throw nb::type_error("book_router must be callable");
            }
        }

        [[nodiscard]] std::optional<orvyquant::BookId>
        operator()(const orvyquant::WorkingOrder &order) const {
            auto owned_order = order;
            const auto selected = callback_(nb::cast(std::move(owned_order)));
            if (selected.is_none()) {
                return std::nullopt;
            }
            if (!nb::isinstance<nb::int_>(selected) || nb::isinstance<nb::bool_>(selected)) {
                throw nb::type_error("book_router must return an integer or None");
            }
            return orvyquant::BookId{book_id_value(nb::cast<nb::int_>(selected))};
        }

    private:
        nb::object callback_;
    };

    /// @brief Built-in L2 displayed-liquidity behavior selected by Python callers.
    enum class PythonDepthReplenishmentRule : std::uint8_t { Reset,
                                                             CarryForward };

    /** @brief Copies the account facts needed by Python after an accounted replay. */
    struct PythonPostedTrade {
        orvyquant::Fill fill;
        orvyquant::CashPosting cash_posting;
        std::vector<orvyquant::FeePosting> fees;
        std::uint64_t accounting_sequence{};
    };

    /** @brief Calls the user-supplied, read-only Python valuation provider. */
    class PythonEquityObservationProvider {
    public:
        explicit PythonEquityObservationProvider(nb::object callback)
            : callback_{std::move(callback)} {
            if (PyCallable_Check(callback_.ptr()) == 0) {
                throw nb::type_error("valuation_provider must be callable");
            }
        }

        [[nodiscard]] orvyquant::EquityObservation
        observe(const orvyquant::MarketTimestamp effective_at) const {
            auto owned_effective_at = effective_at;
            return nb::cast<orvyquant::EquityObservation>(
                    callback_(nb::cast(std::move(owned_effective_at))));
        }

    private:
        nb::object callback_;
    };

    /** @brief Owns a validated built-in observation schedule selected by Python. */
    class PythonObservationSchedule {
    public:
        using Schedule = std::variant<orvyquant::FinalOnlyObservationSchedule,
                                      orvyquant::EveryEffectiveTimestampObservationSchedule,
                                      orvyquant::IntervalObservationSchedule>;

        [[nodiscard]] static PythonObservationSchedule final_only() {
            return PythonObservationSchedule{orvyquant::FinalOnlyObservationSchedule{}};
        }

        [[nodiscard]] static PythonObservationSchedule every_effective_timestamp() {
            return PythonObservationSchedule{
                    orvyquant::EveryEffectiveTimestampObservationSchedule{}};
        }

        [[nodiscard]] static PythonObservationSchedule interval(
                const std::chrono::nanoseconds interval, const orvyquant::MarketTimestamp anchor) {
            auto schedule = orvyquant::IntervalObservationSchedule::from_interval(interval, anchor);
            if (!schedule) {
                throw nb::value_error("observation interval must be positive");
            }
            return PythonObservationSchedule{*schedule};
        }

        [[nodiscard]] const Schedule &value() const noexcept { return schedule_; }

        [[nodiscard]] orvyquant::ResultComponentDescriptor descriptor() const {
            return std::visit(
                    []<typename Value>(const Value &schedule) {
                        return schedule.descriptor();
                    },
                    schedule_);
        }

        [[nodiscard]] bool includes_effective_event_times() const noexcept {
            return std::visit(
                    []<typename Value>(const Value &schedule) {
                        return schedule.includes_effective_event_times();
                    },
                    schedule_);
        }

        [[nodiscard]] std::optional<orvyquant::MarketTimestamp> next_checkpoint(
                const std::optional<orvyquant::MarketTimestamp> previous,
                const orvyquant::ObservationRunInterval interval) const noexcept {
            return std::visit(
                    [&]<typename Value>(const Value &schedule) {
                        return schedule.next_checkpoint(previous, interval);
                    },
                    schedule_);
        }

    private:
        explicit PythonObservationSchedule(Schedule schedule) : schedule_{schedule} {}

        Schedule schedule_;
    };

    static_assert(orvyquant::EquityObservationSchedule<PythonObservationSchedule>);

    /** @brief Associates one instrument identity with its explicit fixed tick grid. */
    struct PythonInstrumentTickSize {
        orvyquant::InstrumentId instrument_id;
        orvyquant::TickSize tick_size;
    };

    /** @brief Converts optional Python nanoseconds to a checked nonnegative age. */
    std::optional<std::chrono::nanoseconds> maximum_quote_age(nb::handle age_nanoseconds);

    /** @brief Names one metric status for its stable Python representation. */
    std::string_view metric_status_name(const orvyquant::MetricStatus status) noexcept {
        switch (status) {
        case orvyquant::MetricStatus::Valid:
            return "valid";
        case orvyquant::MetricStatus::Incomplete:
            return "incomplete";
        case orvyquant::MetricStatus::InsufficientInput:
            return "insufficient_input";
        case orvyquant::MetricStatus::NotApplicable:
            return "not_applicable";
        case orvyquant::MetricStatus::Failed:
            return "failed";
        }
        return "unknown";
    }

    /** @brief Converts metric unit kinds to stable Python result labels. */
    std::string_view metric_unit_kind_name(const orvyquant::MetricUnitKind kind) noexcept {
        switch (kind) {
        case orvyquant::MetricUnitKind::Currency:
            return "currency";
        case orvyquant::MetricUnitKind::Ratio:
            return "ratio";
        case orvyquant::MetricUnitKind::Percentage:
            return "percentage";
        case orvyquant::MetricUnitKind::Count:
            return "count";
        case orvyquant::MetricUnitKind::Duration:
            return "duration";
        case orvyquant::MetricUnitKind::Custom:
            return "custom";
        }
        return "unknown";
    }

    /** @brief Converts metric scopes to stable Python result labels. */
    std::string_view metric_scope_kind_name(const orvyquant::MetricScopeKind kind) noexcept {
        switch (kind) {
        case orvyquant::MetricScopeKind::Run:
            return "run";
        case orvyquant::MetricScopeKind::Instrument:
            return "instrument";
        case orvyquant::MetricScopeKind::Currency:
            return "currency";
        case orvyquant::MetricScopeKind::Custom:
            return "custom";
        }
        return "unknown";
    }

    using PythonCustomMetricResult = orvyquant::MetricResult<nb::object>;

    /** @brief Reads one field from a mapping or attribute-based Python value. */
    nb::object metric_field(const nb::handle source, const char *name) {
        if (PyMapping_Check(source.ptr()) != 0) {
            PyObject *const value = PyMapping_GetItemString(source.ptr(), name);
            if (value == nullptr) {
                if (PyErr_ExceptionMatches(PyExc_KeyError) != 0) {
                    PyErr_Clear();
                    throw nb::value_error("metric mapping is missing a required field");
                }
                throw nb::python_error();
            }
            return nb::steal<nb::object>(value);
        }
        if (nb::hasattr(source, name)) {
            return source.attr(name);
        }
        throw nb::value_error("metric object is missing a required field");
    }

    /** @brief Reads an optional field and preserves Python's explicit None value. */
    nb::object optional_metric_field(const nb::handle source, const char *name) {
        if (PyMapping_Check(source.ptr()) != 0) {
            PyObject *const value = PyMapping_GetItemString(source.ptr(), name);
            if (value == nullptr) {
                if (PyErr_ExceptionMatches(PyExc_KeyError) != 0) {
                    PyErr_Clear();
                    return nb::none();
                }
                throw nb::python_error();
            }
            return nb::steal<nb::object>(value);
        }
        return nb::hasattr(source, name) ? source.attr(name) : nb::none();
    }

    /** @brief Reads one optional string field with an empty default. */
    std::string optional_metric_string(const nb::handle source, const char *name) {
        const auto value = optional_metric_field(source, name);
        return value.is_none() ? std::string{} : nb::cast<std::string>(value);
    }

    /** @brief Parses a stable metric status name from a Python definition or result. */
    orvyquant::MetricStatus parse_metric_status(const nb::handle value) {
        const auto name = nb::cast<std::string>(value);
        if (name == "valid") {
            return orvyquant::MetricStatus::Valid;
        }
        if (name == "incomplete") {
            return orvyquant::MetricStatus::Incomplete;
        }
        if (name == "insufficient_input") {
            return orvyquant::MetricStatus::InsufficientInput;
        }
        if (name == "not_applicable") {
            return orvyquant::MetricStatus::NotApplicable;
        }
        if (name == "failed") {
            return orvyquant::MetricStatus::Failed;
        }
        throw nb::value_error("metric status must be valid, incomplete, insufficient_input, not_applicable, or failed");
    }

    /** @brief Parses a stable metric unit name. */
    orvyquant::MetricUnitKind parse_metric_unit_kind(const nb::handle value) {
        const auto name = nb::cast<std::string>(value);
        if (name == "currency") {
            return orvyquant::MetricUnitKind::Currency;
        }
        if (name == "ratio") {
            return orvyquant::MetricUnitKind::Ratio;
        }
        if (name == "percentage") {
            return orvyquant::MetricUnitKind::Percentage;
        }
        if (name == "count") {
            return orvyquant::MetricUnitKind::Count;
        }
        if (name == "duration") {
            return orvyquant::MetricUnitKind::Duration;
        }
        if (name == "custom") {
            return orvyquant::MetricUnitKind::Custom;
        }
        throw nb::value_error("unknown metric unit kind");
    }

    /** @brief Parses a stable metric scope name. */
    orvyquant::MetricScopeKind parse_metric_scope_kind(const nb::handle value) {
        const auto name = nb::cast<std::string>(value);
        if (name == "run") {
            return orvyquant::MetricScopeKind::Run;
        }
        if (name == "instrument") {
            return orvyquant::MetricScopeKind::Instrument;
        }
        if (name == "currency") {
            return orvyquant::MetricScopeKind::Currency;
        }
        if (name == "custom") {
            return orvyquant::MetricScopeKind::Custom;
        }
        throw nb::value_error("unknown metric scope kind");
    }

    /** @brief Parses Python metric metadata into the native validation contract. */
    orvyquant::MetricDefinition parse_metric_definition(const nb::handle value) {
        const auto unit_value = metric_field(value, "unit");
        const auto scope_value = metric_field(value, "scope");
        const auto unit_currency = optional_metric_field(unit_value, "currency_id");
        const auto scope_instrument = optional_metric_field(scope_value, "instrument_id");
        const auto scope_currency = optional_metric_field(scope_value, "currency_id");

        auto definition = orvyquant::MetricDefinition{
                .identity = {.name = nb::cast<std::string>(metric_field(value, "name")),
                             .version = nb::cast<std::string>(metric_field(value, "version"))},
                .unit = {.kind = parse_metric_unit_kind(metric_field(unit_value, "kind")),
                         .currency = unit_currency.is_none()
                                             ? std::nullopt
                                             : std::optional{currency_id_value(
                                                       nb::cast<nb::int_>(unit_currency))},
                         .label = optional_metric_string(unit_value, "label")},
                .scope = {.kind = parse_metric_scope_kind(metric_field(scope_value, "kind")),
                          .instrument_id = scope_instrument.is_none()
                                                   ? std::nullopt
                                                   : std::optional{orvyquant::InstrumentId{
                                                             instrument_id_value(nb::cast<nb::int_>(
                                                                     scope_instrument))}},
                          .currency_id = scope_currency.is_none()
                                                 ? std::nullopt
                                                 : std::optional{currency_id_value(
                                                           nb::cast<nb::int_>(scope_currency))},
                          .label = optional_metric_string(scope_value, "label")},
        };

        const auto parameters = optional_metric_field(value, "parameters");
        if (!parameters.is_none()) {
            for (const nb::handle parameter : nb::borrow<nb::iterable>(parameters)) {
                definition.parameters.push_back(
                        {.name = nb::cast<std::string>(metric_field(parameter, "name")),
                         .value = nb::cast<std::string>(metric_field(parameter, "value"))});
            }
        }

        const auto requirements = optional_metric_field(value, "requirements");
        if (!requirements.is_none()) {
            const auto minimum = optional_metric_field(requirements, "minimum_observations");
            if (!minimum.is_none()) {
                const auto count = checked_python_unsigned_integer(nb::cast<nb::int_>(minimum));
                if (count > std::numeric_limits<std::size_t>::max()) {
                    throw nb::value_error("minimum_observations exceeds the platform size range");
                }
                definition.requirements.minimum_observations = static_cast<std::size_t>(count);
            }
            const auto read_flag = [&](const char *name, const bool fallback) {
                const auto field = optional_metric_field(requirements, name);
                if (field.is_none()) {
                    return fallback;
                }
                if (!nb::isinstance<nb::bool_>(field)) {
                    throw nb::type_error("metric requirement flags must be booleans");
                }
                return nb::cast<bool>(field);
            };
            definition.requirements.accepts_aborted_prefix =
                    read_flag("accepts_aborted_prefix", false);
            definition.requirements.accepts_observation_gaps =
                    read_flag("accepts_observation_gaps", false);
            definition.requirements.requires_accounting_capture =
                    read_flag("requires_accounting_capture", false);
            definition.requirements.requires_no_external_cash_flows =
                    read_flag("requires_no_external_cash_flows", false);
            definition.requirements.requires_complete_capture =
                    read_flag("requires_complete_capture", true);
        }
        return definition;
    }

    /** @brief Parses a Python metric's typed status, value, and diagnostics. */
    PythonCustomMetricResult parse_custom_metric_result(
            const nb::handle value, const orvyquant::MetricDefinition &definition) {
        PythonCustomMetricResult result{
                .identity = definition.identity,
                .unit = definition.unit,
                .scope = definition.scope,
                .status = parse_metric_status(metric_field(value, "status")),
                .value = std::nullopt,
                .parameters = definition.parameters,
        };
        const auto metric_value = optional_metric_field(value, "value");
        if (!metric_value.is_none()) {
            result.value = nb::borrow<nb::object>(metric_value);
        }
        const auto diagnostics = optional_metric_field(value, "diagnostics");
        if (!diagnostics.is_none()) {
            for (const nb::handle diagnostic : nb::borrow<nb::iterable>(diagnostics)) {
                result.diagnostics.push_back(
                        {.code = nb::cast<std::string>(metric_field(diagnostic, "code")),
                         .message = nb::cast<std::string>(metric_field(diagnostic, "message"))});
            }
        }
        return result;
    }

    /** @brief Builds a failed custom metric while preserving its declared metadata. */
    PythonCustomMetricResult failed_custom_metric(
            const orvyquant::MetricDefinition &definition,
            const orvyquant::MetricStatus status, const std::string_view code,
            const std::string_view message) {
        return PythonCustomMetricResult{
                .identity = definition.identity,
                .unit = definition.unit,
                .scope = definition.scope,
                .status = status,
                .value = std::nullopt,
                .parameters = definition.parameters,
                .diagnostics = {{.code = std::string{code}, .message = std::string{message}}},
        };
    }

    /** @brief Serializes a custom metric result with its full interpretation metadata. */
    nb::dict custom_metric_result_object(const PythonCustomMetricResult &metric) {
        auto output = nb::dict();
        set_python_dict_item(output, "name", metric.identity.name);
        set_python_dict_item(output, "version", metric.identity.version);
        set_python_dict_item(output, "status", std::string{metric_status_name(metric.status)});
        set_python_dict_item(output, "value", metric.value ? *metric.value : nb::none());

        auto unit = nb::dict();
        set_python_dict_item(unit, "kind", std::string{metric_unit_kind_name(metric.unit.kind)});
        set_python_dict_item(unit, "currency_id",
                             metric.unit.currency
                                     ? nb::cast(static_cast<std::uint32_t>(
                                               *metric.unit.currency))
                                     : nb::none());
        set_python_dict_item(unit, "label", metric.unit.label);
        set_python_dict_item(output, "unit", std::move(unit));

        auto scope = nb::dict();
        set_python_dict_item(scope, "kind", std::string{metric_scope_kind_name(metric.scope.kind)});
        set_python_dict_item(scope, "instrument_id",
                             metric.scope.instrument_id
                                     ? nb::cast(static_cast<std::uint32_t>(
                                               *metric.scope.instrument_id))
                                     : nb::none());
        set_python_dict_item(scope, "currency_id",
                             metric.scope.currency_id
                                     ? nb::cast(static_cast<std::uint32_t>(
                                               *metric.scope.currency_id))
                                     : nb::none());
        set_python_dict_item(scope, "label", metric.scope.label);
        set_python_dict_item(output, "scope", std::move(scope));

        auto parameters = nb::list();
        for (const auto &parameter : metric.parameters) {
            auto entry = nb::dict();
            set_python_dict_item(entry, "name", parameter.name);
            set_python_dict_item(entry, "value", parameter.value);
            parameters.append(std::move(entry));
        }
        set_python_dict_item(output, "parameters", std::move(parameters));

        auto diagnostics = nb::list();
        for (const auto &diagnostic : metric.diagnostics) {
            auto entry = nb::dict();
            set_python_dict_item(entry, "code", diagnostic.code);
            set_python_dict_item(entry, "message", diagnostic.message);
            diagnostics.append(std::move(entry));
        }
        set_python_dict_item(output, "diagnostics", std::move(diagnostics));
        return output;
    }

    /** @brief Converts the built-in drawdown payload without losing timestamps. */
    nb::object metric_value_object(const orvyquant::DrawdownSummary &value) {
        auto output = nb::dict();
        set_python_dict_item(output, "maximum_amount", nb::cast(value.maximum_amount));
        set_python_dict_item(output, "maximum_percent",
                             value.maximum_percent ? nb::cast(*value.maximum_percent)
                                                   : nb::none());
        set_python_dict_item(output, "peak_at_ns",
                             value.peak_at.time_since_epoch().count());
        set_python_dict_item(output, "trough_at_ns",
                             value.trough_at.time_since_epoch().count());
        set_python_dict_item(output, "recovered_at_ns",
                             value.recovered_at
                                     ? nb::cast(value.recovered_at->time_since_epoch().count())
                                     : nb::none());
        set_python_dict_item(output, "duration_ns", value.duration.count());
        set_python_dict_item(output, "longest_duration_ns", value.longest_duration.count());
        set_python_dict_item(output, "has_drawdown", value.has_drawdown);
        return std::move(output);
    }

    /** @brief Converts a currency cash-change series into explicit-money dictionaries. */
    nb::object metric_value_object(const std::vector<orvyquant::RunCashChange> &values) {
        auto output = nb::list();
        for (const auto &value : values) {
            auto entry = nb::dict();
            set_python_dict_item(entry, "currency_id",
                                 static_cast<std::uint32_t>(value.currency_id));
            set_python_dict_item(entry, "opening", nb::cast(value.opening));
            set_python_dict_item(entry, "ending", nb::cast(value.ending));
            set_python_dict_item(entry, "change", nb::cast(value.change));
            output.append(std::move(entry));
        }
        return std::move(output);
    }

    /** @brief Converts source-currency P&L contributions into explicit-money dictionaries. */
    nb::object metric_value_object(const std::vector<orvyquant::RunCurrencyPnl> &values) {
        auto output = nb::list();
        for (const auto &value : values) {
            auto entry = nb::dict();
            set_python_dict_item(entry, "source_currency_id",
                                 static_cast<std::uint32_t>(value.source_currency));
            set_python_dict_item(entry, "reporting_change", nb::cast(value.reporting_change));
            output.append(std::move(entry));
        }
        return std::move(output);
    }

    /** @brief Converts net fees grouped by their source currency. */
    nb::object metric_value_object(const std::vector<orvyquant::RunFeeByCurrency> &values) {
        auto output = nb::list();
        for (const auto &value : values) {
            auto entry = nb::dict();
            set_python_dict_item(entry, "currency_id",
                                 static_cast<std::uint32_t>(value.currency_id));
            set_python_dict_item(entry, "net_amount", nb::cast(value.net_amount));
            output.append(std::move(entry));
        }
        return std::move(output);
    }

    /** @brief Converts the committed-activity count bundle to a Python dictionary. */
    nb::object metric_value_object(const orvyquant::RunActivitySummary &value) {
        auto output = nb::dict();
        set_python_dict_item(output, "accepted_orders", value.accepted_orders);
        set_python_dict_item(output, "executions", value.executions);
        set_python_dict_item(output, "position_changes", value.position_changes);
        set_python_dict_item(output, "execution_fee_postings", value.execution_fee_postings);
        set_python_dict_item(output, "lifecycle_fee_postings", value.lifecycle_fee_postings);
        set_python_dict_item(output, "lifecycle_events", value.lifecycle_events);
        set_python_dict_item(output, "cash_transfers", value.cash_transfers);
        return std::move(output);
    }

    /** @brief Converts run and capture completeness flags to a Python dictionary. */
    nb::object metric_value_object(const orvyquant::RunCompletenessSummary &value) {
        auto output = nb::dict();
        set_python_dict_item(output, "completion",
                             value.completion == orvyquant::SimulationCompletion::Completed
                                     ? "completed"
                                     : "aborted");
        set_python_dict_item(output, "capture",
                             value.capture == orvyquant::RunCaptureStatus::Complete
                                     ? "complete"
                                     : "incomplete");
        set_python_dict_item(output, "accounting_capture",
                             value.accounting ==
                                             orvyquant::RunAccountingCaptureStatus::Complete
                                     ? "complete"
                             : value.accounting ==
                                             orvyquant::RunAccountingCaptureStatus::Incomplete
                                     ? "incomplete"
                                     : "not_provided");
        set_python_dict_item(output, "observations", value.observations);
        set_python_dict_item(output, "incomplete_observations",
                             value.incomplete_observations);
        set_python_dict_item(output, "diagnostics", value.diagnostics);
        set_python_dict_item(output, "opening_observation_present",
                             value.opening_observation_present);
        set_python_dict_item(output, "opening_observation_complete",
                             value.opening_observation_complete);
        return std::move(output);
    }

    template <typename Value>
    nb::object metric_value_object(const Value &value) {
        if constexpr (std::same_as<Value, double>) {
            return nb::float_(value);
        } else {
            return nb::cast(value);
        }
    }

    /** @brief Converts a typed metric result while retaining status and diagnostics. */
    template <typename Value>
    nb::dict metric_result_object(const orvyquant::MetricResult<Value> &metric) {
        auto output = nb::dict();
        set_python_dict_item(output, "name", metric.identity.name);
        set_python_dict_item(output, "version", metric.identity.version);
        set_python_dict_item(output, "status",
                             std::string{metric_status_name(metric.status)});
        set_python_dict_item(output, "value",
                             metric.value ? metric_value_object(*metric.value) : nb::none());
        auto diagnostics = nb::list();
        for (const auto &diagnostic : metric.diagnostics) {
            auto entry = nb::dict();
            set_python_dict_item(entry, "code", diagnostic.code);
            set_python_dict_item(entry, "message", diagnostic.message);
            diagnostics.append(std::move(entry));
        }
        set_python_dict_item(output, "diagnostics", std::move(diagnostics));
        return output;
    }

    /** @brief Carries native trade-analysis output or its stage-level failure. */
    struct PythonTradeAnalysisOutcome {
        bool succeeded{};
        std::string stage;
        std::string error_kind;
        std::optional<orvyquant::TradeOutcomeAnalysis> result;
    };

    /** @brief Owns the canonical C++ result and exposes reports and built-in metrics. */
    class PythonRunResult {
    public:
        PythonRunResult(orvyquant::RunResult<> result, std::string replay_error)
            : result_{std::move(result)}, replay_error_{std::move(replay_error)} {}
        PythonRunResult(const PythonRunResult &) = delete;
        PythonRunResult &operator=(const PythonRunResult &) = delete;
        PythonRunResult(PythonRunResult &&) noexcept = default;
        PythonRunResult &operator=(PythonRunResult &&) noexcept = default;
        ~PythonRunResult() = default;

        [[nodiscard]] const orvyquant::RunMetadata &metadata() const noexcept {
            return result_.metadata;
        }

        [[nodiscard]] const orvyquant::RunResult<> &native_result() const noexcept {
            return result_;
        }

        [[nodiscard]] std::string completion() const {
            return result_.completion == orvyquant::SimulationCompletion::Completed
                           ? "completed"
                           : "aborted";
        }

        [[nodiscard]] const std::string &replay_error() const noexcept {
            return replay_error_;
        }

        [[nodiscard]] std::size_t observation_count() const noexcept {
            return result_.observations.size();
        }

        [[nodiscard]] const std::vector<orvyquant::EquityObservation> &observations() const noexcept {
            return result_.observations;
        }

        [[nodiscard]] const std::optional<orvyquant::EquityObservation> &initial_equity() const noexcept {
            return result_.initial_equity;
        }

        [[nodiscard]] std::string capture_status() const {
            return result_.capture_status == orvyquant::RunCaptureStatus::Complete
                           ? "complete"
                           : "incomplete";
        }

        [[nodiscard]] std::string accounting_capture_status() const {
            switch (result_.accounting_capture) {
            case orvyquant::RunAccountingCaptureStatus::NotProvided:
                return "not_provided";
            case orvyquant::RunAccountingCaptureStatus::Complete:
                return "complete";
            case orvyquant::RunAccountingCaptureStatus::Incomplete:
                return "incomplete";
            }
            return "unknown";
        }

        /** @brief Evaluates Python metrics independently with the native completeness rules. */
        [[nodiscard]] nb::list evaluate_custom_metrics(const nb::iterable &metrics) {
            const orvyquant::RunResultView<> view{result_};
            const auto run_view = nb::cast(this, nb::rv_policy::reference);
            auto output = nb::list();
            for (const nb::handle item : metrics) {
                auto selected = nb::borrow<nb::object>(item);
                auto definition = orvyquant::MetricDefinition{
                        .identity = {.name = "custom.metric", .version = "unknown"},
                        .unit = {.kind = orvyquant::MetricUnitKind::Custom,
                                 .currency = std::nullopt,
                                 .label = "unknown"},
                        .scope = {.kind = orvyquant::MetricScopeKind::Custom,
                                  .instrument_id = std::nullopt,
                                  .currency_id = std::nullopt,
                                  .label = "unknown"},
                };
                bool has_definition = false;
                auto append_failure = [&](const orvyquant::MetricStatus status,
                                          const std::string_view code,
                                          const std::string_view message) {
                    output.append(custom_metric_result_object(
                            failed_custom_metric(definition, status, code, message)));
                };
                try {
                    if (!nb::hasattr(selected, "definition") ||
                        PyCallable_Check(selected.attr("definition").ptr()) == 0 ||
                        !nb::hasattr(selected, "evaluate") ||
                        PyCallable_Check(selected.attr("evaluate").ptr()) == 0) {
                        append_failure(orvyquant::MetricStatus::Failed, "metric-contract",
                                       "Metric must provide callable definition() and evaluate().");
                        continue;
                    }
                    definition = parse_metric_definition(selected.attr("definition")());
                    has_definition = true;
                    if (!definition.is_valid()) {
                        append_failure(orvyquant::MetricStatus::Failed,
                                       "invalid-metric-definition",
                                       "Metric definition has invalid identity, units, scope, or parameters.");
                        continue;
                    }

                    const auto &required = definition.requirements;
                    if (!required.accepts_aborted_prefix &&
                        view.completion() != orvyquant::SimulationCompletion::Completed) {
                        append_failure(orvyquant::MetricStatus::InsufficientInput,
                                       "run-aborted",
                                       "Metric does not accept an aborted run prefix.");
                        continue;
                    }
                    if (view.observations().size() < required.minimum_observations) {
                        append_failure(orvyquant::MetricStatus::InsufficientInput,
                                       "observation-count",
                                       "Run does not contain the minimum observations required.");
                        continue;
                    }
                    if (required.requires_complete_capture &&
                        view.capture_status() != orvyquant::RunCaptureStatus::Complete) {
                        append_failure(orvyquant::MetricStatus::Incomplete,
                                       "capture-incomplete",
                                       "Run observation capture is incomplete.");
                        continue;
                    }
                    if (required.requires_accounting_capture &&
                        view.accounting_capture() !=
                                orvyquant::RunAccountingCaptureStatus::Complete) {
                        const auto status =
                                view.accounting_capture() ==
                                                orvyquant::RunAccountingCaptureStatus::Incomplete
                                        ? orvyquant::MetricStatus::Incomplete
                                        : orvyquant::MetricStatus::InsufficientInput;
                        append_failure(status, "accounting-capture",
                                       "Complete accounting capture is required.");
                        continue;
                    }
                    if (required.requires_no_external_cash_flows &&
                        !view.committed_facts().cash_transfers.empty()) {
                        append_failure(orvyquant::MetricStatus::NotApplicable,
                                       "external-cash-flow",
                                       "Metric requires a run without external cash flows.");
                        continue;
                    }
                    if (!required.accepts_observation_gaps &&
                        std::ranges::any_of(view.observations(), [](const auto &sample) {
                            return sample.status !=
                                   orvyquant::EquityObservationStatus::Complete;
                        })) {
                        append_failure(orvyquant::MetricStatus::Incomplete,
                                       "incomplete-observation",
                                       "Metric does not define gap handling for incomplete observations.");
                        continue;
                    }

                    auto evaluated = parse_custom_metric_result(
                            selected.attr("evaluate")(run_view), definition);
                    evaluated.identity = definition.identity;
                    evaluated.unit = definition.unit;
                    evaluated.scope = definition.scope;
                    evaluated.parameters = definition.parameters;
                    if (evaluated.status == orvyquant::MetricStatus::Valid &&
                        !evaluated.value) {
                        append_failure(orvyquant::MetricStatus::Failed,
                                       "missing-valid-value",
                                       "A valid metric result must contain a value.");
                        continue;
                    }
                    output.append(custom_metric_result_object(evaluated));
                } catch (...) {
                    append_failure(orvyquant::MetricStatus::Failed,
                                   has_definition ? "metric-exception"
                                                  : "metric-definition-exception",
                                   has_definition ? "Metric evaluation raised an exception."
                                                  : "Metric definition could not be read.");
                }
            }
            return output;
        }

        [[nodiscard]] nb::object failure() const {
            if (!result_.failure) {
                return nb::none();
            }
            auto output = nb::dict();
            set_python_dict_item(output, "event_index", result_.failure->event_index);
            set_python_dict_item(output, "effective_at", nb::cast(result_.failure->effective_at));
            set_python_dict_item(output, "callback", result_.failure->callback);
            set_python_dict_item(output, "diagnostic", result_.failure->diagnostic);
            return std::move(output);
        }

        [[nodiscard]] std::string json() const {
            const orvyquant::RunResultView<> view{result_};
            return orvyquant::run_result_json(view);
        }

        /** @brief Adds JSON-compatible custom metric results to the Python report. */
        [[nodiscard]] std::string json_with_custom_metrics(
                const nb::object &custom_metrics) const {
            auto json_module = nb::module_::import_("json");
            auto report = nb::cast<nb::dict>(json_module.attr("loads")(json()));
            set_python_dict_item(report, "python_custom_metrics", custom_metrics);
            const auto separators = nb::make_tuple(",", ":");
            return nb::cast<std::string>(json_module.attr("dumps")(
                    report, nb::arg("separators") = separators,
                    nb::arg("allow_nan") = false));
        }

        [[nodiscard]] std::string terminal_summary() const {
            const orvyquant::RunResultView<> view{result_};
            return orvyquant::run_result_terminal_summary(view);
        }

        [[nodiscard]] nb::dict calculate_metrics(
                const std::vector<double> &risk_free_returns,
                const std::vector<double> &target_returns) const {
            const orvyquant::RunResultView<> view{result_};
            const orvyquant::PeriodicMetricInputs inputs{
                    .risk_free_returns = risk_free_returns,
                    .target_returns = target_returns};
            const auto metrics = orvyquant::calculate_run_metrics(view, inputs);
            auto output = nb::dict();
            set_python_dict_item(output, "starting_equity",
                                 metric_result_object(metrics.starting_equity));
            set_python_dict_item(output, "ending_equity",
                                 metric_result_object(metrics.ending_equity));
            set_python_dict_item(output, "equity_change",
                                 metric_result_object(metrics.equity_change));
            set_python_dict_item(output, "net_pnl", metric_result_object(metrics.net_pnl));
            set_python_dict_item(output, "cumulative_return",
                                 metric_result_object(metrics.cumulative_return));
            set_python_dict_item(output, "drawdown", metric_result_object(metrics.drawdown));
            set_python_dict_item(output, "periodic_volatility",
                                 metric_result_object(metrics.periodic_volatility));
            set_python_dict_item(output, "periodic_sharpe",
                                 metric_result_object(metrics.periodic_sharpe));
            set_python_dict_item(output, "periodic_sortino",
                                 metric_result_object(metrics.periodic_sortino));
            set_python_dict_item(output, "cash_by_currency",
                                 metric_result_object(metrics.cash_by_currency));
            set_python_dict_item(output, "pnl_by_source_currency",
                                 metric_result_object(metrics.pnl_by_source_currency));
            set_python_dict_item(output, "fees_by_currency",
                                 metric_result_object(metrics.fees_by_currency));
            set_python_dict_item(output, "activity", metric_result_object(metrics.activity));
            set_python_dict_item(output, "completeness",
                                 metric_result_object(metrics.completeness));
            return output;
        }

        /** @brief Builds native time-weighted returns from captured equity evidence. */
        [[nodiscard]] nb::dict calculate_return_series(
                const std::vector<orvyquant::PortfolioFlowBoundary> &flow_boundaries) const {
            const orvyquant::RunResultView<> view{result_};
            const auto calculated =
                    orvyquant::TimeWeightedPortfolioReturnPolicy::calculate(
                            view, std::span<const orvyquant::PortfolioFlowBoundary>{flow_boundaries});
            auto output = nb::dict();
            set_python_dict_item(output, "succeeded", calculated.has_value());
            if (!calculated) {
                auto error = std::string{"unknown"};
                switch (calculated.error()) {
                case orvyquant::PortfolioReturnError::InvalidRunMetadata:
                    error = "invalid_run_metadata";
                    break;
                case orvyquant::PortfolioReturnError::InvalidFlowBoundary:
                    error = "invalid_flow_boundary";
                    break;
                case orvyquant::PortfolioReturnError::OutOfOrderObservations:
                    error = "out_of_order_observations";
                    break;
                case orvyquant::PortfolioReturnError::ArithmeticOutOfRange:
                    error = "arithmetic_out_of_range";
                    break;
                }
                set_python_dict_item(output, "error_kind", error);
                set_python_dict_item(output, "series", nb::none());
                return output;
            }
            set_python_dict_item(output, "error_kind", "");
            set_python_dict_item(output, "series", nb::cast(calculated.value()));
            return output;
        }

        /** @brief Runs native trade accounting with optional Python policy adapters. */
        [[nodiscard]] PythonTradeAnalysisOutcome analyze_trade_outcomes(
                nb::object realization_model, nb::object grouping_model,
                nb::object cost_allocation_model) const {
            if (realization_model.is_none()) {
                throw nb::type_error("realization_model is required for trade analysis");
            }
            const auto view = orvyquant::RunResultView<>{result_};
            auto self = nb::cast(this, nb::rv_policy::reference);
            policy_detail::TradeRealizationModelAdapter realization{
                    std::move(realization_model), std::move(self)};
            if (grouping_model.is_none()) {
                const orvyquant::PositionCycleTradeGroupingPolicy grouping{};
                if (cost_allocation_model.is_none()) {
                    const orvyquant::ExecutionQuantityTradeCostPolicy cost{
                            orvyquant::RoundingMode::HalfEven,
                            orvyquant::TradeCostRemainderDestination::ClosingCycle};
                    return analyze_with(view, realization, grouping, cost);
                }
                policy_detail::TradeCostAllocationModelAdapter cost{
                        std::move(cost_allocation_model), nb::cast(this, nb::rv_policy::reference)};
                return analyze_with(view, realization, grouping, cost);
            }
            policy_detail::TradeGroupingModelAdapter grouping{
                    std::move(grouping_model), nb::cast(this, nb::rv_policy::reference)};
            if (cost_allocation_model.is_none()) {
                const orvyquant::ExecutionQuantityTradeCostPolicy cost{
                        orvyquant::RoundingMode::HalfEven,
                        orvyquant::TradeCostRemainderDestination::ClosingCycle};
                return analyze_with(view, realization, grouping, cost);
            }
            policy_detail::TradeCostAllocationModelAdapter cost{
                    std::move(cost_allocation_model), nb::cast(this, nb::rv_policy::reference)};
            return analyze_with(view, realization, grouping, cost);
        }

    private:
        template <typename Realization, typename Grouping, typename Cost>
        [[nodiscard]] PythonTradeAnalysisOutcome analyze_with(
                const orvyquant::RunResultView<> &view, const Realization &realization,
                const Grouping &grouping, const Cost &cost) const {
            const auto statistics =
                    orvyquant::DefaultTradeStatisticsPolicy{orvyquant::RoundingMode::HalfEven};
            auto result = orvyquant::analyze_trade_outcomes(
                    view, realization, grouping, cost, statistics);
            if (result) {
                return PythonTradeAnalysisOutcome{
                        .succeeded = true,
                        .stage = {},
                        .error_kind = {},
                        .result = std::move(result).value()};
            }
            const auto stage = std::visit(
                    []<typename Error>(const Error &) -> std::string {
                        if constexpr (std::same_as<Error, orvyquant::TradeRealizationError>) {
                            return "realization";
                        } else if constexpr (std::same_as<Error, orvyquant::TradeGroupingError>) {
                            return "grouping";
                        } else if constexpr (std::same_as<Error,
                                                          orvyquant::TradeCostAllocationError>) {
                            return "cost_allocation";
                        } else if constexpr (std::same_as<Error,
                                                          orvyquant::TradeNetOutcomeError>) {
                            return "net_outcome";
                        } else {
                            return "statistics";
                        }
                    },
                    result.error().detail);
            return PythonTradeAnalysisOutcome{
                    .succeeded = false,
                    .stage = stage,
                    .error_kind = "policy_rejected_or_returned_invalid_data",
                    .result = std::nullopt};
        }

        orvyquant::RunResult<> result_;
        std::string replay_error_;
    };

    /** @brief Owns comparable run attempts used by DSR and CSCV-PBO calculations. */
    class PythonExperimentSelection {
    public:
        PythonExperimentSelection(std::string name, std::string version,
                                  const PythonRunResult &baseline,
                                  const std::vector<std::uint32_t> &instrument_ids) {
            instrument_universe_.reserve(instrument_ids.size());
            for (const auto id : instrument_ids) {
                instrument_universe_.push_back(orvyquant::InstrumentId{id});
            }
            auto common = orvyquant::make_experiment_comparability_key(
                    baseline.metadata(), instrument_universe_);
            if (!common) {
                throw nb::value_error("baseline run metadata or instrument universe is invalid");
            }
            experiment_ = orvyquant::ExperimentResult{
                    .identity = {.name = std::move(name), .version = std::move(version)},
                    .comparability = std::move(common).value(),
                    .search_history_complete = false,
                    .attempts = {}};
            if (!experiment_.identity.is_valid()) {
                throw nb::value_error("experiment name and version must not be empty");
            }
        }

        /** @brief Adds a run with native or caller-supplied validated returns. */
        [[nodiscard]] nb::dict add_trial(const std::string &trial_id,
                                         const std::string &configuration_digest,
                                         const PythonRunResult &run,
                                         const nb::object &provided_returns) {
            if (trial_id.empty() || configuration_digest.empty() || contains_trial(trial_id)) {
                return trial_receipt(false, false, "invalid_or_duplicate_trial_identity");
            }
            auto returns = std::optional<orvyquant::PortfolioReturnSeries>{};
            if (provided_returns.is_none()) {
                const auto view = orvyquant::RunResultView<>{run.native_result()};
                const auto calculated =
                        orvyquant::TimeWeightedPortfolioReturnPolicy::calculate(
                                view, std::span<const orvyquant::PortfolioFlowBoundary>{});
                if (!calculated) {
                    return trial_receipt(false, false, "return_calculation_failed");
                }
                returns = calculated.value();
            } else {
                try {
                    returns = nb::cast<orvyquant::PortfolioReturnSeries>(provided_returns);
                } catch (...) {
                    PyErr_Clear();
                    return trial_receipt(false, false, "invalid_return_series_type");
                }
            }
            if (returns->status != orvyquant::MetricStatus::Valid) {
                if (!returns->is_consistent() ||
                    returns->source_run_id != run.metadata().run_id ||
                    returns->reporting_currency != experiment_.comparability.reporting_currency ||
                    !orvyquant::experiment_detail::same_descriptor(
                            returns->observation_schedule,
                            experiment_.comparability.observation_schedule)) {
                    return trial_receipt(false, false, "invalid_incomplete_trial");
                }
                const auto observed_key = orvyquant::make_experiment_comparability_key(
                        run.metadata(), instrument_universe_);
                if (!observed_key ||
                    !orvyquant::experiment_detail::same_key(
                            observed_key.value(), experiment_.comparability)) {
                    return trial_receipt(false, false, "incompatible_run");
                }
                auto reason = std::string{"return series is incomplete or not selectable"};
                if (!returns->diagnostics.empty()) {
                    reason = returns->diagnostics.front().message;
                }
                auto trial = orvyquant::ExperimentTrial{
                        .trial_id = trial_id,
                        .run_id = run.metadata().run_id,
                        .configuration_digest = configuration_digest,
                        .status = orvyquant::ExperimentTrialStatus::Incomplete,
                        .reason = std::move(reason),
                        .comparability = experiment_.comparability,
                        .returns = std::move(returns)};
                if (!trial.is_consistent()) {
                    return trial_receipt(false, false, "invalid_incomplete_trial");
                }
                experiment_.attempts.push_back(std::move(trial));
                return trial_receipt(true, false, "");
            }
            auto trial = orvyquant::make_eligible_experiment_trial(
                    trial_id, configuration_digest, run.metadata(), instrument_universe_,
                    std::move(*returns), experiment_.comparability);
            if (!trial) {
                return trial_receipt(false, false, experiment_trial_error(trial.error()));
            }
            experiment_.attempts.push_back(std::move(trial).value());
            return trial_receipt(true, true, "");
        }

        /** @brief Records a failed or deliberately excluded search attempt. */
        [[nodiscard]] nb::dict record_ineligible(const std::string &trial_id,
                                                 const std::string &configuration_digest,
                                                 const orvyquant::ExperimentTrialStatus status,
                                                 std::string reason) {
            if (trial_id.empty() || configuration_digest.empty() || contains_trial(trial_id) ||
                status == orvyquant::ExperimentTrialStatus::Eligible || reason.empty()) {
                return trial_receipt(false, false, "invalid_ineligible_trial");
            }
            auto trial = orvyquant::ExperimentTrial{
                    .trial_id = trial_id,
                    .run_id = {},
                    .configuration_digest = configuration_digest,
                    .status = status,
                    .reason = std::move(reason),
                    .comparability = experiment_.comparability,
                    .returns = std::nullopt};
            if (!trial.is_consistent()) {
                return trial_receipt(false, false, "invalid_ineligible_trial");
            }
            experiment_.attempts.push_back(std::move(trial));
            return trial_receipt(true, false, "");
        }

        void mark_search_history_complete(const bool complete) noexcept {
            experiment_.search_history_complete = complete;
        }

        [[nodiscard]] bool is_consistent() const { return experiment_.is_consistent(); }

        [[nodiscard]] std::size_t attempt_count() const noexcept {
            return experiment_.attempts.size();
        }

        [[nodiscard]] nb::list trial_ids() const {
            auto output = nb::list();
            for (const auto &attempt : experiment_.attempts) {
                output.append(attempt.trial_id);
            }
            return output;
        }

        [[nodiscard]] nb::dict calculate_deflated_sharpe(
                const std::string &selected_trial_id, const double risk_free_return,
                const nb::int_ &minimum_observations,
                const double effective_independent_trials,
                const std::string &trial_count_method) const {
            const auto minimum = checked_python_unsigned_integer(minimum_observations);
            if (minimum > std::numeric_limits<std::size_t>::max()) {
                throw nb::value_error("minimum_observations is outside the platform range");
            }
            const auto config = orvyquant::DeflatedSharpeConfig{
                    .per_period_risk_free_return = risk_free_return,
                    .minimum_observations = static_cast<std::size_t>(minimum),
                    .effective_independent_trials = effective_independent_trials,
                    .trial_count_method = trial_count_method};
            const auto result =
                    orvyquant::DeflatedSharpePolicy{config}.calculate(experiment_, selected_trial_id);
            auto output = nb::dict();
            set_python_dict_item(output, "succeeded", result.has_value());
            if (!result) {
                set_python_dict_item(output, "error_kind",
                                     std::string{deflated_sharpe_error(result.error())});
                set_python_dict_item(output, "probability", nb::none());
                set_python_dict_item(output, "expected_maximum_sharpe", nb::none());
                return output;
            }
            set_python_dict_item(output, "error_kind", "");
            set_python_dict_item(output, "probability", metric_result_object(result.value().probability));
            set_python_dict_item(output, "expected_maximum_sharpe",
                                 metric_result_object(result.value().expected_maximum_sharpe));
            return output;
        }

        [[nodiscard]] nb::dict calculate_pbo(
                const nb::int_ &contiguous_blocks,
                const orvyquant::CscvSelectionMetric selection_metric,
                const orvyquant::CscvRankTieRule rank_tie_rule,
                const nb::int_ &maximum_partitions) const {
            const auto blocks = checked_python_unsigned_integer(contiguous_blocks);
            const auto maximum = checked_python_unsigned_integer(maximum_partitions);
            if (blocks > std::numeric_limits<std::uint16_t>::max() ||
                maximum > std::numeric_limits<std::size_t>::max()) {
                throw nb::value_error("CSCV configuration is outside the supported integer range");
            }
            const auto config = orvyquant::CscvPboConfig{
                    .contiguous_blocks = static_cast<std::uint16_t>(blocks),
                    .selection_metric = selection_metric,
                    .rank_tie_rule = rank_tie_rule,
                    .maximum_partitions = static_cast<std::size_t>(maximum)};
            const auto result = orvyquant::CscvPboPolicy{config}.calculate(experiment_);
            auto output = nb::dict();
            set_python_dict_item(output, "succeeded", result.has_value());
            if (!result) {
                set_python_dict_item(output, "error_kind", std::string{pbo_error(result.error())});
                return output;
            }
            const auto &report = result.value();
            set_python_dict_item(output, "error_kind", "");
            set_python_dict_item(output, "probability", metric_result_object(report.probability));
            set_python_dict_item(output, "rank_logits", report.rank_logits);
            set_python_dict_item(output, "selected_trial_ids", report.selected_trial_ids);
            set_python_dict_item(output, "trial_count", report.trial_count);
            set_python_dict_item(output, "partition_count", report.partition_count);
            return output;
        }

    private:
        [[nodiscard]] bool contains_trial(const std::string_view trial_id) const noexcept {
            return std::ranges::any_of(experiment_.attempts, [trial_id](const auto &attempt) {
                return attempt.trial_id == trial_id;
            });
        }

        [[nodiscard]] static nb::dict trial_receipt(const bool recorded, const bool eligible,
                                                    const std::string_view error_kind) {
            auto output = nb::dict();
            set_python_dict_item(output, "recorded", recorded);
            set_python_dict_item(output, "eligible", eligible);
            set_python_dict_item(output, "error_kind", std::string{error_kind});
            return output;
        }

        [[nodiscard]] static std::string_view experiment_trial_error(
                const orvyquant::ExperimentTrialError error) noexcept {
            switch (error) {
            case orvyquant::ExperimentTrialError::InvalidRunMetadata:
                return "invalid_run_metadata";
            case orvyquant::ExperimentTrialError::InvalidInstrumentUniverse:
                return "invalid_instrument_universe";
            case orvyquant::ExperimentTrialError::InvalidReturnSeries:
                return "invalid_return_series";
            case orvyquant::ExperimentTrialError::IncompatibleRun:
                return "incompatible_run";
            case orvyquant::ExperimentTrialError::InvalidTrialIdentity:
                return "invalid_trial_identity";
            }
            return "unknown";
        }

        [[nodiscard]] static std::string_view deflated_sharpe_error(
                const orvyquant::DeflatedSharpeError error) noexcept {
            switch (error) {
            case orvyquant::DeflatedSharpeError::InvalidConfiguration:
                return "invalid_configuration";
            case orvyquant::DeflatedSharpeError::InvalidExperiment:
                return "invalid_experiment";
            case orvyquant::DeflatedSharpeError::TrialNotEligible:
                return "trial_not_eligible";
            case orvyquant::DeflatedSharpeError::ArithmeticOutOfRange:
                return "arithmetic_out_of_range";
            }
            return "unknown";
        }

        [[nodiscard]] static std::string_view pbo_error(
                const orvyquant::CscvPboError error) noexcept {
            switch (error) {
            case orvyquant::CscvPboError::InvalidConfiguration:
                return "invalid_configuration";
            case orvyquant::CscvPboError::InvalidExperiment:
                return "invalid_experiment";
            case orvyquant::CscvPboError::InsufficientTrials:
                return "insufficient_trials";
            case orvyquant::CscvPboError::InsufficientPeriods:
                return "insufficient_periods";
            case orvyquant::CscvPboError::PartitionLimitExceeded:
                return "partition_limit_exceeded";
            case orvyquant::CscvPboError::UndefinedSelectionMetric:
                return "undefined_selection_metric";
            case orvyquant::CscvPboError::ArithmeticOutOfRange:
                return "arithmetic_out_of_range";
            }
            return "unknown";
        }

        std::vector<orvyquant::InstrumentId> instrument_universe_;
        orvyquant::ExperimentResult experiment_;
    };

    /** @brief Separates capture setup failure from a completed or aborted run result. */
    struct PythonRunCaptureOutcome {
        bool captured{};
        std::string error_kind;
        std::optional<PythonRunResult> result;
    };

    /** @brief Reports the atomic outcome of one manually posted fill and basis update. */
    struct PythonCostBasisOutcome {
        bool succeeded{};
        std::string error_kind;
    };

    /**
     * @brief Python-owned ledger whose committed state survives replay errors.
     * @note Access and mutation remain on the creating Python thread, matching
     *       the native ledger's single-owner contract.
     */
    class PythonPortfolioLedger {
    public:
        PythonPortfolioLedger() = default;
        ~PythonPortfolioLedger() = default;
        PythonPortfolioLedger(const PythonPortfolioLedger &) = delete;
        PythonPortfolioLedger &operator=(const PythonPortfolioLedger &) = delete;
        PythonPortfolioLedger(PythonPortfolioLedger &&) = delete;
        PythonPortfolioLedger &operator=(PythonPortfolioLedger &&) = delete;

        [[nodiscard]] bool open_cash_balance(const orvyquant::Money opening) {
            return ledger_.open_cash_balance(opening);
        }

        /** @brief Atomically posts a fill and publishes the Python model's staged state. */
        [[nodiscard]] PythonCostBasisOutcome apply_trade_with_cost_basis(
                policy_detail::TransactionalCostBasisModelAdapter &model,
                const orvyquant::CostBasisInput &input,
                const orvyquant::CashPosting &posting,
                const std::vector<orvyquant::FeePosting> &fees) {
            const auto result = orvyquant::apply_trade_with_cost_basis(
                    ledger_, model, input, posting,
                    std::span<const orvyquant::FeePosting>{fees});
            if (result) {
                return PythonCostBasisOutcome{.succeeded = true, .error_kind = {}};
            }
            const auto kind = std::holds_alternative<orvyquant::CostBasisError>(result.error())
                                      ? "cost_basis_rejected"
                                      : "ledger_rejected";
            return PythonCostBasisOutcome{.succeeded = false, .error_kind = kind};
        }

        /** @brief Adds scale-only terms used by validation and result serialization.
         * @param instrument_id Caller-mapped stable instrument ID.
         * @param pricing_currency_id Currency used by normalized instrument prices.
         * @param price_decimal_places Decimal scale used by normalized prices.
         * @param quantity_unit_id Caller-mapped meaning of one normalized unit.
         * @param quantity_decimal_places Decimal scale used by normalized quantities.
         * @param effective_at First time these terms apply.
         * @param known_at First time these terms are available to replay.
         * @return False when another version already uses this instrument ID.
         * This records scale metadata with a custom family key; it does not
         * provide stock, futures, option, or FX lifecycle behavior.
         */
        [[nodiscard]] bool register_scale_metadata(
                const nb::int_ &instrument_id, const nb::int_ &pricing_currency_id,
                const nb::int_ &price_decimal_places, const nb::int_ &quantity_unit_id,
                const nb::int_ &quantity_decimal_places,
                const orvyquant::MarketTimestamp effective_at,
                const orvyquant::MarketTimestamp known_at) {
            const auto price_scale = make_price_scale(price_decimal_places);
            const auto quantity_scale = checked_python_unsigned_integer(quantity_decimal_places);
            if (quantity_scale > orvyquant::max_quantity_decimal_places) {
                throw nb::value_error("quantity_decimal_places must be between 0 and 18");
            }
            const orvyquant::InstrumentId instrument{
                    instrument_id_value(instrument_id)};
            const auto currency = currency_id_value(pricing_currency_id);
            const auto unit = checked_python_unsigned_integer(quantity_unit_id);
            if (unit > std::numeric_limits<std::uint32_t>::max()) {
                throw nb::value_error("quantity_unit_id must fit an unsigned 32-bit value");
            }
            const auto inserted = terms_.insert(orvyquant::InstrumentTermsRevision{
                    .terms = {.instrument_id = instrument,
                              .asset_class = orvyquant::AssetClass::Other,
                              .pricing_currency_id = currency,
                              .price_scale = price_scale,
                              .quantity_unit_id =
                                      orvyquant::QuantityUnitId{static_cast<std::uint32_t>(unit)},
                              .quantity_decimal_places =
                                      static_cast<std::uint8_t>(quantity_scale)},
                    .family_terms = orvyquant::CustomInstrumentTerms{
                            .family_key = "python.scale-only",
                            .normalized_metadata = ""},
                    .version = 1,
                    .known_at = known_at,
                    .effective_at = effective_at});
            return inserted.has_value();
        }

        /** @brief Registers normalized scales and opaque family-owned metadata. */
        [[nodiscard]] bool register_custom_terms(
                const nb::int_ &instrument_id, const nb::int_ &pricing_currency_id,
                const nb::int_ &price_decimal_places, const nb::int_ &quantity_unit_id,
                const nb::int_ &quantity_decimal_places, std::string family_key,
                std::string normalized_metadata,
                const orvyquant::MarketTimestamp effective_at,
                const orvyquant::MarketTimestamp known_at) {
            if (family_key.empty()) {
                throw nb::value_error("family_key must not be empty");
            }
            const auto price_scale = make_price_scale(price_decimal_places);
            const auto quantity_scale = checked_python_unsigned_integer(quantity_decimal_places);
            if (quantity_scale > orvyquant::max_quantity_decimal_places) {
                throw nb::value_error("quantity_decimal_places must be between 0 and 18");
            }
            const auto unit = checked_python_unsigned_integer(quantity_unit_id);
            if (unit > std::numeric_limits<std::uint32_t>::max()) {
                throw nb::value_error("quantity_unit_id must fit an unsigned 32-bit value");
            }
            const auto inserted = terms_.insert(orvyquant::InstrumentTermsRevision{
                    .terms = {.instrument_id = orvyquant::InstrumentId{
                                              instrument_id_value(instrument_id)},
                              .asset_class = orvyquant::AssetClass::Other,
                              .pricing_currency_id = currency_id_value(pricing_currency_id),
                              .price_scale = price_scale,
                              .quantity_unit_id = orvyquant::QuantityUnitId{
                                      static_cast<std::uint32_t>(unit)},
                              .quantity_decimal_places =
                                      static_cast<std::uint8_t>(quantity_scale)},
                    .family_terms = orvyquant::CustomInstrumentTerms{
                            .family_key = std::move(family_key),
                            .normalized_metadata = std::move(normalized_metadata)},
                    .version = 1,
                    .known_at = known_at,
                    .effective_at = effective_at});
            return inserted.has_value();
        }

        [[nodiscard]] std::optional<orvyquant::Money> cash(
                const nb::int_ &currency_id) const {
            return ledger_.cash(currency_id_value(currency_id));
        }

        [[nodiscard]] std::vector<orvyquant::Money> cash_balances() const {
            std::vector<orvyquant::Money> balances;
            if (!ledger_.visit_cash_balances(
                        [&balances](const orvyquant::CurrencyId &, const orvyquant::Money amount) {
                            balances.push_back(amount);
                        })) {
                raise_runtime_error("ledger access must occur on its owner thread");
            }
            return balances;
        }

        [[nodiscard]] std::vector<orvyquant::Position> positions() const {
            std::vector<orvyquant::Position> values;
            if (!ledger_.visit_positions(
                        [&values](const orvyquant::InstrumentId &, const orvyquant::Position &position) {
                            values.push_back(position);
                        })) {
                raise_runtime_error("ledger access must occur on its owner thread");
            }
            return values;
        }

        [[nodiscard]] std::vector<PythonPostedTrade> posted_trades() const {
            std::vector<PythonPostedTrade> values;
            if (!ledger_.visit_posted_trades(
                        [&values](const orvyquant::Fill &fill,
                                  const orvyquant::CashPosting &cash_posting,
                                  const std::span<const orvyquant::FeePosting> fees,
                                  const std::uint64_t sequence) {
                            values.push_back(PythonPostedTrade{
                                    .fill = fill,
                                    .cash_posting = cash_posting,
                                    .fees = std::vector<orvyquant::FeePosting>(fees.begin(),
                                                                               fees.end()),
                                    .accounting_sequence = sequence});
                        })) {
                raise_runtime_error("ledger access must occur on its owner thread");
            }
            return values;
        }

        [[nodiscard]] orvyquant::PortfolioLedger &native() noexcept { return ledger_; }

        [[nodiscard]] const orvyquant::InstrumentTermsCatalog &terms() const noexcept {
            return terms_;
        }

    private:
        orvyquant::PortfolioLedger ledger_;
        orvyquant::InstrumentTermsCatalog terms_;
    };

    /**
     * @brief Holds a borrowed C++ context only while its Python callback is active.
     * @note Every wrapper shares this token; invalidation makes retained Python
     *       references fail safely instead of reaching expired replay state.
     */
    struct PythonContextState {
        const orvyquant::ExecutionReplayContext *execution{};   ///< Current event context, if any.
        const orvyquant::StrategyLifecycleContext *lifecycle{}; ///< Current hook context, if any.
        bool active{true};                                      ///< Cleared as the Python callback exits.

        void invalidate() noexcept {
            active = false;
            execution = nullptr;
            lifecycle = nullptr;
        }
    };

    /** @brief Invalidates retained Python context wrappers after callback return. */
    class PythonContextScope {
    public:
        explicit PythonContextScope(std::shared_ptr<PythonContextState> state) noexcept
            : state_{std::move(state)} {}
        PythonContextScope(const PythonContextScope &) = delete;
        PythonContextScope &operator=(const PythonContextScope &) = delete;
        PythonContextScope(PythonContextScope &&) = delete;
        PythonContextScope &operator=(PythonContextScope &&) = delete;
        ~PythonContextScope() { state_->invalidate(); }

    private:
        std::shared_ptr<PythonContextState> state_;
    };

    /** @brief Python-owned handle that safely rejects use after its callback. */
    class PythonStrategyContext {
    public:
        explicit PythonStrategyContext(std::shared_ptr<PythonContextState> state) noexcept
            : state_{std::move(state)} {}

        /** @brief Returns simulated delivery time during an event callback. */
        [[nodiscard]] orvyquant::MarketTimestamp now() const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("now is available only during an event callback");
            }
            return state_->execution->now();
        }

        /** @brief Returns `event`, `starting`, or `finishing` for this callback. */
        [[nodiscard]] std::string phase() const {
            check_active();
            if (state_->lifecycle == nullptr) {
                return "event";
            }
            return state_->lifecycle->phase() == orvyquant::StrategyLifecyclePhase::Starting
                           ? "starting"
                           : "finishing";
        }

        /** @brief Copies dispatch metadata so Python never retains a borrowed C++ span. */
        [[nodiscard]] nb::dict metadata() const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("dispatch metadata is available only during event callbacks");
            }
            const auto &source = state_->execution->metadata();
            nb::dict result;
            nb::list feed_order;
            for (const auto feed : source.declared_feed_order) {
                feed_order.append(feed.value());
            }
            set_python_dict_item(result, "declared_feed_order", std::move(feed_order));
            if (source.source) {
                set_python_dict_item(
                        result, "source",
                        nb::make_tuple(source.source->feed.value(), source.source->row));
            } else {
                set_python_dict_item(result, "source", nb::none());
            }
            set_python_dict_item(result, "processing_sequence", source.processing_sequence);
            return result;
        }

        /** @brief Returns owned timing evidence, or `None` for historical events. */
        [[nodiscard]] nb::object report_delivery_timing() const {
            check_active();
            if (state_->execution == nullptr) {
                return nb::none();
            }
            const auto timing = state_->execution->report_delivery_timing();
            if (!timing) {
                return nb::none();
            }
            nb::dict result;
            set_python_dict_item(result, "kind", static_cast<std::uint8_t>(timing->kind));
            set_python_dict_item(result, "created_at", nb::cast(timing->created_at));
            set_python_dict_item(result, "modeled_visible_at",
                                 nb::cast(timing->modeled_visible_at));
            set_python_dict_item(result, "strategy_visible_at",
                                 nb::cast(timing->strategy_visible_at));
            set_python_dict_item(result, "queueing_delay_nanoseconds",
                                 timing->queueing_delay.value().count());
            set_python_dict_item(result, "profile_id",
                                 static_cast<std::uint32_t>(timing->profile_id));
            set_python_dict_item(result, "profile_version", timing->profile_version);
            set_python_dict_item(result, "stream_sequence", timing->stream_sequence);
            set_python_dict_item(result, "order_state_revision", timing->order_state_revision);
            set_python_dict_item(
                    result, "ordered_stream",
                    timing->ordered_stream ? nb::cast(timing->ordered_stream->value())
                                           : nb::none());
            set_python_dict_item(result, "route",
                                 timing->route ? nb::cast(timing->route->value()) : nb::none());
            return std::move(result);
        }

        /**
         * @brief Submits an order synchronously at the current event callback.
         * @param key Stable source and sequence identity reused for exact retries.
         * @param request Immutable order instructions to admit through the C++ run.
         * @return The typed C++ admission outcome, converted by the binding layer.
         * @throws nanobind::python_error Outside an event callback or after callback return,
         *         translated to Python `RuntimeError`.
         */
        [[nodiscard]] orvyquant::RiskSubmissionResult submit(
                const orvyquant::OrderSubmissionId key,
                const orvyquant::OrderRequest &request) const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("orders can be submitted only during event callbacks");
            }
            return state_->execution->submit(key, request);
        }

        /**
         * @brief Admits one executable child for a persistent target revision.
         * @param candidate Request, profile, and persistent target provenance.
         * @param run_profile Profile selected for this run.
         * @param child_submission_id Stable retry identity for this child order.
         * @return Accepted-order and target-link state, or a typed admission error.
         * @throws nanobind::python_error Outside an active event callback.
         */
        [[nodiscard]] orvyquant::Result<orvyquant::TargetOrderAdmissionReceipt,
                                        orvyquant::TargetOrderAdmissionError>
        submit_target_candidate(
                const orvyquant::TargetOrderCandidate &candidate,
                const orvyquant::ExecutionProfileId run_profile,
                const orvyquant::OrderSubmissionId child_submission_id) const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("target orders can be submitted only during event callbacks");
            }
            return state_->execution->submit_target_candidate(
                    candidate, run_profile, child_submission_id);
        }

        /** @brief Admits a direct-order batch at the current callback position.
         * @param intents Caller-ordered direct order instructions and identities.
         * @param equivalent_groups Producer-declared groups of equivalent source indices.
         * @param conflicts Producer-declared candidate index pairs; defaults reject conflicts.
         * @return Per-selected-candidate outcomes and arbitration diagnostics.
         * @throws nanobind::python_error Outside an active event callback.
         * Each selected order admission commits independently, matching the C++ contract.
         */
        [[nodiscard]] orvyquant::Result<orvyquant::IntentBatchReplayReceipt,
                                        orvyquant::IntentBatchReplayError>
        submit_intent_batch(
                const std::vector<orvyquant::DirectOrderIntent> &intents,
                const std::vector<std::vector<std::size_t>> &equivalent_groups,
                const std::vector<orvyquant::IntentConflictPair> &conflicts,
                const nb::object &arbitrator = nb::none()) const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("intent batches can be submitted only during event callbacks");
            }
            std::vector<orvyquant::IntentEquivalentCandidateGroup> groups;
            groups.reserve(equivalent_groups.size());
            for (const auto &indices : equivalent_groups) {
                groups.push_back(orvyquant::IntentEquivalentCandidateGroup{
                        .candidate_indices = std::span<const std::size_t>{indices}});
            }
            if (arbitrator.is_none()) {
                return state_->execution->submit_intent_batch(intents, groups, conflicts);
            }
            policy_detail::IntentArbitratorAdapter adapter{nb::borrow<nb::object>(arbitrator)};
            return state_->execution->submit_intent_batch(intents, groups, conflicts, adapter);
        }

        /** @brief Declares a shared-capacity OCO relationship for future members. */
        [[nodiscard]] orvyquant::Result<void, orvyquant::OrderGroupError>
        create_oco_group(const orvyquant::OcoGroupDefinition &definition) const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("order groups can be created only during event callbacks");
            }
            return state_->execution->create_oco_group(definition);
        }

        /** @brief Admits an order as one member of a declared OCO group. */
        [[nodiscard]] orvyquant::RiskSubmissionResult submit_oco_member(
                const orvyquant::OrderGroupId group_id,
                const orvyquant::OrderSubmissionId key,
                const orvyquant::OrderRequest &request) const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("OCO members can be submitted only during event callbacks");
            }
            return state_->execution->submit_oco_member(group_id, key, request);
        }

        /** @brief Links an accepted entry order to two contingent exit requests. */
        [[nodiscard]] orvyquant::Result<void, orvyquant::OrderBracketError>
        create_bracket(const orvyquant::BracketDefinition &definition) const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("brackets can be created only during event callbacks");
            }
            return state_->execution->create_bracket(definition);
        }

        /**
         * @brief Requests cancellation through the run's timing and reporting path.
         * @param key Stable cancellation identity reused for exact retries.
         * @param order_id Accepted order identity to cancel.
         * @return Cancellation result or a typed cancellation error.
         * @throws nanobind::python_error Outside an event callback or after callback return.
         */
        [[nodiscard]] orvyquant::Result<orvyquant::OrderCancelReceipt,
                                        orvyquant::OrderCancelError>
        cancel(const orvyquant::OrderCancelRequestId key,
               const orvyquant::OrderId order_id) const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("orders can be canceled only during event callbacks");
            }
            return state_->execution->cancel(key, order_id);
        }

        /**
         * @brief Sequentially cancels an order and submits its replacement request.
         * @param cancel_key Idempotency key for cancellation of the prior order.
         * @param submission_key Idempotency key for the replacement request.
         * @param old_order_id Accepted order identity being replaced.
         * @param request New request whose quantity is the desired order-chain total.
         * @return Replacement receipt or typed cancellation/admission error.
         * @note Cancellation commits before replacement admission.
         * @throws nanobind::python_error Outside an event callback or after callback return.
         */
        [[nodiscard]] orvyquant::Result<orvyquant::OrderReplaceReceipt,
                                        orvyquant::RiskAwareOrderReplaceError>
        replace(const orvyquant::OrderCancelRequestId cancel_key,
                const orvyquant::OrderSubmissionId submission_key,
                const orvyquant::OrderId old_order_id,
                const orvyquant::OrderRequest &request) const {
            check_active();
            if (state_->execution == nullptr) {
                raise_runtime_error("orders can be replaced only during event callbacks");
            }
            return state_->execution->replace(cancel_key, submission_key, old_order_id, request);
        }

        /** @brief Returns a report-visible accepted-order snapshot, if present. */
        [[nodiscard]] std::optional<orvyquant::WorkingOrder> order(
                const nb::int_ &order_id) const {
            check_active();
            if (state_->lifecycle != nullptr) {
                return state_->lifecycle->order(orvyquant::OrderId{
                        checked_python_unsigned_integer(order_id)});
            }
            if (state_->execution != nullptr) {
                return state_->execution->order(orvyquant::OrderId{
                        checked_python_unsigned_integer(order_id)});
            }
            return std::nullopt;
        }

        /** @brief Returns a tracked report-visible currency balance, if available. */
        [[nodiscard]] std::optional<orvyquant::Money> cash(
                const nb::int_ &currency_id) const {
            check_active();
            const auto id = checked_currency_id(currency_id);
            if (state_->lifecycle != nullptr) {
                return state_->lifecycle->cash(id);
            }
            if (state_->execution != nullptr) {
                return state_->execution->cash(id);
            }
            return std::nullopt;
        }

        /** @brief Returns a tracked report-visible position, if available. */
        [[nodiscard]] std::optional<orvyquant::Position> position(
                const nb::int_ &instrument_id) const {
            check_active();
            const auto id = orvyquant::InstrumentId{instrument_id_value(instrument_id)};
            if (state_->lifecycle != nullptr) {
                return state_->lifecycle->position(id);
            }
            if (state_->execution != nullptr) {
                return state_->execution->position(id);
            }
            return std::nullopt;
        }

    private:
        void check_active() const {
            if (!state_ || !state_->active) {
                raise_runtime_error("strategy context is no longer active");
            }
        }

        static orvyquant::CurrencyId checked_currency_id(const nb::int_ &currency_id) {
            const auto value = checked_python_unsigned_integer(currency_id);
            if (value > std::numeric_limits<std::uint32_t>::max()) {
                throw nb::value_error("currency_id must fit an unsigned 32-bit value");
            }
            return orvyquant::CurrencyId{static_cast<std::uint32_t>(value)};
        }

        std::shared_ptr<PythonContextState> state_;
    };

    /**
     * @brief Adapts Python strategy methods to the C++ structural strategy contract.
     * @note Python callback execution remains serialized on the replay owner thread.
     *       Optional hooks, subscriptions, and capability declarations use the same
     *       boundaries as native C++ strategies.
     */
    class PythonStrategyAdapter {
    public:
        explicit PythonStrategyAdapter(nb::object strategy) : strategy_{std::move(strategy)} {
            if (!nb::hasattr(strategy_, "on_event") ||
                PyCallable_Check(strategy_.attr("on_event").ptr()) == 0) {
                throw nb::type_error("strategy must provide callable on_event(event, context)");
            }
        }

        /** @brief Delivers one subscribed event and invalidates its context on return. */
        void operator()(const orvyquant::ReplayEvent &event,
                        const orvyquant::ExecutionReplayContext &context) const {
            auto owned_event = event;
            auto state = std::make_shared<PythonContextState>();
            state->execution = &context;
            const PythonContextScope scope{state};
            strategy_.attr("on_event")(nb::cast(std::move(owned_event)),
                                       nb::cast(PythonStrategyContext{state}));
        }

        /** @brief Runs the optional Python `on_start` hook with a read-only context. */
        void on_start(const orvyquant::StrategyLifecycleContext &context) {
            if (nb::hasattr(strategy_, "on_start")) {
                call_lifecycle("on_start", context);
            }
        }

        /** @brief Runs the optional Python `on_finish` hook with a read-only context. */
        void on_finish(const orvyquant::StrategyLifecycleContext &context) {
            if (nb::hasattr(strategy_, "on_finish")) {
                call_lifecycle("on_finish", context);
            }
        }

        /** @brief Reads an optional typed subscription declaration after start. */
        [[nodiscard]] orvyquant::StrategySubscriptions subscriptions() const {
            if (!nb::hasattr(strategy_, "subscriptions")) {
                return orvyquant::StrategySubscriptions::all();
            }
            return nb::cast<orvyquant::StrategySubscriptions>(
                    strategy_.attr("subscriptions")());
        }

        /** @brief Reads an optional input requirement before replay begins. */
        [[nodiscard]] orvyquant::StrategyInputRequirements
        required_input_capabilities() const {
            if (!nb::hasattr(strategy_, "required_input_capabilities")) {
                return orvyquant::StrategyInputRequirements::none();
            }
            return nb::cast<orvyquant::StrategyInputRequirements>(
                    strategy_.attr("required_input_capabilities")());
        }

    private:
        void call_lifecycle(const char *hook,
                            const orvyquant::StrategyLifecycleContext &context) const {
            const auto state = std::make_shared<PythonContextState>();
            state->lifecycle = &context;
            const PythonContextScope scope{state};
            strategy_.attr(hook)(nb::cast(PythonStrategyContext{state}));
        }

        nb::object strategy_;
    };

    /** @brief Reports success or the coarse typed-error category from one run. */
    struct PythonReplayOutcome {
        bool succeeded{};       ///< True only when the C++ execution replay succeeds.
        std::string error_kind; ///< Empty on success; otherwise a stable error category.
    };

    /** @brief Returns the stable coarse category of one execution replay error. */
    template <typename Error>
    std::string_view execution_error_kind(const Error & /*unused*/) {
        if constexpr (std::same_as<Error, orvyquant::ReplayScheduleError>) {
            return "replay_schedule";
        } else if constexpr (std::same_as<Error, orvyquant::ReplayFeedMergeDiagnostic>) {
            return "feed_merge";
        } else if constexpr (std::same_as<Error, orvyquant::ApplyFillError>) {
            return "fill_application";
        } else if constexpr (std::same_as<Error, orvyquant::ExecutionReplayFailure>) {
            return "execution";
        } else if constexpr (std::same_as<Error, orvyquant::QuoteQualityDiagnostic>) {
            return "quote_quality";
        } else if constexpr (std::same_as<Error, orvyquant::StopTriggerPolicyDiagnostic>) {
            return "stop_trigger";
        } else if constexpr (std::same_as<Error, orvyquant::ReportDeliveryDiagnostic>) {
            return "report_delivery";
        } else if constexpr (std::same_as<Error,
                                          orvyquant::StrategyInputRequirementDiagnostic>) {
            return "strategy_input_requirement";
        } else {
            return "replay_error";
        }
    }

    template <orvyquant::ReplayEventRange Events, typename Policy>
    PythonReplayOutcome run_python_execution(
            const Events &events, nb::object strategy, Policy &policy,
            orvyquant::QuoteQualityPolicy quote_quality,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities);

    /**
     * @brief Runs normalized replay events with the built-in next-bar-open policy.
     * @param events Owned Python-visible events in their source order.
     * @param strategy Python object with `on_event(event, context)` and optional hooks.
     * @param feed_capabilities Caller-declared input capabilities checked against strategy needs.
     * @return A success value or coarse category for the typed C++ replay failure.
     * @note The Python GIL remains held while synchronous strategy callbacks execute.
     */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_next_bar_open(
            const Events &events, nb::object strategy,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        orvyquant::NextBarOpenPolicy policy;
        return run_python_execution(events, std::move(strategy), policy, {}, feed_capabilities);
    }

    /** @brief Runs one replay policy with the same Python callback adapter and error mapping. */
    template <orvyquant::ReplayEventRange Events, typename Policy>
    PythonReplayOutcome run_python_execution(
            const Events &events, nb::object strategy, Policy &policy,
            const orvyquant::QuoteQualityPolicy quote_quality,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const PythonReplayRangeGuard feed_guard{events};
        if (!feed_guard.acquired()) {
            return PythonReplayOutcome{.succeeded = false, .error_kind = "feed_in_use"};
        }
        PythonStrategyAdapter adapter{std::move(strategy)};
        const orvyquant::ReplayInputCapabilities capabilities{
                std::span<const orvyquant::InstrumentReplayCapabilities>{feed_capabilities}};
        auto result = orvyquant::replay_with_execution(events, policy, adapter, 0,
                                                       quote_quality, capabilities);
        if (result) {
            return PythonReplayOutcome{.succeeded = true, .error_kind = {}};
        }
        return PythonReplayOutcome{
                .succeeded = false,
                .error_kind = std::string{std::visit(
                        []<typename Error>(const Error &error) {
                            return execution_error_kind(error);
                        },
                        result.error())}};
    }

    /** @brief Maps accounting-specific error alternatives without hiding execution errors. */
    template <typename Error>
    std::string_view accounting_error_kind(const Error &error) {
        if constexpr (std::same_as<Error, orvyquant::TradePostingError>) {
            return "trade_posting";
        } else if constexpr (std::same_as<Error, orvyquant::LifecycleReplayError>) {
            return "instrument_lifecycle";
        } else if constexpr (std::same_as<Error, orvyquant::CapitalPolicyDiagnostic>) {
            return "capital_policy";
        } else if constexpr (std::same_as<Error, orvyquant::DepthReplayDiagnostic>) {
            return "depth_replay";
        } else if constexpr (std::same_as<Error, orvyquant::DepthSweepError>) {
            return "depth_sweep";
        } else if constexpr (std::same_as<Error, orvyquant::DepthQuoteDiagnostic>) {
            return "depth_quote_quality";
        } else if constexpr (std::same_as<Error,
                                          orvyquant::DepthReplenishmentDiagnostic>) {
            return "depth_replenishment";
        } else {
            return execution_error_kind(error);
        }
    }

    /** @brief Selects the native event-matching or quote-arrival policy shape. */
    template <typename Callback>
    auto with_python_execution_policy(nb::object policy, nb::object stop_trigger_policy,
                                      Callback &&callback) {
        if (nb::hasattr(policy, "on_order_arrival")) {
            if (PyCallable_Check(policy.ptr()) != 0) {
                throw nb::type_error(
                        "execution policy must be either callable or provide on_order_arrival(), not both");
            }
            policy_detail::OrderArrivalExecutionPolicyAdapter execution{
                    std::move(policy), std::move(stop_trigger_policy)};
            return std::invoke(std::forward<Callback>(callback), execution);
        }
        policy_detail::ExecutionPolicyAdapter execution{std::move(policy),
                                                        std::move(stop_trigger_policy)};
        return std::invoke(std::forward<Callback>(callback), execution);
    }

    /** @brief Runs a caller-defined Python fill policy through native order validation. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_with_python_policies(
            const Events &events, nb::object strategy, nb::object execution_policy,
            nb::object order_validation_policy, nb::object hard_risk_gate,
            nb::object order_eligibility, nb::object report_delivery,
            nb::object stop_trigger_policy,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const PythonReplayRangeGuard feed_guard{events};
        if (!feed_guard.acquired()) {
            return PythonReplayOutcome{.succeeded = false, .error_kind = "feed_in_use"};
        }
        return with_python_execution_policy(
                std::move(execution_policy), std::move(stop_trigger_policy),
                [&](auto &execution) {
                    policy_detail::OrderValidationPolicyAdapter validation{
                            std::move(order_validation_policy)};
                    policy_detail::HardRiskGateAdapter risk{std::move(hard_risk_gate)};
                    policy_detail::OrderEligibilityPolicyAdapter eligibility{
                            std::move(order_eligibility)};
                    policy_detail::ReportDeliveryPolicyAdapter delivery{
                            std::move(report_delivery)};
                    PythonStrategyAdapter adapter{std::move(strategy)};
                    const orvyquant::ReplayInputCapabilities capabilities{
                            std::span<const orvyquant::InstrumentReplayCapabilities>{
                                    feed_capabilities}};
                    const auto result = orvyquant::replay_with_execution(
                            events, execution, adapter, 0, {}, capabilities, {}, nullptr,
                            validation, risk, eligibility, delivery);
                    if (result) {
                        return PythonReplayOutcome{.succeeded = true, .error_kind = {}};
                    }
                    return PythonReplayOutcome{
                            .succeeded = false,
                            .error_kind = std::string{std::visit(
                                    []<typename Error>(const Error &error) {
                                        return execution_error_kind(error);
                                    },
                                    result.error())}};
                });
    }

    /** @brief Holds a caller-owned replay feed while invoking custom policies. */
    PythonReplayOutcome run_with_python_policies_feed(
            const PythonReplayFeed &feed, nb::object strategy,
            nb::object execution_policy, nb::object order_validation_policy,
            nb::object hard_risk_gate, nb::object order_eligibility,
            nb::object report_delivery, nb::object stop_trigger_policy,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        return run_with_python_policies(
                feed, std::move(strategy), std::move(execution_policy),
                std::move(order_validation_policy), std::move(hard_risk_gate),
                std::move(order_eligibility), std::move(report_delivery),
                std::move(stop_trigger_policy), feed_capabilities);
    }

    /** @brief Runs custom Python execution and admission policies with native atomic accounting. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_with_python_policies_accounted(
            const Events &events, nb::object strategy, nb::object execution_policy,
            PythonPortfolioLedger &ledger, nb::object cash_posting_model, nb::object fee_model,
            nb::object order_validation_policy, nb::object hard_risk_gate,
            nb::object capital_execution_policy, nb::object order_eligibility,
            nb::object report_delivery, nb::object stop_trigger_policy,
            nb::object lifecycle_model,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const PythonReplayRangeGuard feed_guard{events};
        if (!feed_guard.acquired()) {
            return PythonReplayOutcome{.succeeded = false, .error_kind = "feed_in_use"};
        }
        return with_python_execution_policy(
                std::move(execution_policy), std::move(stop_trigger_policy),
                [&](auto &execution) {
                    policy_detail::OrderValidationPolicyAdapter validation{
                            std::move(order_validation_policy)};
                    policy_detail::HardRiskGateAdapter risk{std::move(hard_risk_gate)};
                    policy_detail::CapitalExecutionPolicyAdapter capital{
                            std::move(capital_execution_policy)};
                    policy_detail::OrderEligibilityPolicyAdapter eligibility{
                            std::move(order_eligibility)};
                    policy_detail::ReportDeliveryPolicyAdapter delivery{
                            std::move(report_delivery)};
                    PythonCashPostingModel cash_model{std::move(cash_posting_model)};
                    PythonFeePostingModel fees{std::move(fee_model)};
                    PythonStrategyAdapter adapter{std::move(strategy)};
                    const orvyquant::ReplayInputCapabilities capabilities{
                            std::span<const orvyquant::InstrumentReplayCapabilities>{
                                    feed_capabilities}};
                    return policy_detail::with_python_lifecycle_model(
                            std::move(lifecycle_model), [&](auto &model) {
                                orvyquant::OrderSubmissions orders;
                                orvyquant::InstrumentLifecycleEventStore fallback_event_store;
                                auto &event_store = lifecycle_store_for(events, fallback_event_store);
                                const auto observer = [](const orvyquant::InstrumentLifecycleEvent &) {};
                                const auto result =
                                        orvyquant::replay_with_accounting_and_instrument_lifecycle(
                                                events, execution, cash_model, fees, model,
                                                event_store, ledger.terms(), ledger.native(), orders,
                                                observer, adapter, 0, {}, capabilities, {},
                                                validation, risk, eligibility, delivery, nullptr,
                                                nullptr, nullptr, capital);
                                if (result) {
                                    return PythonReplayOutcome{.succeeded = true, .error_kind = {}};
                                }
                                return PythonReplayOutcome{
                                        .succeeded = false,
                                        .error_kind = std::string{std::visit(
                                                []<typename Error>(const Error &error) {
                                                    return accounting_error_kind(error);
                                                },
                                                result.error())}};
                            });
                });
    }

    /** @brief Holds an owned feed while accounting custom-policy replay. */
    PythonReplayOutcome run_with_python_policies_accounted_feed(
            const PythonReplayFeed &feed, nb::object strategy,
            nb::object execution_policy, PythonPortfolioLedger &ledger,
            nb::object cash_posting_model, nb::object fee_model,
            nb::object order_validation_policy, nb::object hard_risk_gate,
            nb::object capital_execution_policy, nb::object order_eligibility,
            nb::object report_delivery, nb::object stop_trigger_policy,
            nb::object lifecycle_model,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        return run_with_python_policies_accounted(
                feed, std::move(strategy), std::move(execution_policy), ledger,
                std::move(cash_posting_model), std::move(fee_model),
                std::move(order_validation_policy), std::move(hard_risk_gate),
                std::move(capital_execution_policy), std::move(order_eligibility),
                std::move(report_delivery), std::move(stop_trigger_policy),
                std::move(lifecycle_model), feed_capabilities);
    }

    /** @brief Runs execution and atomic ledger accounting with Python prepare adapters. */
    template <orvyquant::ReplayEventRange Events, typename Policy>
    PythonReplayOutcome run_python_accounting(
            const Events &events, nb::object strategy, Policy &policy,
            PythonPortfolioLedger &ledger, nb::object cash_posting_callback,
            nb::object fee_postings_callback,
            const orvyquant::QuoteQualityPolicy quote_quality,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const PythonReplayRangeGuard feed_guard{events};
        if (!feed_guard.acquired()) {
            return PythonReplayOutcome{.succeeded = false, .error_kind = "feed_in_use"};
        }
        PythonCashPostingModel cash_model{std::move(cash_posting_callback)};
        PythonFeePostingModel fee_model{std::move(fee_postings_callback)};
        PythonStrategyAdapter adapter{std::move(strategy)};
        const orvyquant::ReplayInputCapabilities capabilities{
                std::span<const orvyquant::InstrumentReplayCapabilities>{feed_capabilities}};
        const auto result = orvyquant::replay_with_accounting(
                events, policy, cash_model, fee_model, ledger.native(), adapter, 0,
                quote_quality, capabilities, {});
        if (result) {
            return PythonReplayOutcome{.succeeded = true, .error_kind = {}};
        }
        return PythonReplayOutcome{
                .succeeded = false,
                .error_kind = std::string{std::visit(
                        []<typename Error>(const Error &error) {
                            return accounting_error_kind(error);
                        },
                        result.error())}};
    }

    /** @brief Captures canonical account, valuation, and replay facts for one run. */
    template <orvyquant::ReplayEventRange Events, typename Policy>
    PythonRunCaptureOutcome run_python_accounting_capture(
            const Events &events, nb::object strategy, Policy &policy,
            PythonPortfolioLedger &ledger, nb::object cash_posting_callback,
            nb::object fee_postings_callback, nb::object valuation_callback,
            orvyquant::RunMetadata metadata, PythonObservationSchedule schedule,
            const orvyquant::QuoteQualityPolicy quote_quality,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const PythonReplayRangeGuard feed_guard{events};
        if (!feed_guard.acquired()) {
            return PythonRunCaptureOutcome{.captured = false, .error_kind = "feed_in_use"};
        }
        metadata.observation_schedule = schedule.descriptor();
        PythonCashPostingModel cash_model{std::move(cash_posting_callback)};
        PythonFeePostingModel fee_model{std::move(fee_postings_callback)};
        PythonEquityObservationProvider valuation{std::move(valuation_callback)};
        PythonStrategyAdapter adapter{std::move(strategy)};
        orvyquant::OrderSubmissions orders;
        orvyquant::InstrumentLifecycleEventStore fallback_event_store;
        auto &event_store = lifecycle_store_for(events, fallback_event_store);
        orvyquant::BuiltInInstrumentLifecycleModel lifecycle_model;
        const auto observer = [](const orvyquant::InstrumentLifecycleEvent &) {};
        const orvyquant::ReplayInputCapabilities capabilities{
                std::span<const orvyquant::InstrumentReplayCapabilities>{feed_capabilities}};
        auto captured = orvyquant::replay_with_accounting_and_instrument_lifecycle_capture(
                events, policy, cash_model, fee_model, lifecycle_model, event_store,
                ledger.terms(), ledger.native(), orders, observer, adapter, std::move(metadata),
                std::move(schedule), std::move(valuation), 0, quote_quality, capabilities);
        if (!captured) {
            return PythonRunCaptureOutcome{.captured = false,
                                           .error_kind = "capture_setup"};
        }
        auto outcome = std::move(captured).value();
        std::string replay_error;
        if (outcome.replay_failure) {
            replay_error = std::visit(
                    []<typename Error>(const Error &error) {
                        return std::string{accounting_error_kind(error)};
                    },
                    *outcome.replay_failure);
        }
        return PythonRunCaptureOutcome{
                .captured = true,
                .error_kind = {},
                .result = PythonRunResult{std::move(outcome.result), std::move(replay_error)}};
    }

    /** @brief Captures canonical results while caller-owned policies drive replay. */
    template <orvyquant::ReplayEventRange Events>
    PythonRunCaptureOutcome run_with_python_policies_accounted_capture(
            const Events &events, nb::object strategy, nb::object execution_policy,
            PythonPortfolioLedger &ledger, nb::object cash_posting_model, nb::object fee_model,
            nb::object valuation_callback, orvyquant::RunMetadata metadata,
            PythonObservationSchedule schedule, nb::object order_validation_policy,
            nb::object hard_risk_gate, nb::object capital_execution_policy,
            nb::object order_eligibility, nb::object report_delivery,
            nb::object stop_trigger_policy, nb::object lifecycle_model,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const PythonReplayRangeGuard feed_guard{events};
        if (!feed_guard.acquired()) {
            return PythonRunCaptureOutcome{.captured = false, .error_kind = "feed_in_use"};
        }
        metadata.observation_schedule = schedule.descriptor();
        return with_python_execution_policy(
                std::move(execution_policy), std::move(stop_trigger_policy),
                [&](auto &execution) {
                    policy_detail::OrderValidationPolicyAdapter validation{
                            std::move(order_validation_policy)};
                    policy_detail::HardRiskGateAdapter risk{std::move(hard_risk_gate)};
                    policy_detail::CapitalExecutionPolicyAdapter capital{
                            std::move(capital_execution_policy)};
                    policy_detail::OrderEligibilityPolicyAdapter eligibility{
                            std::move(order_eligibility)};
                    policy_detail::ReportDeliveryPolicyAdapter delivery{
                            std::move(report_delivery)};
                    PythonCashPostingModel cash_model{std::move(cash_posting_model)};
                    PythonFeePostingModel fees{std::move(fee_model)};
                    PythonEquityObservationProvider valuation{std::move(valuation_callback)};
                    PythonStrategyAdapter adapter{std::move(strategy)};
                    const auto observer = [](const orvyquant::InstrumentLifecycleEvent &) {};
                    const orvyquant::ReplayInputCapabilities capabilities{
                            std::span<const orvyquant::InstrumentReplayCapabilities>{
                                    feed_capabilities}};
                    return policy_detail::with_python_lifecycle_model(
                            std::move(lifecycle_model), [&](auto &model) {
                                orvyquant::OrderSubmissions orders;
                                orvyquant::InstrumentLifecycleEventStore fallback_event_store;
                                auto &event_store = lifecycle_store_for(events, fallback_event_store);
                                auto captured =
                                        orvyquant::replay_with_accounting_and_instrument_lifecycle_capture(
                                                events, execution, cash_model, fees, model,
                                                event_store, ledger.terms(), ledger.native(), orders,
                                                observer, adapter, std::move(metadata),
                                                std::move(schedule), std::move(valuation), 0, {},
                                                capabilities, {}, validation, risk, eligibility,
                                                delivery, {}, capital);
                                if (!captured) {
                                    return PythonRunCaptureOutcome{.captured = false,
                                                                   .error_kind = "capture_setup"};
                                }
                                auto outcome = std::move(captured).value();
                                std::string replay_error;
                                if (outcome.replay_failure) {
                                    replay_error = std::visit(
                                            []<typename Error>(const Error &error) {
                                                return std::string{accounting_error_kind(error)};
                                            },
                                            *outcome.replay_failure);
                                }
                                return PythonRunCaptureOutcome{
                                        .captured = true,
                                        .error_kind = {},
                                        .result = PythonRunResult{std::move(outcome.result),
                                                                  std::move(replay_error)}};
                            });
                });
    }

    /** @brief Captures caller-defined policy replay from a guarded owned feed. */
    PythonRunCaptureOutcome run_with_python_policies_accounted_capture_feed(
            const PythonReplayFeed &feed, nb::object strategy, nb::object execution_policy,
            PythonPortfolioLedger &ledger, nb::object cash_posting_model, nb::object fee_model,
            nb::object valuation_callback, orvyquant::RunMetadata metadata,
            PythonObservationSchedule schedule, nb::object order_validation_policy,
            nb::object hard_risk_gate, nb::object capital_execution_policy,
            nb::object order_eligibility, nb::object report_delivery,
            nb::object stop_trigger_policy, nb::object lifecycle_model,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        return run_with_python_policies_accounted_capture(
                feed, std::move(strategy), std::move(execution_policy), ledger,
                std::move(cash_posting_model), std::move(fee_model),
                std::move(valuation_callback), std::move(metadata), std::move(schedule),
                std::move(order_validation_policy), std::move(hard_risk_gate),
                std::move(capital_execution_policy), std::move(order_eligibility),
                std::move(report_delivery), std::move(stop_trigger_policy),
                std::move(lifecycle_model), feed_capabilities);
    }

    /** @brief Runs accounted next-bar-open replay and returns its canonical result. */
    template <orvyquant::ReplayEventRange Events>
    PythonRunCaptureOutcome run_next_bar_open_accounted_capture(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object cash_posting_callback, nb::object fee_postings_callback,
            nb::object valuation_callback, orvyquant::RunMetadata metadata,
            const PythonObservationSchedule observation_schedule,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        orvyquant::NextBarOpenPolicy policy;
        return run_python_accounting_capture(
                events, std::move(strategy), policy, ledger,
                std::move(cash_posting_callback), std::move(fee_postings_callback),
                std::move(valuation_callback), std::move(metadata), observation_schedule, {},
                feed_capabilities);
    }

    /** @brief Captures from an owned feed while preventing callback-time mutation. */
    PythonRunCaptureOutcome run_next_bar_open_accounted_capture_feed(
            const PythonReplayFeed &feed, nb::object strategy,
            PythonPortfolioLedger &ledger, nb::object cash_posting_callback,
            nb::object fee_postings_callback, nb::object valuation_callback,
            orvyquant::RunMetadata metadata,
            const PythonObservationSchedule observation_schedule,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        return run_next_bar_open_accounted_capture(
                feed, std::move(strategy), ledger,
                std::move(cash_posting_callback), std::move(fee_postings_callback),
                std::move(valuation_callback), std::move(metadata), observation_schedule,
                feed_capabilities);
    }

    /** @brief Builds an optional maximum quote age from a checked Python integer. */
    std::optional<std::chrono::nanoseconds> maximum_quote_age(
            const nb::handle age_nanoseconds) {
        if (age_nanoseconds.is_none()) {
            return std::nullopt;
        }
        if (!nb::isinstance<nb::int_>(age_nanoseconds) ||
            nb::isinstance<nb::bool_>(age_nanoseconds)) {
            throw nb::type_error("maximum_quote_age_nanoseconds must be an integer or None");
        }
        const auto count = checked_python_integer(age_nanoseconds);
        if (count < 0) {
            throw nb::value_error("maximum_quote_age_nanoseconds must be nonnegative");
        }
        return std::chrono::nanoseconds{count};
    }

    /** @brief Passes an owned feed to a capture helper that acquires its replay guard. */
    template <typename Callback>
    PythonRunCaptureOutcome capture_from_owned_feed(const PythonReplayFeed &feed,
                                                    Callback callback) {
        return std::invoke(callback, feed);
    }

    /** @brief Builds a midpoint policy with a checked, sorted tick lookup. */
    auto make_midpoint_policy(std::vector<PythonInstrumentTickSize> tick_sizes,
                              const orvyquant::MidpointPriceRounding price_rounding,
                              const orvyquant::MidpointSizeRules &size_rules,
                              nb::object tick_lookup = nb::none(),
                              nb::object size_model = nb::none()) {
        using TickEntry = policy_detail::MidpointTickLookupAdapter::Entry;
        std::vector<TickEntry> entries;
        entries.reserve(tick_sizes.size());
        for (const auto &entry : tick_sizes) {
            entries.emplace_back(entry.instrument_id, entry.tick_size);
        }
        policy_detail::MidpointTickLookupAdapter lookup{std::move(tick_lookup),
                                                        std::move(entries)};
        policy_detail::MidpointSizeModelAdapter model{std::move(size_model), size_rules};
        return orvyquant::NextQuoteMidpointPolicy{
                std::move(lookup), price_rounding, std::move(model)};
    }

    /** @brief Captures accounted L1 touch replay with explicit quote assumptions. */
    template <orvyquant::ReplayEventRange Events>
    PythonRunCaptureOutcome run_next_quote_at_touch_accounted_capture(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object cash_posting_callback, nb::object fee_postings_callback,
            nb::object valuation_callback, orvyquant::RunMetadata metadata,
            PythonObservationSchedule schedule,
            const orvyquant::UnknownQuoteSizeRule unknown_size_rule,
            const orvyquant::QuoteQualityAction quote_quality_action,
            const nb::handle maximum_quote_age_nanoseconds,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const auto created = orvyquant::NextQuoteAtTouchPolicy::create(unknown_size_rule);
        if (!created) {
            throw nb::value_error("unknown quote-size rule");
        }
        auto policy = *created;
        const orvyquant::QuoteQualityPolicy quality{
                .invalid_quote_action = quote_quality_action,
                .maximum_quote_age = maximum_quote_age(maximum_quote_age_nanoseconds)};
        return run_python_accounting_capture(
                events, std::move(strategy), policy, ledger,
                std::move(cash_posting_callback), std::move(fee_postings_callback),
                std::move(valuation_callback), std::move(metadata), std::move(schedule), quality,
                feed_capabilities);
    }

    /** @brief Captures accounted reported-trade replay with explicit print rules. */
    template <orvyquant::ReplayEventRange Events>
    PythonRunCaptureOutcome run_next_trade_print_accounted_capture(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object cash_posting_callback, nb::object fee_postings_callback,
            nb::object valuation_callback, orvyquant::RunMetadata metadata,
            PythonObservationSchedule schedule,
            const orvyquant::TradePrintLimitRule limit_rule,
            const orvyquant::UnknownTradeSizeRule unknown_size_rule,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        auto created = orvyquant::NextTradePrintPolicy::create(limit_rule, unknown_size_rule);
        if (!created) {
            throw nb::value_error("invalid trade-print execution rule");
        }
        auto policy = std::move(created).value();
        return run_python_accounting_capture(
                events, std::move(strategy), policy, ledger,
                std::move(cash_posting_callback), std::move(fee_postings_callback),
                std::move(valuation_callback), std::move(metadata), std::move(schedule), {},
                feed_capabilities);
    }

    /** @brief Captures accounted midpoint replay with explicit tick and size rules. */
    template <orvyquant::ReplayEventRange Events>
    PythonRunCaptureOutcome run_next_quote_midpoint_accounted_capture(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object cash_posting_callback, nb::object fee_postings_callback,
            nb::object valuation_callback, orvyquant::RunMetadata metadata,
            PythonObservationSchedule schedule,
            std::vector<PythonInstrumentTickSize> tick_sizes,
            const orvyquant::MidpointPriceRounding price_rounding,
            const orvyquant::MidpointSizeRules &size_rules,
            const orvyquant::QuoteQualityAction quote_quality_action,
            const nb::handle maximum_quote_age_nanoseconds,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
            nb::object tick_lookup = nb::none(), nb::object size_model = nb::none()) {
        auto policy = make_midpoint_policy(std::move(tick_sizes), price_rounding, size_rules,
                                           std::move(tick_lookup), std::move(size_model));
        const orvyquant::QuoteQualityPolicy quality{
                .invalid_quote_action = quote_quality_action,
                .maximum_quote_age = maximum_quote_age(maximum_quote_age_nanoseconds)};
        return run_python_accounting_capture(
                events, std::move(strategy), policy, ledger,
                std::move(cash_posting_callback), std::move(fee_postings_callback),
                std::move(valuation_callback), std::move(metadata), std::move(schedule), quality,
                feed_capabilities);
    }

    /** @brief Runs the L1 touch model with explicit unknown-size and quality choices. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_next_quote_at_touch(
            const Events &events, nb::object strategy,
            const orvyquant::UnknownQuoteSizeRule unknown_size_rule,
            const orvyquant::QuoteQualityAction quote_quality_action,
            const nb::handle maximum_quote_age_nanoseconds,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const auto created = orvyquant::NextQuoteAtTouchPolicy::create(unknown_size_rule);
        if (!created) {
            throw nb::value_error("unknown quote-size rule");
        }
        const auto max_age = maximum_quote_age(maximum_quote_age_nanoseconds);
        auto policy = *created;
        const orvyquant::QuoteQualityPolicy quality{
                .invalid_quote_action = quote_quality_action,
                .maximum_quote_age = max_age};
        return run_python_execution(events, std::move(strategy), policy, quality,
                                    feed_capabilities);
    }

    /** @brief Runs the reported-trade model with explicit price and size assumptions. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_next_trade_print(
            const Events &events, nb::object strategy,
            const orvyquant::TradePrintLimitRule limit_rule,
            const orvyquant::UnknownTradeSizeRule unknown_size_rule,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        auto created = orvyquant::NextTradePrintPolicy::create(limit_rule, unknown_size_rule);
        if (!created) {
            throw nb::value_error("invalid trade-print execution rule");
        }
        auto policy = std::move(created).value();
        return run_python_execution(events, std::move(strategy), policy, {}, feed_capabilities);
    }

    /** @brief Builds a checked instrument-to-tick lookup for the midpoint policy. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_next_quote_midpoint(
            const Events &events, nb::object strategy,
            std::vector<PythonInstrumentTickSize> tick_sizes,
            const orvyquant::MidpointPriceRounding price_rounding,
            const orvyquant::MidpointSizeRules &size_rules,
            const orvyquant::QuoteQualityAction quote_quality_action,
            const nb::handle maximum_quote_age_nanoseconds,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
            nb::object tick_lookup = nb::none(), nb::object size_model = nb::none()) {
        auto policy = make_midpoint_policy(std::move(tick_sizes), price_rounding, size_rules,
                                           std::move(tick_lookup), std::move(size_model));
        const auto max_age = maximum_quote_age(maximum_quote_age_nanoseconds);
        const orvyquant::QuoteQualityPolicy quality{
                .invalid_quote_action = quote_quality_action,
                .maximum_quote_age = max_age};
        return run_python_execution(events, std::move(strategy), policy, quality,
                                    feed_capabilities);
    }

    /** @brief Runs next-open execution with caller-owned cash and fee accounting. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_next_bar_open_accounted(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object cash_posting_model, nb::object fee_model,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        orvyquant::NextBarOpenPolicy policy;
        return run_python_accounting(events, std::move(strategy), policy, ledger,
                                     std::move(cash_posting_model), std::move(fee_model), {},
                                     feed_capabilities);
    }

    /** @brief Runs quote-at-touch with explicit liquidity and quote-quality rules. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_next_quote_at_touch_accounted(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object cash_posting_model, nb::object fee_model,
            const orvyquant::UnknownQuoteSizeRule unknown_size_rule,
            const orvyquant::QuoteQualityAction quote_quality_action,
            const nb::handle maximum_quote_age_nanoseconds,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const auto created = orvyquant::NextQuoteAtTouchPolicy::create(unknown_size_rule);
        if (!created) {
            throw nb::value_error("unknown quote-size rule");
        }
        auto policy = *created;
        const orvyquant::QuoteQualityPolicy quality{
                .invalid_quote_action = quote_quality_action,
                .maximum_quote_age = maximum_quote_age(maximum_quote_age_nanoseconds)};
        return run_python_accounting(events, std::move(strategy), policy, ledger,
                                     std::move(cash_posting_model), std::move(fee_model), quality,
                                     feed_capabilities);
    }

    /** @brief Runs trade-print execution with explicit limit and size assumptions. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_next_trade_print_accounted(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object cash_posting_model, nb::object fee_model,
            const orvyquant::TradePrintLimitRule limit_rule,
            const orvyquant::UnknownTradeSizeRule unknown_size_rule,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        auto created = orvyquant::NextTradePrintPolicy::create(limit_rule, unknown_size_rule);
        if (!created) {
            throw nb::value_error("invalid trade-print execution rule");
        }
        auto policy = std::move(created).value();
        return run_python_accounting(events, std::move(strategy), policy, ledger,
                                     std::move(cash_posting_model), std::move(fee_model), {},
                                     feed_capabilities);
    }

    /** @brief Runs midpoint execution with explicit tick, rounding, and size assumptions. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_next_quote_midpoint_accounted(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object cash_posting_model, nb::object fee_model,
            std::vector<PythonInstrumentTickSize> tick_sizes,
            const orvyquant::MidpointPriceRounding price_rounding,
            const orvyquant::MidpointSizeRules &size_rules,
            const orvyquant::QuoteQualityAction quote_quality_action,
            const nb::handle maximum_quote_age_nanoseconds,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
            nb::object tick_lookup = nb::none(), nb::object size_model = nb::none()) {
        auto policy = make_midpoint_policy(std::move(tick_sizes), price_rounding, size_rules,
                                           std::move(tick_lookup), std::move(size_model));
        const orvyquant::QuoteQualityPolicy quality{
                .invalid_quote_action = quote_quality_action,
                .maximum_quote_age = maximum_quote_age(maximum_quote_age_nanoseconds)};
        return run_python_accounting(events, std::move(strategy), policy, ledger,
                                     std::move(cash_posting_model), std::move(fee_model), quality,
                                     feed_capabilities);
    }

    /** @brief Runs a depth sweep using an explicit Python route and replenishment rule. */
    template <orvyquant::ReplayEventRange Events, typename Replenishment>
    PythonReplayOutcome run_python_depth_accounted(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object route_callback, nb::object cash_posting_model, nb::object fee_model,
            const Replenishment &replenishment,
            const orvyquant::QuoteQualityPolicy quote_quality,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const PythonReplayRangeGuard feed_guard{events};
        if (!feed_guard.acquired()) {
            return PythonReplayOutcome{.succeeded = false, .error_kind = "feed_in_use"};
        }
        PythonDepthOrderRouter route{std::move(route_callback)};
        PythonCashPostingModel cash_model{std::move(cash_posting_model)};
        PythonFeePostingModel fees{std::move(fee_model)};
        PythonStrategyAdapter adapter{std::move(strategy)};
        const orvyquant::ReplayInputCapabilities capabilities{
                std::span<const orvyquant::InstrumentReplayCapabilities>{feed_capabilities}};
        const auto result = orvyquant::replay_with_depth_accounting(
                events, route, replenishment, cash_model, fees, ledger.native(), adapter, 0,
                quote_quality, nullptr, {}, {}, {}, {}, capabilities);
        if (result) {
            return PythonReplayOutcome{.succeeded = true, .error_kind = {}};
        }
        return PythonReplayOutcome{
                .succeeded = false,
                .error_kind = std::string{std::visit(
                        []<typename Error>(const Error &error) {
                            return accounting_error_kind(error);
                        },
                        result.error())}};
    }

    /** @brief Captures L2 replay with Python routing and accounting preparation. */
    template <orvyquant::ReplayEventRange Events, typename Replenishment>
    PythonRunCaptureOutcome run_python_depth_accounted_capture(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object route_callback, nb::object cash_posting_model, nb::object fee_model,
            nb::object valuation_callback, orvyquant::RunMetadata metadata,
            PythonObservationSchedule schedule, const Replenishment &replenishment,
            const orvyquant::QuoteQualityPolicy quote_quality,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        const PythonReplayRangeGuard feed_guard{events};
        if (!feed_guard.acquired()) {
            return PythonRunCaptureOutcome{.captured = false, .error_kind = "feed_in_use"};
        }
        PythonDepthOrderRouter route{std::move(route_callback)};
        PythonCashPostingModel cash_model{std::move(cash_posting_model)};
        PythonFeePostingModel fees{std::move(fee_model)};
        PythonEquityObservationProvider valuation{std::move(valuation_callback)};
        PythonStrategyAdapter adapter{std::move(strategy)};
        metadata.observation_schedule = schedule.descriptor();
        const orvyquant::ReplayInputCapabilities capabilities{
                std::span<const orvyquant::InstrumentReplayCapabilities>{feed_capabilities}};
        auto captured = orvyquant::replay_with_depth_accounting_capture(
                events, route, replenishment, cash_model, fees, ledger.native(), adapter,
                std::move(metadata), std::move(schedule), std::move(valuation), 0, quote_quality,
                &ledger.terms(), {}, {}, {}, {}, capabilities);
        if (!captured) {
            return PythonRunCaptureOutcome{.captured = false,
                                           .error_kind = "capture_setup"};
        }
        auto outcome = std::move(captured).value();
        std::string replay_error;
        if (outcome.replay_failure) {
            replay_error = std::visit(
                    []<typename Error>(const Error &error) {
                        return std::string{accounting_error_kind(error)};
                    },
                    *outcome.replay_failure);
        }
        return PythonRunCaptureOutcome{
                .captured = true,
                .error_kind = {},
                .result = PythonRunResult{std::move(outcome.result), std::move(replay_error)}};
    }

    /** @brief Selects one built-in depth replenishment rule for result capture. */
    template <orvyquant::ReplayEventRange Events>
    PythonRunCaptureOutcome run_depth_accounted_capture(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object route_callback, nb::object cash_posting_model, nb::object fee_model,
            nb::object valuation_callback, orvyquant::RunMetadata metadata,
            PythonObservationSchedule schedule,
            const PythonDepthReplenishmentRule replenishment_rule,
            const orvyquant::QuoteQualityAction quality_action,
            const nb::handle maximum_quote_age_nanoseconds,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
            nb::object custom_replenishment_policy) {
        const orvyquant::QuoteQualityPolicy quality{
                .invalid_quote_action = quality_action,
                .maximum_quote_age = maximum_quote_age(maximum_quote_age_nanoseconds)};
        if (!custom_replenishment_policy.is_none()) {
            policy_detail::DepthReplenishmentPolicyAdapter replenishment{
                    std::move(custom_replenishment_policy)};
            return run_python_depth_accounted_capture(
                    events, std::move(strategy), ledger, std::move(route_callback),
                    std::move(cash_posting_model), std::move(fee_model),
                    std::move(valuation_callback), std::move(metadata), std::move(schedule),
                    replenishment, quality, feed_capabilities);
        }
        switch (replenishment_rule) {
        case PythonDepthReplenishmentRule::Reset: {
            constexpr orvyquant::ResetDepthReplenishment replenishment;
            return run_python_depth_accounted_capture(
                    events, std::move(strategy), ledger, std::move(route_callback),
                    std::move(cash_posting_model), std::move(fee_model),
                    std::move(valuation_callback), std::move(metadata), std::move(schedule),
                    replenishment, quality, feed_capabilities);
        }
        case PythonDepthReplenishmentRule::CarryForward: {
            constexpr orvyquant::CarryForwardDepthReplenishment replenishment;
            return run_python_depth_accounted_capture(
                    events, std::move(strategy), ledger, std::move(route_callback),
                    std::move(cash_posting_model), std::move(fee_model),
                    std::move(valuation_callback), std::move(metadata), std::move(schedule),
                    replenishment, quality, feed_capabilities);
        }
        }
        throw nb::value_error("invalid depth replenishment rule");
    }

    /** @brief Selects a built-in liquidity replenishment rule for depth replay. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_depth_accounted(
            const Events &events, nb::object strategy, PythonPortfolioLedger &ledger,
            nb::object route_callback, nb::object cash_posting_model, nb::object fee_model,
            const PythonDepthReplenishmentRule replenishment_rule,
            const orvyquant::QuoteQualityAction quality_action,
            const nb::handle maximum_quote_age_nanoseconds,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
            nb::object custom_replenishment_policy) {
        const auto maximum_age = maximum_quote_age(maximum_quote_age_nanoseconds);
        const orvyquant::QuoteQualityPolicy quality{
                .invalid_quote_action = quality_action,
                .maximum_quote_age = maximum_age};
        if (!custom_replenishment_policy.is_none()) {
            policy_detail::DepthReplenishmentPolicyAdapter replenishment{
                    std::move(custom_replenishment_policy)};
            return run_python_depth_accounted(
                    events, std::move(strategy), ledger, std::move(route_callback),
                    std::move(cash_posting_model), std::move(fee_model), replenishment, quality,
                    feed_capabilities);
        }
        switch (replenishment_rule) {
        case PythonDepthReplenishmentRule::Reset: {
            constexpr orvyquant::ResetDepthReplenishment replenishment;
            return run_python_depth_accounted(
                    events, std::move(strategy), ledger, std::move(route_callback),
                    std::move(cash_posting_model), std::move(fee_model), replenishment, quality,
                    feed_capabilities);
        }
        case PythonDepthReplenishmentRule::CarryForward: {
            constexpr orvyquant::CarryForwardDepthReplenishment replenishment;
            return run_python_depth_accounted(
                    events, std::move(strategy), ledger, std::move(route_callback),
                    std::move(cash_posting_model), std::move(fee_model), replenishment, quality,
                    feed_capabilities);
        }
        }
        throw nb::value_error("invalid depth replenishment rule");
    }

    /** @brief Adapts the owned feed overload to nanobind's concrete function pointer. */
    PythonReplayOutcome run_next_bar_open_feed(
            const PythonReplayFeed &feed, nb::object strategy,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        return run_next_bar_open(feed, std::move(strategy), feed_capabilities);
    }

    /** @brief Creates an L1 quote with an explicitly supplied source timestamp. */
    orvyquant::QuoteEvent make_quote_event(
            const orvyquant::TopOfBook &top_of_book,
            const orvyquant::MarketTimestamp timestamp,
            const nb::int_ &instrument_id) {
        return orvyquant::QuoteEvent{
                .top_of_book = top_of_book,
                .timestamp = timestamp,
                .instrument_id = orvyquant::InstrumentId{instrument_id_value(instrument_id)}};
    }

    /** @brief Creates a trade-print event with optional vendor-reported size. */
    orvyquant::TradePrintEvent make_trade_print_event(
            const orvyquant::Trade &trade,
            const orvyquant::MarketTimestamp timestamp,
            const nb::int_ &instrument_id) {
        return orvyquant::TradePrintEvent{
                .trade = trade,
                .timestamp = timestamp,
                .instrument_id = orvyquant::InstrumentId{instrument_id_value(instrument_id)}};
    }

    /**
     * @brief Builds a submission idempotency key with checked Python integer conversion.
     * @param sequence Unsigned 64-bit retry identity within the submitter namespace.
     * @param submitter Unsigned 32-bit source namespace.
     * @return A key accepted by the C++ order-submission registry.
     */
    orvyquant::OrderSubmissionId make_submission_id(const nb::int_ &sequence,
                                                    const nb::int_ &submitter) {
        const auto sequence_value = checked_python_unsigned_integer(sequence);
        const auto submitter_value = checked_python_unsigned_integer(submitter);
        if (submitter_value > std::numeric_limits<std::uint32_t>::max()) {
            throw nb::value_error("submitter must fit an unsigned 32-bit value");
        }
        return orvyquant::OrderSubmissionId{
                .sequence = sequence_value,
                .submitter = static_cast<orvyquant::OrderSubmitterId>(
                        static_cast<std::uint32_t>(submitter_value))};
    }

    /**
     * @brief Builds a cancellation idempotency key with checked Python integer conversion.
     * @param sequence Unsigned 64-bit retry identity within the submitter namespace.
     * @param submitter Unsigned 32-bit source namespace.
     * @return A key accepted by the C++ cancellation registry.
     */
    orvyquant::OrderCancelRequestId make_cancel_id(const nb::int_ &sequence,
                                                   const nb::int_ &submitter) {
        const auto key = make_submission_id(sequence, submitter);
        return orvyquant::OrderCancelRequestId{.sequence = key.sequence, .submitter = key.submitter};
    }

    /** @brief Validates an intent's knowledge and effective times. */
    orvyquant::IntentTimes make_intent_times(
            const orvyquant::MarketTimestamp known_at,
            const orvyquant::MarketTimestamp effective_at) {
        const auto times = orvyquant::IntentTimes::make(known_at, effective_at);
        if (!times) {
            throw nb::value_error("effective_at must not precede known_at");
        }
        return times.value();
    }

    /** @brief Converts a Python conflict pair to checked native indices. */
    orvyquant::IntentConflictPair make_intent_conflict(
            const nb::int_ &first, const nb::int_ &second) {
        const auto first_value = checked_python_unsigned_integer(first);
        const auto second_value = checked_python_unsigned_integer(second);
        if (first_value > std::numeric_limits<std::size_t>::max() ||
            second_value > std::numeric_limits<std::size_t>::max()) {
            throw nb::value_error("intent conflict indices exceed the platform size range");
        }
        return orvyquant::IntentConflictPair{
                .first = static_cast<std::size_t>(first_value),
                .second = static_cast<std::size_t>(second_value)};
    }

    /** @brief Builds a nonzero caller-assigned order-group identity. */
    orvyquant::OrderGroupId make_order_group_id(const nb::int_ &value) {
        const auto id = checked_python_unsigned_integer(value);
        if (id == 0) {
            throw nb::value_error("order group ID must be positive");
        }
        return static_cast<orvyquant::OrderGroupId>(id);
    }

    /** @brief Converts an accepted-order integer to the native order ID type. */
    orvyquant::OrderId make_order_id(const nb::int_ &value) {
        const auto id = checked_python_unsigned_integer(value);
        if (id == 0) {
            throw nb::value_error("order ID must be positive");
        }
        return static_cast<orvyquant::OrderId>(id);
    }

    /** @brief Builds a target identity from checked integer namespaces. */
    orvyquant::PositionTargetKey make_position_target_key(
            const nb::int_ &producer_id, const orvyquant::TargetOwnerKind owner_kind,
            const nb::int_ &owner_id, const nb::int_ &target_id) {
        const auto producer = checked_python_unsigned_integer(producer_id);
        const auto owner_value = checked_python_unsigned_integer(owner_id);
        const auto target_value = checked_python_unsigned_integer(target_id);
        if (producer == 0 || producer > std::numeric_limits<std::uint32_t>::max() ||
            owner_value == 0 || target_value == 0) {
            throw nb::value_error("target identity values must be positive and in range");
        }
        if (owner_kind != orvyquant::TargetOwnerKind::Account &&
            owner_kind != orvyquant::TargetOwnerKind::Portfolio) {
            throw nb::value_error("target owner kind is invalid");
        }
        const auto owner = owner_kind == orvyquant::TargetOwnerKind::Account
                                   ? orvyquant::TargetOwner::account(
                                             static_cast<orvyquant::AccountId>(owner_value))
                                   : orvyquant::TargetOwner::portfolio(
                                             static_cast<orvyquant::PortfolioId>(owner_value));
        if (!owner) {
            throw nb::value_error("target owner identity is invalid");
        }
        const auto key = orvyquant::PositionTargetKey::make(
                static_cast<orvyquant::IntentProducerId>(
                        static_cast<std::uint32_t>(producer)),
                owner.value(), static_cast<orvyquant::PositionTargetId>(target_value));
        if (!key) {
            throw nb::value_error("position target identity is invalid");
        }
        return key.value();
    }

    /** @brief Creates a positive target revision from a checked Python integer. */
    orvyquant::IntentRevision make_intent_revision(const nb::int_ &value) {
        const auto revision = orvyquant::IntentRevision::from_value(
                checked_python_unsigned_integer(value));
        if (!revision) {
            throw nb::value_error("target revision must be positive");
        }
        return revision.value();
    }

    /** @brief Creates a nonzero run execution-profile identity. */
    orvyquant::ExecutionProfileId make_execution_profile_id(const nb::int_ &value) {
        const auto raw = checked_python_unsigned_integer(value);
        if (raw > std::numeric_limits<std::uint32_t>::max()) {
            throw nb::value_error("execution profile ID must fit uint32");
        }
        const auto profile = orvyquant::ExecutionProfileId::from_value(
                static_cast<std::uint32_t>(raw));
        if (!profile) {
            throw nb::value_error("execution profile ID must be positive");
        }
        return profile.value();
    }

    /** @brief Validates an executable target candidate at the Python boundary. */
    orvyquant::TargetOrderCandidate make_target_order_candidate(
            const orvyquant::OrderRequest &request,
            const orvyquant::ExecutionProfileId profile_id,
            const orvyquant::PositionTargetKey &target_key,
            const orvyquant::IntentRevision revision) {
        const auto candidate = orvyquant::TargetOrderCandidate::make(
                request, profile_id, target_key, revision);
        if (!candidate) {
            throw nb::value_error("target order candidate is invalid");
        }
        return candidate.value();
    }

    /** @brief Converts a risk result into a stable Python-facing receipt value. */
    struct PythonSubmissionOutcome {
        bool accepted{};                       ///< True when the submission produced an accepted order ID.
        std::optional<std::uint64_t> order_id; ///< Empty for a rejected or ID-less decision.
        bool is_new{};                         ///< True only for the call that first recorded the decision.
        std::string error_kind;                ///< Empty on success; otherwise the typed error family.
    };

    /** @brief Python-facing target admission receipt and provenance status. */
    struct PythonTargetAdmissionOutcome {
        bool accepted{};                                  ///< True when normal order admission assigned an ID.
        std::optional<std::uint64_t> order_id;            ///< Accepted child order ID, when present.
        bool is_new{};                                    ///< True only for the first recorded admission.
        bool child_linked{};                              ///< True when the accepted order retains target provenance.
        std::optional<std::uint64_t> child_link_order_id; ///< Linked child ID, when present.
        std::string error_kind;                           ///< Empty on success; otherwise a typed error family.
    };

    /** @brief Python-facing cancellation outcome preserving result and retry state. */
    struct PythonCancelOutcome {
        bool succeeded{};        ///< False when the cancellation could not be recorded.
        std::string result_kind; ///< `canceled`, `pending`, or `too_late` on success.
        bool is_new{};           ///< False for an idempotent retry of a recorded decision.
        std::string error_kind;  ///< Empty on success; otherwise the cancellation error family.
    };

    /** @brief Python-facing sequential replacement result. */
    struct PythonReplaceOutcome {
        bool succeeded{};                                  ///< True after cancellation and replacement sequencing complete.
        std::string error_kind;                            ///< Empty on success; otherwise the replacement error family.
        std::optional<std::uint64_t> replacement_order_id; ///< Empty when prior fills meet target.
        std::uint64_t replaced_order_id{};                 ///< ID canceled by this replacement.
        std::uint64_t filled_before_replace{};             ///< Previously filled quantity in adapter units.
        std::string cancellation_result;                   ///< Canceled, pending, or too-late result.
    };

    /** @brief Python-facing result of declaring an OCO group or bracket. */
    struct PythonCommandOutcome {
        bool succeeded{};       ///< True when the definition was committed or recognized.
        std::string error_kind; ///< Empty on success; otherwise the error family.
    };

    /** @brief Gives stable lowercase names for cancellation results. */
    std::string_view cancel_result_kind(const orvyquant::OrderCancelResult result) noexcept {
        switch (result) {
        case orvyquant::OrderCancelResult::Canceled:
            return "canceled";
        case orvyquant::OrderCancelResult::TooLateToCancel:
            return "too_late";
        case orvyquant::OrderCancelResult::Pending:
            return "pending";
        }
        return "unknown";
    }

    /** @brief Converts a typed cancellation result for Python strategy code. */
    PythonCancelOutcome cancel_outcome(
            const orvyquant::Result<orvyquant::OrderCancelReceipt,
                                    orvyquant::OrderCancelError> &result) {
        if (result) {
            return PythonCancelOutcome{
                    .succeeded = true,
                    .result_kind = std::string{cancel_result_kind(result.value().result)},
                    .is_new = result.value().is_new,
                    .error_kind = {}};
        }
        return PythonCancelOutcome{.succeeded = false, .result_kind = {}, .is_new = false, .error_kind = "order_cancel"};
    }

    /** @brief Converts a typed replacement result for Python strategy code. */
    PythonReplaceOutcome replace_outcome(
            const orvyquant::Result<orvyquant::OrderReplaceReceipt,
                                    orvyquant::RiskAwareOrderReplaceError> &result) {
        if (!result) {
            return PythonReplaceOutcome{
                    .succeeded = false,
                    .error_kind = "order_replace",
                    .replacement_order_id = std::nullopt,
                    .replaced_order_id = 0,
                    .filled_before_replace = 0,
                    .cancellation_result = {}};
        }
        const auto &receipt = result.value();
        std::optional<std::uint64_t> replacement_id;
        if (receipt.replacement && receipt.replacement->order_id) {
            replacement_id = static_cast<std::uint64_t>(*receipt.replacement->order_id);
        }
        return PythonReplaceOutcome{
                .succeeded = true,
                .error_kind = {},
                .replacement_order_id = replacement_id,
                .replaced_order_id = static_cast<std::uint64_t>(receipt.replaced_order),
                .filled_before_replace = receipt.filled_before_replace.scaled_units(),
                .cancellation_result =
                        std::string{cancel_result_kind(receipt.cancellation.result)}};
    }

    /** @brief Converts an OCO group declaration result for strategy code. */
    PythonCommandOutcome group_outcome(
            const orvyquant::Result<void, orvyquant::OrderGroupError> &result) {
        return PythonCommandOutcome{.succeeded = result.has_value(),
                                    .error_kind = result ? "" : "order_group"};
    }

    /** @brief Converts a bracket declaration result for strategy code. */
    PythonCommandOutcome bracket_outcome(
            const orvyquant::Result<void, orvyquant::OrderBracketError> &result) {
        if (result) {
            return PythonCommandOutcome{.succeeded = true, .error_kind = {}};
        }
        const auto error_kind = std::visit(
                []<typename Error>(const Error &) -> const char * {
                    if constexpr (std::same_as<Error, orvyquant::OrderBracketIssue>) {
                        return "order_bracket_validation";
                    } else if constexpr (std::same_as<Error, orvyquant::OrderGroupError>) {
                        return "order_group";
                    } else if constexpr (std::same_as<Error, orvyquant::OrderSubmissionError>) {
                        return "order_submission";
                    } else if constexpr (std::same_as<Error, orvyquant::HardRiskGateError>) {
                        return "hard_risk_gate";
                    } else if constexpr (std::same_as<Error, orvyquant::RiskGateDecision>) {
                        return "risk_rejected";
                    } else {
                        return "capital_reservation";
                    }
                },
                result.error());
        return PythonCommandOutcome{.succeeded = false, .error_kind = error_kind};
    }

    const char *risk_submission_error_kind(
            const orvyquant::RiskSubmissionError &error) noexcept {
        return std::visit(
                []<typename Error>(const Error &selected) -> const char * {
                    if constexpr (std::same_as<Error, orvyquant::OrderSubmissionError>) {
                        switch (selected) {
                        case orvyquant::OrderSubmissionError::ConflictingRequest:
                            return "conflicting_request";
                        case orvyquant::OrderSubmissionError::InProgress:
                            return "submission_in_progress";
                        case orvyquant::OrderSubmissionError::OrderIdsExhausted:
                            return "order_ids_exhausted";
                        case orvyquant::OrderSubmissionError::UnsupportedOrderType:
                            return "unsupported_order_type";
                        case orvyquant::OrderSubmissionError::MissingTriggerCapability:
                            return "missing_trigger_capability";
                        case orvyquant::OrderSubmissionError::UnresolvedTimeInForce:
                            return "unresolved_time_in_force";
                        case orvyquant::OrderSubmissionError::InvalidExpiry:
                            return "invalid_expiry";
                        case orvyquant::OrderSubmissionError::MissingSessionCalendar:
                            return "missing_session_calendar";
                        case orvyquant::OrderSubmissionError::OutsideActiveSession:
                            return "outside_active_session";
                        case orvyquant::OrderSubmissionError::UnsupportedTimeInForce:
                            return "unsupported_time_in_force";
                        case orvyquant::OrderSubmissionError::ReduceOnlyRequiresAccounting:
                            return "reduce_only_requires_accounting";
                        case orvyquant::OrderSubmissionError::ReduceOnlyPositionUnavailable:
                            return "reduce_only_position_unavailable";
                        case orvyquant::OrderSubmissionError::ReduceOnlyWrongSide:
                            return "reduce_only_wrong_side";
                        case orvyquant::OrderSubmissionError::ReduceOnlyExceedsAvailable:
                            return "reduce_only_exceeds_available";
                        case orvyquant::OrderSubmissionError::UnknownOrderGroup:
                            return "unknown_order_group";
                        case orvyquant::OrderSubmissionError::InvalidOrderGroupMember:
                            return "invalid_order_group_member";
                        case orvyquant::OrderSubmissionError::OrderGroupCapacityReached:
                            return "order_group_capacity_reached";
                        case orvyquant::OrderSubmissionError::PriceOffTick:
                            return "price_off_tick";
                        case orvyquant::OrderSubmissionError::QuantityOffIncrement:
                            return "quantity_off_increment";
                        case orvyquant::OrderSubmissionError::MissingInstrumentTerms:
                            return "missing_instrument_terms";
                        case orvyquant::OrderSubmissionError::InvalidEffectiveRequest:
                            return "invalid_effective_request";
                        case orvyquant::OrderSubmissionError::OrderValidationRejected:
                            return "order_validation_rejected";
                        case orvyquant::OrderSubmissionError::InstrumentClosed:
                            return "instrument_closed";
                        case orvyquant::OrderSubmissionError::LifecycleFeePostingFailed:
                            return "lifecycle_fee_posting_failed";
                        case orvyquant::OrderSubmissionError::OrderEligibilityTimeInvalid:
                            return "order_eligibility_time_invalid";
                        case orvyquant::OrderSubmissionError::ReportDeliveryFailed:
                            return "report_delivery_failed";
                        }
                        return "unknown_order_submission_error";
                    } else if constexpr (std::same_as<Error, orvyquant::HardRiskGateError>) {
                        return "hard_risk_gate";
                    } else if constexpr (std::same_as<Error, orvyquant::RiskGateDecision>) {
                        return "risk_rejected";
                    } else {
                        return "capital_reservation";
                    }
                },
                error);
    }

    PythonSubmissionOutcome submission_outcome(const orvyquant::RiskSubmissionResult &result) {
        if (result) {
            const auto &receipt = result.value();
            return PythonSubmissionOutcome{
                    .accepted = receipt.order_id.has_value(),
                    .order_id = receipt.order_id
                                        ? std::optional{static_cast<std::uint64_t>(
                                                  *receipt.order_id)}
                                        : std::nullopt,
                    .is_new = receipt.is_new,
                    .error_kind = {}};
        }
        return PythonSubmissionOutcome{
                .accepted = false,
                .order_id = std::nullopt,
                .is_new = false,
                .error_kind = risk_submission_error_kind(result.error())};
    }

    /** @brief Converts target admission into owned and stable Python values. */
    PythonTargetAdmissionOutcome target_admission_outcome(
            const orvyquant::Result<orvyquant::TargetOrderAdmissionReceipt,
                                    orvyquant::TargetOrderAdmissionError> &result) {
        if (!result) {
            const auto error_kind = std::visit(
                    []<typename Error>(const Error &error) -> std::string {
                        if constexpr (std::same_as<Error,
                                                   orvyquant::TargetOrderAdmissionFailure>) {
                            return "target_admission";
                        } else {
                            return risk_submission_error_kind(error);
                        }
                    },
                    result.error());
            return PythonTargetAdmissionOutcome{.error_kind = error_kind};
        }

        const auto &receipt = result.value();
        const auto order_id = receipt.admission.order_id
                                      ? std::optional{static_cast<std::uint64_t>(
                                                *receipt.admission.order_id)}
                                      : std::nullopt;
        const auto linked_order_id = receipt.child_link
                                             ? std::optional{static_cast<std::uint64_t>(
                                                       receipt.child_link->order_id())}
                                             : std::nullopt;
        return PythonTargetAdmissionOutcome{
                .accepted = order_id.has_value(),
                .order_id = order_id,
                .is_new = receipt.admission.is_new,
                .child_linked = receipt.child_link.has_value(),
                .child_link_order_id = linked_order_id,
                .error_kind = {}};
    }

    /** @brief Converts the default direct-order batch result to owned Python values. */
    nb::dict intent_batch_outcome(
            const orvyquant::Result<orvyquant::IntentBatchReplayReceipt,
                                    orvyquant::IntentBatchReplayError> &result) {
        nb::dict output;
        set_python_dict_item(output, "succeeded", result.has_value());
        if (!result) {
            const auto error_kind = std::visit(
                    []<typename Error>(const Error &) -> const char * {
                        if constexpr (std::same_as<Error,
                                                   orvyquant::IntentBatchReplayFailure>) {
                            return "batch_preflight";
                        } else if constexpr (std::same_as<Error,
                                                          orvyquant::IntentCoalescingError>) {
                            return "intent_coalescing";
                        } else if constexpr (std::same_as<Error,
                                                          orvyquant::IntentArbitrationError>) {
                            return "intent_arbitration";
                        } else {
                            return "hard_risk_gate";
                        }
                    },
                    result.error());
            set_python_dict_item(output, "error_kind", error_kind);
            set_python_dict_item(output, "submissions", nb::list{});
            set_python_dict_item(output, "preflight_rejections", nb::list{});
            set_python_dict_item(output, "coalesced_representatives", nb::list{});
            set_python_dict_item(output, "arbitration", nb::none());
            return output;
        }

        set_python_dict_item(output, "error_kind", "");
        const auto &receipt = result.value();
        auto submissions = nb::list();
        for (const auto &entry : receipt.submissions) {
            auto item = nb::dict();
            set_python_dict_item(item, "representative_index", entry.representative_index);
            auto provenance = nb::list();
            for (std::size_t index = 0; index < entry.provenance.provenance_index_count(); ++index) {
                provenance.append(entry.provenance.provenance_index_at(index));
            }
            set_python_dict_item(item, "provenance_indices", std::move(provenance));
            set_python_dict_item(item, "result", nb::cast(submission_outcome(entry.result)));
            submissions.append(std::move(item));
        }
        set_python_dict_item(output, "submissions", std::move(submissions));

        auto rejections = nb::list();
        for (const auto &entry : receipt.preflight_rejections) {
            auto item = nb::dict();
            set_python_dict_item(item, "candidate_index", entry.candidate_index);
            set_python_dict_item(item, "error_kind", risk_submission_error_kind(entry.reason));
            rejections.append(std::move(item));
        }
        set_python_dict_item(output, "preflight_rejections", std::move(rejections));
        set_python_dict_item(output, "coalesced_representatives",
                             receipt.coalesced_representatives);

        auto arbitration = nb::dict();
        set_python_dict_item(arbitration, "selected_indices",
                             receipt.arbitration.selected_indices);
        auto diagnostics = nb::list();
        for (const auto &entry : receipt.arbitration.diagnostics) {
            auto item = nb::dict();
            set_python_dict_item(item, "candidate_index", entry.candidate_index);
            set_python_dict_item(
                    item, "reason",
                    entry.reason == orvyquant::IntentArbitrationReason::ConflictWithoutArbitrator
                            ? "conflict_without_arbitrator"
                            : "not_selected_by_arbitrator");
            diagnostics.append(std::move(item));
        }
        set_python_dict_item(arbitration, "diagnostics", std::move(diagnostics));
        set_python_dict_item(output, "arbitration", std::move(arbitration));
        return output;
    }

    /** @brief Exposes one input capability mask without leaking its bit representation. */
    orvyquant::InstrumentReplayCapabilities make_instrument_capabilities(
            const nb::int_ &instrument_id,
            const std::vector<orvyquant::ReplayDataCapability> &values) {
        orvyquant::ReplayDataCapabilitySet mask;
        for (const auto value : values) {
            mask = mask | value;
        }
        return orvyquant::InstrumentReplayCapabilities{
                .instrument_id = orvyquant::InstrumentId{instrument_id_value(instrument_id)},
                .mask = mask};
    }

    /** @brief Creates a checked execution proposal using the ID supplied by replay. */
    orvyquant::Fill make_policy_fill(
            const nb::int_ &execution_id, const nb::int_ &order_id,
            const nb::int_ &instrument_id, const orvyquant::OrderSide side,
            const orvyquant::Price price, const orvyquant::Quantity quantity,
            const orvyquant::MarketTimestamp executed_at) {
        const auto execution = checked_python_unsigned_integer(execution_id);
        const auto order = checked_python_unsigned_integer(order_id);
        if (execution == 0 || order == 0) {
            throw nb::value_error("execution_id and order_id must be positive");
        }
        const auto fill = orvyquant::Fill::from_execution(
                orvyquant::ExecutionId{execution}, orvyquant::OrderId{order},
                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, side,
                price, quantity, executed_at);
        if (!fill) {
            throw nb::value_error("fill quantity must be positive");
        }
        return *fill;
    }

    /** @brief Creates a validated single-constraint rejection decision for Python risk gates. */
    orvyquant::RiskGateDecision reject_risk_candidate(
            const orvyquant::RiskDiagnostic &diagnostic) {
        return orvyquant::RiskGateDecision{
                .disposition = orvyquant::RiskGateDisposition::Rejected,
                .maximum_quantity = std::nullopt,
                .diagnostics = {diagnostic}};
    }

    /** @brief Creates a validated single-constraint quantity-reduction decision. */
    orvyquant::RiskGateDecision reduce_risk_candidate(
            const orvyquant::Quantity maximum_quantity,
            const orvyquant::RiskDiagnostic &diagnostic) {
        return orvyquant::RiskGateDecision{
                .disposition = orvyquant::RiskGateDisposition::Reduced,
                .maximum_quantity = maximum_quantity,
                .diagnostics = {diagnostic}};
    }

    /** @brief Creates a Python report plan after checking its integer fields. */
    policy_detail::ReportDeliveryPlan make_report_delivery_plan(
            const nb::int_ &delay_nanoseconds, const nb::object &ordered_stream,
            const nb::object &route, const nb::int_ &profile_id,
            const nb::int_ &profile_version) {
        const auto delay = checked_python_integer(delay_nanoseconds);
        const auto profile = checked_python_unsigned_integer(profile_id);
        const auto version = checked_python_unsigned_integer(profile_version);
        if (delay < 0 || profile > std::numeric_limits<std::uint32_t>::max() ||
            version > std::numeric_limits<std::uint32_t>::max()) {
            throw nb::value_error("report delay must be nonnegative and profile fields must fit uint32");
        }
        std::optional<std::uint64_t> stream;
        if (!ordered_stream.is_none()) {
            if (!nb::isinstance<nb::int_>(ordered_stream) ||
                nb::isinstance<nb::bool_>(ordered_stream)) {
                throw nb::type_error("ordered_stream must be an integer or None");
            }
            stream = checked_python_unsigned_integer(nb::cast<nb::int_>(ordered_stream));
            if (*stream == 0) {
                throw nb::value_error("ordered_stream must be positive when supplied");
            }
        }
        std::optional<std::uint32_t> route_id;
        if (!route.is_none()) {
            if (!nb::isinstance<nb::int_>(route) || nb::isinstance<nb::bool_>(route)) {
                throw nb::type_error("route must be an integer or None");
            }
            const auto value = checked_python_unsigned_integer(nb::cast<nb::int_>(route));
            if (value == 0 || value > std::numeric_limits<std::uint32_t>::max()) {
                throw nb::value_error("route must be a positive uint32 when supplied");
            }
            route_id = static_cast<std::uint32_t>(value);
        }
        return policy_detail::ReportDeliveryPlan{
                .delay_nanoseconds = delay,
                .ordered_stream = stream,
                .route = route_id,
                .profile_id = static_cast<std::uint32_t>(profile),
                .profile_version = static_cast<std::uint32_t>(version),
        };
    }

    /** @brief Returns stable Python identity data for any native risk candidate source. */
    nb::tuple risk_source_identity(const orvyquant::RiskCandidate &candidate) {
        return std::visit(
                []<typename Source>(const Source &source) -> nb::tuple {
                    if constexpr (std::same_as<Source, orvyquant::OrderSubmissionId>) {
                        return nb::make_tuple("submission", source.sequence,
                                              static_cast<std::uint32_t>(source.submitter));
                    } else {
                        return nb::make_tuple(
                                std::same_as<Source, orvyquant::PositionTargetKey>
                                        ? "position_target"
                                        : "portfolio_target_set",
                                static_cast<std::uint32_t>(source.producer),
                                static_cast<std::uint8_t>(source.owner.kind()),
                                source.owner.value(), static_cast<std::uint64_t>(source.target));
                    }
                },
                candidate.source);
    }

} // namespace

/**
 * @brief Registers OrvyQuant's domain values, replay inputs, and strategy adapter.
 * @note Replay-event constructors retain availability validation to prevent look-ahead.
 *       Strategy callbacks use the same C++ order-admission and event-visibility paths.
 */
// NOLINTNEXTLINE
NB_MODULE(orvyquant, module) {
    module.doc() = "Nanobind access to OrvyQuant replay, accounting, and run results.";

    nb::class_<orvyquant::PriceScale>(module, "PriceScale")
            .def_static("from_decimal_places", &make_price_scale, nb::arg("decimal_places"))
            .def_prop_ro("decimal_places", &orvyquant::PriceScale::decimal_places);

    nb::class_<orvyquant::Price>(module, "Price")
            .def_static(
                    "from_scaled_units",
                    [](const nb::int_ &units) {
                        const auto signed_units = checked_python_integer(units);
                        const auto price = orvyquant::Price::from_scaled_units(signed_units);
                        if (!price) {
                            throw nb::value_error(
                                    "price units are outside the signed 64-bit range");
                        }
                        return *price;
                    },
                    nb::arg("units"),
                    "Create a price from its signed integer units.")
            .def_prop_ro("scaled_units", &orvyquant::Price::scaled_units)
            .def("__repr__", [](const orvyquant::Price &price) {
                return "Price(scaled_units=" + std::to_string(price.scaled_units()) + ")";
            });

    nb::class_<orvyquant::MarketTimestamp>(module, "MarketTimestamp")
            .def_static("from_unix_nanoseconds", &timestamp_from_nanoseconds,
                        nb::arg("unix_nanoseconds"))
            .def_prop_ro("unix_nanoseconds", &timestamp_nanoseconds);

    nb::class_<orvyquant::Quantity>(module, "Quantity")
            .def_static("from_scaled_units", &quantity_from_scaled_units, nb::arg("units"))
            .def_prop_ro("scaled_units", &orvyquant::Quantity::scaled_units);

    nb::enum_<orvyquant::OrderSide>(module, "OrderSide")
            .value("BUY", orvyquant::OrderSide::Buy)
            .value("SELL", orvyquant::OrderSide::Sell);

    nb::enum_<orvyquant::OrderType>(module, "OrderType")
            .value("MARKET", orvyquant::OrderType::Market)
            .value("LIMIT", orvyquant::OrderType::Limit)
            .value("STOP_MARKET", orvyquant::OrderType::StopMarket)
            .value("STOP_LIMIT", orvyquant::OrderType::StopLimit);

    nb::enum_<orvyquant::TimeInForce>(module, "TimeInForce")
            .value("GOOD_TILL_CANCELED", orvyquant::TimeInForce::GoodTillCanceled)
            .value("GOOD_TILL_DATE", orvyquant::TimeInForce::GoodTillDate)
            .value("DAY", orvyquant::TimeInForce::Day)
            .value("IMMEDIATE_OR_CANCEL", orvyquant::TimeInForce::ImmediateOrCancel)
            .value("FILL_OR_KILL", orvyquant::TimeInForce::FillOrKill);

    nb::enum_<orvyquant::StopTriggerSource>(module, "StopTriggerSource")
            .value("TRADE_PRICE", orvyquant::StopTriggerSource::TradePrice)
            .value("EXECUTABLE_QUOTE", orvyquant::StopTriggerSource::ExecutableQuote)
            .value("COMPLETED_BAR_RANGE", orvyquant::StopTriggerSource::CompletedBarRange)
            .value("CUSTOM", orvyquant::StopTriggerSource::Custom);

    nb::class_<orvyquant::StopTriggerDecision>(module, "StopTriggerDecision")
            .def_static("no_trigger", &orvyquant::StopTriggerDecision::no_trigger)
            .def_static("triggered_by", &orvyquant::StopTriggerDecision::triggered_by,
                        nb::arg("observed_price"), nb::arg("trigger_level"))
            .def_prop_ro("observed_price", [](const orvyquant::StopTriggerDecision &decision) {
                return decision.observed_price;
            })
            .def_prop_ro("trigger_level", [](const orvyquant::StopTriggerDecision &decision) {
                return decision.trigger_level;
            })
            .def_prop_ro("should_trigger", [](const orvyquant::StopTriggerDecision &decision) {
                return decision.should_trigger;
            })
            .def_prop_ro("has_trigger_level", [](const orvyquant::StopTriggerDecision &decision) {
                return decision.has_trigger_level;
            })
            .def("triggered", &orvyquant::StopTriggerDecision::triggered);

    nb::enum_<orvyquant::TrailingOffsetKind>(module, "TrailingOffsetKind")
            .value("NONE", orvyquant::TrailingOffsetKind::None)
            .value("ABSOLUTE_PRICE_UNITS", orvyquant::TrailingOffsetKind::AbsolutePriceUnits)
            .value("PERCENTAGE", orvyquant::TrailingOffsetKind::Percentage);

    nb::class_<orvyquant::TrailingStopOffset>(module, "TrailingStopOffset")
            .def_static("absolute", &orvyquant::TrailingStopOffset::absolute,
                        nb::arg("distance"))
            .def_static(
                    "percentage",
                    [](const nb::int_ &numerator, const nb::int_ &denominator) {
                        const auto numerator_value = checked_python_unsigned_integer(numerator);
                        const auto denominator_value = checked_python_unsigned_integer(denominator);
                        if (denominator_value > std::numeric_limits<std::uint32_t>::max()) {
                            throw nb::value_error("percentage denominator must fit uint32");
                        }
                        return orvyquant::TrailingStopOffset::percentage(
                                numerator_value, static_cast<std::uint32_t>(denominator_value));
                    },
                    nb::arg("numerator"), nb::arg("denominator"))
            .def_prop_ro("kind", &orvyquant::TrailingStopOffset::kind)
            .def_prop_ro("numerator", &orvyquant::TrailingStopOffset::numerator)
            .def_prop_ro("denominator", &orvyquant::TrailingStopOffset::denominator)
            .def("trigger_level", &orvyquant::TrailingStopOffset::trigger_level,
                 nb::arg("reference"), nb::arg("side"));

    nb::class_<orvyquant::OrderValidity>(module, "OrderValidity")
            .def_static("good_till_canceled", &orvyquant::OrderValidity::good_till_canceled)
            .def_static("good_till_date", &orvyquant::OrderValidity::good_till_date,
                        nb::arg("expires_at"))
            .def_static("day", &orvyquant::OrderValidity::day)
            .def_static("immediate_or_cancel", &orvyquant::OrderValidity::immediate_or_cancel)
            .def_static("fill_or_kill", &orvyquant::OrderValidity::fill_or_kill)
            .def_prop_ro("time_in_force", &orvyquant::OrderValidity::time_in_force)
            .def_prop_ro("expires_at", &orvyquant::OrderValidity::expires_at);

    nb::class_<orvyquant::OrderRequest>(module, "OrderRequest")
            .def_static(
                    "market",
                    [](const nb::int_ &instrument_id, const orvyquant::OrderSide side,
                       const orvyquant::Quantity quantity,
                       const orvyquant::OrderValidity validity) {
                        return orvyquant::OrderRequest::market(
                                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, side,
                                quantity, validity);
                    },
                    nb::arg("instrument_id"), nb::arg("side"), nb::arg("quantity"),
                    nb::arg("validity") = orvyquant::OrderValidity::good_till_canceled())
            .def_static(
                    "limit",
                    [](const nb::int_ &instrument_id, const orvyquant::OrderSide side,
                       const orvyquant::Quantity quantity, const orvyquant::Price price,
                       const orvyquant::OrderValidity validity) {
                        return orvyquant::OrderRequest::limit(
                                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, side,
                                quantity, price, validity);
                    },
                    nb::arg("instrument_id"), nb::arg("side"), nb::arg("quantity"),
                    nb::arg("limit_price"),
                    nb::arg("validity") = orvyquant::OrderValidity::good_till_canceled())
            .def_static(
                    "stop_market",
                    [](const nb::int_ &instrument_id, const orvyquant::OrderSide side,
                       const orvyquant::Quantity quantity, const orvyquant::Price stop_price,
                       const orvyquant::StopTriggerSource trigger_source,
                       const orvyquant::OrderValidity validity) {
                        return orvyquant::OrderRequest::stop_market(
                                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, side,
                                quantity, stop_price, trigger_source, validity);
                    },
                    nb::arg("instrument_id"), nb::arg("side"), nb::arg("quantity"),
                    nb::arg("stop_price"), nb::arg("trigger_source"),
                    nb::arg("validity") = orvyquant::OrderValidity::good_till_canceled())
            .def_static(
                    "stop_limit",
                    [](const nb::int_ &instrument_id, const orvyquant::OrderSide side,
                       const orvyquant::Quantity quantity, const orvyquant::Price stop_price,
                       const orvyquant::Price limit_price,
                       const orvyquant::StopTriggerSource trigger_source,
                       const orvyquant::OrderValidity validity) {
                        return orvyquant::OrderRequest::stop_limit(
                                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, side,
                                quantity, stop_price, limit_price, trigger_source, validity);
                    },
                    nb::arg("instrument_id"), nb::arg("side"), nb::arg("quantity"),
                    nb::arg("stop_price"), nb::arg("limit_price"),
                    nb::arg("trigger_source"),
                    nb::arg("validity") = orvyquant::OrderValidity::good_till_canceled())
            .def_static(
                    "trailing_stop_market",
                    [](const nb::int_ &instrument_id, const orvyquant::OrderSide side,
                       const orvyquant::Quantity quantity,
                       const orvyquant::StopTriggerSource trigger_source,
                       const orvyquant::TrailingStopOffset offset,
                       const orvyquant::OrderValidity validity) {
                        return orvyquant::OrderRequest::trailing_stop_market(
                                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, side,
                                quantity, trigger_source, offset, validity);
                    },
                    nb::arg("instrument_id"), nb::arg("side"), nb::arg("quantity"),
                    nb::arg("trigger_source"), nb::arg("offset"),
                    nb::arg("validity") = orvyquant::OrderValidity::good_till_canceled())
            .def_static(
                    "trailing_stop_limit",
                    [](const nb::int_ &instrument_id, const orvyquant::OrderSide side,
                       const orvyquant::Quantity quantity, const orvyquant::Price limit_price,
                       const orvyquant::StopTriggerSource trigger_source,
                       const orvyquant::TrailingStopOffset offset,
                       const orvyquant::OrderValidity validity) {
                        return orvyquant::OrderRequest::trailing_stop_limit(
                                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, side,
                                quantity, limit_price, trigger_source, offset, validity);
                    },
                    nb::arg("instrument_id"), nb::arg("side"), nb::arg("quantity"),
                    nb::arg("limit_price"), nb::arg("trigger_source"), nb::arg("offset"),
                    nb::arg("validity") = orvyquant::OrderValidity::good_till_canceled())
            .def_prop_ro("instrument_id", [](const orvyquant::OrderRequest &request) {
                return static_cast<std::uint32_t>(request.instrument_id());
            })
            .def_prop_ro("side", &orvyquant::OrderRequest::side)
            .def_prop_ro("quantity", &orvyquant::OrderRequest::quantity)
            .def_prop_ro("type", &orvyquant::OrderRequest::type)
            .def_prop_ro("limit_price", &orvyquant::OrderRequest::limit_price)
            .def_prop_ro("stop_price", &orvyquant::OrderRequest::stop_price)
            .def_prop_ro("stop_trigger_source", &orvyquant::OrderRequest::stop_trigger_source)
            .def_prop_ro("trailing_offset", &orvyquant::OrderRequest::trailing_offset)
            .def_prop_ro("is_trailing", &orvyquant::OrderRequest::is_trailing)
            .def_prop_ro("reduce_only", &orvyquant::OrderRequest::reduce_only)
            .def_prop_ro("time_in_force", &orvyquant::OrderRequest::time_in_force)
            .def_prop_ro("expires_at", &orvyquant::OrderRequest::expires_at)
            .def("with_reduce_only", &orvyquant::OrderRequest::with_reduce_only, nb::arg("enabled") = true);

    nb::class_<orvyquant::OrderSubmissionId>(module, "OrderSubmissionId")
            .def(nb::new_(&make_submission_id), nb::arg("sequence"), nb::arg("submitter"))
            .def_prop_ro("sequence", [](const orvyquant::OrderSubmissionId &key) {
                return key.sequence;
            })
            .def_prop_ro("submitter", [](const orvyquant::OrderSubmissionId &key) {
                return static_cast<std::uint32_t>(key.submitter);
            });

    nb::class_<orvyquant::IntentTimes>(module, "IntentTimes")
            .def_static("make", &make_intent_times, nb::arg("known_at"),
                        nb::arg("effective_at"))
            .def_ro("known_at", &orvyquant::IntentTimes::known_at)
            .def_ro("effective_at", &orvyquant::IntentTimes::effective_at);

    nb::enum_<orvyquant::TargetOwnerKind>(module, "TargetOwnerKind")
            .value("ACCOUNT", orvyquant::TargetOwnerKind::Account)
            .value("PORTFOLIO", orvyquant::TargetOwnerKind::Portfolio);

    nb::class_<orvyquant::PositionTargetKey>(module, "PositionTargetKey")
            .def(nb::new_(&make_position_target_key), nb::arg("producer_id"),
                 nb::arg("owner_kind"), nb::arg("owner_id"), nb::arg("target_id"))
            .def_prop_ro("producer_id", [](const orvyquant::PositionTargetKey &key) {
                return static_cast<std::uint32_t>(key.producer);
            })
            .def_prop_ro("owner_kind", [](const orvyquant::PositionTargetKey &key) {
                return key.owner.kind();
            })
            .def_prop_ro("owner_id", [](const orvyquant::PositionTargetKey &key) {
                return key.owner.value();
            })
            .def_prop_ro("target_id", [](const orvyquant::PositionTargetKey &key) {
                return static_cast<std::uint64_t>(key.target);
            });

    nb::class_<orvyquant::IntentRevision>(module, "IntentRevision")
            .def(nb::new_(&make_intent_revision), nb::arg("value"))
            .def_prop_ro("value", &orvyquant::IntentRevision::value);

    nb::class_<orvyquant::ExecutionProfileId>(module, "ExecutionProfileId")
            .def(nb::new_(&make_execution_profile_id), nb::arg("value"))
            .def_prop_ro("value", &orvyquant::ExecutionProfileId::value);

    nb::class_<orvyquant::TargetOrderCandidate>(module, "TargetOrderCandidate")
            .def_static("make", &make_target_order_candidate, nb::arg("request"),
                        nb::arg("profile_id"), nb::arg("target_key"), nb::arg("revision"))
            .def_prop_ro("request", &orvyquant::TargetOrderCandidate::request)
            .def_prop_ro("profile_id", &orvyquant::TargetOrderCandidate::execution_profile)
            .def_prop_ro("target_key", &orvyquant::TargetOrderCandidate::target_key)
            .def_prop_ro("revision", &orvyquant::TargetOrderCandidate::revision);

    nb::class_<orvyquant::DirectOrderIntent>(module, "DirectOrderIntent")
            .def(nb::new_([](const orvyquant::OrderSubmissionId submission_id,
                             const orvyquant::IntentTimes timing,
                             const orvyquant::OrderRequest &request) {
                     return orvyquant::DirectOrderIntent{
                             .submission_id = submission_id,
                             .timing = timing,
                             .request = request};
                 }),
                 nb::arg("submission_id"), nb::arg("timing"), nb::arg("request"))
            .def_ro("submission_id", &orvyquant::DirectOrderIntent::submission_id)
            .def_ro("timing", &orvyquant::DirectOrderIntent::timing)
            .def_ro("request", &orvyquant::DirectOrderIntent::request);

    nb::class_<orvyquant::IntentConflictPair>(module, "IntentConflictPair")
            .def(nb::new_(&make_intent_conflict), nb::arg("first"), nb::arg("second"))
            .def_ro("first", &orvyquant::IntentConflictPair::first)
            .def_ro("second", &orvyquant::IntentConflictPair::second);

    nb::class_<orvyquant::OrderCancelRequestId>(module, "OrderCancelRequestId")
            .def(nb::new_(&make_cancel_id), nb::arg("sequence"), nb::arg("submitter"))
            .def_prop_ro("sequence", [](const orvyquant::OrderCancelRequestId &key) {
                return key.sequence;
            })
            .def_prop_ro("submitter", [](const orvyquant::OrderCancelRequestId &key) {
                return static_cast<std::uint32_t>(key.submitter);
            });

    nb::class_<orvyquant::OcoGroupDefinition>(module, "OcoGroupDefinition")
            .def(nb::new_([](const nb::int_ &group_id,
                             const nb::int_ &instrument_id,
                             const orvyquant::OrderSide side,
                             const orvyquant::Quantity maximum_fill,
                             const bool reduce_only) {
                     return orvyquant::OcoGroupDefinition{
                             .id = make_order_group_id(group_id),
                             .instrument_id = orvyquant::InstrumentId{
                                     instrument_id_value(instrument_id)},
                             .side = side,
                             .maximum_fill = maximum_fill,
                             .reduce_only = reduce_only,
                             .deferred_activation = false};
                 }),
                 nb::arg("id"), nb::arg("instrument_id"), nb::arg("side"),
                 nb::arg("maximum_fill"), nb::arg("reduce_only") = false)
            .def_prop_ro("id", [](const orvyquant::OcoGroupDefinition &group) {
                return static_cast<std::uint64_t>(group.id);
            })
            .def_prop_ro("instrument_id", [](const orvyquant::OcoGroupDefinition &group) {
                return static_cast<std::uint32_t>(group.instrument_id);
            })
            .def_ro("side", &orvyquant::OcoGroupDefinition::side)
            .def_ro("maximum_fill", &orvyquant::OcoGroupDefinition::maximum_fill)
            .def_ro("reduce_only", &orvyquant::OcoGroupDefinition::reduce_only);

    nb::class_<orvyquant::BracketDefinition>(module, "BracketDefinition")
            .def(nb::new_([](const nb::int_ &group_id,
                             const nb::int_ &parent_order_id,
                             const orvyquant::OrderSubmissionId first_exit_key,
                             const orvyquant::OrderRequest &first_exit,
                             const orvyquant::OrderSubmissionId second_exit_key,
                             const orvyquant::OrderRequest &second_exit) {
                     return orvyquant::BracketDefinition{
                             make_order_group_id(group_id), make_order_id(parent_order_id), first_exit_key, first_exit,
                             second_exit_key, second_exit};
                 }),
                 nb::arg("id"), nb::arg("parent_order_id"), nb::arg("first_exit_key"),
                 nb::arg("first_exit"), nb::arg("second_exit_key"), nb::arg("second_exit"));

    nb::enum_<orvyquant::OrderStatus>(module, "OrderStatus")
            .value("PENDING_ACCEPTANCE", orvyquant::OrderStatus::PendingAcceptance)
            .value("WORKING", orvyquant::OrderStatus::Working)
            .value("PARTIALLY_FILLED", orvyquant::OrderStatus::PartiallyFilled)
            .value("FILLED", orvyquant::OrderStatus::Filled)
            .value("CANCELED", orvyquant::OrderStatus::Canceled)
            .value("REJECTED", orvyquant::OrderStatus::Rejected)
            .value("EXPIRED", orvyquant::OrderStatus::Expired)
            .value("TRIGGERED", orvyquant::OrderStatus::Triggered)
            .value("PENDING_CANCEL", orvyquant::OrderStatus::PendingCancel)
            .value("CONTINGENT", orvyquant::OrderStatus::Contingent);

    nb::class_<orvyquant::WorkingOrder>(module, "WorkingOrder")
            .def_prop_ro("id", [](const orvyquant::WorkingOrder &order) {
                return static_cast<std::uint64_t>(order.id());
            })
            .def_prop_ro("request", &orvyquant::WorkingOrder::request)
            .def_prop_ro("status", &orvyquant::WorkingOrder::status)
            .def_prop_ro("filled_quantity", &orvyquant::WorkingOrder::filled_quantity)
            .def_prop_ro("open_quantity", &orvyquant::WorkingOrder::open_quantity);

    nb::enum_<orvyquant::PositionSide>(module, "PositionSide")
            .value("FLAT", orvyquant::PositionSide::Flat)
            .value("LONG", orvyquant::PositionSide::Long)
            .value("SHORT", orvyquant::PositionSide::Short);

    nb::class_<orvyquant::Money>(module, "Money")
            .def_static("from_scaled_units", &make_money, nb::arg("currency_id"),
                        nb::arg("units"), nb::arg("decimal_places"))
            .def_prop_ro("scaled_units", &orvyquant::Money::scaled_units)
            .def_prop_ro("currency_id", [](const orvyquant::Money &money) {
                return static_cast<std::uint32_t>(money.currency_id());
            })
            .def_prop_ro("decimal_places", &orvyquant::Money::decimal_places);

    nb::class_<orvyquant::CashPosting>(module, "CashPosting")
            .def_static("for_execution", &make_execution_cash_posting, nb::arg("amount"),
                        nb::arg("execution_id"), nb::arg("posting_time"))
            .def_ro("amount", &orvyquant::CashPosting::amount)
            .def_ro("posting_time", &orvyquant::CashPosting::posting_time);

    nb::class_<orvyquant::FeePosting>(module, "FeePosting")
            .def_static("for_order", &make_order_fee_posting, nb::arg("amount"),
                        nb::arg("posting_time"), nb::arg("order_id"), nb::arg("category_id"))
            .def_ro("amount", &orvyquant::FeePosting::amount)
            .def_ro("posting_time", &orvyquant::FeePosting::posting_time)
            .def_prop_ro("order_id", [](const orvyquant::FeePosting &fee) {
                const auto id = fee.order_id();
                return id ? std::optional{static_cast<std::uint64_t>(*id)} : std::nullopt;
            })
            .def_prop_ro("submission_id", [](const orvyquant::FeePosting &fee) -> nb::object {
                const auto id = fee.submission_id();
                if (!id) {
                    return nb::none();
                }
                return nb::cast(nb::make_tuple(id->sequence,
                                               static_cast<std::uint32_t>(id->submitter)));
            })
            .def_prop_ro("category_id", [](const orvyquant::FeePosting &fee) {
                return static_cast<std::uint32_t>(fee.category_id);
            });

    nb::class_<orvyquant::Position>(module, "Position")
            .def_static("from_parts", [](const nb::int_ &instrument_id, const orvyquant::PositionSide side, const orvyquant::Quantity quantity) {
                            const auto id = orvyquant::InstrumentId{
                                    instrument_id_value(instrument_id)};
                            auto position = orvyquant::Position{id};
                            if (quantity.scaled_units() == 0) {
                                if (side != orvyquant::PositionSide::Flat) {
                                    throw nb::value_error("a zero quantity must have flat side");
                                }
                                return position;
                            }
                            if (side == orvyquant::PositionSide::Flat ||
                                !position.apply_adjustment(side, quantity)) {
                                throw nb::value_error("position parts are inconsistent");
                            }
                            return position; }, nb::arg("instrument_id"), nb::arg("side"), nb::arg("quantity"))
            .def_prop_ro("instrument_id", [](const orvyquant::Position &position) { return static_cast<std::uint32_t>(position.instrument_id()); })
            .def_prop_ro("side", &orvyquant::Position::side)
            .def_prop_ro("quantity", &orvyquant::Position::quantity);

    nb::class_<orvyquant::Fill>(module, "Fill")
            .def_static("from_execution", &make_policy_fill,
                        nb::arg("execution_id"), nb::arg("order_id"),
                        nb::arg("instrument_id"), nb::arg("side"), nb::arg("price"),
                        nb::arg("quantity"), nb::arg("executed_at"),
                        "Create one execution proposal using the ID supplied by replay.")
            .def_prop_ro("execution_id", [](const orvyquant::Fill &fill) {
                return static_cast<std::uint64_t>(fill.execution_id());
            })
            .def_prop_ro("order_id", [](const orvyquant::Fill &fill) {
                return static_cast<std::uint64_t>(fill.order_id());
            })
            .def_prop_ro("instrument_id", [](const orvyquant::Fill &fill) {
                return static_cast<std::uint32_t>(fill.instrument_id());
            })
            .def_prop_ro("side", &orvyquant::Fill::side)
            .def_prop_ro("price", &orvyquant::Fill::price)
            .def_prop_ro("quantity", &orvyquant::Fill::quantity)
            .def_prop_ro("executed_at", &orvyquant::Fill::executed_at);

    nb::class_<policy_detail::OrderAcceptanceCutoffView>(module, "OrderAcceptanceCutoff")
            .def("includes", [](const policy_detail::OrderAcceptanceCutoffView &cutoff, const nb::int_ &order_id) { return cutoff.includes(checked_python_unsigned_integer(order_id)); }, nb::arg("order_id"));

    nb::class_<orvyquant::RiskCandidate>(module, "RiskCandidate")
            .def_prop_ro("request", [](const orvyquant::RiskCandidate &candidate) {
                return candidate.request;
            })
            .def_prop_ro("source_identity", &risk_source_identity);

    nb::class_<policy_detail::RiskSnapshotView>(module, "RiskSnapshot")
            .def_prop_ro("as_of", &policy_detail::RiskSnapshotView::as_of)
            .def("cash", [](const policy_detail::RiskSnapshotView &snapshot, const nb::int_ &currency_id) { return snapshot.cash(static_cast<std::uint32_t>(
                                                                                                                    currency_id_value(currency_id))); }, nb::arg("currency_id"))
            .def("position", [](const policy_detail::RiskSnapshotView &snapshot, const nb::int_ &instrument_id) { return snapshot.position(instrument_id_value(instrument_id)); }, nb::arg("instrument_id"))
            .def("order", [](const policy_detail::RiskSnapshotView &snapshot, const nb::int_ &order_id) { return snapshot.order(checked_python_unsigned_integer(order_id)); }, nb::arg("order_id"));

    nb::class_<orvyquant::RiskDiagnostic>(module, "RiskDiagnostic")
            .def_static("make", [](const nb::int_ &constraint_id, const nb::int_ &reason_code) {
                const auto constraint = checked_python_unsigned_integer(constraint_id);
                const auto reason = checked_python_unsigned_integer(reason_code);
                if (constraint == 0 || reason == 0 ||
                    constraint > std::numeric_limits<std::uint32_t>::max() ||
                    reason > std::numeric_limits<std::uint32_t>::max()) {
                    throw nb::value_error("risk diagnostic IDs must be positive uint32 values");
                }
                return orvyquant::RiskDiagnostic{
                        .constraint_id = orvyquant::RiskConstraintId{
                                static_cast<std::uint32_t>(constraint)},
                        .reason_code = orvyquant::RiskReasonCode{
                                static_cast<std::uint32_t>(reason)}}; }, nb::arg("constraint_id"), nb::arg("reason_code"))
            .def_prop_ro("constraint_id", [](const orvyquant::RiskDiagnostic &diagnostic) { return static_cast<std::uint32_t>(diagnostic.constraint_id); })
            .def_prop_ro("reason_code", [](const orvyquant::RiskDiagnostic &diagnostic) { return static_cast<std::uint32_t>(diagnostic.reason_code); });

    nb::enum_<orvyquant::RiskGateDisposition>(module, "RiskGateDisposition")
            .value("ALLOWED", orvyquant::RiskGateDisposition::Allowed)
            .value("REJECTED", orvyquant::RiskGateDisposition::Rejected)
            .value("REDUCED", orvyquant::RiskGateDisposition::Reduced);

    nb::class_<orvyquant::RiskGateDecision>(module, "RiskGateDecision")
            .def_static("allow", [] {
                return orvyquant::RiskGateDecision{
                        .disposition = orvyquant::RiskGateDisposition::Allowed,
                        .maximum_quantity = std::nullopt,
                        .diagnostics = {}};
            })
            .def_static("reject", &reject_risk_candidate, nb::arg("diagnostic"))
            .def_static("reduce_to", &reduce_risk_candidate, nb::arg("maximum_quantity"), nb::arg("diagnostic"))
            .def_prop_ro("disposition", [](const orvyquant::RiskGateDecision &decision) {
                return decision.disposition;
            })
            .def_prop_ro("maximum_quantity", [](const orvyquant::RiskGateDecision &decision) {
                return decision.maximum_quantity;
            })
            .def_prop_ro("diagnostics", [](const orvyquant::RiskGateDecision &decision) {
                return decision.diagnostics;
            });

    nb::class_<policy_detail::InstrumentTermsView>(module, "InstrumentTermsView")
            .def_ro("instrument_id", &policy_detail::InstrumentTermsView::instrument_id)
            .def_ro("asset_class", &policy_detail::InstrumentTermsView::asset_class)
            .def_ro("pricing_currency_id", &policy_detail::InstrumentTermsView::pricing_currency_id)
            .def_ro("price_decimal_places", &policy_detail::InstrumentTermsView::price_decimal_places)
            .def_ro("quantity_unit_id", &policy_detail::InstrumentTermsView::quantity_unit_id)
            .def_ro("quantity_decimal_places", &policy_detail::InstrumentTermsView::quantity_decimal_places)
            .def_ro("tick_size", &policy_detail::InstrumentTermsView::tick_size)
            .def_ro("quantity_increment", &policy_detail::InstrumentTermsView::quantity_increment)
            .def_ro("version", &policy_detail::InstrumentTermsView::version)
            .def_ro("known_at", &policy_detail::InstrumentTermsView::known_at)
            .def_ro("effective_at", &policy_detail::InstrumentTermsView::effective_at);

    nb::class_<orvyquant::CapitalReservation>(module, "CapitalReservation")
            .def_prop_ro("order_id", [](const orvyquant::CapitalReservation &reserve) {
                return static_cast<std::uint64_t>(reserve.order_id);
            })
            .def_ro("amount", &orvyquant::CapitalReservation::amount);

    nb::class_<policy_detail::CapitalExecutionSnapshotView>(module, "CapitalExecutionSnapshot")
            .def_ro("as_of", &policy_detail::CapitalExecutionSnapshotView::as_of)
            .def_ro("settled_cash", &policy_detail::CapitalExecutionSnapshotView::settled_cash)
            .def_ro("positions", &policy_detail::CapitalExecutionSnapshotView::positions)
            .def_ro("reserves", &policy_detail::CapitalExecutionSnapshotView::reserves);

    nb::class_<policy_detail::CapitalExecutionCandidateView>(module, "CapitalExecutionCandidate")
            .def_ro("fill", &policy_detail::CapitalExecutionCandidateView::fill)
            .def_ro("trade_cash", &policy_detail::CapitalExecutionCandidateView::trade_cash)
            .def_ro("fees", &policy_detail::CapitalExecutionCandidateView::fees)
            .def_ro("instrument_terms", &policy_detail::CapitalExecutionCandidateView::instrument_terms);

    nb::enum_<orvyquant::CapitalExecutionAction>(module, "CapitalExecutionAction")
            .value("ACCEPT", orvyquant::CapitalExecutionAction::Accept)
            .value("REJECT", orvyquant::CapitalExecutionAction::Reject)
            .value("REDUCE_AND_CANCEL_REMAINDER",
                   orvyquant::CapitalExecutionAction::ReduceAndCancelRemainder);

    nb::class_<orvyquant::CapitalExecutionDecision>(module, "CapitalExecutionDecision")
            .def_static("accept", &orvyquant::CapitalExecutionDecision::accept)
            .def_static("reject", [] {
                return orvyquant::CapitalExecutionDecision{
                        .action = orvyquant::CapitalExecutionAction::Reject,
                        .accepted_quantity = std::nullopt,
                        .diagnostic = std::nullopt};
            })
            .def_static("reduce_to", [](const orvyquant::Quantity quantity) { return orvyquant::CapitalExecutionDecision::reduce_to(quantity); }, nb::arg("quantity"))
            .def_prop_ro("action", [](const orvyquant::CapitalExecutionDecision &decision) { return decision.action; })
            .def_prop_ro("accepted_quantity", [](const orvyquant::CapitalExecutionDecision &decision) { return decision.accepted_quantity; });

    nb::enum_<orvyquant::OrderReportKind>(module, "OrderReportKind")
            .value("ACKNOWLEDGEMENT", orvyquant::OrderReportKind::Acknowledgement)
            .value("EXECUTION", orvyquant::OrderReportKind::Execution)
            .value("ORDER_STATE", orvyquant::OrderReportKind::OrderState)
            .value("CANCELLATION", orvyquant::OrderReportKind::Cancellation);

    nb::class_<orvyquant::ReportDeliveryRequest>(module, "ReportDeliveryRequest")
            .def_ro("kind", &orvyquant::ReportDeliveryRequest::kind)
            .def_ro("created_at", &orvyquant::ReportDeliveryRequest::created_at)
            .def_prop_ro("instrument_id", [](const orvyquant::ReportDeliveryRequest &request) {
                return static_cast<std::uint32_t>(request.instrument_id);
            })
            .def_prop_ro("order_id", [](const orvyquant::ReportDeliveryRequest &request) {
                return request.order_id
                               ? std::optional{static_cast<std::uint64_t>(*request.order_id)}
                               : std::nullopt;
            })
            .def_prop_ro("execution_id", [](const orvyquant::ReportDeliveryRequest &request) {
                return request.execution_id
                               ? std::optional{static_cast<std::uint64_t>(*request.execution_id)}
                               : std::nullopt;
            });

    nb::class_<policy_detail::ReportDeliveryPlan>(module, "ReportDeliveryPlan")
            .def(nb::new_(&make_report_delivery_plan), nb::arg("delay_nanoseconds"),
                 nb::arg("ordered_stream") = nb::none(), nb::arg("route") = nb::none(),
                 nb::arg("profile_id") = 0, nb::arg("profile_version") = 0)
            .def_ro("delay_nanoseconds", &policy_detail::ReportDeliveryPlan::delay_nanoseconds)
            .def_ro("ordered_stream", &policy_detail::ReportDeliveryPlan::ordered_stream)
            .def_ro("route", &policy_detail::ReportDeliveryPlan::route)
            .def_ro("profile_id", &policy_detail::ReportDeliveryPlan::profile_id)
            .def_ro("profile_version", &policy_detail::ReportDeliveryPlan::profile_version);

    nb::class_<PythonPostedTrade>(module, "PostedTrade")
            .def_ro("fill", &PythonPostedTrade::fill)
            .def_ro("cash_posting", &PythonPostedTrade::cash_posting)
            .def_ro("fees", &PythonPostedTrade::fees)
            .def_ro("accounting_sequence", &PythonPostedTrade::accounting_sequence);

    nb::enum_<orvyquant::CostBasisError>(module, "CostBasisError")
            .value("WRONG_THREAD", orvyquant::CostBasisError::WrongThread)
            .value("INVALID_QUANTITY_SCALE", orvyquant::CostBasisError::InvalidQuantityScale)
            .value("INVALID_ORDER_SIDE", orvyquant::CostBasisError::InvalidOrderSide)
            .value("QUANTITY_OUT_OF_RANGE", orvyquant::CostBasisError::QuantityOutOfRange)
            .value("STALE_PROPOSAL", orvyquant::CostBasisError::StaleProposal)
            .value("STORAGE_OUT_OF_RANGE", orvyquant::CostBasisError::StorageOutOfRange)
            .value("INVALID_POLICY_PROPOSAL", orvyquant::CostBasisError::InvalidPolicyProposal);

    nb::class_<orvyquant::CostBasisInput>(module, "CostBasisInput")
            .def(nb::new_([](orvyquant::Fill fill,
                             const nb::int_ &pricing_currency_id,
                             const orvyquant::PriceScale price_scale,
                             const nb::int_ &quantity_decimal_places) {
                     const auto scale = checked_python_unsigned_integer(quantity_decimal_places);
                     if (scale > orvyquant::max_quantity_decimal_places) {
                         throw nb::value_error("quantity_decimal_places must be between 0 and 18");
                     }
                     return orvyquant::CostBasisInput{
                             .fill = std::move(fill),
                             .pricing_currency = currency_id_value(pricing_currency_id),
                             .price_scale = price_scale,
                             .quantity_decimal_places = static_cast<std::uint8_t>(scale)};
                 }),
                 nb::arg("fill"), nb::arg("pricing_currency_id"), nb::arg("price_scale"),
                 nb::arg("quantity_decimal_places"))
            .def_prop_ro("fill", [](const orvyquant::CostBasisInput &input) {
                return input.fill;
            })
            .def_prop_ro("pricing_currency_id", [](const orvyquant::CostBasisInput &input) {
                return static_cast<std::uint32_t>(input.pricing_currency);
            })
            .def_prop_ro("price_scale", [](const orvyquant::CostBasisInput &input) {
                return input.price_scale;
            })
            .def_prop_ro("quantity_decimal_places", [](const orvyquant::CostBasisInput &input) {
                return input.quantity_decimal_places;
            });

    nb::class_<policy_detail::TransactionalCostBasisModelAdapter>(
            module, "TransactionalCostBasisModelAdapter")
            .def(nb::init<nb::object>(), nb::arg("model"))
            .def_prop_ro("state", &policy_detail::TransactionalCostBasisModelAdapter::state_snapshot);

    nb::class_<PythonCostBasisOutcome>(module, "CostBasisOutcome")
            .def_ro("succeeded", &PythonCostBasisOutcome::succeeded)
            .def_ro("error_kind", &PythonCostBasisOutcome::error_kind);

    nb::class_<PythonPortfolioLedger>(module, "PortfolioLedger")
            .def(nb::init<>())
            .def("open_cash_balance", &PythonPortfolioLedger::open_cash_balance,
                 nb::arg("opening"))
            .def("apply_trade_with_cost_basis",
                 &PythonPortfolioLedger::apply_trade_with_cost_basis,
                 nb::arg("model"), nb::arg("input"), nb::arg("cash_posting"),
                 nb::arg("fees") = std::vector<orvyquant::FeePosting>{})
            .def("register_scale_metadata", &PythonPortfolioLedger::register_scale_metadata,
                 nb::arg("instrument_id"), nb::arg("pricing_currency_id"),
                 nb::arg("price_decimal_places"), nb::arg("quantity_unit_id"),
                 nb::arg("quantity_decimal_places"), nb::arg("effective_at"),
                 nb::arg("known_at"))
            .def("register_custom_terms", &PythonPortfolioLedger::register_custom_terms,
                 nb::arg("instrument_id"), nb::arg("pricing_currency_id"),
                 nb::arg("price_decimal_places"), nb::arg("quantity_unit_id"),
                 nb::arg("quantity_decimal_places"), nb::arg("family_key"),
                 nb::arg("normalized_metadata"), nb::arg("effective_at"),
                 nb::arg("known_at"))
            .def("cash", &PythonPortfolioLedger::cash, nb::arg("currency_id"))
            .def("cash_balances", &PythonPortfolioLedger::cash_balances)
            .def("positions", &PythonPortfolioLedger::positions)
            .def("posted_trades", &PythonPortfolioLedger::posted_trades);

    nb::class_<orvyquant::OrderUpdate>(module, "OrderUpdate")
            .def_prop_ro("order_id", [](const orvyquant::OrderUpdate &update) {
                const auto id = update.order_id();
                return id ? std::optional{static_cast<std::uint64_t>(*id)} : std::nullopt;
            })
            .def_prop_ro("instrument_id", [](const orvyquant::OrderUpdate &update) {
                return static_cast<std::uint32_t>(update.instrument_id());
            })
            .def_prop_ro("status", &orvyquant::OrderUpdate::status)
            .def_prop_ro("effective_at", &orvyquant::OrderUpdate::effective_at)
            .def_prop_ro("filled_quantity", &orvyquant::OrderUpdate::filled_quantity)
            .def_prop_ro("open_quantity", &orvyquant::OrderUpdate::open_quantity);

    nb::enum_<orvyquant::StrategyLifecyclePhase>(module, "StrategyLifecyclePhase")
            .value("STARTING", orvyquant::StrategyLifecyclePhase::Starting)
            .value("FINISHING", orvyquant::StrategyLifecyclePhase::Finishing);

    nb::enum_<orvyquant::StrategyEventKind>(module, "StrategyEventKind")
            .value("MARKET_EVENT", orvyquant::StrategyEventKind::MarketEvent)
            .value("BAR_EVENT", orvyquant::StrategyEventKind::BarEvent)
            .value("BAR_OPEN_EVENT", orvyquant::StrategyEventKind::BarOpenEvent)
            .value("QUOTE_EVENT", orvyquant::StrategyEventKind::QuoteEvent)
            .value("TRADE_PRINT_EVENT", orvyquant::StrategyEventKind::TradePrintEvent)
            .value("DEPTH_FRAME", orvyquant::StrategyEventKind::DepthFrame)
            .value("FILL", orvyquant::StrategyEventKind::Fill)
            .value("ORDER_UPDATE", orvyquant::StrategyEventKind::OrderUpdate)
            .value("FEE_POSTING", orvyquant::StrategyEventKind::FeePosting)
            .value("ORDER_CANCEL_REPORT", orvyquant::StrategyEventKind::OrderCancelReport)
            .value("INSTRUMENT_LIFECYCLE", orvyquant::StrategyEventKind::InstrumentLifecycle)
            .value("CASH_TRANSFER", orvyquant::StrategyEventKind::CashTransfer);

    nb::class_<orvyquant::StrategyEventSubscription>(module, "StrategyEventSubscription")
            .def(nb::new_([](const orvyquant::StrategyEventKind kind,
                             const nb::object &instrument_id) {
                     if (instrument_id.is_none()) {
                         return orvyquant::StrategyEventSubscription{
                                 .kind = kind, .instrument_id = std::nullopt};
                     }
                     const auto id = nb::cast<nb::int_>(instrument_id);
                     return orvyquant::StrategyEventSubscription{
                             .kind = kind,
                             .instrument_id = orvyquant::InstrumentId{
                                     instrument_id_value(id)}};
                 }),
                 nb::arg("kind"), nb::arg("instrument_id") = nb::none());

    nb::class_<orvyquant::StrategySubscriptions>(module, "StrategySubscriptions")
            .def_static("all", &orvyquant::StrategySubscriptions::all)
            .def_static("none", &orvyquant::StrategySubscriptions::none)
            .def_static("only", [](const std::vector<orvyquant::StrategyEventSubscription> &items) { return orvyquant::StrategySubscriptions::only(
                                                                                                             std::vector<orvyquant::StrategyEventSubscription>{items}); }, nb::arg("subscriptions"));

    nb::enum_<orvyquant::ReplayDataCapability>(module, "ReplayDataCapability")
            .value("NONE", orvyquant::ReplayDataCapability::None)
            .value("COMPLETED_BARS", orvyquant::ReplayDataCapability::CompletedBars)
            .value("TOP_OF_BOOK_QUOTES", orvyquant::ReplayDataCapability::TopOfBookQuotes)
            .value("TRADE_PRINTS", orvyquant::ReplayDataCapability::TradePrints)
            .value("DEPTH_BOOKS", orvyquant::ReplayDataCapability::DepthBooks)
            .value("MARKET_OBSERVATIONS", orvyquant::ReplayDataCapability::MarketObservations)
            .value("BAR_OPEN_EVENTS", orvyquant::ReplayDataCapability::BarOpenEvents)
            .value("INSTRUMENT_LIFECYCLE_EVENTS",
                   orvyquant::ReplayDataCapability::InstrumentLifecycleEvents);

    nb::class_<orvyquant::InstrumentReplayCapabilities>(module, "InstrumentReplayCapabilities")
            .def(nb::new_(&make_instrument_capabilities), nb::arg("instrument_id"),
                 nb::arg("capabilities"))
            .def_prop_ro("instrument_id", [](const orvyquant::InstrumentReplayCapabilities &value) {
                return static_cast<std::uint32_t>(value.instrument_id);
            })
            .def("includes", [](const orvyquant::InstrumentReplayCapabilities &value, const orvyquant::ReplayDataCapability capability) { return value.includes(capability); }, nb::arg("capability"));

    nb::class_<orvyquant_python_detail::StopTriggerMetadataView>(module,
                                                                 "StopTriggerMetadata")
            .def_ro("declared_feed_order",
                    &orvyquant_python_detail::StopTriggerMetadataView::declared_feed_order)
            .def_ro("source_feed_id",
                    &orvyquant_python_detail::StopTriggerMetadataView::source_feed_id)
            .def_ro("source_row", &orvyquant_python_detail::StopTriggerMetadataView::source_row)
            .def_ro("processing_sequence",
                    &orvyquant_python_detail::StopTriggerMetadataView::processing_sequence);

    nb::class_<orvyquant::StrategyInputRequirements>(module, "StrategyInputRequirements")
            .def_static("none", &orvyquant::StrategyInputRequirements::none)
            .def_static("for_instruments", [](const std::vector<orvyquant::InstrumentReplayCapabilities> &items) { return orvyquant::StrategyInputRequirements::for_instruments(
                                                                                                                           std::vector<orvyquant::InstrumentReplayCapabilities>{items}); }, nb::arg("requirements"));

    nb::class_<PythonStrategyContext>(module, "StrategyContext")
            .def_prop_ro("now", &PythonStrategyContext::now)
            .def_prop_ro("phase", &PythonStrategyContext::phase)
            .def_prop_ro("metadata", &PythonStrategyContext::metadata)
            .def_prop_ro("report_delivery_timing",
                         &PythonStrategyContext::report_delivery_timing)
            .def("submit", [](const PythonStrategyContext &context, const orvyquant::OrderSubmissionId key, const orvyquant::OrderRequest &request) { return submission_outcome(context.submit(key, request)); }, nb::arg("key"), nb::arg("request"))
            .def("submit_target_candidate", [](const PythonStrategyContext &context, const orvyquant::TargetOrderCandidate &candidate, const orvyquant::ExecutionProfileId run_profile, const orvyquant::OrderSubmissionId child_submission_id) { return target_admission_outcome(context.submit_target_candidate(candidate, run_profile, child_submission_id)); }, nb::arg("candidate"), nb::arg("run_profile"), nb::arg("child_submission_id"))
            .def("cancel", [](const PythonStrategyContext &context, const orvyquant::OrderCancelRequestId key, const nb::int_ &order_id) { return cancel_outcome(context.cancel(
                                                                                                                                                   key, orvyquant::OrderId{checked_python_unsigned_integer(order_id)})); }, nb::arg("key"), nb::arg("order_id"))
            .def("replace", [](const PythonStrategyContext &context, const orvyquant::OrderCancelRequestId cancel_key, const orvyquant::OrderSubmissionId submission_key, const nb::int_ &old_order_id, const orvyquant::OrderRequest &request) { return replace_outcome(context.replace(
                                                                                                                                                                                                                                                          cancel_key, submission_key,
                                                                                                                                                                                                                                                          orvyquant::OrderId{checked_python_unsigned_integer(old_order_id)},
                                                                                                                                                                                                                                                          request)); }, nb::arg("cancel_key"), nb::arg("submission_key"), nb::arg("old_order_id"), nb::arg("request"))
            .def("submit_intent_batch", [](const PythonStrategyContext &context, const std::vector<orvyquant::DirectOrderIntent> &intents, const std::vector<std::vector<std::size_t>> &equivalent_groups, const std::vector<orvyquant::IntentConflictPair> &conflicts, const nb::object &arbitrator) { return intent_batch_outcome(context.submit_intent_batch(intents, equivalent_groups, conflicts, arbitrator)); }, nb::arg("intents"), nb::arg("equivalent_groups") = std::vector<std::vector<std::size_t>>{}, nb::arg("conflicts") = std::vector<orvyquant::IntentConflictPair>{}, nb::arg("arbitrator") = nb::none())
            .def("create_oco_group", [](const PythonStrategyContext &context, const orvyquant::OcoGroupDefinition &definition) { return group_outcome(context.create_oco_group(definition)); }, nb::arg("definition"))
            .def("submit_oco_member", [](const PythonStrategyContext &context, const nb::int_ &group_id, const orvyquant::OrderSubmissionId key, const orvyquant::OrderRequest &request) { return submission_outcome(context.submit_oco_member(make_order_group_id(group_id), key, request)); }, nb::arg("group_id"), nb::arg("key"), nb::arg("request"))
            .def("create_bracket", [](const PythonStrategyContext &context, const orvyquant::BracketDefinition &definition) { return bracket_outcome(context.create_bracket(definition)); }, nb::arg("definition"))
            .def("order", &PythonStrategyContext::order, nb::arg("order_id"))
            .def("cash", &PythonStrategyContext::cash, nb::arg("currency_id"))
            .def("position", &PythonStrategyContext::position, nb::arg("instrument_id"));

    nb::class_<PythonSubmissionOutcome>(module, "SubmissionOutcome")
            .def_ro("accepted", &PythonSubmissionOutcome::accepted)
            .def_ro("order_id", &PythonSubmissionOutcome::order_id)
            .def_ro("is_new", &PythonSubmissionOutcome::is_new)
            .def_ro("error_kind", &PythonSubmissionOutcome::error_kind);

    nb::class_<PythonTargetAdmissionOutcome>(module, "TargetAdmissionOutcome")
            .def_ro("accepted", &PythonTargetAdmissionOutcome::accepted)
            .def_ro("order_id", &PythonTargetAdmissionOutcome::order_id)
            .def_ro("is_new", &PythonTargetAdmissionOutcome::is_new)
            .def_ro("child_linked", &PythonTargetAdmissionOutcome::child_linked)
            .def_ro("child_link_order_id", &PythonTargetAdmissionOutcome::child_link_order_id)
            .def_ro("error_kind", &PythonTargetAdmissionOutcome::error_kind);

    nb::class_<PythonCancelOutcome>(module, "CancelOutcome")
            .def_ro("succeeded", &PythonCancelOutcome::succeeded)
            .def_ro("result_kind", &PythonCancelOutcome::result_kind)
            .def_ro("is_new", &PythonCancelOutcome::is_new)
            .def_ro("error_kind", &PythonCancelOutcome::error_kind);

    nb::class_<PythonReplaceOutcome>(module, "ReplaceOutcome")
            .def_ro("succeeded", &PythonReplaceOutcome::succeeded)
            .def_ro("error_kind", &PythonReplaceOutcome::error_kind)
            .def_ro("replacement_order_id", &PythonReplaceOutcome::replacement_order_id)
            .def_ro("replaced_order_id", &PythonReplaceOutcome::replaced_order_id)
            .def_ro("filled_before_replace", &PythonReplaceOutcome::filled_before_replace)
            .def_ro("cancellation_result", &PythonReplaceOutcome::cancellation_result);

    nb::class_<PythonCommandOutcome>(module, "CommandOutcome")
            .def_ro("succeeded", &PythonCommandOutcome::succeeded)
            .def_ro("error_kind", &PythonCommandOutcome::error_kind);

    nb::class_<PythonReplayOutcome>(module, "ReplayOutcome")
            .def_ro("succeeded", &PythonReplayOutcome::succeeded)
            .def_ro("error_kind", &PythonReplayOutcome::error_kind);

    nb::class_<orvyquant::ResultComponentDescriptor>(module, "ResultComponentDescriptor")
            .def(nb::new_([](std::string name, std::string version, std::string configuration) {
                     return orvyquant::ResultComponentDescriptor{
                             .name = std::move(name),
                             .version = std::move(version),
                             .configuration = std::move(configuration)};
                 }),
                 nb::arg("name"), nb::arg("version"), nb::arg("configuration") = "")
            .def_prop_ro("name", [](const orvyquant::ResultComponentDescriptor &value) {
                return value.name;
            })
            .def_prop_ro("version", [](const orvyquant::ResultComponentDescriptor &value) {
                return value.version;
            })
            .def_prop_ro("configuration", [](const orvyquant::ResultComponentDescriptor &value) {
                return value.configuration;
            });

    nb::class_<orvyquant::RunInputDescriptor>(module, "RunInputDescriptor")
            .def(nb::new_([](orvyquant::ResultComponentDescriptor source,
                             std::string content_id, std::vector<std::string> capabilities) {
                     return orvyquant::RunInputDescriptor{
                             .source = std::move(source),
                             .content_id = std::move(content_id),
                             .capabilities = std::move(capabilities)};
                 }),
                 nb::arg("source"), nb::arg("content_id") = "",
                 nb::arg("capabilities") = std::vector<std::string>{})
            .def_prop_ro("source", [](const orvyquant::RunInputDescriptor &value) {
                return value.source;
            })
            .def_prop_ro("content_id", [](const orvyquant::RunInputDescriptor &value) {
                return value.content_id;
            })
            .def_prop_ro("capabilities", [](const orvyquant::RunInputDescriptor &value) {
                return value.capabilities;
            });

    nb::class_<orvyquant::RunMetadata>(module, "RunMetadata")
            .def(nb::new_([](const nb::int_ &schema_version, std::string run_id,
                             std::string engine_version,
                             const orvyquant::MarketTimestamp simulation_start,
                             const orvyquant::MarketTimestamp simulation_end,
                             const nb::int_ &reporting_currency_id,
                             orvyquant::ResultComponentDescriptor strategy,
                             std::vector<orvyquant::ResultComponentDescriptor> policies,
                             std::vector<orvyquant::RunInputDescriptor> inputs) {
                     const auto schema = checked_python_unsigned_integer(schema_version);
                     if (schema > std::numeric_limits<std::uint32_t>::max()) {
                         throw nb::value_error("schema_version must fit an unsigned 32-bit value");
                     }
                     return orvyquant::RunMetadata{
                             .schema_version = static_cast<std::uint32_t>(schema),
                             .run_id = std::move(run_id),
                             .engine_version = std::move(engine_version),
                             .simulation_start = simulation_start,
                             .simulation_end = simulation_end,
                             .reporting_currency = currency_id_value(reporting_currency_id),
                             .strategy = std::move(strategy),
                             .observation_schedule = {},
                             .policies = std::move(policies),
                             .inputs = std::move(inputs)};
                 }),
                 nb::arg("schema_version"), nb::arg("run_id"), nb::arg("engine_version"),
                 nb::arg("simulation_start"), nb::arg("simulation_end"),
                 nb::arg("reporting_currency_id"), nb::arg("strategy"),
                 nb::arg("policies") = std::vector<orvyquant::ResultComponentDescriptor>{},
                 nb::arg("inputs") = std::vector<orvyquant::RunInputDescriptor>{})
            .def_prop_ro("schema_version", [](const orvyquant::RunMetadata &value) {
                return value.schema_version;
            })
            .def_prop_ro("run_id", [](const orvyquant::RunMetadata &value) {
                return value.run_id;
            })
            .def_prop_ro("engine_version", [](const orvyquant::RunMetadata &value) {
                return value.engine_version;
            })
            .def_prop_ro("simulation_start", [](const orvyquant::RunMetadata &value) {
                return value.simulation_start;
            })
            .def_prop_ro("simulation_end", [](const orvyquant::RunMetadata &value) {
                return value.simulation_end;
            })
            .def_prop_ro("reporting_currency_id", [](const orvyquant::RunMetadata &value) {
                return static_cast<std::uint32_t>(value.reporting_currency);
            })
            .def_prop_ro("strategy", [](const orvyquant::RunMetadata &value) {
                return value.strategy;
            })
            .def_prop_ro("observation_schedule", [](const orvyquant::RunMetadata &value) {
                return value.observation_schedule;
            })
            .def_prop_ro("policies", [](const orvyquant::RunMetadata &value) {
                return value.policies;
            })
            .def_prop_ro("inputs", [](const orvyquant::RunMetadata &value) {
                return value.inputs;
            });

    /** @brief Exposes metric completeness states used by return and selection results. */
    nb::enum_<orvyquant::MetricStatus>(module, "MetricStatus")
            .value("VALID", orvyquant::MetricStatus::Valid)
            .value("INCOMPLETE", orvyquant::MetricStatus::Incomplete)
            .value("INSUFFICIENT_INPUT", orvyquant::MetricStatus::InsufficientInput)
            .value("NOT_APPLICABLE", orvyquant::MetricStatus::NotApplicable)
            .value("FAILED", orvyquant::MetricStatus::Failed);

    nb::enum_<orvyquant::ExperimentTrialStatus>(module, "ExperimentTrialStatus")
            .value("ELIGIBLE", orvyquant::ExperimentTrialStatus::Eligible)
            .value("FAILED", orvyquant::ExperimentTrialStatus::Failed)
            .value("INCOMPLETE", orvyquant::ExperimentTrialStatus::Incomplete)
            .value("EXCLUDED", orvyquant::ExperimentTrialStatus::Excluded);

    nb::enum_<orvyquant::CscvSelectionMetric>(module, "CscvSelectionMetric")
            .value("MEAN_RETURN", orvyquant::CscvSelectionMetric::MeanReturn)
            .value("SHARPE", orvyquant::CscvSelectionMetric::Sharpe);

    nb::enum_<orvyquant::CscvRankTieRule>(module, "CscvRankTieRule")
            .value("MIDRANK", orvyquant::CscvRankTieRule::Midrank)
            .value("WORST_RANK", orvyquant::CscvRankTieRule::WorstRank);

    nb::enum_<orvyquant::PortfolioReturnPointKind>(module, "PortfolioReturnPointKind")
            .value("OPENING_EQUITY", orvyquant::PortfolioReturnPointKind::OpeningEquity)
            .value("SCHEDULED_OBSERVATION",
                   orvyquant::PortfolioReturnPointKind::ScheduledObservation)
            .value("PRE_FLOW_BOUNDARY", orvyquant::PortfolioReturnPointKind::PreFlowBoundary)
            .value("POST_FLOW_BOUNDARY", orvyquant::PortfolioReturnPointKind::PostFlowBoundary);

    nb::class_<orvyquant::PortfolioReturnPointSource>(module, "PortfolioReturnPointSource")
            .def(nb::new_([](const orvyquant::PortfolioReturnPointKind kind,
                             const nb::int_ &index) {
                     const auto value = checked_python_unsigned_integer(index);
                     if (value > std::numeric_limits<std::size_t>::max()) {
                         throw nb::value_error("return point source index is outside the platform range");
                     }
                     return orvyquant::PortfolioReturnPointSource{
                             .kind = kind, .index = static_cast<std::size_t>(value)};
                 }),
                 nb::arg("kind"), nb::arg("index") = 0)
            .def_ro("kind", &orvyquant::PortfolioReturnPointSource::kind)
            .def_ro("index", &orvyquant::PortfolioReturnPointSource::index);

    nb::class_<orvyquant::PortfolioReturnPeriod>(module, "PortfolioReturnPeriod")
            .def(nb::new_([](const orvyquant::MarketTimestamp start_at,
                             const orvyquant::MarketTimestamp end_at,
                             const orvyquant::Money start_equity,
                             const orvyquant::Money end_equity,
                             const double simple_return,
                             const orvyquant::PortfolioReturnPointSource start_source,
                             const orvyquant::PortfolioReturnPointSource end_source) {
                     return orvyquant::PortfolioReturnPeriod{
                             .start_at = start_at,
                             .end_at = end_at,
                             .start_equity = start_equity,
                             .end_equity = end_equity,
                             .simple_return = simple_return,
                             .start_source = start_source,
                             .end_source = end_source};
                 }),
                 nb::arg("start_at"), nb::arg("end_at"), nb::arg("start_equity"),
                 nb::arg("end_equity"), nb::arg("simple_return"), nb::arg("start_source"),
                 nb::arg("end_source"))
            .def_ro("start_at", &orvyquant::PortfolioReturnPeriod::start_at)
            .def_ro("end_at", &orvyquant::PortfolioReturnPeriod::end_at)
            .def_ro("start_equity", &orvyquant::PortfolioReturnPeriod::start_equity)
            .def_ro("end_equity", &orvyquant::PortfolioReturnPeriod::end_equity)
            .def_ro("simple_return", &orvyquant::PortfolioReturnPeriod::simple_return)
            .def_ro("start_source", &orvyquant::PortfolioReturnPeriod::start_source)
            .def_ro("end_source", &orvyquant::PortfolioReturnPeriod::end_source)
            .def("is_consistent", &orvyquant::PortfolioReturnPeriod::is_consistent);

    nb::class_<orvyquant::PortfolioFlowBoundary>(module, "PortfolioFlowBoundary")
            .def(nb::new_([](const orvyquant::MarketTimestamp effective_at,
                             const orvyquant::EquityObservation &before_flow,
                             const orvyquant::EquityObservation &after_flow) {
                     return orvyquant::PortfolioFlowBoundary{
                             .effective_at = effective_at,
                             .before_flow = before_flow,
                             .after_flow = after_flow};
                 }),
                 nb::arg("effective_at"), nb::arg("before_flow"), nb::arg("after_flow"))
            .def_ro("effective_at", &orvyquant::PortfolioFlowBoundary::effective_at)
            .def_ro("before_flow", &orvyquant::PortfolioFlowBoundary::before_flow)
            .def_ro("after_flow", &orvyquant::PortfolioFlowBoundary::after_flow);

    nb::class_<orvyquant::PortfolioReturnSeries>(module, "PortfolioReturnSeries")
            .def(nb::new_([](std::string policy_name, std::string policy_version,
                             std::string source_run_id,
                             const nb::int_ &source_observation_count,
                             orvyquant::ResultComponentDescriptor observation_schedule,
                             const nb::int_ &reporting_currency_id,
                             const orvyquant::MetricStatus status,
                             std::vector<orvyquant::PortfolioReturnPeriod> periods,
                             std::vector<orvyquant::PortfolioFlowBoundary> flow_boundaries,
                             std::vector<orvyquant::MetricDiagnostic> diagnostics) {
                     const auto observation_count =
                             checked_python_unsigned_integer(source_observation_count);
                     if (observation_count > std::numeric_limits<std::size_t>::max()) {
                         throw nb::value_error("source_observation_count is outside the platform range");
                     }
                     return orvyquant::PortfolioReturnSeries{
                             .policy = {.name = std::move(policy_name),
                                        .version = std::move(policy_version)},
                             .source_run_id = std::move(source_run_id),
                             .source_observation_count =
                                     static_cast<std::size_t>(observation_count),
                             .observation_schedule = std::move(observation_schedule),
                             .reporting_currency = currency_id_value(reporting_currency_id),
                             .status = status,
                             .periods = std::move(periods),
                             .flow_boundaries = std::move(flow_boundaries),
                             .diagnostics = std::move(diagnostics)};
                 }),
                 nb::arg("policy_name"), nb::arg("policy_version"), nb::arg("source_run_id"),
                 nb::arg("source_observation_count"), nb::arg("observation_schedule"),
                 nb::arg("reporting_currency_id"), nb::arg("status"),
                 nb::arg("periods") = std::vector<orvyquant::PortfolioReturnPeriod>{},
                 nb::arg("flow_boundaries") = std::vector<orvyquant::PortfolioFlowBoundary>{},
                 nb::arg("diagnostics") = std::vector<orvyquant::MetricDiagnostic>{})
            .def_ro("policy", &orvyquant::PortfolioReturnSeries::policy)
            .def_ro("source_run_id", &orvyquant::PortfolioReturnSeries::source_run_id)
            .def_ro("source_observation_count",
                    &orvyquant::PortfolioReturnSeries::source_observation_count)
            .def_ro("observation_schedule", &orvyquant::PortfolioReturnSeries::observation_schedule)
            .def_prop_ro("reporting_currency_id", [](const orvyquant::PortfolioReturnSeries &value) {
                return static_cast<std::uint32_t>(value.reporting_currency);
            })
            .def_ro("status", &orvyquant::PortfolioReturnSeries::status)
            .def_ro("periods", &orvyquant::PortfolioReturnSeries::periods)
            .def_ro("flow_boundaries", &orvyquant::PortfolioReturnSeries::flow_boundaries)
            .def_ro("diagnostics", &orvyquant::PortfolioReturnSeries::diagnostics)
            .def("is_consistent", &orvyquant::PortfolioReturnSeries::is_consistent);

    nb::enum_<orvyquant::EquityObservationStatus>(module, "EquityObservationStatus")
            .value("COMPLETE", orvyquant::EquityObservationStatus::Complete)
            .value("INCOMPLETE", orvyquant::EquityObservationStatus::Incomplete);

    nb::enum_<orvyquant::EquityComponentKind>(module, "EquityComponentKind")
            .value("CASH", orvyquant::EquityComponentKind::Cash)
            .value("POSITION", orvyquant::EquityComponentKind::Position);

    nb::enum_<orvyquant::EquityRateOrientation>(module, "EquityRateOrientation")
            .value("DIRECT", orvyquant::EquityRateOrientation::Direct)
            .value("INVERSE", orvyquant::EquityRateOrientation::Inverse);

    nb::class_<orvyquant::EquityMarkEvidence>(module, "EquityMarkEvidence")
            .def(nb::new_([](std::string source, const orvyquant::MarketTimestamp observed_at,
                             const orvyquant::MarketTimestamp available_at,
                             const orvyquant::Price price,
                             const orvyquant::PriceScale price_scale) {
                     return orvyquant::EquityMarkEvidence{
                             .source = std::move(source),
                             .observed_at = observed_at,
                             .available_at = available_at,
                             .price = price,
                             .price_scale = price_scale};
                 }),
                 nb::arg("source"), nb::arg("observed_at"), nb::arg("available_at"),
                 nb::arg("price"), nb::arg("price_scale"))
            .def_ro("source", &orvyquant::EquityMarkEvidence::source)
            .def_ro("observed_at", &orvyquant::EquityMarkEvidence::observed_at)
            .def_ro("available_at", &orvyquant::EquityMarkEvidence::available_at)
            .def_ro("price", &orvyquant::EquityMarkEvidence::price)
            .def_ro("price_scale", &orvyquant::EquityMarkEvidence::price_scale);

    nb::class_<orvyquant::EquityConversionEvidence>(module, "EquityConversionEvidence")
            .def(nb::new_([](const nb::int_ &source_instrument_id, std::string route,
                             const nb::int_ &base_currency_id,
                             const nb::int_ &quote_currency_id,
                             const orvyquant::EquityRateOrientation orientation,
                             const orvyquant::MarketTimestamp observed_at,
                             const orvyquant::MarketTimestamp available_at,
                             const orvyquant::Price rate,
                             const orvyquant::PriceScale rate_scale) {
                     return orvyquant::EquityConversionEvidence{
                             .source_instrument_id = orvyquant::InstrumentId{
                                     instrument_id_value(source_instrument_id)},
                             .route = std::move(route),
                             .base_currency = currency_id_value(base_currency_id),
                             .quote_currency = currency_id_value(quote_currency_id),
                             .orientation = orientation,
                             .observed_at = observed_at,
                             .available_at = available_at,
                             .rate = rate,
                             .rate_scale = rate_scale};
                 }),
                 nb::arg("source_instrument_id"), nb::arg("route"),
                 nb::arg("base_currency_id"), nb::arg("quote_currency_id"),
                 nb::arg("orientation"), nb::arg("observed_at"), nb::arg("available_at"),
                 nb::arg("rate"), nb::arg("rate_scale"))
            .def_prop_ro("source_instrument_id", [](const orvyquant::EquityConversionEvidence &value) {
                return static_cast<std::uint32_t>(value.source_instrument_id);
            })
            .def_prop_ro("route", [](const orvyquant::EquityConversionEvidence &value) {
                return value.route;
            })
            .def_prop_ro("base_currency_id", [](const orvyquant::EquityConversionEvidence &value) {
                return static_cast<std::uint32_t>(value.base_currency);
            })
            .def_prop_ro("quote_currency_id", [](const orvyquant::EquityConversionEvidence &value) {
                return static_cast<std::uint32_t>(value.quote_currency);
            })
            .def_ro("orientation", &orvyquant::EquityConversionEvidence::orientation)
            .def_ro("observed_at", &orvyquant::EquityConversionEvidence::observed_at)
            .def_ro("available_at", &orvyquant::EquityConversionEvidence::available_at)
            .def_ro("rate", &orvyquant::EquityConversionEvidence::rate)
            .def_ro("rate_scale", &orvyquant::EquityConversionEvidence::rate_scale);

    nb::class_<orvyquant::EquityObservationComponent>(module, "EquityObservationComponent")
            .def(nb::new_([](const orvyquant::EquityComponentKind kind,
                             const nb::int_ &source_currency_id,
                             const nb::object &instrument_id,
                             const std::optional<orvyquant::Money> &source_value,
                             const std::optional<orvyquant::Money> &reporting_value,
                             const std::optional<orvyquant::EquityMarkEvidence> &mark,
                             const std::optional<orvyquant::EquityConversionEvidence> &conversion,
                             std::string diagnostic) {
                     std::optional<orvyquant::InstrumentId> instrument;
                     if (!instrument_id.is_none()) {
                         instrument = orvyquant::InstrumentId{
                                 instrument_id_value(nb::cast<nb::int_>(instrument_id))};
                     }
                     return orvyquant::EquityObservationComponent{
                             .kind = kind,
                             .instrument_id = instrument,
                             .source_currency = currency_id_value(source_currency_id),
                             .source_value = source_value,
                             .reporting_value = reporting_value,
                             .mark = mark,
                             .conversion = conversion,
                             .diagnostic = std::move(diagnostic)};
                 }),
                 nb::arg("kind"), nb::arg("source_currency_id"),
                 nb::arg("instrument_id") = nb::none(), nb::arg("source_value") = nb::none(),
                 nb::arg("reporting_value") = nb::none(), nb::arg("mark") = nb::none(),
                 nb::arg("conversion") = nb::none(), nb::arg("diagnostic") = "")
            .def_ro("kind", &orvyquant::EquityObservationComponent::kind)
            .def_prop_ro("instrument_id", [](const orvyquant::EquityObservationComponent &value) -> std::optional<std::uint32_t> {
                return value.instrument_id
                               ? std::optional{static_cast<std::uint32_t>(*value.instrument_id)}
                               : std::nullopt;
            })
            .def_prop_ro("source_currency_id", [](const orvyquant::EquityObservationComponent &value) {
                return static_cast<std::uint32_t>(value.source_currency);
            })
            .def_ro("source_value", &orvyquant::EquityObservationComponent::source_value)
            .def_ro("reporting_value", &orvyquant::EquityObservationComponent::reporting_value)
            .def_ro("mark", &orvyquant::EquityObservationComponent::mark)
            .def_ro("conversion", &orvyquant::EquityObservationComponent::conversion)
            .def_ro("diagnostic", &orvyquant::EquityObservationComponent::diagnostic);

    nb::class_<orvyquant::EquityObservation>(module, "EquityObservation")
            .def(nb::new_([](const orvyquant::MarketTimestamp effective_at,
                             const orvyquant::EquityObservationStatus status,
                             const std::optional<orvyquant::Money> &reporting_equity,
                             std::vector<orvyquant::EquityObservationComponent> components) {
                     return orvyquant::EquityObservation{
                             .effective_at = effective_at,
                             .status = status,
                             .reporting_equity = reporting_equity,
                             .components = std::move(components)};
                 }),
                 nb::arg("effective_at"), nb::arg("status"),
                 nb::arg("reporting_equity") = nb::none(),
                 nb::arg("components") = std::vector<orvyquant::EquityObservationComponent>{})
            .def_ro("effective_at", &orvyquant::EquityObservation::effective_at)
            .def_ro("status", &orvyquant::EquityObservation::status)
            .def_ro("reporting_equity", &orvyquant::EquityObservation::reporting_equity)
            .def_ro("components", &orvyquant::EquityObservation::components);

    nb::class_<PythonObservationSchedule>(module, "ObservationSchedule")
            .def_static("final_only", &PythonObservationSchedule::final_only)
            .def_static("every_effective_timestamp",
                        &PythonObservationSchedule::every_effective_timestamp)
            .def_static(
                    "interval",
                    [](const nb::int_ &interval_nanoseconds,
                       const orvyquant::MarketTimestamp anchor) {
                        return PythonObservationSchedule::interval(
                                std::chrono::nanoseconds{
                                        checked_python_integer(interval_nanoseconds)},
                                anchor);
                    },
                    nb::arg("interval_nanoseconds"), nb::arg("anchor"));

    nb::class_<PythonRunResult>(module, "RunResult")
            .def_prop_ro("metadata", &PythonRunResult::metadata,
                         nb::rv_policy::reference_internal)
            .def_prop_ro("completion", &PythonRunResult::completion)
            .def_prop_ro("replay_error", &PythonRunResult::replay_error)
            .def_prop_ro("capture_status", &PythonRunResult::capture_status)
            .def_prop_ro("accounting_capture_status",
                         &PythonRunResult::accounting_capture_status)
            .def_prop_ro("observation_count", &PythonRunResult::observation_count)
            .def_prop_ro("observations", &PythonRunResult::observations,
                         nb::rv_policy::reference_internal)
            .def_prop_ro("initial_equity", &PythonRunResult::initial_equity,
                         nb::rv_policy::reference_internal)
            .def_prop_ro("failure", &PythonRunResult::failure)
            .def("to_json", [](const PythonRunResult &result, const nb::object &custom_metrics) {
                     if (custom_metrics.is_none()) {
                         return result.json();
                     }
                     if (PyList_Check(custom_metrics.ptr()) == 0 &&
                         PyTuple_Check(custom_metrics.ptr()) == 0) {
                         throw nb::type_error("custom_metrics must be a list or tuple or None");
                     }
                     return result.json_with_custom_metrics(custom_metrics); }, nb::arg("custom_metrics") = nb::none())
            .def("terminal_summary", &PythonRunResult::terminal_summary)
            .def("calculate_metrics", &PythonRunResult::calculate_metrics, nb::arg("risk_free_returns") = std::vector<double>{}, nb::arg("target_returns") = std::vector<double>{})
            .def("calculate_return_series", &PythonRunResult::calculate_return_series, nb::arg("flow_boundaries") = std::vector<orvyquant::PortfolioFlowBoundary>{})
            .def("analyze_trade_outcomes", &PythonRunResult::analyze_trade_outcomes, nb::arg("realization_model"), nb::arg("grouping_model") = nb::none(), nb::arg("cost_allocation_model") = nb::none(), "Group captured position changes and calculate source-currency trade metrics.")
            .def("evaluate_custom_metrics", &PythonRunResult::evaluate_custom_metrics, nb::arg("metrics"), "Evaluate independent Python metrics against this immutable run result.");

    nb::class_<PythonRunCaptureOutcome>(module, "RunCaptureOutcome")
            .def_ro("captured", &PythonRunCaptureOutcome::captured)
            .def_ro("error_kind", &PythonRunCaptureOutcome::error_kind)
            .def_prop_ro("result", [](PythonRunCaptureOutcome &outcome) -> PythonRunResult * { return outcome.result ? std::addressof(*outcome.result) : nullptr; }, nb::rv_policy::reference_internal);

    nb::class_<orvyquant::MetricDiagnostic>(module, "MetricDiagnostic")
            .def(nb::new_([](std::string code, std::string message) {
                     return orvyquant::MetricDiagnostic{
                             .code = std::move(code), .message = std::move(message)};
                 }),
                 nb::arg("code"), nb::arg("message"))
            .def_ro("code", &orvyquant::MetricDiagnostic::code)
            .def_ro("message", &orvyquant::MetricDiagnostic::message);

    nb::enum_<orvyquant::PositionAccountingSourceKind>(module, "PositionAccountingSourceKind")
            .value("EXECUTION", orvyquant::PositionAccountingSourceKind::Execution)
            .value("LIFECYCLE", orvyquant::PositionAccountingSourceKind::Lifecycle);

    nb::enum_<orvyquant::TradeRealizationStatus>(module, "TradeRealizationStatus")
            .value("COMPLETE", orvyquant::TradeRealizationStatus::Complete)
            .value("INCOMPLETE", orvyquant::TradeRealizationStatus::Incomplete)
            .value("UNSUPPORTED", orvyquant::TradeRealizationStatus::Unsupported)
            .value("FAILED", orvyquant::TradeRealizationStatus::Failed);

    nb::class_<orvyquant::TradeRealizedAllocation>(module, "TradeRealizedAllocation")
            .def(nb::new_([](const std::uint64_t sequence, const nb::int_ &instrument_id,
                             const orvyquant::PositionAccountingSourceKind source_kind,
                             const orvyquant::PositionSide side, const orvyquant::Quantity quantity,
                             const nb::int_ &quantity_scale, const orvyquant::Money gross_realized,
                             const std::optional<std::uint64_t> opening_execution_id,
                             const std::optional<std::uint64_t> closing_execution_id) {
                     const auto scale = checked_python_unsigned_integer(quantity_scale);
                     if (scale > orvyquant::max_quantity_decimal_places) {
                         throw nb::value_error("quantity_decimal_places must be between 0 and 18");
                     }
                     return orvyquant::TradeRealizedAllocation{
                             .accounting_sequence = sequence,
                             .instrument_id = orvyquant::InstrumentId{
                                     instrument_id_value(instrument_id)},
                             .source_kind = source_kind,
                             .position_side = side,
                             .quantity = quantity,
                             .quantity_decimal_places = static_cast<std::uint8_t>(scale),
                             .gross_realized = gross_realized,
                             .opening_execution_id = opening_execution_id ? std::optional{orvyquant::ExecutionId{*opening_execution_id}} : std::nullopt,
                             .closing_execution_id = closing_execution_id ? std::optional{orvyquant::ExecutionId{*closing_execution_id}} : std::nullopt};
                 }),
                 nb::arg("accounting_sequence"), nb::arg("instrument_id"),
                 nb::arg("source_kind"), nb::arg("position_side"), nb::arg("quantity"),
                 nb::arg("quantity_decimal_places"), nb::arg("gross_realized"),
                 nb::arg("opening_execution_id") = std::nullopt,
                 nb::arg("closing_execution_id") = std::nullopt)
            .def_prop_ro("instrument_id", [](const orvyquant::TradeRealizedAllocation &value) {
                return static_cast<std::uint32_t>(value.instrument_id);
            })
            .def_ro("accounting_sequence", &orvyquant::TradeRealizedAllocation::accounting_sequence)
            .def_ro("source_kind", &orvyquant::TradeRealizedAllocation::source_kind)
            .def_ro("position_side", &orvyquant::TradeRealizedAllocation::position_side)
            .def_ro("quantity", &orvyquant::TradeRealizedAllocation::quantity)
            .def_ro("quantity_decimal_places", &orvyquant::TradeRealizedAllocation::quantity_decimal_places)
            .def_ro("gross_realized", &orvyquant::TradeRealizedAllocation::gross_realized)
            .def_prop_ro("opening_execution_id", [](const orvyquant::TradeRealizedAllocation &value) -> std::optional<std::uint64_t> {
                return value.opening_execution_id
                               ? std::optional{static_cast<std::uint64_t>(
                                         *value.opening_execution_id)}
                               : std::nullopt;
            })
            .def_prop_ro("closing_execution_id", [](const orvyquant::TradeRealizedAllocation &value) -> std::optional<std::uint64_t> {
                return value.closing_execution_id
                               ? std::optional{static_cast<std::uint64_t>(
                                         *value.closing_execution_id)}
                               : std::nullopt;
            })
            .def("is_consistent", &orvyquant::TradeRealizedAllocation::is_consistent);

    nb::class_<orvyquant::TradeRealizationCoverage>(module, "TradeRealizationCoverage")
            .def(nb::new_([](const nb::int_ &instrument_id, std::string model_name,
                             std::string model_version,
                             const orvyquant::TradeRealizationStatus status,
                             std::vector<orvyquant::MetricDiagnostic> diagnostics) {
                     return orvyquant::TradeRealizationCoverage{
                             .instrument_id = orvyquant::InstrumentId{
                                     instrument_id_value(instrument_id)},
                             .model = {.name = std::move(model_name), .version = std::move(model_version)},
                             .status = status,
                             .diagnostics = std::move(diagnostics)};
                 }),
                 nb::arg("instrument_id"), nb::arg("model_name"), nb::arg("model_version"),
                 nb::arg("status"), nb::arg("diagnostics") = std::vector<orvyquant::MetricDiagnostic>{})
            .def_prop_ro("instrument_id", [](const orvyquant::TradeRealizationCoverage &value) {
                return static_cast<std::uint32_t>(value.instrument_id);
            })
            .def_prop_ro("model", [](const orvyquant::TradeRealizationCoverage &value) {
                return nb::make_tuple(value.model.name, value.model.version);
            })
            .def_ro("status", &orvyquant::TradeRealizationCoverage::status)
            .def_ro("diagnostics", &orvyquant::TradeRealizationCoverage::diagnostics)
            .def("is_consistent", &orvyquant::TradeRealizationCoverage::is_consistent);

    nb::class_<orvyquant::TradeRealizationSeries>(module, "TradeRealizationSeries")
            .def(nb::init<>())
            .def_rw("allocations", &orvyquant::TradeRealizationSeries::allocations)
            .def_rw("coverage", &orvyquant::TradeRealizationSeries::coverage)
            .def("is_consistent", &orvyquant::TradeRealizationSeries::is_consistent);

    nb::enum_<orvyquant::TradeOutcomeState>(module, "TradeOutcomeState")
            .value("CLOSED", orvyquant::TradeOutcomeState::Closed)
            .value("OPEN", orvyquant::TradeOutcomeState::Open);

    nb::enum_<orvyquant::TradeExecutionRole>(module, "TradeExecutionRole")
            .value("ENTRY", orvyquant::TradeExecutionRole::Entry)
            .value("EXIT", orvyquant::TradeExecutionRole::Exit);

    nb::class_<orvyquant::TradeExecutionParticipation>(module, "TradeExecutionParticipation")
            .def(nb::new_([](const std::uint64_t sequence, const std::uint64_t execution_id,
                             const orvyquant::TradeExecutionRole role,
                             const orvyquant::Quantity quantity,
                             const nb::int_ &quantity_scale) {
                     const auto scale = checked_python_unsigned_integer(quantity_scale);
                     if (scale > orvyquant::max_quantity_decimal_places) {
                         throw nb::value_error("quantity_decimal_places must be between 0 and 18");
                     }
                     return orvyquant::TradeExecutionParticipation{
                             .accounting_sequence = sequence,
                             .execution_id = orvyquant::ExecutionId{execution_id},
                             .role = role,
                             .quantity = quantity,
                             .quantity_decimal_places = static_cast<std::uint8_t>(scale)};
                 }),
                 nb::arg("accounting_sequence"), nb::arg("execution_id"), nb::arg("role"),
                 nb::arg("quantity"), nb::arg("quantity_decimal_places"))
            .def_ro("accounting_sequence", &orvyquant::TradeExecutionParticipation::accounting_sequence)
            .def_prop_ro("execution_id", [](const orvyquant::TradeExecutionParticipation &value) {
                return static_cast<std::uint64_t>(value.execution_id);
            })
            .def_ro("role", &orvyquant::TradeExecutionParticipation::role)
            .def_ro("quantity", &orvyquant::TradeExecutionParticipation::quantity)
            .def_ro("quantity_decimal_places", &orvyquant::TradeExecutionParticipation::quantity_decimal_places)
            .def("is_consistent", &orvyquant::TradeExecutionParticipation::is_consistent);

    nb::class_<orvyquant::TradeCycleOutcome>(module, "TradeCycleOutcome")
            .def(nb::new_([](const std::uint64_t id, const nb::int_ &instrument_id,
                             const orvyquant::PositionSide direction,
                             const orvyquant::TradeOutcomeState state,
                             const std::uint64_t opened_sequence,
                             const std::optional<std::uint64_t> closed_sequence,
                             const orvyquant::MarketTimestamp opened_at,
                             const std::optional<orvyquant::MarketTimestamp> closed_at,
                             const bool opened_before_run,
                             const orvyquant::Position remaining_position,
                             const orvyquant::TradeRealizationStatus realization_status,
                             std::string realization_model_name,
                             std::string realization_model_version,
                             std::vector<std::uint64_t> accounting_sequences,
                             std::vector<std::uint64_t> entry_execution_ids,
                             std::vector<std::uint64_t> exit_execution_ids,
                             std::vector<orvyquant::TradeExecutionParticipation> participations,
                             std::vector<orvyquant::TradeRealizedAllocation> allocations,
                             std::vector<orvyquant::MetricDiagnostic> diagnostics) {
                     auto entries = std::vector<orvyquant::ExecutionId>{};
                     auto exits = std::vector<orvyquant::ExecutionId>{};
                     entries.reserve(entry_execution_ids.size());
                     exits.reserve(exit_execution_ids.size());
                     for (const auto id_value : entry_execution_ids) {
                         entries.push_back(orvyquant::ExecutionId{id_value});
                     }
                     for (const auto id_value : exit_execution_ids) {
                         exits.push_back(orvyquant::ExecutionId{id_value});
                     }
                     return orvyquant::TradeCycleOutcome{
                             .id = id,
                             .instrument_id = orvyquant::InstrumentId{
                                     instrument_id_value(instrument_id)},
                             .direction = direction,
                             .state = state,
                             .opened_sequence = opened_sequence,
                             .closed_sequence = closed_sequence,
                             .opened_at = opened_at,
                             .closed_at = closed_at,
                             .opened_before_run = opened_before_run,
                             .remaining_position = remaining_position,
                             .realization_status = realization_status,
                             .realization_model = {.name = std::move(realization_model_name), .version = std::move(realization_model_version)},
                             .accounting_sequences = std::move(accounting_sequences),
                             .entry_executions = std::move(entries),
                             .exit_executions = std::move(exits),
                             .execution_participations = std::move(participations),
                             .realized_allocations = std::move(allocations),
                             .diagnostics = std::move(diagnostics)};
                 }),
                 nb::arg("id"), nb::arg("instrument_id"), nb::arg("direction"),
                 nb::arg("state"), nb::arg("opened_sequence"), nb::arg("closed_sequence"),
                 nb::arg("opened_at"), nb::arg("closed_at"), nb::arg("opened_before_run"),
                 nb::arg("remaining_position"), nb::arg("realization_status"),
                 nb::arg("realization_model_name") = "",
                 nb::arg("realization_model_version") = "",
                 nb::arg("accounting_sequences") = std::vector<std::uint64_t>{},
                 nb::arg("entry_execution_ids") = std::vector<std::uint64_t>{},
                 nb::arg("exit_execution_ids") = std::vector<std::uint64_t>{},
                 nb::arg("participations") =
                         std::vector<orvyquant::TradeExecutionParticipation>{},
                 nb::arg("allocations") = std::vector<orvyquant::TradeRealizedAllocation>{},
                 nb::arg("diagnostics") = std::vector<orvyquant::MetricDiagnostic>{})
            .def_prop_ro("instrument_id", [](const orvyquant::TradeCycleOutcome &value) {
                return static_cast<std::uint32_t>(value.instrument_id);
            })
            .def_ro("id", &orvyquant::TradeCycleOutcome::id)
            .def_ro("direction", &orvyquant::TradeCycleOutcome::direction)
            .def_ro("state", &orvyquant::TradeCycleOutcome::state)
            .def_ro("opened_sequence", &orvyquant::TradeCycleOutcome::opened_sequence)
            .def_ro("closed_sequence", &orvyquant::TradeCycleOutcome::closed_sequence)
            .def_ro("opened_at", &orvyquant::TradeCycleOutcome::opened_at)
            .def_ro("closed_at", &orvyquant::TradeCycleOutcome::closed_at)
            .def_ro("opened_before_run", &orvyquant::TradeCycleOutcome::opened_before_run)
            .def_ro("remaining_position", &orvyquant::TradeCycleOutcome::remaining_position)
            .def_ro("realization_status", &orvyquant::TradeCycleOutcome::realization_status)
            .def_prop_ro("realization_model", [](const orvyquant::TradeCycleOutcome &value) {
                return nb::make_tuple(value.realization_model.name,
                                      value.realization_model.version);
            })
            .def_ro("accounting_sequences", &orvyquant::TradeCycleOutcome::accounting_sequences)
            .def_prop_ro("entry_execution_ids", [](const orvyquant::TradeCycleOutcome &value) {
                auto output = std::vector<std::uint64_t>{};
                output.reserve(value.entry_executions.size());
                for (const auto id : value.entry_executions) {
                    output.push_back(static_cast<std::uint64_t>(id));
                }
                return output;
            })
            .def_prop_ro("exit_execution_ids", [](const orvyquant::TradeCycleOutcome &value) {
                auto output = std::vector<std::uint64_t>{};
                output.reserve(value.exit_executions.size());
                for (const auto id : value.exit_executions) {
                    output.push_back(static_cast<std::uint64_t>(id));
                }
                return output;
            })
            .def_ro("execution_participations", &orvyquant::TradeCycleOutcome::execution_participations)
            .def_ro("realized_allocations", &orvyquant::TradeCycleOutcome::realized_allocations)
            .def_ro("diagnostics", &orvyquant::TradeCycleOutcome::diagnostics)
            .def("is_consistent", &orvyquant::TradeCycleOutcome::is_consistent);

    nb::class_<orvyquant::TradeOutcomeSeries>(module, "TradeOutcomeSeries")
            .def(nb::init<>())
            .def_rw("closed_cycles", &orvyquant::TradeOutcomeSeries::closed_cycles)
            .def_rw("open_cycles", &orvyquant::TradeOutcomeSeries::open_cycles)
            .def_rw("diagnostics", &orvyquant::TradeOutcomeSeries::diagnostics)
            .def("is_consistent", &orvyquant::TradeOutcomeSeries::is_consistent);

    nb::enum_<orvyquant::TradeCostSourceKind>(module, "TradeCostSourceKind")
            .value("EXECUTION_FEE", orvyquant::TradeCostSourceKind::ExecutionFee)
            .value("ORDER_LIFECYCLE_FEE", orvyquant::TradeCostSourceKind::OrderLifecycleFee);

    nb::class_<orvyquant::TradeCostAllocation>(module, "TradeCostAllocation")
            .def(nb::new_([](const std::uint64_t cycle_id,
                             const orvyquant::TradeCostSourceKind source_kind,
                             const orvyquant::FeePosting source_posting,
                             const orvyquant::Money allocated_amount,
                             const std::optional<std::uint64_t> execution_id,
                             const orvyquant::Quantity attributed_quantity,
                             const nb::int_ &quantity_scale) {
                     const auto scale = checked_python_unsigned_integer(quantity_scale);
                     if (scale > orvyquant::max_quantity_decimal_places) {
                         throw nb::value_error("quantity_decimal_places must be between 0 and 18");
                     }
                     return orvyquant::TradeCostAllocation{
                             .cycle_id = cycle_id,
                             .source_kind = source_kind,
                             .source_posting = source_posting,
                             .allocated_amount = allocated_amount,
                             .execution_id = execution_id
                                                     ? std::optional{orvyquant::ExecutionId{
                                                               *execution_id}}
                                                     : std::nullopt,
                             .attributed_quantity = attributed_quantity,
                             .quantity_decimal_places = static_cast<std::uint8_t>(scale)};
                 }),
                 nb::arg("cycle_id"), nb::arg("source_kind"), nb::arg("source_posting"),
                 nb::arg("allocated_amount"), nb::arg("execution_id"),
                 nb::arg("attributed_quantity"), nb::arg("quantity_decimal_places"))
            .def_ro("cycle_id", &orvyquant::TradeCostAllocation::cycle_id)
            .def_ro("source_kind", &orvyquant::TradeCostAllocation::source_kind)
            .def_ro("source_posting", &orvyquant::TradeCostAllocation::source_posting)
            .def_ro("allocated_amount", &orvyquant::TradeCostAllocation::allocated_amount)
            .def_prop_ro("execution_id", [](const orvyquant::TradeCostAllocation &value) -> std::optional<std::uint64_t> {
                return value.execution_id
                               ? std::optional{static_cast<std::uint64_t>(*value.execution_id)}
                               : std::nullopt;
            })
            .def_ro("attributed_quantity", &orvyquant::TradeCostAllocation::attributed_quantity)
            .def_ro("quantity_decimal_places", &orvyquant::TradeCostAllocation::quantity_decimal_places)
            .def("is_consistent", &orvyquant::TradeCostAllocation::is_consistent);

    nb::class_<orvyquant::UnallocatedTradeCost>(module, "UnallocatedTradeCost")
            .def(nb::new_([](const orvyquant::TradeCostSourceKind source_kind,
                             const orvyquant::FeePosting posting,
                             const std::optional<std::uint64_t> execution_id,
                             std::string reason) {
                     return orvyquant::UnallocatedTradeCost{
                             .source_kind = source_kind,
                             .posting = posting,
                             .execution_id = execution_id
                                                     ? std::optional{orvyquant::ExecutionId{
                                                               *execution_id}}
                                                     : std::nullopt,
                             .reason = std::move(reason)};
                 }),
                 nb::arg("source_kind"), nb::arg("posting"), nb::arg("execution_id"),
                 nb::arg("reason"))
            .def_ro("source_kind", &orvyquant::UnallocatedTradeCost::source_kind)
            .def_ro("posting", &orvyquant::UnallocatedTradeCost::posting)
            .def_prop_ro("execution_id", [](const orvyquant::UnallocatedTradeCost &value) -> std::optional<std::uint64_t> {
                return value.execution_id
                               ? std::optional{static_cast<std::uint64_t>(*value.execution_id)}
                               : std::nullopt;
            })
            .def_ro("reason", &orvyquant::UnallocatedTradeCost::reason)
            .def("is_consistent", &orvyquant::UnallocatedTradeCost::is_consistent);

    nb::class_<orvyquant::TradeCostAllocationSeries>(module, "TradeCostAllocationSeries")
            .def(nb::new_([](std::string policy_name, std::string policy_version,
                             std::vector<orvyquant::TradeCostAllocation> allocations,
                             std::vector<orvyquant::UnallocatedTradeCost> unallocated) {
                     return orvyquant::TradeCostAllocationSeries{
                             .policy = {.name = std::move(policy_name),
                                        .version = std::move(policy_version)},
                             .allocations = std::move(allocations),
                             .unallocated = std::move(unallocated)};
                 }),
                 nb::arg("policy_name"), nb::arg("policy_version"),
                 nb::arg("allocations") = std::vector<orvyquant::TradeCostAllocation>{},
                 nb::arg("unallocated") = std::vector<orvyquant::UnallocatedTradeCost>{})
            .def_ro("allocations", &orvyquant::TradeCostAllocationSeries::allocations)
            .def_ro("unallocated", &orvyquant::TradeCostAllocationSeries::unallocated)
            .def_prop_ro("policy", [](const orvyquant::TradeCostAllocationSeries &value) {
                return nb::make_tuple(value.policy.name, value.policy.version);
            })
            .def("is_consistent", &orvyquant::TradeCostAllocationSeries::is_consistent);

    nb::class_<orvyquant::TradeCurrencyOutcome>(module, "TradeCurrencyOutcome")
            .def_prop_ro("currency_id", [](const orvyquant::TradeCurrencyOutcome &value) {
                return static_cast<std::uint32_t>(value.currency_id);
            })
            .def_ro("gross_realized", &orvyquant::TradeCurrencyOutcome::gross_realized)
            .def_ro("signed_costs", &orvyquant::TradeCurrencyOutcome::signed_costs)
            .def_ro("net_realized", &orvyquant::TradeCurrencyOutcome::net_realized)
            .def("is_consistent", &orvyquant::TradeCurrencyOutcome::is_consistent);

    nb::class_<orvyquant::TradeNetCycleOutcome>(module, "TradeNetCycleOutcome")
            .def_prop_ro("cycle_id", [](const orvyquant::TradeNetCycleOutcome &value) {
                return value.cycle_id;
            })
            .def_prop_ro("instrument_id", [](const orvyquant::TradeNetCycleOutcome &value) {
                return static_cast<std::uint32_t>(value.instrument_id);
            })
            .def_ro("state", &orvyquant::TradeNetCycleOutcome::state)
            .def_ro("closed_sequence", &orvyquant::TradeNetCycleOutcome::closed_sequence)
            .def_ro("opened_at", &orvyquant::TradeNetCycleOutcome::opened_at)
            .def_ro("closed_at", &orvyquant::TradeNetCycleOutcome::closed_at)
            .def_ro("realization_complete", &orvyquant::TradeNetCycleOutcome::realization_complete)
            .def_ro("currency_components", &orvyquant::TradeNetCycleOutcome::currency_components)
            .def_ro("diagnostics", &orvyquant::TradeNetCycleOutcome::diagnostics)
            .def("is_consistent", &orvyquant::TradeNetCycleOutcome::is_consistent);

    nb::class_<orvyquant::TradeNetOutcomeSeries>(module, "TradeNetOutcomeSeries")
            .def_ro("closed_cycles", &orvyquant::TradeNetOutcomeSeries::closed_cycles)
            .def_ro("open_cycles", &orvyquant::TradeNetOutcomeSeries::open_cycles)
            .def_ro("unallocated_costs", &orvyquant::TradeNetOutcomeSeries::unallocated_costs)
            .def_ro("diagnostics", &orvyquant::TradeNetOutcomeSeries::diagnostics)
            .def_prop_ro("cost_policy", [](const orvyquant::TradeNetOutcomeSeries &value) {
                return nb::make_tuple(value.cost_policy.name, value.cost_policy.version);
            })
            .def("is_consistent", &orvyquant::TradeNetOutcomeSeries::is_consistent);

    nb::class_<orvyquant::TradeMetricCounts>(module, "TradeMetricCounts")
            .def_ro("closed_cycles", &orvyquant::TradeMetricCounts::closed_cycles)
            .def_ro("complete_cycles", &orvyquant::TradeMetricCounts::complete_cycles)
            .def_ro("incomplete_cycles", &orvyquant::TradeMetricCounts::incomplete_cycles)
            .def_ro("winners", &orvyquant::TradeMetricCounts::winners)
            .def_ro("losers", &orvyquant::TradeMetricCounts::losers)
            .def_ro("break_even", &orvyquant::TradeMetricCounts::break_even)
            .def_ro("unallocated_costs", &orvyquant::TradeMetricCounts::unallocated_costs);

    nb::class_<orvyquant::TradeStreakSummary>(module, "TradeStreakSummary")
            .def_ro("current_wins", &orvyquant::TradeStreakSummary::current_wins)
            .def_ro("maximum_wins", &orvyquant::TradeStreakSummary::maximum_wins)
            .def_ro("current_losses", &orvyquant::TradeStreakSummary::current_losses)
            .def_ro("maximum_losses", &orvyquant::TradeStreakSummary::maximum_losses);

    nb::class_<orvyquant::TradeHoldingDurationSummary>(module, "TradeHoldingDurationSummary")
            .def_ro("measured_cycles", &orvyquant::TradeHoldingDurationSummary::measured_cycles)
            .def_prop_ro("total_nanoseconds", [](const orvyquant::TradeHoldingDurationSummary &value) {
                return value.total.count();
            })
            .def_prop_ro("average_nanoseconds", [](const orvyquant::TradeHoldingDurationSummary &value) {
                return value.average.count();
            });

    nb::class_<orvyquant::TradeStatisticsByCurrency>(module, "TradeStatisticsByCurrency")
            .def_prop_ro("currency_id", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return static_cast<std::uint32_t>(value.currency_id);
            })
            .def_prop_ro("counts", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.counts);
            })
            .def_prop_ro("win_rate", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.win_rate);
            })
            .def_prop_ro("net_profit", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.net_profit);
            })
            .def_prop_ro("gross_profit", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.gross_profit);
            })
            .def_prop_ro("gross_loss", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.gross_loss);
            })
            .def_prop_ro("profit_factor", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.profit_factor);
            })
            .def_prop_ro("expectancy", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.expectancy);
            })
            .def_prop_ro("average_win", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.average_win);
            })
            .def_prop_ro("average_loss", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.average_loss);
            })
            .def_prop_ro("streaks", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.streaks);
            })
            .def_prop_ro("holding_duration", [](const orvyquant::TradeStatisticsByCurrency &value) {
                return metric_result_object(value.holding_duration);
            });

    nb::class_<orvyquant::TradeStatisticsReport>(module, "TradeStatisticsReport")
            .def_ro("by_currency", &orvyquant::TradeStatisticsReport::by_currency)
            .def_ro("open_cycle_count", &orvyquant::TradeStatisticsReport::open_cycle_count)
            .def_ro("diagnostics", &orvyquant::TradeStatisticsReport::diagnostics)
            .def("is_consistent", &orvyquant::TradeStatisticsReport::is_consistent);

    nb::class_<orvyquant::TradeOutcomeAnalysis>(module, "TradeOutcomeAnalysis")
            .def_ro("realizations", &orvyquant::TradeOutcomeAnalysis::realizations)
            .def_ro("outcomes", &orvyquant::TradeOutcomeAnalysis::outcomes)
            .def_ro("costs", &orvyquant::TradeOutcomeAnalysis::costs)
            .def_ro("net_outcomes", &orvyquant::TradeOutcomeAnalysis::net_outcomes)
            .def_ro("statistics", &orvyquant::TradeOutcomeAnalysis::statistics);

    nb::class_<PythonTradeAnalysisOutcome>(module, "TradeAnalysisOutcome")
            .def_ro("succeeded", &PythonTradeAnalysisOutcome::succeeded)
            .def_ro("stage", &PythonTradeAnalysisOutcome::stage)
            .def_ro("error_kind", &PythonTradeAnalysisOutcome::error_kind)
            .def_prop_ro("result", [](PythonTradeAnalysisOutcome &outcome) -> orvyquant::TradeOutcomeAnalysis * { return outcome.result ? std::addressof(*outcome.result) : nullptr; }, nb::rv_policy::reference_internal);

    /** @brief Owns validated trial history for built-in DSR and CSCV-PBO metrics. */
    nb::class_<PythonExperimentSelection>(module, "ExperimentSelection")
            .def(nb::init<std::string, std::string, const PythonRunResult &,
                          const std::vector<std::uint32_t> &>(),
                 nb::arg("name"), nb::arg("version"), nb::arg("baseline_run"),
                 nb::arg("instrument_universe"))
            .def("add_trial", &PythonExperimentSelection::add_trial,
                 nb::arg("trial_id"), nb::arg("configuration_digest"), nb::arg("run"),
                 nb::arg("returns") = nb::none())
            .def("record_ineligible", &PythonExperimentSelection::record_ineligible,
                 nb::arg("trial_id"), nb::arg("configuration_digest"), nb::arg("status"),
                 nb::arg("reason"))
            .def("mark_search_history_complete",
                 &PythonExperimentSelection::mark_search_history_complete,
                 nb::arg("complete") = true)
            .def("is_consistent", &PythonExperimentSelection::is_consistent)
            .def_prop_ro("attempt_count", &PythonExperimentSelection::attempt_count)
            .def_prop_ro("trial_ids", &PythonExperimentSelection::trial_ids)
            .def("calculate_deflated_sharpe",
                 &PythonExperimentSelection::calculate_deflated_sharpe,
                 nb::arg("selected_trial_id"), nb::arg("risk_free_return"),
                 nb::arg("minimum_observations"),
                 nb::arg("effective_independent_trials"), nb::arg("trial_count_method"))
            .def("calculate_pbo", &PythonExperimentSelection::calculate_pbo,
                 nb::arg("contiguous_blocks"), nb::arg("selection_metric"),
                 nb::arg("rank_tie_rule"), nb::arg("maximum_partitions"));

    nb::class_<orvyquant::BarInterval>(module, "BarInterval")
            .def_static("from_bounds", &make_bar_interval, nb::arg("start"), nb::arg("end"))
            .def_prop_ro("start", &orvyquant::BarInterval::start)
            .def_prop_ro("end", &orvyquant::BarInterval::end)
            .def("contains", &orvyquant::BarInterval::contains, nb::arg("timestamp"))
            .def("is_complete_at", &orvyquant::BarInterval::is_complete_at,
                 nb::arg("timestamp"));

    nb::class_<orvyquant::OhlcBar>(module, "OhlcBar")
            .def(nb::new_([](const orvyquant::Price &open, const orvyquant::Price &high,
                             const orvyquant::Price &low, const orvyquant::Price &close,
                             const std::optional<orvyquant::Quantity> &volume) {
                     return orvyquant::OhlcBar{.open = open,
                                               .high = high,
                                               .low = low,
                                               .close = close,
                                               .volume = volume};
                 }),
                 nb::arg("open"), nb::arg("high"), nb::arg("low"), nb::arg("close"),
                 nb::arg("volume") = nb::none())
            .def_prop_ro("open", [](const orvyquant::OhlcBar &bar) { return bar.open; })
            .def_prop_ro("high", [](const orvyquant::OhlcBar &bar) { return bar.high; })
            .def_prop_ro("low", [](const orvyquant::OhlcBar &bar) { return bar.low; })
            .def_prop_ro("close", [](const orvyquant::OhlcBar &bar) { return bar.close; })
            .def_prop_ro("volume", [](const orvyquant::OhlcBar &bar) { return bar.volume; })
            .def("has_consistent_prices", &orvyquant::OhlcBar::has_consistent_prices);

    nb::class_<orvyquant::MarketEvent>(module, "MarketEvent")
            .def(nb::new_([](const orvyquant::MarketTimestamp &timestamp,
                             const orvyquant::Price &price, const nb::int_ &instrument_id) {
                     return orvyquant::MarketEvent{
                             .timestamp = timestamp,
                             .price = price,
                             .instrument_id =
                                     orvyquant::InstrumentId{instrument_id_value(instrument_id)}};
                 }),
                 nb::arg("timestamp"), nb::arg("price"), nb::arg("instrument_id"))
            .def_prop_ro("timestamp", [](const orvyquant::MarketEvent &event) {
                return event.timestamp;
            })
            .def_prop_ro("price", [](const orvyquant::MarketEvent &event) { return event.price; })
            .def_prop_ro("instrument_id", [](const orvyquant::MarketEvent &event) {
                return static_cast<std::uint32_t>(event.instrument_id);
            });

    nb::enum_<orvyquant::SpreadState>(module, "SpreadState")
            .value("INCOMPLETE", orvyquant::SpreadState::Incomplete)
            .value("POSITIVE", orvyquant::SpreadState::Positive)
            .value("LOCKED", orvyquant::SpreadState::Locked)
            .value("CROSSED", orvyquant::SpreadState::Crossed);

    nb::enum_<orvyquant::UnknownQuoteSizeRule>(module, "UnknownQuoteSizeRule")
            .value("ASSUME_FULL_REMAINDER",
                   orvyquant::UnknownQuoteSizeRule::AssumeFullRemainder)
            .value("WAIT_FOR_KNOWN_SIZE", orvyquant::UnknownQuoteSizeRule::WaitForKnownSize);

    nb::enum_<orvyquant::QuoteQualityAction>(module, "QuoteQualityAction")
            .value("SKIP_FOR_EXECUTION", orvyquant::QuoteQualityAction::SkipForExecution)
            .value("STOP_REPLAY", orvyquant::QuoteQualityAction::StopReplay)
            .value("ALLOW_FOR_EXECUTION", orvyquant::QuoteQualityAction::AllowForExecution);

    nb::enum_<orvyquant::TradePrintLimitRule>(module, "TradePrintLimitRule")
            .value("TOUCH_OR_BETTER", orvyquant::TradePrintLimitRule::TouchOrBetter)
            .value("TRADE_THROUGH", orvyquant::TradePrintLimitRule::TradeThrough);

    nb::enum_<orvyquant::UnknownTradeSizeRule>(module, "UnknownTradeSizeRule")
            .value("ASSUME_FULL_REMAINDER",
                   orvyquant::UnknownTradeSizeRule::AssumeFullRemainder)
            .value("WAIT_FOR_KNOWN_SIZE",
                   orvyquant::UnknownTradeSizeRule::WaitForKnownSize);

    nb::enum_<orvyquant::MidpointPriceRounding>(module, "MidpointPriceRounding")
            .value("HALF_UP", orvyquant::MidpointPriceRounding::HalfUp)
            .value("HALF_EVEN", orvyquant::MidpointPriceRounding::HalfEven);

    nb::enum_<orvyquant::BothMidpointSizes>(module, "BothMidpointSizes")
            .value("AVERAGE_DOWN", orvyquant::BothMidpointSizes::AverageDown)
            .value("AVERAGE_UP", orvyquant::BothMidpointSizes::AverageUp)
            .value("MINIMUM", orvyquant::BothMidpointSizes::Minimum);

    nb::enum_<orvyquant::OneMidpointSize>(module, "OneMidpointSize")
            .value("USE_KNOWN", orvyquant::OneMidpointSize::UseKnown)
            .value("WAIT", orvyquant::OneMidpointSize::Wait);

    nb::enum_<orvyquant::NoMidpointSizes>(module, "NoMidpointSizes")
            .value("WAIT", orvyquant::NoMidpointSizes::Wait)
            .value("ASSUME_FULL_REMAINDER",
                   orvyquant::NoMidpointSizes::AssumeFullRemainder);

    nb::enum_<PythonDepthReplenishmentRule>(module, "DepthReplenishmentRule")
            .value("RESET", PythonDepthReplenishmentRule::Reset)
            .value("CARRY_FORWARD", PythonDepthReplenishmentRule::CarryForward);

    nb::class_<orvyquant::TickSize>(module, "TickSize")
            .def_static("from_increment", [](const orvyquant::Price increment) {
                const auto tick = orvyquant::TickSize::from_increment(increment);
                if (!tick) {
                    throw nb::value_error("tick increment must be positive");
                }
                return *tick;
            })
            .def_prop_ro("increment", &orvyquant::TickSize::increment)
            .def("is_on_tick", &orvyquant::TickSize::is_on_tick, nb::arg("price"));

    nb::class_<orvyquant::MidpointSizeRules>(module, "MidpointSizeRules")
            .def(nb::new_([](const orvyquant::BothMidpointSizes both,
                             const orvyquant::OneMidpointSize one,
                             const orvyquant::NoMidpointSizes neither) {
                     return orvyquant::MidpointSizeRules{both, one, neither};
                 }),
                 nb::arg("both_sizes"), nb::arg("one_size"), nb::arg("no_sizes"));

    nb::class_<PythonInstrumentTickSize>(module, "InstrumentTickSize")
            .def(nb::new_([](const nb::int_ &instrument_id,
                             const orvyquant::TickSize tick_size) {
                     return PythonInstrumentTickSize{
                             .instrument_id =
                                     orvyquant::InstrumentId{instrument_id_value(instrument_id)},
                             .tick_size = tick_size};
                 }),
                 nb::arg("instrument_id"), nb::arg("tick_size"))
            .def_prop_ro("instrument_id", [](const PythonInstrumentTickSize &entry) {
                return static_cast<std::uint32_t>(entry.instrument_id);
            })
            .def_prop_ro("tick_size", [](const PythonInstrumentTickSize &entry) {
                return entry.tick_size;
            });

    nb::class_<orvyquant::QuoteSide>(module, "QuoteSide")
            .def(nb::new_([](const orvyquant::Price price,
                             const std::optional<orvyquant::Quantity> displayed_size) {
                     return orvyquant::QuoteSide{.price = price,
                                                 .displayed_size = displayed_size};
                 }),
                 nb::arg("price"), nb::arg("displayed_size") = nb::none())
            .def_prop_ro("price", [](const orvyquant::QuoteSide &side) { return side.price; })
            .def_prop_ro("displayed_size", [](const orvyquant::QuoteSide &side) {
                return side.displayed_size;
            });

    nb::class_<orvyquant::TopOfBook>(module, "TopOfBook")
            .def(nb::new_([](const std::optional<orvyquant::QuoteSide> &bid,
                             const std::optional<orvyquant::QuoteSide> &ask) {
                     return orvyquant::TopOfBook{.bid = bid, .ask = ask};
                 }),
                 nb::arg("bid") = nb::none(), nb::arg("ask") = nb::none())
            .def_prop_ro("bid", [](const orvyquant::TopOfBook &book) { return book.bid; })
            .def_prop_ro("ask", [](const orvyquant::TopOfBook &book) { return book.ask; })
            .def_prop_ro("spread_state", &orvyquant::TopOfBook::spread_state);

    nb::class_<orvyquant::QuoteEvent>(module, "QuoteEvent")
            .def(nb::new_(&make_quote_event), nb::arg("top_of_book"), nb::arg("timestamp"),
                 nb::arg("instrument_id"))
            .def_prop_ro("top_of_book", [](const orvyquant::QuoteEvent &event) {
                return event.top_of_book;
            })
            .def_prop_ro("timestamp", [](const orvyquant::QuoteEvent &event) {
                return event.timestamp;
            })
            .def_prop_ro("instrument_id", [](const orvyquant::QuoteEvent &event) {
                return static_cast<std::uint32_t>(event.instrument_id);
            });

    nb::class_<orvyquant::Trade>(module, "Trade")
            .def(nb::new_([](const orvyquant::Price price,
                             const std::optional<orvyquant::Quantity> size) {
                     return orvyquant::Trade{.price = price, .size = size};
                 }),
                 nb::arg("price"), nb::arg("size") = nb::none())
            .def_prop_ro("price", [](const orvyquant::Trade &trade) { return trade.price; })
            .def_prop_ro("size", [](const orvyquant::Trade &trade) { return trade.size; });

    nb::class_<orvyquant::TradePrintEvent>(module, "TradePrintEvent")
            .def(nb::new_(&make_trade_print_event), nb::arg("trade"), nb::arg("timestamp"),
                 nb::arg("instrument_id"))
            .def_prop_ro("trade", [](const orvyquant::TradePrintEvent &event) {
                return event.trade;
            })
            .def_prop_ro("timestamp", [](const orvyquant::TradePrintEvent &event) {
                return event.timestamp;
            })
            .def_prop_ro("instrument_id", [](const orvyquant::TradePrintEvent &event) {
                return static_cast<std::uint32_t>(event.instrument_id);
            });

    nb::enum_<orvyquant::BookSide>(module, "BookSide")
            .value("BID", orvyquant::BookSide::Bid)
            .value("ASK", orvyquant::BookSide::Ask);

    nb::class_<orvyquant::DepthLevel>(module, "DepthLevel")
            .def(nb::new_([](const orvyquant::Price price,
                             const orvyquant::Quantity displayed_size) {
                     return orvyquant::DepthLevel{.price = price,
                                                  .displayed_size = displayed_size};
                 }),
                 nb::arg("price"), nb::arg("displayed_size"))
            .def_prop_ro("price", [](const orvyquant::DepthLevel &level) { return level.price; })
            .def_prop_ro("displayed_size", [](const orvyquant::DepthLevel &level) {
                return level.displayed_size;
            });

    nb::class_<orvyquant::DepthUpdate>(module, "DepthUpdate")
            .def(nb::new_([](const orvyquant::BookSide side,
                             const orvyquant::Price price,
                             const orvyquant::Quantity displayed_size) {
                     return orvyquant::DepthUpdate{side, price, displayed_size};
                 }),
                 nb::arg("side"), nb::arg("price"), nb::arg("displayed_size"))
            .def_prop_ro("side", &orvyquant::DepthUpdate::side)
            .def_prop_ro("price", &orvyquant::DepthUpdate::price)
            .def_prop_ro("displayed_size", &orvyquant::DepthUpdate::displayed_size);

    nb::class_<orvyquant::DepthReplenishmentInput>(module, "DepthReplenishmentInput")
            .def_prop_ro("previous_displayed",
                         [](const orvyquant::DepthReplenishmentInput &input) {
                             return input.previous_displayed;
                         })
            .def_prop_ro("consumed", [](const orvyquant::DepthReplenishmentInput &input) {
                return input.consumed;
            })
            .def_prop_ro("updated_displayed", [](const orvyquant::DepthReplenishmentInput &input) {
                return input.updated_displayed;
            });

    nb::class_<orvyquant::BarEvent>(module, "BarEvent")
            .def_static("from_observation", &make_bar_event, nb::arg("instrument_id"),
                        nb::arg("interval"), nb::arg("available_at"), nb::arg("bar"))
            .def_prop_ro("instrument_id", [](const orvyquant::BarEvent &event) {
                return static_cast<std::uint32_t>(event.instrument_id());
            })
            .def_prop_ro("interval", &orvyquant::BarEvent::interval)
            .def_prop_ro("available_at", &orvyquant::BarEvent::available_at)
            .def_prop_ro("bar", [](const orvyquant::BarEvent &event) { return event.bar(); });

    nb::class_<orvyquant::BarOpenEvent>(module, "BarOpenEvent")
            .def(nb::new_([](const orvyquant::MarketTimestamp &starts_at,
                             const orvyquant::Price &price, const nb::int_ &instrument_id) {
                     return orvyquant::BarOpenEvent{
                             .starts_at = starts_at,
                             .price = price,
                             .instrument_id =
                                     orvyquant::InstrumentId{instrument_id_value(instrument_id)}};
                 }),
                 nb::arg("starts_at"), nb::arg("price"), nb::arg("instrument_id"))
            .def_prop_ro("starts_at", [](const orvyquant::BarOpenEvent &event) {
                return event.starts_at;
            })
            .def_prop_ro("price", [](const orvyquant::BarOpenEvent &event) { return event.price; })
            .def_prop_ro("instrument_id", [](const orvyquant::BarOpenEvent &event) {
                return static_cast<std::uint32_t>(event.instrument_id);
            });

    nb::enum_<orvyquant::LifecycleRevisionAction>(module, "LifecycleRevisionAction")
            .value("ORIGINAL", orvyquant::LifecycleRevisionAction::Original)
            .value("CORRECTION", orvyquant::LifecycleRevisionAction::Correction)
            .value("CANCELLATION", orvyquant::LifecycleRevisionAction::Cancellation)
            .value("SUPERSEDING", orvyquant::LifecycleRevisionAction::Superseding);

    nb::class_<orvyquant::LifecycleEventKey>(module, "LifecycleEventKey")
            .def(nb::new_([](std::string source_namespace, std::string source,
                             std::string event_id, const nb::int_ &revision) {
                     const auto value = checked_python_unsigned_integer(revision);
                     if (value == 0) {
                         throw nb::value_error("lifecycle revision must be positive");
                     }
                     return orvyquant::LifecycleEventKey{.source_namespace = std::move(source_namespace),
                                                        .source = std::move(source),
                                                        .event_id = std::move(event_id),
                                                        .revision = value};
                 }),
                 nb::arg("source_namespace"), nb::arg("source"), nb::arg("event_id"),
                 nb::arg("revision"))
            .def_ro("source_namespace", &orvyquant::LifecycleEventKey::source_namespace)
            .def_ro("source", &orvyquant::LifecycleEventKey::source)
            .def_ro("event_id", &orvyquant::LifecycleEventKey::event_id)
            .def_ro("revision", &orvyquant::LifecycleEventKey::revision);

    nb::class_<orvyquant::LifecycleEventEnvelope>(module, "LifecycleEventEnvelope")
            .def(nb::new_([](const orvyquant::LifecycleEventKey key,
                             const nb::int_ &terms_instrument_id,
                             const orvyquant::LifecycleRevisionAction action,
                             const std::vector<nb::int_> &affected_instruments,
                             const orvyquant::MarketTimestamp known_at,
                             const orvyquant::MarketTimestamp effective_at,
                             const std::optional<orvyquant::LifecycleEventKey> &supersedes) {
                     std::vector<orvyquant::InstrumentId> instruments;
                     instruments.reserve(affected_instruments.size());
                     for (const auto &instrument : affected_instruments) {
                         instruments.push_back(orvyquant::InstrumentId{
                                 instrument_id_value(instrument)});
                     }
                     return orvyquant::LifecycleEventEnvelope{
                             .key = key,
                             .terms_instrument_id = orvyquant::InstrumentId{
                                     instrument_id_value(terms_instrument_id)},
                             .action = action,
                             .affected_instruments = std::move(instruments),
                             .known_at = known_at,
                             .effective_at = effective_at,
                             .supersedes = supersedes};
                 }),
                 nb::arg("key"), nb::arg("terms_instrument_id"), nb::arg("action"),
                 nb::arg("affected_instruments"), nb::arg("known_at"),
                 nb::arg("effective_at"), nb::arg("supersedes") = nb::none())
            .def_ro("key", &orvyquant::LifecycleEventEnvelope::key)
            .def_prop_ro("terms_instrument_id", [](const orvyquant::LifecycleEventEnvelope &value) {
                return static_cast<std::uint32_t>(value.terms_instrument_id);
            })
            .def_ro("action", &orvyquant::LifecycleEventEnvelope::action)
            .def_prop_ro("affected_instruments", [](const orvyquant::LifecycleEventEnvelope &value) {
                std::vector<std::uint32_t> ids;
                ids.reserve(value.affected_instruments.size());
                for (const auto id : value.affected_instruments) {
                    ids.push_back(static_cast<std::uint32_t>(id));
                }
                return ids;
            })
            .def_ro("known_at", &orvyquant::LifecycleEventEnvelope::known_at)
            .def_ro("effective_at", &orvyquant::LifecycleEventEnvelope::effective_at)
            .def_ro("supersedes", &orvyquant::LifecycleEventEnvelope::supersedes);

    nb::class_<orvyquant::CustomLifecycleEvent>(module, "CustomLifecycleEvent")
            .def(nb::new_([](std::string family_key, std::string normalized_payload) {
                     return orvyquant::CustomLifecycleEvent{
                             .family_key = std::move(family_key),
                             .normalized_payload = std::move(normalized_payload)};
                 }),
                 nb::arg("family_key"), nb::arg("normalized_payload"))
            .def_ro("family_key", &orvyquant::CustomLifecycleEvent::family_key)
            .def_ro("normalized_payload", &orvyquant::CustomLifecycleEvent::normalized_payload);

    nb::class_<orvyquant::InstrumentLifecycleEvent>(module, "InstrumentLifecycleEvent")
            .def_static("custom", [](const orvyquant::LifecycleEventEnvelope &envelope,
                                      const orvyquant::CustomLifecycleEvent &payload) {
                return orvyquant::InstrumentLifecycleEvent{
                        .envelope = envelope,
                        .payload = orvyquant::InstrumentLifecyclePayload{payload}};
            }, nb::arg("envelope"), nb::arg("payload"))
            .def_ro("envelope", &orvyquant::InstrumentLifecycleEvent::envelope)
            .def_prop_ro("payload_kind", [](const orvyquant::InstrumentLifecycleEvent &event) {
                return std::holds_alternative<orvyquant::CustomLifecycleEvent>(event.payload)
                               ? "custom"
                               : "unsupported";
            })
            .def_prop_ro("custom_payload", [](const orvyquant::InstrumentLifecycleEvent &event) {
                const auto *payload =
                        std::get_if<orvyquant::CustomLifecycleEvent>(&event.payload);
                if (payload == nullptr) {
                    throw nb::value_error("lifecycle event does not contain custom payload data");
                }
                return *payload;
            });

    nb::class_<orvyquant::LifecycleSignedQuantity>(module, "LifecycleSignedQuantity")
            .def(nb::new_([](const nb::int_ &scaled_units,
                             const nb::int_ &decimal_places, const bool negative) {
                     const auto scale = checked_python_unsigned_integer(decimal_places);
                     const auto units = checked_python_unsigned_integer(scaled_units);
                     if (scale > orvyquant::max_quantity_decimal_places ||
                         (units == 0 && negative)) {
                         throw nb::value_error("invalid lifecycle signed quantity");
                     }
                     return orvyquant::LifecycleSignedQuantity{
                             .scaled_units = units,
                             .decimal_places = static_cast<std::uint8_t>(scale),
                             .negative = negative};
                 }),
                 nb::arg("scaled_units"), nb::arg("decimal_places"), nb::arg("negative"))
            .def_ro("scaled_units", &orvyquant::LifecycleSignedQuantity::scaled_units)
            .def_ro("decimal_places", &orvyquant::LifecycleSignedQuantity::decimal_places)
            .def_ro("negative", &orvyquant::LifecycleSignedQuantity::negative);

    nb::class_<orvyquant::LifecycleAssetLeg>(module, "LifecycleAssetLeg")
            .def(nb::new_([](const nb::int_ &instrument_id,
                             const orvyquant::LifecycleSignedQuantity quantity) {
                     return orvyquant::LifecycleAssetLeg{
                             .instrument_id = orvyquant::InstrumentId{
                                     instrument_id_value(instrument_id)},
                             .quantity = quantity};
                 }),
                 nb::arg("instrument_id"), nb::arg("quantity"))
            .def_prop_ro("instrument_id", [](const orvyquant::LifecycleAssetLeg &leg) {
                return static_cast<std::uint32_t>(leg.instrument_id);
            })
            .def_ro("quantity", &orvyquant::LifecycleAssetLeg::quantity);

    nb::class_<orvyquant::LifecycleCashLeg>(module, "LifecycleCashLeg")
            .def(nb::new_([](const orvyquant::Money amount) {
                     return orvyquant::LifecycleCashLeg{.amount = amount};
                 }), nb::arg("amount"))
            .def_ro("amount", &orvyquant::LifecycleCashLeg::amount);

    nb::class_<orvyquant::LifecycleDueObligation>(module, "LifecycleDueObligation")
            .def(nb::new_([](const orvyquant::MarketTimestamp due_at,
                             std::vector<orvyquant::LifecycleSettlementLeg> legs) {
                     return orvyquant::LifecycleDueObligation{
                             .due_at = due_at, .legs = std::move(legs)};
                 }),
                 nb::arg("due_at"), nb::arg("legs"))
            .def_ro("due_at", &orvyquant::LifecycleDueObligation::due_at)
            .def_prop_ro("leg_count", [](const orvyquant::LifecycleDueObligation &value) {
                return value.legs.size();
            });

    nb::class_<orvyquant::LifecyclePostingPlan>(module, "LifecyclePostingPlan")
            .def(nb::init<>())
            .def("add_position", [](orvyquant::LifecyclePostingPlan &plan,
                                     const nb::int_ &instrument_id,
                                     const orvyquant::PositionSide direction,
                                     const orvyquant::Quantity quantity) {
                plan.positions.push_back(orvyquant::LifecyclePositionAdjustment{
                        .instrument_id = orvyquant::InstrumentId{
                                instrument_id_value(instrument_id)},
                        .direction = direction,
                        .quantity = quantity});
            }, nb::arg("instrument_id"), nb::arg("direction"), nb::arg("quantity"))
            .def("add_cash", [](orvyquant::LifecyclePostingPlan &plan,
                                 const orvyquant::Money amount) {
                plan.cash.push_back(orvyquant::LifecycleCashAdjustment{.amount = amount});
            }, nb::arg("amount"))
            .def("create_receivable", [](orvyquant::LifecyclePostingPlan &plan,
                                           const orvyquant::LifecycleEventKey &id,
                                           const orvyquant::Money amount,
                                           const orvyquant::MarketTimestamp due_at) {
                plan.receivables.push_back(orvyquant::CreateLifecycleReceivable{
                        .id = id, .amount = amount, .due_at = due_at});
            }, nb::arg("id"), nb::arg("amount"), nb::arg("due_at"))
            .def("adjust_receivable", [](orvyquant::LifecyclePostingPlan &plan,
                                           const orvyquant::LifecycleEventKey &id,
                                           const orvyquant::Money delta) {
                plan.receivables.push_back(
                        orvyquant::AdjustLifecycleReceivable{.id = id, .delta = delta});
            }, nb::arg("id"), nb::arg("delta"))
            .def("cancel_receivable", [](orvyquant::LifecyclePostingPlan &plan,
                                           const orvyquant::LifecycleEventKey &id) {
                plan.receivables.push_back(orvyquant::CancelLifecycleReceivable{.id = id});
            }, nb::arg("id"))
            .def("pay_receivable", [](orvyquant::LifecyclePostingPlan &plan,
                                        const orvyquant::LifecycleEventKey &id) {
                plan.receivables.push_back(orvyquant::PayLifecycleReceivable{.id = id});
            }, nb::arg("id"))
            .def("create_obligation", [](orvyquant::LifecyclePostingPlan &plan,
                                           const orvyquant::LifecycleEventKey &id,
                                           const orvyquant::MarketTimestamp due_at,
                                           std::vector<orvyquant::LifecycleSettlementLeg> legs) {
                plan.obligations.push_back(orvyquant::CreateLifecycleObligation{
                        .id = id, .due_at = due_at, .legs = std::move(legs)});
            }, nb::arg("id"), nb::arg("due_at"), nb::arg("legs"))
            .def("settle_obligation", [](orvyquant::LifecyclePostingPlan &plan,
                                           const orvyquant::LifecycleEventKey &id) {
                plan.obligations.push_back(orvyquant::SettleLifecycleObligation{.id = id});
            }, nb::arg("id"))
            .def("roll_obligation", [](orvyquant::LifecyclePostingPlan &plan,
                                        const orvyquant::LifecycleEventKey &id,
                                        const orvyquant::MarketTimestamp previous_due_at,
                                        const orvyquant::MarketTimestamp next_due_at) {
                plan.obligations.push_back(orvyquant::RollLifecycleObligation{
                        .id = id, .previous_due_at = previous_due_at,
                        .next_due_at = next_due_at});
            }, nb::arg("id"), nb::arg("previous_due_at"), nb::arg("next_due_at"))
            .def("amend_obligation", [](orvyquant::LifecyclePostingPlan &plan,
                                         const orvyquant::LifecycleEventKey &id,
                                         const orvyquant::MarketTimestamp expected_due_at,
                                         const std::optional<orvyquant::LifecycleDueObligation> &replacement) {
                plan.obligations.push_back(orvyquant::AmendLifecycleObligation{
                        .id = id, .expected_due_at = expected_due_at,
                        .replacement = replacement});
            }, nb::arg("id"), nb::arg("expected_due_at"), nb::arg("replacement") = nb::none())
            .def_prop_ro("position_count", [](const orvyquant::LifecyclePostingPlan &plan) {
                return plan.positions.size();
            })
            .def_prop_ro("cash_count", [](const orvyquant::LifecyclePostingPlan &plan) {
                return plan.cash.size();
            })
            .def_prop_ro("receivable_action_count", [](const orvyquant::LifecyclePostingPlan &plan) {
                return plan.receivables.size();
            })
            .def_prop_ro("obligation_action_count", [](const orvyquant::LifecyclePostingPlan &plan) {
                return plan.obligations.size();
            });

    nb::class_<orvyquant::InstrumentLifecycleProposal>(module, "InstrumentLifecycleProposal")
            .def(nb::new_([](orvyquant::LifecyclePostingPlan postings) {
                     return orvyquant::InstrumentLifecycleProposal{std::move(postings)};
                 }), nb::arg("postings"))
            .def("cancel_orders_for", [](orvyquant::InstrumentLifecycleProposal &proposal,
                                          const nb::int_ &instrument_id) {
                proposal.cancel_orders_for(orvyquant::InstrumentId{
                        instrument_id_value(instrument_id)});
            }, nb::arg("instrument_id"))
            .def("close_instrument_at", [](orvyquant::InstrumentLifecycleProposal &proposal,
                                            const nb::int_ &instrument_id,
                                            const orvyquant::MarketTimestamp effective_at) {
                proposal.close_instrument_at(orvyquant::InstrumentId{
                                                     instrument_id_value(instrument_id)},
                                             effective_at);
            }, nb::arg("instrument_id"), nb::arg("effective_at"))
            .def_prop_ro("postings", &orvyquant::InstrumentLifecycleProposal::postings,
                         nb::rv_policy::reference_internal);

    nb::class_<orvyquant::ReplayEvent>(module, "ReplayEvent")
            .def_static("from_market_event", [](const orvyquant::MarketEvent &event, const orvyquant::MarketTimestamp available_at) {
                            const orvyquant::ReplayPayload payload{event};
                            return make_replay_event(payload, available_at); }, nb::arg("event"), nb::arg("available_at"))
            .def_static("from_bar_event", [](const orvyquant::BarEvent &event, const orvyquant::MarketTimestamp available_at) {
                            const orvyquant::ReplayPayload payload{event};
                            return make_replay_event(payload, available_at); }, nb::arg("event"), nb::arg("available_at"))
            .def_static("from_bar_open_event", [](const orvyquant::BarOpenEvent &event, const orvyquant::MarketTimestamp available_at) {
                            const orvyquant::ReplayPayload payload{event};
                            return make_replay_event(payload, available_at); }, nb::arg("event"), nb::arg("available_at"))
            .def_static("from_quote_event", [](const orvyquant::QuoteEvent &event, const orvyquant::MarketTimestamp available_at) {
                            const orvyquant::ReplayPayload payload{event};
                            return make_replay_event(payload, available_at); }, nb::arg("event"), nb::arg("available_at"))
            .def_static("from_trade_print_event", [](const orvyquant::TradePrintEvent &event, const orvyquant::MarketTimestamp available_at) {
                            const orvyquant::ReplayPayload payload{event};
                            return make_replay_event(payload, available_at); }, nb::arg("event"), nb::arg("available_at"))
            .def_prop_ro("available_at", &orvyquant::ReplayEvent::available_at)
            .def_prop_ro("payload_kind", [](const orvyquant::ReplayEvent &event) {
                if (std::holds_alternative<orvyquant::MarketEvent>(event.payload())) {
                    return "market";
                }
                if (std::holds_alternative<orvyquant::BarEvent>(event.payload())) {
                    return "bar";
                }
                if (std::holds_alternative<orvyquant::BarOpenEvent>(event.payload())) {
                    return "bar_open";
                }
                if (std::holds_alternative<orvyquant::Fill>(event.payload())) {
                    return "fill";
                }
                if (std::holds_alternative<orvyquant::OrderUpdate>(event.payload())) {
                    return "order_update";
                }
                if (std::holds_alternative<orvyquant::CashPosting>(event.payload())) {
                    return "cash_posting";
                }
                if (std::holds_alternative<orvyquant::FeePosting>(event.payload())) {
                    return "fee_posting";
                }
                if (std::holds_alternative<orvyquant::QuoteEvent>(event.payload())) {
                    return "quote";
                }
                if (std::holds_alternative<orvyquant::TradePrintEvent>(event.payload())) {
                    return "trade_print";
                }
                if (std::holds_alternative<orvyquant::DepthFrame>(event.payload())) {
                    return "depth";
                }
                if (std::holds_alternative<orvyquant::LifecycleReplayEvent>(event.payload())) {
                    return "instrument_lifecycle";
                }
                if (std::holds_alternative<orvyquant::OrderCancelReport>(event.payload())) {
                    return "order_cancel_report";
                }
                return "other"; })
            .def("market_event", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::MarketEvent>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain a market event");
                }
                return *payload; })
            .def("bar_event", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::BarEvent>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain a bar event");
                }
                return *payload; })
            .def("bar_open_event", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::BarOpenEvent>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain a bar-open event");
                }
                return *payload; })
            .def("quote_event", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::QuoteEvent>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain a quote event");
                }
                return *payload; })
            .def("trade_print_event", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::TradePrintEvent>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain a trade-print event");
                }
                return *payload; })
            .def("depth_frame", &depth_frame_values)
            .def("fill", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::Fill>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain a fill");
                }
                return *payload; })
            .def("order_update", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::OrderUpdate>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain an order update");
                }
                return *payload; });

    nb::class_<PythonReplayFeed>(module, "ReplayFeed")
            .def(nb::init<>())
            .def("append", &PythonReplayFeed::append, nb::arg("event"))
            .def("append_lifecycle_event", [](PythonReplayFeed &feed,
                                                const orvyquant::InstrumentLifecycleEvent &event) {
                return feed.append_lifecycle_event(event).value;
            }, nb::arg("event"))
            .def("append_depth_snapshot", [](PythonReplayFeed &feed, const orvyquant::MarketTimestamp timestamp, const orvyquant::MarketTimestamp available_at, const nb::int_ &instrument_id, const nb::int_ &book_id, std::vector<orvyquant::DepthLevel> bids, std::vector<orvyquant::DepthLevel> asks) { feed.append_depth_snapshot(timestamp, instrument_id_value(instrument_id),
                                                                                                                                                                                                                                                                                                                                       available_at, book_id_value(book_id),
                                                                                                                                                                                                                                                                                                                                       std::move(bids), std::move(asks)); }, nb::arg("timestamp"), nb::arg("available_at"), nb::arg("instrument_id"), nb::arg("book_id"), nb::arg("bids"), nb::arg("asks"))
            .def("append_depth_updates", [](PythonReplayFeed &feed, const orvyquant::MarketTimestamp timestamp, const orvyquant::MarketTimestamp available_at, const nb::int_ &instrument_id, const nb::int_ &book_id, std::vector<orvyquant::DepthUpdate> updates) { feed.append_depth_updates(timestamp, instrument_id_value(instrument_id),
                                                                                                                                                                                                                                                                                                available_at, book_id_value(book_id),
                                                                                                                                                                                                                                                                                                std::move(updates)); }, nb::arg("timestamp"), nb::arg("available_at"), nb::arg("instrument_id"), nb::arg("book_id"), nb::arg("updates"))
            .def("__len__", &PythonReplayFeed::size);

    /** @brief Merges source feeds without materializing or reordering their events eagerly. */
    module.def("merge_replay_feeds", &merge_python_replay_feeds,
               nb::arg("feeds"), nb::arg("tie_policy") = nb::none(),
               "Merge owned replay feeds by availability time; tie_policy receives tied (feed_id, row) pairs.");

    module.def(
            "parse_decimal_price",
            &parse_price,
            nb::arg("text"),
            nb::arg("scale"),
            "Parse exact decimal text using an explicit instrument price scale.");

    /** @brief Replays Python-owned event values with the built-in next-bar-open policy. */
    module.def(
            "run_next_bar_open",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_bar_open(events, std::move(strategy), feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay a Python event sequence with next-bar-open execution.");

    /** @brief Replays an owned feed, including L2 frames, with next-bar-open execution. */
    module.def(
            "run_next_bar_open",
            [](const PythonReplayFeed &feed, nb::object strategy,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_bar_open_feed(feed, std::move(strategy), feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed, including L2 frames, with next-bar-open execution.");

    /** @brief Runs caller-injected execution and admission policies without accounting. */
    module.def(
            "run_with_policies",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               nb::object execution_policy, nb::object order_validation_policy,
               nb::object hard_risk_gate, nb::object order_eligibility,
               nb::object report_delivery, nb::object stop_trigger_policy,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_with_python_policies(
                        events, std::move(strategy), std::move(execution_policy),
                        std::move(order_validation_policy), std::move(hard_risk_gate),
                        std::move(order_eligibility), std::move(report_delivery),
                        std::move(stop_trigger_policy), feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("execution_policy"),
            nb::arg("order_validation_policy") = nb::none(),
            nb::arg("hard_risk_gate") = nb::none(),
            nb::arg("order_eligibility") = nb::none(),
            nb::arg("report_delivery") = nb::none(),
            nb::arg("stop_trigger_policy") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay with Python policy objects implementing the documented callback contracts.");

    module.def(
            "run_with_policies",
            [](const PythonReplayFeed &feed, nb::object strategy,
               nb::object execution_policy, nb::object order_validation_policy,
               nb::object hard_risk_gate, nb::object order_eligibility,
               nb::object report_delivery, nb::object stop_trigger_policy,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_with_python_policies_feed(
                        feed, std::move(strategy), std::move(execution_policy),
                        std::move(order_validation_policy), std::move(hard_risk_gate),
                        std::move(order_eligibility), std::move(report_delivery),
                        std::move(stop_trigger_policy), feed_capabilities);
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("execution_policy"),
            nb::arg("order_validation_policy") = nb::none(),
            nb::arg("hard_risk_gate") = nb::none(),
            nb::arg("order_eligibility") = nb::none(),
            nb::arg("report_delivery") = nb::none(),
            nb::arg("stop_trigger_policy") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed with caller-injected Python policies.");

    /** @brief Runs L1 ask/bid touch fills with explicit quote-quality handling. */
    module.def(
            "run_next_quote_at_touch",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               const orvyquant::UnknownQuoteSizeRule size_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_quote_at_touch(events, std::move(strategy), size_rule,
                                               quality_action, maximum_quote_age_nanoseconds,
                                               feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("unknown_size_rule"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay L1 quotes using the configured side-size and quality policies.");

    module.def(
            "run_next_quote_at_touch",
            [](const PythonReplayFeed &feed, nb::object strategy,
               const orvyquant::UnknownQuoteSizeRule size_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_quote_at_touch(feed, std::move(strategy), size_rule,
                                               quality_action, maximum_quote_age_nanoseconds,
                                               feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("unknown_size_rule"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed with L1 touch execution.");

    /** @brief Runs trade-print fills with explicit limit and unknown-size rules. */
    module.def(
            "run_next_trade_print",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               const orvyquant::TradePrintLimitRule limit_rule,
               const orvyquant::UnknownTradeSizeRule size_rule,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_trade_print(events, std::move(strategy), limit_rule, size_rule,
                                            feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("limit_rule"),
            nb::arg("unknown_size_rule"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay reported prints using the configured limit and size assumptions.");

    module.def(
            "run_next_trade_print",
            [](const PythonReplayFeed &feed, nb::object strategy,
               const orvyquant::TradePrintLimitRule limit_rule,
               const orvyquant::UnknownTradeSizeRule size_rule,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_trade_print(feed, std::move(strategy), limit_rule, size_rule,
                                            feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("limit_rule"),
            nb::arg("unknown_size_rule"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed with reported-trade execution.");

    /** @brief Runs rounded L1 midpoint execution with explicit tick and size assumptions. */
    module.def(
            "run_next_quote_midpoint",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               std::vector<PythonInstrumentTickSize> tick_sizes,
               const orvyquant::MidpointPriceRounding price_rounding,
               const orvyquant::MidpointSizeRules &size_rules,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object tick_lookup, nb::object size_model) {
                return run_next_quote_midpoint(
                        events, std::move(strategy), std::move(tick_sizes), price_rounding,
                        size_rules, quality_action,
                        maximum_quote_age_nanoseconds, feed_capabilities,
                        std::move(tick_lookup), std::move(size_model));
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("tick_sizes"),
            nb::arg("price_rounding"), nb::arg("size_rules"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("tick_lookup") = nb::none(), nb::arg("size_model") = nb::none(),
            "Replay quotes with the configured tick-rounded midpoint policy.");

    module.def(
            "run_next_quote_midpoint",
            [](const PythonReplayFeed &feed, nb::object strategy,
               std::vector<PythonInstrumentTickSize> tick_sizes,
               const orvyquant::MidpointPriceRounding price_rounding,
               const orvyquant::MidpointSizeRules &size_rules,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object tick_lookup, nb::object size_model) {
                return run_next_quote_midpoint(
                        feed, std::move(strategy), std::move(tick_sizes), price_rounding,
                        size_rules, quality_action,
                        maximum_quote_age_nanoseconds, feed_capabilities,
                        std::move(tick_lookup), std::move(size_model));
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("tick_sizes"),
            nb::arg("price_rounding"), nb::arg("size_rules"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("tick_lookup") = nb::none(), nb::arg("size_model") = nb::none(),
            "Replay an owned feed with tick-rounded midpoint execution.");

    /** @brief Runs next-bar-open execution with caller-defined cash and fee models. */
    module.def(
            "run_next_bar_open_accounted",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_bar_open_accounted(
                        events, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay and atomically post fills, cash, and fee outcomes to a ledger.");

    module.def(
            "run_next_bar_open_accounted",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_bar_open_accounted(
                        feed, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), feed_capabilities);
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed and account each committed next-open fill.");

    /** @brief Runs injected Python policies with native atomic fill accounting. */
    module.def(
            "run_with_policies_accounted",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               nb::object execution_policy, PythonPortfolioLedger &ledger,
               nb::object cash_posting_model, nb::object fee_model,
               nb::object order_validation_policy, nb::object hard_risk_gate,
               nb::object capital_execution_policy, nb::object order_eligibility,
               nb::object report_delivery, nb::object stop_trigger_policy,
               nb::object lifecycle_model,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_with_python_policies_accounted(
                        events, std::move(strategy), std::move(execution_policy), ledger,
                        std::move(cash_posting_model), std::move(fee_model),
                        std::move(order_validation_policy), std::move(hard_risk_gate),
                        std::move(capital_execution_policy), std::move(order_eligibility),
                        std::move(report_delivery), std::move(stop_trigger_policy),
                        std::move(lifecycle_model), feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("execution_policy"),
            nb::arg("ledger"), nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("order_validation_policy") = nb::none(),
            nb::arg("hard_risk_gate") = nb::none(),
            nb::arg("capital_execution_policy") = nb::none(),
            nb::arg("order_eligibility") = nb::none(),
            nb::arg("report_delivery") = nb::none(),
            nb::arg("stop_trigger_policy") = nb::none(),
            nb::arg("lifecycle_model") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay caller-defined policies while retaining native accounting transactions.");

    module.def(
            "run_with_policies_accounted",
            [](const PythonReplayFeed &feed, nb::object strategy,
               nb::object execution_policy, PythonPortfolioLedger &ledger,
               nb::object cash_posting_model, nb::object fee_model,
               nb::object order_validation_policy, nb::object hard_risk_gate,
               nb::object capital_execution_policy, nb::object order_eligibility,
               nb::object report_delivery, nb::object stop_trigger_policy,
               nb::object lifecycle_model,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_with_python_policies_accounted_feed(
                        feed, std::move(strategy), std::move(execution_policy), ledger,
                        std::move(cash_posting_model), std::move(fee_model),
                        std::move(order_validation_policy), std::move(hard_risk_gate),
                        std::move(capital_execution_policy), std::move(order_eligibility),
                        std::move(report_delivery), std::move(stop_trigger_policy),
                        std::move(lifecycle_model), feed_capabilities);
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("execution_policy"),
            nb::arg("ledger"), nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("order_validation_policy") = nb::none(),
            nb::arg("hard_risk_gate") = nb::none(),
            nb::arg("capital_execution_policy") = nb::none(),
            nb::arg("order_eligibility") = nb::none(),
            nb::arg("report_delivery") = nb::none(),
            nb::arg("stop_trigger_policy") = nb::none(),
            nb::arg("lifecycle_model") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed with caller-defined policies and native accounting.");

    /** @brief Captures one canonical result after replay with caller-defined policies. */
    module.def(
            "run_with_policies_accounted_capture",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               nb::object execution_policy, PythonPortfolioLedger &ledger,
               nb::object cash_posting_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               PythonObservationSchedule schedule, nb::object order_validation_policy,
               nb::object hard_risk_gate, nb::object capital_execution_policy,
               nb::object order_eligibility, nb::object report_delivery,
               nb::object stop_trigger_policy, nb::object lifecycle_model,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_with_python_policies_accounted_capture(
                        events, std::move(strategy), std::move(execution_policy), ledger,
                        std::move(cash_posting_model), std::move(fee_model),
                        std::move(valuation_provider), std::move(metadata), std::move(schedule),
                        std::move(order_validation_policy), std::move(hard_risk_gate),
                        std::move(capital_execution_policy), std::move(order_eligibility),
                        std::move(report_delivery), std::move(stop_trigger_policy),
                        std::move(lifecycle_model), feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("execution_policy"),
            nb::arg("ledger"), nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("order_validation_policy") = nb::none(),
            nb::arg("hard_risk_gate") = nb::none(),
            nb::arg("capital_execution_policy") = nb::none(),
            nb::arg("order_eligibility") = nb::none(),
            nb::arg("report_delivery") = nb::none(),
            nb::arg("stop_trigger_policy") = nb::none(),
            nb::arg("lifecycle_model") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay custom policies, account committed fills, and capture a RunResult.");

    module.def(
            "run_with_policies_accounted_capture",
            [](const PythonReplayFeed &feed, nb::object strategy, nb::object execution_policy,
               PythonPortfolioLedger &ledger, nb::object cash_posting_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               PythonObservationSchedule schedule, nb::object order_validation_policy,
               nb::object hard_risk_gate, nb::object capital_execution_policy,
               nb::object order_eligibility, nb::object report_delivery,
               nb::object stop_trigger_policy, nb::object lifecycle_model,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_with_python_policies_accounted_capture_feed(
                        feed, std::move(strategy), std::move(execution_policy), ledger,
                        std::move(cash_posting_model), std::move(fee_model),
                        std::move(valuation_provider), std::move(metadata), std::move(schedule),
                        std::move(order_validation_policy), std::move(hard_risk_gate),
                        std::move(capital_execution_policy), std::move(order_eligibility),
                        std::move(report_delivery), std::move(stop_trigger_policy),
                        std::move(lifecycle_model), feed_capabilities);
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("execution_policy"),
            nb::arg("ledger"), nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("order_validation_policy") = nb::none(),
            nb::arg("hard_risk_gate") = nb::none(),
            nb::arg("capital_execution_policy") = nb::none(),
            nb::arg("order_eligibility") = nb::none(),
            nb::arg("report_delivery") = nb::none(),
            nb::arg("stop_trigger_policy") = nb::none(),
            nb::arg("lifecycle_model") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay custom policies from an owned feed and capture a RunResult.");

    /** @brief Runs next-open accounting and captures valuation and audit results. */
    module.def(
            "run_next_bar_open_accounted_capture",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               const PythonObservationSchedule schedule,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_bar_open_accounted_capture(
                        events, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), std::move(valuation_provider), std::move(metadata),
                        schedule, feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay and return a canonical result with equity observations, account facts, "
            "JSON, and built-in metrics.");

    module.def(
            "run_next_bar_open_accounted_capture",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               const PythonObservationSchedule schedule,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_bar_open_accounted_capture_feed(
                        feed, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), std::move(valuation_provider), std::move(metadata),
                        schedule, feed_capabilities);
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed and return its canonical accounted run result.");

    /** @brief Captures a caller-selected L1 quote-at-touch accounted run. */
    module.def(
            "run_next_quote_at_touch_accounted_capture",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               PythonObservationSchedule schedule,
               const orvyquant::UnknownQuoteSizeRule size_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_quote_at_touch_accounted_capture(
                        events, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), std::move(valuation_provider),
                        std::move(metadata), schedule, size_rule, quality_action,
                        maximum_quote_age_nanoseconds, feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("unknown_size_rule"), nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay L1 touch execution and return a canonical accounted result.");

    module.def(
            "run_next_quote_at_touch_accounted_capture",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               PythonObservationSchedule schedule,
               const orvyquant::UnknownQuoteSizeRule size_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return capture_from_owned_feed(
                        feed, [&](const auto &events) {
                            return run_next_quote_at_touch_accounted_capture(
                                    events, std::move(strategy), ledger, std::move(cash_model),
                                    std::move(fee_model), std::move(valuation_provider),
                                    std::move(metadata), std::move(schedule), size_rule,
                                    quality_action, maximum_quote_age_nanoseconds,
                                    feed_capabilities);
                        });
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("unknown_size_rule"), nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed with L1 touch execution and capture its result.");

    /** @brief Captures a caller-selected reported-trade accounted run. */
    module.def(
            "run_next_trade_print_accounted_capture",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               PythonObservationSchedule schedule,
               const orvyquant::TradePrintLimitRule limit_rule,
               const orvyquant::UnknownTradeSizeRule size_rule,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_trade_print_accounted_capture(
                        events, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), std::move(valuation_provider),
                        std::move(metadata), schedule, limit_rule, size_rule,
                        feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("limit_rule"), nb::arg("unknown_size_rule"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay reported trades and return a canonical accounted result.");

    module.def(
            "run_next_trade_print_accounted_capture",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               PythonObservationSchedule schedule,
               const orvyquant::TradePrintLimitRule limit_rule,
               const orvyquant::UnknownTradeSizeRule size_rule,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return capture_from_owned_feed(
                        feed, [&](const auto &events) {
                            return run_next_trade_print_accounted_capture(
                                    events, std::move(strategy), ledger,
                                    std::move(cash_model), std::move(fee_model),
                                    std::move(valuation_provider), std::move(metadata),
                                    std::move(schedule), limit_rule, size_rule, feed_capabilities);
                        });
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("limit_rule"), nb::arg("unknown_size_rule"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed with reported trades and capture its result.");

    /** @brief Captures a caller-selected L1 midpoint accounted run. */
    module.def(
            "run_next_quote_midpoint_accounted_capture",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               PythonObservationSchedule schedule,
               std::vector<PythonInstrumentTickSize> tick_sizes,
               const orvyquant::MidpointPriceRounding price_rounding,
               const orvyquant::MidpointSizeRules &size_rules,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object tick_lookup, nb::object size_model) {
                return run_next_quote_midpoint_accounted_capture(
                        events, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), std::move(valuation_provider),
                        std::move(metadata), schedule, std::move(tick_sizes),
                        price_rounding, size_rules, quality_action,
                        maximum_quote_age_nanoseconds, feed_capabilities,
                        std::move(tick_lookup), std::move(size_model));
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("tick_sizes"), nb::arg("price_rounding"), nb::arg("size_rules"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("tick_lookup") = nb::none(), nb::arg("size_model") = nb::none(),
            "Replay L1 midpoint execution and return a canonical accounted result.");

    module.def(
            "run_next_quote_midpoint_accounted_capture",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               nb::object valuation_provider, orvyquant::RunMetadata metadata,
               PythonObservationSchedule schedule,
               std::vector<PythonInstrumentTickSize> tick_sizes,
               const orvyquant::MidpointPriceRounding price_rounding,
               const orvyquant::MidpointSizeRules &size_rules,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object tick_lookup, nb::object size_model) {
                return capture_from_owned_feed(
                        feed, [&](const auto &events) {
                            return run_next_quote_midpoint_accounted_capture(
                                    events, std::move(strategy), ledger,
                                    std::move(cash_model), std::move(fee_model),
                                    std::move(valuation_provider), std::move(metadata),
                                    std::move(schedule), std::move(tick_sizes), price_rounding,
                                    size_rules, quality_action,
                                    maximum_quote_age_nanoseconds, feed_capabilities,
                                    std::move(tick_lookup), std::move(size_model));
                        });
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("tick_sizes"), nb::arg("price_rounding"), nb::arg("size_rules"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("tick_lookup") = nb::none(), nb::arg("size_model") = nb::none(),
            "Replay an owned feed with midpoint execution and capture its result.");

    /** @brief Runs quote-touch execution with caller-defined cash and fee models. */
    module.def(
            "run_next_quote_at_touch_accounted",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               const orvyquant::UnknownQuoteSizeRule size_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_quote_at_touch_accounted(
                        events, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), size_rule, quality_action,
                        maximum_quote_age_nanoseconds, feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("unknown_size_rule"), nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay L1 touch fills and post their ledger effects.");

    module.def(
            "run_next_quote_at_touch_accounted",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               const orvyquant::UnknownQuoteSizeRule size_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_quote_at_touch_accounted(
                        feed, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), size_rule, quality_action,
                        maximum_quote_age_nanoseconds, feed_capabilities);
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("unknown_size_rule"), nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed with accounted L1 touch execution.");

    /** @brief Runs reported-trade execution with caller-defined cash and fee models. */
    module.def(
            "run_next_trade_print_accounted",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               const orvyquant::TradePrintLimitRule limit_rule,
               const orvyquant::UnknownTradeSizeRule size_rule,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_trade_print_accounted(
                        events, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), limit_rule, size_rule, feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("limit_rule"), nb::arg("unknown_size_rule"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay reported trades and post each committed fill to a ledger.");

    module.def(
            "run_next_trade_print_accounted",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               const orvyquant::TradePrintLimitRule limit_rule,
               const orvyquant::UnknownTradeSizeRule size_rule,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_trade_print_accounted(
                        feed, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), limit_rule, size_rule, feed_capabilities);
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("limit_rule"), nb::arg("unknown_size_rule"),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed with accounted reported-trade execution.");

    /** @brief Runs midpoint execution with caller-defined cash and fee models. */
    module.def(
            "run_next_quote_midpoint_accounted",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               std::vector<PythonInstrumentTickSize> tick_sizes,
               const orvyquant::MidpointPriceRounding price_rounding,
               const orvyquant::MidpointSizeRules &size_rules,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object tick_lookup, nb::object size_model) {
                return run_next_quote_midpoint_accounted(
                        events, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), std::move(tick_sizes), price_rounding,
                        size_rules, quality_action, maximum_quote_age_nanoseconds,
                        feed_capabilities, std::move(tick_lookup), std::move(size_model));
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"), nb::arg("tick_sizes"),
            nb::arg("price_rounding"), nb::arg("size_rules"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("tick_lookup") = nb::none(), nb::arg("size_model") = nb::none(),
            "Replay midpoint fills and post their ledger effects.");

    module.def(
            "run_next_quote_midpoint_accounted",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object cash_model, nb::object fee_model,
               std::vector<PythonInstrumentTickSize> tick_sizes,
               const orvyquant::MidpointPriceRounding price_rounding,
               const orvyquant::MidpointSizeRules &size_rules,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object tick_lookup, nb::object size_model) {
                return run_next_quote_midpoint_accounted(
                        feed, std::move(strategy), ledger, std::move(cash_model),
                        std::move(fee_model), std::move(tick_sizes), price_rounding,
                        size_rules, quality_action, maximum_quote_age_nanoseconds,
                        feed_capabilities, std::move(tick_lookup), std::move(size_model));
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("cash_posting_model"), nb::arg("fee_model"), nb::arg("tick_sizes"),
            nb::arg("price_rounding"), nb::arg("size_rules"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("tick_lookup") = nb::none(), nb::arg("size_model") = nb::none(),
            "Replay an owned feed with accounted midpoint execution.");

    /** @brief Runs L2 execution against a book chosen by the Python route callback. */
    module.def(
            "run_depth_accounted",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object route_callback,
               nb::object cash_model, nb::object fee_model,
               const PythonDepthReplenishmentRule replenishment_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object custom_replenishment_policy) {
                return run_depth_accounted(
                        events, std::move(strategy), ledger, std::move(route_callback),
                        std::move(cash_model), std::move(fee_model), replenishment_rule,
                        quality_action, maximum_quote_age_nanoseconds, feed_capabilities,
                        std::move(custom_replenishment_policy));
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("book_router"), nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("replenishment_rule"), nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("replenishment_policy") = nb::none(),
            "Replay L2 depth snapshots and updates with explicit routing and accounting.");

    module.def(
            "run_depth_accounted",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object route_callback,
               nb::object cash_model, nb::object fee_model,
               const PythonDepthReplenishmentRule replenishment_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object custom_replenishment_policy) {
                return run_depth_accounted(
                        feed, std::move(strategy), ledger, std::move(route_callback),
                        std::move(cash_model), std::move(fee_model), replenishment_rule,
                        quality_action, maximum_quote_age_nanoseconds, feed_capabilities,
                        std::move(custom_replenishment_policy));
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("book_router"), nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("replenishment_rule"), nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("replenishment_policy") = nb::none(),
            "Replay an owned feed with routed, accounted L2 depth execution.");

    /** @brief Captures routed L2 depth replay as a canonical accounted result. */
    module.def(
            "run_depth_accounted_capture",
            [](const std::vector<orvyquant::ReplayEvent> &events, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object route_callback,
               nb::object cash_model, nb::object fee_model, nb::object valuation_provider,
               orvyquant::RunMetadata metadata, PythonObservationSchedule schedule,
               const PythonDepthReplenishmentRule replenishment_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object custom_replenishment_policy) {
                return run_depth_accounted_capture(
                        events, std::move(strategy), ledger, std::move(route_callback),
                        std::move(cash_model), std::move(fee_model),
                        std::move(valuation_provider), std::move(metadata), schedule,
                        replenishment_rule, quality_action, maximum_quote_age_nanoseconds,
                        feed_capabilities, std::move(custom_replenishment_policy));
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("book_router"), nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("replenishment_rule"), nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("replenishment_policy") = nb::none(),
            "Replay L2 depth and return a canonical result with account facts.");

    module.def(
            "run_depth_accounted_capture",
            [](const PythonReplayFeed &feed, nb::object strategy,
               PythonPortfolioLedger &ledger, nb::object route_callback,
               nb::object cash_model, nb::object fee_model, nb::object valuation_provider,
               orvyquant::RunMetadata metadata, PythonObservationSchedule schedule,
               const PythonDepthReplenishmentRule replenishment_rule,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities,
               nb::object custom_replenishment_policy) {
                return capture_from_owned_feed(
                        feed, [&](const auto &events) {
                            return run_depth_accounted_capture(
                                    events, std::move(strategy), ledger,
                                    std::move(route_callback), std::move(cash_model),
                                    std::move(fee_model), std::move(valuation_provider),
                                    std::move(metadata), std::move(schedule),
                                    replenishment_rule, quality_action,
                                    maximum_quote_age_nanoseconds, feed_capabilities,
                                    std::move(custom_replenishment_policy));
                        });
            },
            nb::arg("feed"), nb::arg("strategy"), nb::arg("ledger"),
            nb::arg("book_router"), nb::arg("cash_posting_model"), nb::arg("fee_model"),
            nb::arg("valuation_provider"), nb::arg("metadata"), nb::arg("schedule"),
            nb::arg("replenishment_rule"), nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            nb::arg("replenishment_policy") = nb::none(),
            "Replay an owned L2 feed and capture its canonical accounted result.");
}
