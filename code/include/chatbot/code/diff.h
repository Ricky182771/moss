#ifndef CHATBOT_CODE_DIFF_H
#define CHATBOT_CODE_DIFF_H

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace chatbot::code {

enum class DiffLineKind { Context, Added, Removed };

/// Una línea de un diff. text apunta a los textos del FileDiff que la trae.
struct DiffLine {
    DiffLineKind kind = DiffLineKind::Context;
    std::size_t old_line = 0; ///< Número desde 1 en el texto anterior; 0 si es agregada.
    std::size_t new_line = 0; ///< Número desde 1 en el texto nuevo; 0 si es quitada.
    std::string_view text;    ///< Sin el '\n' final; un '\r' sí se queda.
    bool no_newline = false;  ///< Última línea del texto, sin salto al final.
};

/// Cambios cercanos con sus líneas de contexto.
struct DiffHunk {
    std::vector<DiffLine> lines;
};

/// Diferencia por líneas entre dos textos. Es dueño de los dos: se puede copiar y guardar.
struct FileDiff {
    std::shared_ptr<const std::string> before;
    std::shared_ptr<const std::string> after;
    std::vector<DiffHunk> hunks; ///< Vacío si los textos son iguales.
    std::size_t added = 0;
    std::size_t removed = 0;
};

/// Líneas sin cambio alrededor de cada bloque.
inline constexpr std::size_t kDiffContextLines = 3;

/// Diff de Myers con tope de trabajo: si los textos se parecen demasiado poco, lo que queda entre
/// el principio y el final comunes sale como un bloque quitado y uno agregado (correcto, pero no
/// mínimo). Un '\n' final que falta cuenta como diferencia en la última línea.
[[nodiscard]] FileDiff diff_text(std::string before, std::string after);

} // namespace chatbot::code

#endif // CHATBOT_CODE_DIFF_H
