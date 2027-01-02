#ifndef CHATBOT_CHAT_CLIENT_H
#define CHATBOT_CHAT_CLIENT_H

#include "chatbot/cancel_token.h"
#include "chatbot/completion_info.h"
#include "chatbot/config.h"
#include "chatbot/result.h"
#include "chatbot/sleeper.h"
#include "chatbot/transport.h"
#include "chatbot/types.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace chatbot {

/// Un incremento del flujo: texto de la respuesta (delta.content),
/// pensamiento del modelo (delta.reasoning_content o delta.reasoning) o el
/// aviso de que empezó una llamada a herramienta (ToolCallStarted, solo si
/// la petición mandó herramientas). El pensamiento vuelve al modelo solo con
/// RequestOptions::replay_reasoning.
struct StreamDelta {
    enum class Kind { Content, Reasoning, ToolCallStarted };
    Kind kind = Kind::Content;
    /// Nunca vacío; vale solo durante la llamada. En ToolCallStarted, el
    /// nombre de la herramienta.
    std::string_view text;
    /// Solo ToolCallStarted: el lugar de la llamada en CompletionInfo::tool_calls.
    std::size_t tool_index{0};
};

/// Callback de streaming: recibe cada incremento, de texto, de pensamiento
/// o de llamada, en el orden en que llegan. Devolver false cancela la
/// petición (se devuelve ErrorKind::Cancelled).
using StreamDeltaCallback = std::function<bool(const StreamDelta& delta)>;

/// Una herramienta que se ofrece al modelo (formato OpenAI "function").
struct ToolSpec {
    std::string name;
    std::string description;
    std::string parameters; ///< JSON Schema como texto; tiene que ser un objeto.
};

/// Opciones de la petición del modo código (guias/18-moss-code.md, 3.2 y 3.4).
/// Por defecto, el cuerpo es el del chat, byte por byte.
struct RequestOptions {
    /// Con herramientas se mandan "tools" y "tool_choice": "auto"; sin
    /// ellas, ninguna de las dos llaves. Nombre vacío o repetido, o
    /// parameters que no es un objeto JSON: error Config sin mandar nada.
    std::vector<ToolSpec> tools{};
    /// true: cada asistente con reasoning lo lleva en su llave
    /// (reasoning_key). false: el pensamiento nunca se manda.
    bool replay_reasoning{false};
    /// Pide el uso de tokens ("stream_options": {"include_usage": true}) y lo regresa en
    /// CompletionInfo::usage. Si el servidor responde 400 nombrando stream_options, complete_stream
    /// repite una vez sin él, y este cliente ya no lo vuelve a mandar.
    bool include_usage{false};
};

/// Cliente del chat: peticiones completas o por streaming, con reintentos.
/// Las excepciones internas nunca cruzan la API pública (sección 6).
class ChatClient {
public:
    /// Toma posesión del transporte. Usa RealSleeper salvo que se inyecte
    /// otro (para que las pruebas no esperen de verdad).
    ChatClient(Config config, std::unique_ptr<Transport> transport);
    ChatClient(Config config, std::unique_ptr<Transport> transport,
               std::unique_ptr<Sleeper> sleeper);
    ~ChatClient();

    ChatClient(const ChatClient&) = delete;
    ChatClient& operator=(const ChatClient&) = delete;
    ChatClient(ChatClient&&) = delete;
    ChatClient& operator=(ChatClient&&) = delete;

    /// Envía la conversación completa y devuelve el contenido de la respuesta
    /// del asistente (choices[0].message.content). Nunca lanza excepciones.
    /// Con cancel: se revisa antes de cada intento, viaja al transporte e
    /// interrumpe la espera de reintento; si se cancela, devuelve
    /// ErrorKind::Cancelled sin reintentar. El token debe vivir toda la llamada.
    [[nodiscard]] Result<std::string> complete(const std::vector<Message>& messages,
                                               const CancelToken* cancel = nullptr);

    /// Igual que complete() pero pidiendo stream:true al servidor: entrega
    /// los incrementos de texto y de pensamiento por on_delta conforme llegan
    /// (en un mismo chunk, primero el pensamiento, luego el texto y al final
    /// las llamadas) y devuelve el resultado: en éxito, CompletionInfo; el
    /// texto completo ya pasó por el callback. Con herramientas en options,
    /// cada llamada a herramienta sale una vez como ToolCallStarted en cuanto
    /// se conoce su nombre, en orden de aparición, y completa en
    /// CompletionInfo::tool_calls; sin herramientas, los tool_calls del
    /// servidor se ignoran. Reintenta igual que complete() mientras no se
    /// haya entregado ningún delta, de ningún tipo, ni llegado ningún pedazo
    /// de llamada. Con error o cancelación, las llamadas a medias se
    /// descartan. Cancela si on_delta devuelve false o con cancel, igual que
    /// complete(). options: herramientas y pensamiento de regreso
    /// (RequestOptions). Nunca lanza excepciones.
    [[nodiscard]] Result<CompletionInfo> complete_stream(const std::vector<Message>& messages,
                                                         const StreamDeltaCallback& on_delta,
                                                         const CancelToken* cancel = nullptr,
                                                         const RequestOptions& options = {});

    /// GET {base_url}/models: los id de modelo que da el servidor, sin el
    /// prefijo "models/" (Gemini), sin duplicados y en orden alfabético. No
    /// necesita modelo en la configuración (solo URL y key, o un servidor
    /// local). Mismo mapeo de errores, reintentos y cancelación que
    /// complete(); "data" ausente o que no es arreglo da BadResponse. Nunca
    /// lanza excepciones.
    [[nodiscard]] Result<std::vector<std::string>> list_models(const CancelToken* cancel = nullptr);

    /// La ventana de contexto del modelo configurado, en tokens, si GET {base_url}/models la dice
    /// (context_length, max_model_len o top_provider.context_length, entre kMinContextWindow y
    /// kMaxContextWindow). nullopt si no la dice o si la consulta falla. Nunca lanza excepciones.
    [[nodiscard]] std::optional<std::size_t> find_context_window(
        const CancelToken* cancel = nullptr);

    /// Los bytes del cuerpo que mandaría complete_stream; 0 si no se puede armar.
    [[nodiscard]] std::size_t request_bytes(const std::vector<Message>& messages,
                                            const RequestOptions& options) const;

    /// Las llaves de primer nivel que los ajustes del modelo agregan al
    /// cuerpo (request_param_keys de su Config); vacío sin ajustes.
    [[nodiscard]] std::vector<std::string> param_keys() const;

private:
    /// Envía request con la política de reintentos (sección 6) y devuelve el
    /// cuerpo de la respuesta 2xx, o el error mapeado.
    [[nodiscard]] Result<std::string> send_with_retries(const HttpRequest& request,
                                                        const CancelToken* cancel);
    Sleeper& sleeper();
    /// GET {base_url}/models: el cuerpo de la respuesta 2xx.
    [[nodiscard]] Result<std::string> fetch_models(const CancelToken* cancel);

    Config config_;
    std::unique_ptr<Transport> transport_;
    std::unique_ptr<Sleeper> sleeper_;
    bool usage_rejected_ = false; ///< El servidor no acepta stream_options.
};

} // namespace chatbot

#endif // CHATBOT_CHAT_CLIENT_H
