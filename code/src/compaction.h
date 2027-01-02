#ifndef CHATBOT_CODE_SRC_COMPACTION_H
#define CHATBOT_CODE_SRC_COMPACTION_H

#include "chatbot/code/session_record.h"
#include "chatbot/code/tool.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chatbot::code {

/// Un resultado más corto que esto no se poda: la línea que lo sustituye ahorra poco.
inline constexpr std::size_t kMinPrunedChars = 2000;
/// Caracteres de cada resultado en la transcripción que lee quien resume.
inline constexpr std::size_t kTranscriptResultChars = 1000;

/// text sin nada que cierre el bloque <tag>, en mayúsculas o minúsculas.
[[nodiscard]] std::string without_closing(std::string text, std::string_view tag);

/// Los resultados que conviene podar: los Tool que todavía se mandan completos, de más de
/// kMinPrunedChars, salvo los de la última respuesta con llamadas y los más recientes hasta sumar
/// keep_bytes. Vacía si entre todos no liberan min_freed_bytes. Pura.
[[nodiscard]] std::vector<std::size_t> results_to_prune(const SessionRecord& record,
                                                        const ContextState& state,
                                                        std::size_t keep_bytes,
                                                        std::size_t min_freed_bytes);

/// Hasta dónde resumir: el primer mensaje que se sigue mandando completo. Nunca resume un User sin
/// respuesta; los resultados de la última respuesta se conservan si caben en keep_bytes. nullopt si
/// no hay nada nuevo que resumir. Pura.
[[nodiscard]] std::optional<std::size_t> compaction_point(const SessionRecord& record,
                                                          const ContextState& state,
                                                          std::size_t keep_bytes);

/// La petición del resumen: una conversación aparte, sin llamadas, con la transcripción de lo que va
/// del resumen vigente a from en un solo User. focus: en qué fijarse (/compact), o vacío. max_bytes:
/// tope de la transcripción; si no cabe, se quita de en medio. secrets: las keys que se tapan. Pura.
[[nodiscard]] std::vector<Message> summary_request(const SessionRecord& record,
                                                   const ContextState& state, std::size_t from,
                                                   std::string_view focus, std::size_t max_bytes,
                                                   const std::vector<std::string>& secrets);

/// El bloque que sustituye a lo que va antes de from: el resumen del modelo y lo que Moss sabe sin
/// preguntarle (mensajes del usuario, archivos cambiados, comandos con su código y tareas). Pura.
[[nodiscard]] std::string summary_block(std::string_view summary, const SessionRecord& record,
                                        std::size_t from, const std::vector<TodoItem>& todos,
                                        const std::vector<std::string>& secrets);

} // namespace chatbot::code

#endif // CHATBOT_CODE_SRC_COMPACTION_H
