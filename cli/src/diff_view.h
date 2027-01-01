#ifndef CHATBOT_CLI_DIFF_VIEW_H
#define CHATBOT_CLI_DIFF_VIEW_H

#include "conversation.h"
#include "theme.h"

#include <ftxui/dom/elements.hpp>

#include <string_view>
#include <vector>

namespace chatbot::cli {

/// Filas de un cambio ya contestado y plegado.
inline constexpr int kFoldedDiffRows = 12;
/// Filas como mucho de un cambio abierto: la entrada se dibuja entera en memoria.
inline constexpr int kMaxDiffRows = 5000;

/// El diff de un cambio: número de línea, "+", "−" o espacio, y el texto, que pasa a la fila
/// siguiente si no cabe (nunca se corta: es lo que se aprueba). Con más de max_rows filas, la
/// última dice "… N líneas más", con hint detrás.
[[nodiscard]] ftxui::Element render_diff(const std::vector<DiffRow>& rows, int width,
                                         const Palette& palette, int max_rows,
                                         std::string_view hint);

} // namespace chatbot::cli

#endif // CHATBOT_CLI_DIFF_VIEW_H
