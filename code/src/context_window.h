#ifndef CHATBOT_CODE_SRC_CONTEXT_WINDOW_H
#define CHATBOT_CODE_SRC_CONTEXT_WINDOW_H

#include "chatbot/code/context_usage.h"
#include "chatbot/completion_info.h"
#include "chatbot/error.h"

#include <cstddef>
#include <optional>

namespace chatbot::code {

/// Tokens de un texto de bytes bytes, hacia arriba: uno por cada 3.5.
[[nodiscard]] constexpr std::size_t estimated_tokens(std::size_t bytes) {
    return (bytes * 2 + 6) / 7;
}

/// El servidor dijo que la petición no cabe.
struct ContextOverflow {
    std::optional<std::size_t> window; ///< Si dijo cuánto cabe (entre 1 024 y 10 000 000).
};

/// Reconoce en un InvalidRequest las frases con que los servidores compatibles con OpenAI dicen que
/// no cupo; nullopt con cualquier otro error. Pura.
[[nodiscard]] std::optional<ContextOverflow> context_overflow(const ChatError& error);

/// La ventana del modelo y los tokens de cada petición, según el servidor o estimados.
class ContextMeter {
public:
    /// Otro modelo: lo que se sabía de la ventana del anterior ya no vale.
    void set_model(std::optional<std::size_t> configured);
    void set_provider_window(std::size_t window) { provider_ = window; }
    void set_error_window(std::size_t window) { error_ = window; }

    [[nodiscard]] std::size_t window() const;
    [[nodiscard]] WindowSource source() const;
    /// Lo que de verdad cabe: lo que dijo el servidor gana aunque config.json diga más.
    [[nodiscard]] std::size_t real_window() const;

    /// El servidor contó usage.input tokens en un cuerpo de body_bytes.
    void measure(std::size_t body_bytes, const TokenUsage& usage);
    /// Los tokens de un cuerpo de body_bytes. Con una medida, parte de ella: lo nuevo se estima y,
    /// si el cuerpo encogió, en proporción.
    [[nodiscard]] std::size_t estimate(std::size_t body_bytes) const;
    /// Cuántos bytes de texto caben en tokens, sin pasarse si el texto rinde menos que 3.5 por token.
    [[nodiscard]] std::size_t bytes_in(std::size_t tokens) const;

private:
    std::optional<std::size_t> configured_;
    std::optional<std::size_t> error_;
    std::optional<std::size_t> provider_;
    std::size_t measured_bytes_ = 0;
    std::size_t measured_tokens_ = 0; ///< 0: sin medida.
};

} // namespace chatbot::code

#endif // CHATBOT_CODE_SRC_CONTEXT_WINDOW_H
