#pragma once

#include <string>
#include <string_view>

namespace texto {

/// text sin los espacios, tabuladores y saltos de línea de los extremos.
std::string trim(std::string_view text);

/// text repetido times veces, con separator entre cada una.
std::string repeat(std::string_view text, int times, std::string_view separator);

} // namespace texto
