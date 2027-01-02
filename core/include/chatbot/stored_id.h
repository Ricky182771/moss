#ifndef CHATBOT_STORED_ID_H
#define CHATBOT_STORED_ID_H

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include <string_view>

namespace chatbot {

/// Nombres y títulos de lo que se guarda en disco: las conversaciones y las sesiones de Moss Code.

/// Largo máximo del título, en puntos de código (sin contar el "…").
inline constexpr std::size_t kTitleMaxCodePoints = 60;

/// Un id válido solo tiene dígitos, a-f y '-' (hasta 64): no puede salir de la carpeta.
[[nodiscard]] bool is_stored_id(std::string_view id);

/// id = AAAAMMDD-HHMMSS-xxxxxx (hora local + 6 hex).
[[nodiscard]] std::string format_conversation_id(std::time_t time, std::uint32_t random);

/// El sufijo al azar de un id (24 bits). Nunca lanza.
[[nodiscard]] std::uint32_t random_id_suffix();

/// Cada secuencia de espacios y saltos como un solo espacio, sin los de los extremos.
[[nodiscard]] std::string collapse_whitespace(std::string_view text);

/// Título a partir del primer mensaje del usuario: collapse_whitespace, truncado a
/// kTitleMaxCodePoints puntos de código sin partir un carácter UTF-8, más "…" si se truncó.
[[nodiscard]] std::string make_title(std::string_view first_user_message);

} // namespace chatbot

#endif // CHATBOT_STORED_ID_H
