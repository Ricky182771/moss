#ifndef CHATBOT_CODE_SESSION_RECORD_H
#define CHATBOT_CODE_SESSION_RECORD_H

#include "chatbot/types.h"

#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace chatbot::code {

/// Lo que la pantalla necesita de un mensaje y no se manda al modelo.
struct MessageNote {
    /// User: lo que escribió el usuario, sin lo que Moss le agregó.
    /// Tool: ToolResult::display.
    std::string shown{};
    bool error = false; ///< Tool: ToolResult::is_error.
};

/// El registro de la sesión: todo lo que pasó, desde el principio. Solo crece, con una excepción:
/// un User que se quedó sin respuesta sale. Podar y compactar no lo cambian: cambian la vista.
struct SessionRecord {
    /// messages[0] son las instrucciones de sistema de este momento (no se guardan en disco).
    std::vector<Message> messages{Message{Role::System, {}}};
    std::vector<MessageNote> notes{MessageNote{}}; ///< Una por mensaje.

    void add(Message message, MessageNote note = {}) {
        messages.push_back(std::move(message));
        notes.push_back(std::move(note));
    }
    void drop_last() {
        messages.pop_back();
        notes.pop_back();
    }
};

/// El resumen que sustituye a lo viejo.
struct ContextSummary {
    std::string text;     ///< El bloque completo, listo para mandar.
    std::size_t from = 1; ///< El primer mensaje del registro que se sigue mandando.
};

/// Lo que cambia entre el registro y lo que se manda. Los índices son de SessionRecord::messages.
struct ContextState {
    std::optional<ContextSummary> summary{};
    std::set<std::size_t> pruned{}; ///< Mensajes Tool cuyo contenido se quitó.
};

/// Una vez que se compactó, para la pantalla y para la sesión guardada.
struct Compaction {
    std::size_t at = 1;     ///< Cuántos mensajes tenía el registro.
    ContextSummary summary; ///< El vigente es el de la última.
    std::size_t before = 0; ///< Porcentaje del contexto antes y después.
    std::size_t after = 0;
};

/// Lo que va en lugar de un resultado podado.
[[nodiscard]] std::string pruned_text(const std::string& content);

/// La vista: los mensajes de la petición. Pura. Si record pasa validate_tool_history, empieza (tras
/// el System) con User y no tiene dos User seguidos, la vista también; sin resumen ni poda, es
/// record tal cual. Con resumen, el primer User lleva el bloque y, después, el mensaje del usuario
/// donde empieza lo que se conserva; si se compactó a medio turno, la petición de ese turno y una
/// línea para continuar. Crecer el registro no cambia lo anterior de la vista, salvo una vez: si el
/// turno en que se compactó se cancela antes de otra respuesta, el mensaje nuevo entra en ese mismo
/// User (no puede haber dos seguidos), con la petición interrumpida.
[[nodiscard]] std::vector<Message> build_view(const std::vector<Message>& record,
                                              const ContextState& state);

} // namespace chatbot::code

#endif // CHATBOT_CODE_SESSION_RECORD_H
