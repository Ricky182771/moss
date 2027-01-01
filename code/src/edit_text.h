#ifndef CHATBOT_CODE_SRC_EDIT_TEXT_H
#define CHATBOT_CODE_SRC_EDIT_TEXT_H

#include <cstddef>
#include <string>
#include <string_view>
#include <variant>

namespace chatbot::code {

/// Más grande que esto no se lee ni se edita.
inline constexpr std::size_t kMaxFileBytes = 10 * 1024 * 1024;

/// Por qué no se puede aplicar una edición.
struct EditError {
    std::string message; ///< En inglés: le dice al modelo qué corregir.
    std::string display; ///< En español, una línea.
};
/// El contenido nuevo completo o el error.
using EditResult = std::variant<std::string, EditError>;

/// Cambia old_string por new_string en original (los bytes del archivo), sin tocar el disco.
/// - old_string tiene que aparecer exactamente una vez, o replace_all.
/// - Si el archivo es todo \r\n, los \n del modelo cuentan como \r\n; si es mixto, se compara tal
///   cual. El resto del archivo no cambia ni un byte.
/// - Conserva el BOM y si el archivo terminaba o no en salto de línea.
[[nodiscard]] EditResult apply_edit(std::string_view original, std::string_view old_string,
                                    std::string_view new_string, bool replace_all);

} // namespace chatbot::code

#endif // CHATBOT_CODE_SRC_EDIT_TEXT_H
