#include "texto/texto.h"

namespace texto {

std::string trim(std::string_view text) {
    constexpr std::string_view kBlank = " \t\r\n";
    const std::size_t first = text.find_first_not_of(kBlank);
    if (first == std::string_view::npos) {
        return {};
    }
    const std::size_t last = text.find_last_not_of(kBlank);
    return std::string{text.substr(first, last - first + 1)};
}

std::string repeat(std::string_view text, int times, std::string_view separator) {
    std::string out;
    for (int i = 0; i < times; ++i) {
        if (i > 0) {
            out += separator;
        }
        out += text;
    }
    return out;
}

} // namespace texto
