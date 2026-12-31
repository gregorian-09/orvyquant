#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/vector.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/accounting/position.hpp"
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
#include "orvyquant/domain/headers/replay/replay_event.hpp"
#include "orvyquant/domain/headers/instruments/tick_size.hpp"
#include "orvyquant/engine/headers/engine.hpp"

namespace nb = nanobind;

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
        PythonReplayFeed() = default;
        PythonReplayFeed(const PythonReplayFeed &) = delete;
        PythonReplayFeed &operator=(const PythonReplayFeed &) = delete;
        PythonReplayFeed(PythonReplayFeed &&) noexcept = default;
        PythonReplayFeed &operator=(PythonReplayFeed &&) noexcept = default;
        ~PythonReplayFeed() = default;

        /** @brief Acquires exclusive iteration for one synchronous replay call. */
        [[nodiscard]] bool try_begin_replay() const noexcept {
            return !std::exchange(replay_active_, true);
        }

        /** @brief Releases the read lock after replay and all Python hooks finish. */
        void end_replay() const noexcept { replay_active_ = false; }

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
            events_.push_back(event);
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
        [[nodiscard]] std::size_t size() const noexcept { return events_.size(); }

        /** @brief Begins read-only iteration for the C++ replay range contract. */
        [[nodiscard]] auto begin() const noexcept { return events_.begin(); }

        /** @brief Ends read-only iteration for the C++ replay range contract. */
        [[nodiscard]] auto end() const noexcept { return events_.end(); }

    private:
        struct DepthSnapshotStorage {
            std::vector<orvyquant::DepthLevel> bids;
            std::vector<orvyquant::DepthLevel> asks;
        };

        void ensure_mutable() const {
            if (replay_active_) {
                throw nb::value_error("a replay feed cannot be changed while replay is active");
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

        std::vector<std::unique_ptr<DepthSnapshotStorage>> depth_snapshots_;
        std::vector<std::unique_ptr<std::vector<orvyquant::DepthUpdate>>> depth_updates_;
        std::vector<orvyquant::ReplayEvent> events_;
        mutable bool replay_active_{false};
    };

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
                !nb::callable(strategy_.attr("on_event"))) {
                throw nb::type_error("strategy must provide callable on_event(event, context)");
            }
        }

        /** @brief Delivers one subscribed event and invalidates its context on return. */
        void operator()(const orvyquant::ReplayEvent &event,
                        const orvyquant::ExecutionReplayContext &context) const {
            auto state = std::make_shared<PythonContextState>();
            state->execution = &context;
            const PythonContextScope scope{state};
            strategy_.attr("on_event")(event, nb::cast(PythonStrategyContext{state}));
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
        } else {
            return "strategy_input_requirement";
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

    /** @brief Associates one instrument identity with its explicit fixed tick grid. */
    struct PythonInstrumentTickSize {
        orvyquant::InstrumentId instrument_id;
        orvyquant::TickSize tick_size;
    };

    /** @brief Builds a checked instrument-to-tick lookup for the midpoint policy. */
    template <orvyquant::ReplayEventRange Events>
    PythonReplayOutcome run_next_quote_midpoint(
            const Events &events, nb::object strategy,
            std::vector<PythonInstrumentTickSize> tick_sizes,
            const orvyquant::MidpointPriceRounding price_rounding,
            const orvyquant::MidpointSizeRules &size_rules,
            const orvyquant::QuoteQualityAction quote_quality_action,
            const nb::handle maximum_quote_age_nanoseconds,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        std::ranges::sort(tick_sizes, {}, &PythonInstrumentTickSize::instrument_id);
        const auto duplicate = std::ranges::adjacent_find(
                tick_sizes, {}, &PythonInstrumentTickSize::instrument_id);
        if (duplicate != tick_sizes.end()) {
            throw nb::value_error("tick_sizes contains a duplicate instrument_id");
        }

        const auto tick_lookup = [ticks = std::move(tick_sizes)](
                                         const orvyquant::InstrumentId instrument_id) noexcept
                -> std::optional<orvyquant::TickSize> {
            const auto found = std::ranges::lower_bound(
                    ticks, instrument_id, {}, &PythonInstrumentTickSize::instrument_id);
            if (found == ticks.end() || found->instrument_id != instrument_id) {
                return std::nullopt;
            }
            return found->tick_size;
        };
        auto policy = orvyquant::NextQuoteMidpointPolicy{
                std::move(tick_lookup), price_rounding, size_rules};
        const auto max_age = maximum_quote_age(maximum_quote_age_nanoseconds);
        const orvyquant::QuoteQualityPolicy quality{
                .invalid_quote_action = quote_quality_action,
                .maximum_quote_age = max_age};
        return run_python_execution(events, std::move(strategy), policy, quality,
                                    feed_capabilities);
    }

    /** @brief Adapts the owned feed overload to nanobind's concrete function pointer. */
    PythonReplayOutcome run_next_bar_open_feed(
            const PythonReplayFeed &feed, nb::object strategy,
            const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
        return run_next_bar_open(feed, std::move(strategy), feed_capabilities);
    }

    /**
     * @brief Builds a valid market order from checked Python scalar IDs and domain values.
     * @param instrument_id Unsigned catalog identity in the 32-bit domain.
     * @param side Buy or sell direction.
     * @param quantity Positive adapter-unit quantity.
     * @return Empty for a zero quantity; invalid IDs raise a Python value error.
     */
    std::optional<orvyquant::OrderRequest> make_market_order(
            const nb::int_ &instrument_id, const orvyquant::OrderSide side,
            const orvyquant::Quantity quantity) {
        return orvyquant::OrderRequest::market(
                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, side, quantity);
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

    /** @brief Converts a risk result into a stable Python-facing receipt value. */
    struct PythonSubmissionOutcome {
        bool accepted{};                       ///< True when the submission produced an accepted order ID.
        std::optional<std::uint64_t> order_id; ///< Empty for a rejected or ID-less decision.
        bool is_new{};                         ///< True only for the call that first recorded the decision.
        std::string error_kind;                ///< Empty on success; otherwise the typed error family.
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
        const auto *const error_kind = std::visit(
                []<typename Error>(const Error &) {
                    if constexpr (std::same_as<Error, orvyquant::OrderSubmissionError>) {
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
        return PythonSubmissionOutcome{
                .accepted = false, .order_id = std::nullopt, .is_new = false, .error_kind = error_kind};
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

} // namespace

/**
 * @brief Registers OrvyQuant's domain values, replay inputs, and strategy adapter.
 * @note Replay-event constructors retain availability validation to prevent look-ahead.
 *       Strategy callbacks use the same C++ order-admission and event-visibility paths.
 */
// NOLINTNEXTLINE
NB_MODULE(orvyquant, module) {
    module.doc() = "Nanobind access to OrvyQuant's exact fixed-point pricing types.";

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
            .def_static("market", &make_market_order, nb::arg("instrument_id"),
                        nb::arg("side"), nb::arg("quantity"))
            .def_static(
                    "limit",
                    [](const nb::int_ &instrument_id, const orvyquant::OrderSide side,
                       const orvyquant::Quantity quantity, const orvyquant::Price price) {
                        return orvyquant::OrderRequest::limit(
                                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, side,
                                quantity, price);
                    },
                    nb::arg("instrument_id"), nb::arg("side"), nb::arg("quantity"),
                    nb::arg("limit_price"))
            .def_prop_ro("instrument_id", [](const orvyquant::OrderRequest &request) {
                return static_cast<std::uint32_t>(request.instrument_id());
            })
            .def_prop_ro("side", &orvyquant::OrderRequest::side)
            .def_prop_ro("quantity", &orvyquant::OrderRequest::quantity)
            .def_prop_ro("type", &orvyquant::OrderRequest::type)
            .def_prop_ro("limit_price", &orvyquant::OrderRequest::limit_price)
            .def_prop_ro("time_in_force", &orvyquant::OrderRequest::time_in_force)
            .def_prop_ro("expires_at", &orvyquant::OrderRequest::expires_at);

    nb::class_<orvyquant::OrderSubmissionId>(module, "OrderSubmissionId")
            .def(nb::new_(&make_submission_id), nb::arg("sequence"), nb::arg("submitter"))
            .def_prop_ro("sequence", [](const orvyquant::OrderSubmissionId &key) {
                return key.sequence;
            })
            .def_prop_ro("submitter", [](const orvyquant::OrderSubmissionId &key) {
                return static_cast<std::uint32_t>(key.submitter);
            });

    nb::class_<orvyquant::OrderCancelRequestId>(module, "OrderCancelRequestId")
            .def(nb::new_(&make_cancel_id), nb::arg("sequence"), nb::arg("submitter"))
            .def_prop_ro("sequence", [](const orvyquant::OrderCancelRequestId &key) {
                return key.sequence;
            })
            .def_prop_ro("submitter", [](const orvyquant::OrderCancelRequestId &key) {
                return static_cast<std::uint32_t>(key.submitter);
            });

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
            .def_prop_ro("scaled_units", &orvyquant::Money::scaled_units)
            .def_prop_ro("currency_id", [](const orvyquant::Money &money) {
                return static_cast<std::uint32_t>(money.currency_id());
            })
            .def_prop_ro("decimal_places", &orvyquant::Money::decimal_places);

    nb::class_<orvyquant::Position>(module, "Position")
            .def_prop_ro("instrument_id", [](const orvyquant::Position &position) {
                return static_cast<std::uint32_t>(position.instrument_id());
            })
            .def_prop_ro("side", &orvyquant::Position::side)
            .def_prop_ro("quantity", &orvyquant::Position::quantity);

    nb::class_<orvyquant::Fill>(module, "Fill")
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
            .def("cancel", [](const PythonStrategyContext &context, const orvyquant::OrderCancelRequestId key, const nb::int_ &order_id) { return cancel_outcome(context.cancel(
                                                                                                                                                   key, orvyquant::OrderId{checked_python_unsigned_integer(order_id)})); }, nb::arg("key"), nb::arg("order_id"))
            .def("replace", [](const PythonStrategyContext &context, const orvyquant::OrderCancelRequestId cancel_key, const orvyquant::OrderSubmissionId submission_key, const nb::int_ &old_order_id, const orvyquant::OrderRequest &request) { return replace_outcome(context.replace(
                                                                                                                                                                                                                                                          cancel_key, submission_key,
                                                                                                                                                                                                                                                          orvyquant::OrderId{checked_python_unsigned_integer(old_order_id)},
                                                                                                                                                                                                                                                          request)); }, nb::arg("cancel_key"), nb::arg("submission_key"), nb::arg("old_order_id"), nb::arg("request"))
            .def("order", &PythonStrategyContext::order, nb::arg("order_id"))
            .def("cash", &PythonStrategyContext::cash, nb::arg("currency_id"))
            .def("position", &PythonStrategyContext::position, nb::arg("instrument_id"));

    nb::class_<PythonSubmissionOutcome>(module, "SubmissionOutcome")
            .def_ro("accepted", &PythonSubmissionOutcome::accepted)
            .def_ro("order_id", &PythonSubmissionOutcome::order_id)
            .def_ro("is_new", &PythonSubmissionOutcome::is_new)
            .def_ro("error_kind", &PythonSubmissionOutcome::error_kind);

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

    nb::class_<PythonReplayOutcome>(module, "ReplayOutcome")
            .def_ro("succeeded", &PythonReplayOutcome::succeeded)
            .def_ro("error_kind", &PythonReplayOutcome::error_kind);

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
            .def("append_depth_snapshot", [](PythonReplayFeed &feed, const orvyquant::MarketTimestamp timestamp, const orvyquant::MarketTimestamp available_at, const nb::int_ &instrument_id, const nb::int_ &book_id, std::vector<orvyquant::DepthLevel> bids, std::vector<orvyquant::DepthLevel> asks) { feed.append_depth_snapshot(timestamp, instrument_id_value(instrument_id),
                                                                                                                                                                                                                                                                                                                                       available_at, book_id_value(book_id),
                                                                                                                                                                                                                                                                                                                                       std::move(bids), std::move(asks)); }, nb::arg("timestamp"), nb::arg("available_at"), nb::arg("instrument_id"), nb::arg("book_id"), nb::arg("bids"), nb::arg("asks"))
            .def("append_depth_updates", [](PythonReplayFeed &feed, const orvyquant::MarketTimestamp timestamp, const orvyquant::MarketTimestamp available_at, const nb::int_ &instrument_id, const nb::int_ &book_id, std::vector<orvyquant::DepthUpdate> updates) { feed.append_depth_updates(timestamp, instrument_id_value(instrument_id),
                                                                                                                                                                                                                                                                                                available_at, book_id_value(book_id),
                                                                                                                                                                                                                                                                                                std::move(updates)); }, nb::arg("timestamp"), nb::arg("available_at"), nb::arg("instrument_id"), nb::arg("book_id"), nb::arg("updates"))
            .def("__len__", &PythonReplayFeed::size);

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
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_quote_midpoint(
                        events, std::move(strategy), std::move(tick_sizes), price_rounding,
                        size_rules, quality_action,
                        maximum_quote_age_nanoseconds, feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("tick_sizes"),
            nb::arg("price_rounding"), nb::arg("size_rules"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay quotes with the configured tick-rounded midpoint policy.");

    module.def(
            "run_next_quote_midpoint",
            [](const PythonReplayFeed &feed, nb::object strategy,
               std::vector<PythonInstrumentTickSize> tick_sizes,
               const orvyquant::MidpointPriceRounding price_rounding,
               const orvyquant::MidpointSizeRules &size_rules,
               const orvyquant::QuoteQualityAction quality_action,
               const nb::object &maximum_quote_age_nanoseconds,
               const std::vector<orvyquant::InstrumentReplayCapabilities> &feed_capabilities) {
                return run_next_quote_midpoint(
                        feed, std::move(strategy), std::move(tick_sizes), price_rounding,
                        size_rules, quality_action,
                        maximum_quote_age_nanoseconds, feed_capabilities);
            },
            nb::arg("events"), nb::arg("strategy"), nb::arg("tick_sizes"),
            nb::arg("price_rounding"), nb::arg("size_rules"),
            nb::arg("quote_quality_action"),
            nb::arg("maximum_quote_age_nanoseconds") = nb::none(),
            nb::arg("feed_capabilities") =
                    std::vector<orvyquant::InstrumentReplayCapabilities>{},
            "Replay an owned feed with tick-rounded midpoint execution.");
}
