#ifndef ORVYQUANT_DOMAIN_RUN_RESULT_SINK_HPP
#define ORVYQUANT_DOMAIN_RUN_RESULT_SINK_HPP

#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <concepts>
#include <cstdint>
#include <exception>
#include <type_traits>
#include <utility>

namespace orvyquant {

    /// A caller sink rejected a finalized result.
    enum class RunResultSinkFailure : std::uint8_t { Rejected };

    /** @brief Sink contract for a complete, immutable single-run result.
     *
     * The sink receives the same finalized canonical result retained in memory.
     * It may serialize or stream the result into its own destination. A write
     * failure is recorded separately and never changes replay completion or the
     * retained in-memory facts.
     */
    template <typename Sink>
    concept RunResultSink = requires(Sink &sink, const RunResult<> &result) {
        { sink.write(result) } -> std::same_as<Result<void, RunResultSinkFailure>>;
    };

    /// Sentinel used when the caller does not request a sink.
    struct NoRunResultSink {};

    /// Performs one post-run sink write and records its independent outcome.
    template <RunResultSink Sink>
    void deliver_run_result(RunResult<> &result, Sink &sink) {
        try {
            const auto delivered = sink.write(std::as_const(result));
            if (delivered) {
                result.sink_delivery = RunSinkDeliveryStatus::Delivered;
                return;
            }
            result.sink_delivery = RunSinkDeliveryStatus::Failed;
            result.sink_issue = RunSinkIssue::Rejected;
        } catch (const std::exception &error) {
            static_cast<void>(error);
            result.sink_delivery = RunSinkDeliveryStatus::Failed;
            result.sink_issue = RunSinkIssue::Threw;
        } catch (...) {
            result.sink_delivery = RunSinkDeliveryStatus::Failed;
            result.sink_issue = RunSinkIssue::Threw;
        }
    }

    inline void deliver_run_result(RunResult<> & /*unused*/, NoRunResultSink & /*unused*/) noexcept {}

} // namespace orvyquant

#endif
