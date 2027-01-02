#ifndef CHATBOT_CODE_CONTEXT_USAGE_H
#define CHATBOT_CODE_CONTEXT_USAGE_H

#include "chatbot/cancel_token.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>

namespace chatbot::code {

/// La ventana de un modelo del que no se sabe nada, en tokens.
inline constexpr std::size_t kDefaultContextWindow = 128000;

/// De dónde salió la ventana. Gana la primera que haya.
enum class WindowSource {
    Config,   ///< context_window del modelo en config.json.
    Error,    ///< Lo que dijo el servidor al rechazar una petición que no cupo.
    Provider, ///< GET /models.
    Default,  ///< kDefaultContextWindow.
};

/// El modelo del cliente, para saber cuánto contexto le cabe y para la sesión guardada.
struct ModelInfo {
    std::string provider{};
    std::string model{};
    std::optional<std::size_t> context_window{}; ///< El de config.json.
    /// Pregunta al proveedor (ChatClient::find_context_window, con su propio cliente: corre en otro
    /// hilo). Vacía: no se pregunta.
    std::function<std::optional<std::size_t>(const CancelToken& cancel)> find_window{};
};

/// Cuánto contexto lleva la sesión.
struct ContextUsage {
    std::size_t tokens = 0; ///< De la última petición con su respuesta, o de la que sigue.
    bool estimated = true;  ///< No lo dijo el servidor.
    std::size_t window = kDefaultContextWindow;
    WindowSource source = WindowSource::Default;
    std::size_t pruned = 0;      ///< Resultados viejos que se quitaron, en toda la sesión.
    std::size_t compactions = 0; ///< En toda la sesión.
    std::size_t requests = 0;    ///< Peticiones al proveedor desde que se abrió.
    std::size_t peak = 0;        ///< El mayor tokens desde que se abrió.

    /// Hacia abajo: 80 quiere decir que ya va el 80 %. Puede pasar de 100.
    [[nodiscard]] std::size_t percent() const { return tokens * 100 / window; }
    bool operator==(const ContextUsage&) const = default;
};

} // namespace chatbot::code

#endif // CHATBOT_CODE_CONTEXT_USAGE_H
