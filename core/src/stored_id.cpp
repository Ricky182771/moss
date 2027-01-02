#include "chatbot/stored_id.h"

#include "chatbot/platform.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <optional>
#include <random>

namespace chatbot {

bool is_stored_id(std::string_view id) {
    if (id.empty() || id.size() > 64) {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == '-';
    });
}

std::string format_conversation_id(std::time_t time, std::uint32_t random) {
    const std::tm local = local_time(time).value_or(std::tm{});
    std::array<char, 32> stamp{};
    std::strftime(stamp.data(), stamp.size(), "%Y%m%d-%H%M%S", &local);
    std::array<char, 8> hex{};
    std::snprintf(hex.data(), hex.size(), "%06x", static_cast<unsigned>(random & 0xFFFFFFU));
    return std::string{stamp.data()} + "-" + hex.data();
}

std::uint32_t random_id_suffix() {
    try {
        std::random_device device;
        return std::uniform_int_distribution<std::uint32_t>{0, 0xFFFFFFU}(device);
    } catch (...) {
        // random_device puede lanzar si no hay fuente de entropía: se usa el reloj de alta
        // resolución como respaldo.
        return static_cast<std::uint32_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
    }
}

std::string collapse_whitespace(std::string_view text) {
    std::string collapsed;
    bool pending_space = false;
    for (const char c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
            pending_space = !collapsed.empty();
            continue;
        }
        if (pending_space) {
            collapsed.push_back(' ');
            pending_space = false;
        }
        collapsed.push_back(c);
    }
    return collapsed;
}

std::string make_title(std::string_view first_user_message) {
    const std::string collapsed = collapse_whitespace(first_user_message);
    // Cuenta puntos de código: los bytes de continuación (10xxxxxx) no cuentan.
    std::size_t code_points = 0;
    for (std::size_t i = 0; i < collapsed.size(); ++i) {
        const auto byte = static_cast<unsigned char>(collapsed[i]);
        if ((byte & 0xC0U) != 0x80U) {
            if (code_points == kTitleMaxCodePoints) {
                return collapsed.substr(0, i) + "…";
            }
            ++code_points;
        }
    }
    return collapsed;
}

} // namespace chatbot
