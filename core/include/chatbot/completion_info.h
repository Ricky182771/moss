#ifndef CHATBOT_COMPLETION_INFO_H
#define CHATBOT_COMPLETION_INFO_H

#include "chatbot/types.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace chatbot {

/// Los tokens de una petición, según el servidor ("usage").
struct TokenUsage {
    std::size_t input = 0;  ///< prompt_tokens: todo lo que se mandó.
    std::size_t output = 0; ///< completion_tokens, con el pensamiento.
    std::optional<std::size_t> cached{}; ///< La parte de input que salió de la caché, si lo dice.
};

/// Datos de una respuesta de streaming que terminó bien.
struct CompletionInfo {
    /// Último valor no nulo de choices[0].finish_reason que llegó ("stop",
    /// "length", "content_filter", ...), o vacío si nunca llegó.
    std::string finish_reason;
    /// Las llamadas a herramientas que pidió el modelo, en orden de
    /// aparición; solo si la petición mandó herramientas. Mandan aunque
    /// finish_reason no sea "tool_calls". arguments sin validar ("{}" si
    /// llegó vacío); name puede ir vacío si nunca llegó.
    std::vector<ToolCall> tool_calls{};
    /// Llave del primer pensamiento que llegó; ReasoningContent si no llegó ninguno.
    ReasoningKey reasoning_key{ReasoningKey::ReasoningContent};
    /// El último "usage" válido; solo con RequestOptions::include_usage y si el servidor lo mandó.
    std::optional<TokenUsage> usage{};
};

} // namespace chatbot

#endif // CHATBOT_COMPLETION_INFO_H
