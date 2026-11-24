#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <string>
#include <string_view>

namespace {

    using orvyquant::Symbol;

    constexpr std::string_view max_length_text = "01234567890123456789012345678901";
    static_assert(max_length_text.size() == Symbol::max_size);
    constexpr auto max_length = Symbol::parse(max_length_text);
    static_assert(max_length && max_length->view() == max_length_text);
    static_assert(!Symbol::parse("012345678901234567890123456789012"));

    constexpr auto empty = Symbol::parse("");
    static_assert(empty && empty->view().empty());

}  // namespace

int main() {
    std::string input(45, 'X');
    if (Symbol::parse(input)) {
        return 1;
    }

    input = "EUR/USD";
    const auto symbol = Symbol::parse(input);
    input[0] = 'G';
    return symbol && symbol->view() == "EUR/USD" ? 0 : 1;
}
