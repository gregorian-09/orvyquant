#ifndef ORVYQUANT_ENGINE_HPP
#define ORVYQUANT_ENGINE_HPP

#include <concepts>
#include <functional>
#include <ranges>

namespace orvyquant {

    /// Dispatches events in caller-supplied order. The caller schedules their delivery.
    template <std::ranges::input_range Events, typename Handler>
        requires std::invocable<Handler&, std::ranges::range_reference_t<Events>>
    void replay(Events&& events, Handler&& handle_event) {
        for (auto&& event : events) {
            std::invoke(handle_event, static_cast<decltype(event)>(event));
        }
    }

}  // namespace orvyquant

#endif
