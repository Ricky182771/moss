#include "chatbot/chat_client.h"

#include "chatbot/cancel_token.h"
#include "chatbot/error.h"
#include "chatbot/platform.h"
#include "config_internal.h"
#include "error_body.h"
#include "chatbot/hide_secret.h"
#include "chatbot/model_params.h"
#include "model_params_internal.h"
#include "redirect.h"
#include "sse.h"
#include "tool_call_accumulator.h"
#include "chatbot/tool_history.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <fstream>
#include <iomanip>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace chatbot {
namespace {

using nlohmann::json;

/// Máximo de reintentos: 1 petición original + 3 reintentos (decisión del
/// usuario sobre la sección 6).
constexpr int kMaxRetries = 3;

/// Espera base del backoff exponencial: 1 s, 2 s, 4 s (sección 6).
constexpr std::chrono::seconds kBaseDelay{1};

/// Tope de espera entre intentos, también aplicado a Retry-After (decisión
/// del usuario para evitar esperas absurdas).
constexpr std::chrono::seconds kMaxDelay{60};

/// Convierte un rol a su cadena del protocolo OpenAI. Valida el valor.
Result<std::string_view> role_to_string(Role role) {
    switch (role) {
    case Role::System:
        return std::string_view{"system"};
    case Role::User:
        return std::string_view{"user"};
    case Role::Assistant:
        return std::string_view{"assistant"};
    case Role::Tool:
        return std::string_view{"tool"};
    }
    return ChatError{ErrorKind::Config, 0,
                     "Rol de mensaje inválido en el historial.", std::nullopt};
}

ChatError tool_spec_error(std::string message) {
    return ChatError{ErrorKind::Config, 0, std::move(message), std::nullopt};
}

/// Arma "tools" en formato OpenAI. Error Config si un nombre está vacío o
/// repetido, o si parameters no es un objeto JSON.
std::optional<ChatError> build_tools(const std::vector<ToolSpec>& tools,
                                     nlohmann::ordered_json& out) {
    std::set<std::string_view> names;
    for (const ToolSpec& tool : tools) {
        if (tool.name.empty()) {
            return tool_spec_error("Hay una herramienta sin nombre.");
        }
        if (!names.insert(std::string_view{tool.name}).second) {
            return tool_spec_error("La herramienta «" + tool.name + "» está repetida.");
        }
        nlohmann::ordered_json parameters =
            nlohmann::ordered_json::parse(tool.parameters, nullptr, false);
        if (parameters.is_discarded()) {
            return tool_spec_error("Los parámetros de la herramienta «" + tool.name +
                                   "» no son JSON válido.");
        }
        if (!parameters.is_object()) {
            return tool_spec_error("Los parámetros de la herramienta «" + tool.name +
                                   "» no son un objeto JSON.");
        }
        out.push_back({{"type", "function"},
                       {"function",
                        {{"name", tool.name},
                         {"description", tool.description},
                         {"parameters", std::move(parameters)}}}});
    }
    return std::nullopt;
}

/// Un mensaje del historial en formato OpenAI. Asistente con llamadas y sin
/// texto: "content": null. Tool: role, tool_call_id y content.
nlohmann::ordered_json message_json(const Message& message, std::string_view role,
                                    bool replay_reasoning) {
    nlohmann::ordered_json out = nlohmann::ordered_json::object();
    out["role"] = role;
    if (message.role == Role::Tool) {
        out["tool_call_id"] = message.tool_call_id;
    }
    if (message.content.empty()) {
        out["content"] = nullptr; // Solo llega aquí un asistente con llamadas.
    } else {
        out["content"] = message.content;
    }
    if (message.role != Role::Assistant) {
        return out;
    }
    if (!message.tool_calls.empty()) {
        nlohmann::ordered_json calls = nlohmann::ordered_json::array();
        for (const ToolCall& call : message.tool_calls) {
            calls.push_back({{"id", call.id},
                             {"type", "function"},
                             {"function", {{"name", call.name}, {"arguments", call.arguments}}}});
        }
        out["tool_calls"] = std::move(calls);
    }
    if (replay_reasoning && !message.reasoning.empty()) {
        const char* key = message.reasoning_key == ReasoningKey::Reasoning ? "reasoning"
                                                                           : "reasoning_content";
        out[key] = message.reasoning;
    }
    return out;
}

/// Construye el cuerpo JSON de la petición (sección 8), con los ajustes del
/// modelo (request_json). stream indica si se pide respuesta por fragmentos.
/// options agrega herramientas y el pensamiento de regreso (RequestOptions).
Result<std::string> build_request_body(const Config& config,
                                       const std::vector<Message>& messages,
                                       bool stream, const RequestOptions& options) {
    if (messages.empty()) {
        return ChatError{ErrorKind::Config, 0,
                         "La conversación no puede estar vacía.", std::nullopt};
    }
    if (std::optional<ChatError> error = validate_tool_history(messages)) {
        return *error;
    }
    nlohmann::ordered_json tools = nlohmann::ordered_json::array();
    if (std::optional<ChatError> error = build_tools(options.tools, tools)) {
        return *error;
    }

    nlohmann::ordered_json json_messages = nlohmann::ordered_json::array();
    for (const Message& message : messages) {
        const Result<std::string_view> role = role_to_string(message.role);
        if (role.is_error()) {
            return Result<std::string>{role.error()};
        }
        if (message.content.empty() && message.tool_calls.empty()) {
            return ChatError{ErrorKind::Config, 0,
                             "Hay un mensaje sin contenido en el historial.", std::nullopt};
        }
        json_messages.push_back(message_json(message, role.value(), options.replay_reasoning));
    }
    nlohmann::ordered_json body = request_json(
        config.model, stream, std::move(json_messages), config.provider, config.model_params);
    if (!tools.empty()) {
        // Después del JSON avanzado: lo que manda el núcleo no se pisa.
        body["tools"] = std::move(tools);
        body["tool_choice"] = "auto";
    }
    if (stream && options.include_usage) {
        body["stream_options"] = {{"include_usage", true}};
    }
    // replace: los bytes UTF-8 inválidos se sustituyen por U+FFFD en lugar de
    // lanzar type_error 316 (las excepciones no cruzan la API pública).
    return body.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace);
}

/// URL final del endpoint: base sin "/" final + path ("/chat/completions"
/// por defecto, "/models" para list_models).
std::string build_url(std::string_view base_url, std::string_view path = "/chat/completions") {
    std::string base{base_url};
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    return base + std::string{path};
}

/// Interpreta GET /models: {"data":[{"id":"..."}, ...]}. Toma los id que son
/// cadena (ignora el resto), quita el prefijo "models/" (Gemini), elimina
/// duplicados y ordena. Sin "data" o si no es un arreglo: BadResponse.
Result<std::vector<std::string>> parse_models_response(const std::string& body) {
    try {
        const json document = json::parse(body);
        const auto data = document.is_object() ? document.find("data") : document.end();
        if (!document.is_object() || data == document.end() || !data->is_array()) {
            return ChatError{ErrorKind::BadResponse, 0,
                             "La respuesta de /models no contiene la lista \"data\".",
                             std::nullopt};
        }
        std::vector<std::string> models;
        for (const json& item : *data) {
            if (!item.is_object()) {
                continue;
            }
            const auto id = item.find("id");
            if (id == item.end() || !id->is_string()) {
                continue;
            }
            std::string name = id->get<std::string>();
            constexpr std::string_view kPrefix = "models/";
            if (name.rfind(kPrefix, 0) == 0) {
                name.erase(0, kPrefix.size());
            }
            if (!name.empty()) {
                models.push_back(std::move(name));
            }
        }
        std::sort(models.begin(), models.end());
        models.erase(std::unique(models.begin(), models.end()), models.end());
        return models;
    } catch (const std::exception&) {
        return ChatError{ErrorKind::BadResponse, 0,
                         "La respuesta de /models no es JSON válido.", std::nullopt};
    }
}

/// La ventana de contexto de model en una respuesta de GET /models; nullopt si no está, no la dice
/// o no es creíble.
std::optional<std::size_t> parse_context_window(const std::string& body, std::string_view model) {
    constexpr std::string_view kPrefix = "models/";
    const auto bare = [&](std::string_view id) {
        return id.starts_with(kPrefix) ? id.substr(kPrefix.size()) : id;
    };
    const auto window = [](const json& object, const char* key) -> std::optional<std::size_t> {
        const auto value = object.find(key);
        if (value == object.end() || !value->is_number_unsigned()) {
            return std::nullopt;
        }
        const auto tokens = value->get<std::uint64_t>();
        return tokens >= kMinContextWindow && tokens <= kMaxContextWindow
                   ? std::optional{static_cast<std::size_t>(tokens)}
                   : std::nullopt;
    };
    const json document = json::parse(body, nullptr, false);
    const auto data = document.is_object() ? document.find("data") : document.end();
    if (data == document.end() || !data->is_array()) {
        return std::nullopt;
    }
    for (const json& item : *data) {
        const auto id = item.is_object() ? item.find("id") : item.end();
        if (id == item.end() || !id->is_string() ||
            bare(id->get_ref<const std::string&>()) != bare(model)) {
            continue;
        }
        for (const char* key : {"context_length", "max_model_len", "max_context_length"}) {
            if (const std::optional<std::size_t> found = window(item, key)) {
                return found;
            }
        }
        const auto provider = item.find("top_provider");
        return provider != item.end() && provider->is_object() ? window(*provider, "context_length")
                                                               : std::nullopt;
    }
    return std::nullopt;
}

/// Interpreta el valor crudo de Retry-After como segundos enteros, con el
/// tope decidido. Nullopt si no es un entero válido.
std::optional<std::chrono::seconds> parse_retry_after(const std::optional<std::string>& raw) {
    if (!raw.has_value() || raw->empty()) {
        return std::nullopt;
    }
    long long seconds = 0;
    const char* begin = raw->data();
    const char* end = begin + raw->size();
    const std::from_chars_result result = std::from_chars(begin, end, seconds);
    if (result.ec != std::errc{} || result.ptr != end || seconds < 0) {
        return std::nullopt;
    }
    return std::chrono::seconds{std::min<long long>(seconds, kMaxDelay.count())};
}

/// Indica si un tipo de error se reintenta (sección 6).
bool is_retryable(ErrorKind kind) {
    switch (kind) {
    case ErrorKind::RateLimited:
    case ErrorKind::Server:
    case ErrorKind::Network:
    case ErrorKind::Timeout:
        return true;
    case ErrorKind::Auth:
    case ErrorKind::ModelNotFound:
    case ErrorKind::BadResponse:
    case ErrorKind::InvalidRequest:
    case ErrorKind::Config:
    case ErrorKind::Cancelled:
    case ErrorKind::NoSearchResults:
        return false;
    }
    return false;
}

/// Mapea un estado HTTP distinto de 2xx a un ChatError (sección 8).
ChatError map_http_error(int status, const std::string& body) {
    ChatError error;
    error.http_status = status;
    error.message = extract_error_message(
        body, "El servidor respondió con el estado HTTP " + std::to_string(status) + ".");

    error.code = extract_error_code(body);
    error.kind = kind_for_http_status(status);
    return error;
}

/// Mensaje de un 3xx con Location: a dónde redirige el servidor y, si se
/// puede, la URL base sugerida. Nullopt (mensaje genérico) sin redirect_url
/// o si la key aparece en la URL limpia o en la sugerencia (sección 9).
std::optional<std::string> redirect_message(const Config& config, const HttpRequest& request,
                                            const HttpResponse& response) {
    if (response.status < 300 || response.status > 399 || !response.redirect_url.has_value()) {
        return std::nullopt;
    }
    const auto has_key = [&config](std::string_view text) {
        return !config.api_key.empty() && text.find(config.api_key) != std::string_view::npos;
    };
    const std::string shown = redirect_display(*response.redirect_url);
    if (has_key(shown)) {
        return std::nullopt;
    }
    // request.url = build_url(base_url, path): el path es lo que sigue a la base.
    const std::string base = build_url(config.base_url, "");
    const std::string_view path = std::string_view{request.url}.substr(
        std::min(base.size(), request.url.size()));
    const std::optional<std::string> suggestion =
        suggest_base_url(request.url, *response.redirect_url, path);
    if (suggestion.has_value() && !has_key(*suggestion)) {
        return "El servidor redirige a " + shown +
               ". Revisa la URL base: probablemente debe ser " + *suggestion +
               " (CHAT_BASE_URL o \"base_url\").";
    }
    return "El servidor redirige a " + shown +
           ". Revisa la URL base (CHAT_BASE_URL o \"base_url\"): puede faltarle o sobrarle "
           "parte de la ruta, como /v1.";
}

/// Error HTTP de la respuesta del transporte, con el valor crudo de
/// Retry-After y la explicación de las redirecciones.
ChatError map_http_error(const Config& config, const HttpRequest& request,
                         const HttpResponse& response) {
    ChatError error = map_http_error(response.status, hide_secret(response.body, config.api_key));
    if (std::optional<std::string> message = redirect_message(config, request, response)) {
        error.message = std::move(*message);
    }
    // Retry-After aplica a todos los errores HTTP reintentables (429 y 5xx,
    // típicamente 503), con el mismo tope de kMaxDelay.
    if (is_retryable(error.kind)) {
        error.retry_after = parse_retry_after(response.retry_after);
    }
    return error;
}

/// Interpreta una respuesta 2xx (sección 8). Cualquier campo ausente o con
/// tipo inesperado produce BadResponse; nunca se accede a índices inexistentes.
Result<std::string> parse_success_response(const std::string& body) {
    try {
        const json document = json::parse(body);
        if (!document.is_object()) {
            return ChatError{ErrorKind::BadResponse, 0,
                             "La respuesta no es un objeto JSON.", std::nullopt};
        }
        const auto choices_it = document.find("choices");
        if (choices_it == document.end() || !choices_it->is_array()) {
            return ChatError{ErrorKind::BadResponse, 0,
                             "La respuesta no contiene la lista \"choices\".", std::nullopt};
        }
        if (choices_it->empty()) {
            return ChatError{ErrorKind::BadResponse, 0,
                             "La lista \"choices\" está vacía.", std::nullopt};
        }
        const json& first = choices_it->front();
        if (!first.is_object() || !first.contains("message")) {
            return ChatError{ErrorKind::BadResponse, 0,
                             "\"choices[0]\" no contiene \"message\".", std::nullopt};
        }
        const json& message = first.at("message");
        if (!message.is_object() || !message.contains("content")) {
            return ChatError{ErrorKind::BadResponse, 0,
                             "\"choices[0].message\" no contiene \"content\".", std::nullopt};
        }
        const json& content = message.at("content");
        if (content.is_null()) {
            // Frecuente con modelos de razonamiento o llamadas a herramientas.
            return ChatError{ErrorKind::BadResponse, 0,
                             "El modelo no devolvió texto en la respuesta.", std::nullopt};
        }
        if (!content.is_string()) {
            return ChatError{ErrorKind::BadResponse, 0,
                             "\"choices[0].message.content\" no es una cadena.", std::nullopt};
        }
        return content.get<std::string>();
    } catch (const json::exception& e) {
        return ChatError{ErrorKind::BadResponse, 0,
                         "JSON malformado en la respuesta: " + std::string{e.what()},
                         std::nullopt};
    }
}

/// Error de una petición cancelada (token, callback o transporte).
ChatError cancelled_error() {
    return ChatError{ErrorKind::Cancelled, 0, "Petición cancelada por el usuario.",
                     std::nullopt};
}

/// Indica si el token existe y ya se canceló.
bool is_cancelled(const CancelToken* cancel) {
    return cancel != nullptr && cancel->is_cancelled();
}

/// Fallo de transporte sin respuesta HTTP: red, timeout o cancelación.
ChatError transport_error(const HttpResponse& response) {
    ChatError error;
    if (response.cancelled) {
        return cancelled_error();
    }
    error.kind = response.timed_out ? ErrorKind::Timeout : ErrorKind::Network;
    error.message = !response.error.empty()
                        ? response.error
                        : std::string{error_kind_label(error.kind)};
    return error;
}

/// Indica si el texto crudo de un evento solo tiene comentarios (líneas que
/// empiezan con ':') o líneas vacías.
bool is_comment_only(const std::string& raw) {
    std::size_t begin = 0;
    while (begin <= raw.size()) {
        std::size_t end = raw.find('\n', begin);
        if (end == std::string::npos) {
            end = raw.size();
        }
        const std::string_view line{raw.data() + begin, end - begin};
        if (!line.empty() && line != "\r" && line.front() != ':') {
            return false;
        }
        if (end == raw.size()) {
            break;
        }
        begin = end + 1;
    }
    return true;
}

/// Fecha y hora local con formato AAAA-MM-DD HH:MM:SS.
std::string local_timestamp() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    const std::optional<std::tm> local = local_time(now);
    if (!local.has_value()) {
        return "?";
    }
    std::ostringstream text;
    text << std::put_time(&*local, "%Y-%m-%d %H:%M:%S");
    return text.str();
}

/// Volcado de depuración (CHAT_DEBUG_SSE): agrega un bloque por intento con
/// fecha, modelo, número de intento, estado HTTP y el cuerpo crudo de la
/// respuesta (label + detail, si label no está vacía, explica un corte). Nunca escribe
/// cabeceras, la key ni el cuerpo de la petición. Cualquier fallo se ignora:
/// depurar nunca debe romper una petición.
void append_debug_dump(const Config& config, int attempt, int status, std::string_view body,
                       std::string_view label, std::string_view detail) noexcept {
    if (!config.debug_sse_path.has_value()) {
        return;
    }
    try {
        std::ofstream file{*config.debug_sse_path, std::ios::app | std::ios::binary};
        if (!file.is_open()) {
            return;
        }
        file << "fecha: " << local_timestamp() << '\n'
             << "modelo: " << config.model << '\n'
             << "intento: " << attempt + 1 << '\n'
             << "estado HTTP: " << status << '\n';
        if (!label.empty()) {
            file << label << detail << '\n';
        }
        file << "cuerpo:\n"
             << body << '\n'
             << "========================================\n";
    } catch (...) {
        // Se ignora a propósito (ver arriba).
    }
}

/// Volcado de un intento a partir de la respuesta del transporte.
void append_debug_dump(const Config& config, int attempt, const HttpResponse& response) noexcept {
    if (response.status == 0) {
        // Sin respuesta HTTP no hay cuerpo: curl descarta lo parcial.
        append_debug_dump(config, attempt, 0, {}, "error de transporte: ", response.error);
        return;
    }
    append_debug_dump(config, attempt, response.status, response.body, {}, {});
}

/// true si el servidor rechazó la petición por stream_options.
bool rejects_usage(const Result<CompletionInfo>& result) {
    return result.is_error() && result.error().kind == ErrorKind::InvalidRequest &&
           (result.error().message.find("stream_options") != std::string::npos ||
            result.error().message.find("include_usage") != std::string::npos);
}

/// Resultado de un intento de streaming ya consumido.
struct StreamAttemptOutcome {
    Result<CompletionInfo> result{CompletionInfo{}}; ///< Éxito o error final de la petición.
    /// Si ya se entregó al menos un delta o llegó un pedazo de llamada: no
    /// se reintenta.
    bool delivered_any = false;
    bool retryable = true;        ///< false si el fallo de red es permanente.
};

/// Ejecuta un intento de streaming: consume el cuerpo conforme llega con el
/// parser SSE y entrega los deltas por on_delta. Los errores HTTP no se
/// consumen como flujo: el cuerpo se acumula en la respuesta y se mapea al
/// final, igual que en complete(). with_tools: la petición mandó
/// herramientas; si no, los tool_calls del servidor se ignoran. messages:
/// lo enviado, para que un id generado no choque con los suyos. with_usage:
/// leer el uso de tokens.
StreamAttemptOutcome run_stream_attempt(const Config& config, int attempt,
                                        const HttpRequest& request, Transport& transport,
                                        const StreamDeltaCallback& on_delta,
                                        const std::vector<Message>& messages, bool with_tools,
                                        bool with_usage) {
    StreamAttemptOutcome outcome;

    sse::Parser parser;
    std::string finish_reason; ///< Último choices[0].finish_reason no nulo.
    std::string reasoning;     ///< Pensamiento del chunk en curso.
    ReasoningKey chunk_key = ReasoningKey::ReasoningContent; ///< Llave del pensamiento del chunk.
    std::optional<ReasoningKey> reasoning_key; ///< Llave del primer pensamiento.
    std::vector<sse::ToolCallChunk> tool_chunks; ///< Pedazos de llamada del chunk en curso.
    ToolCallAccumulator calls;
    std::optional<TokenUsage> usage;
    bool done = false;    ///< Se recibió data: [DONE].
    bool aborted = false; ///< Cuerpo inválido a mitad del flujo.
    std::optional<ChatError> abort_error;

    // Entrega el delta al callback de quien llama. Si lanza, la excepción
    // no debe llegar a libcurl (frames de C). Devuelve false para abortar.
    const auto deliver = [&](StreamDelta::Kind kind, const std::string& text,
                             std::size_t tool_index = 0) {
        outcome.delivered_any = true;
        try {
            // false: cancelación, curl aborta con status == 0.
            return on_delta(StreamDelta{kind, text, tool_index});
        } catch (const std::exception& e) {
            abort_error = ChatError{ErrorKind::Cancelled, 0,
                                    "El callback de streaming lanzó una excepción: " +
                                        std::string{e.what()},
                                    std::nullopt};
        } catch (...) {
            abort_error = ChatError{ErrorKind::Cancelled, 0,
                                    "El callback de streaming lanzó una excepción desconocida.",
                                    std::nullopt};
        }
        aborted = true;
        return false;
    };

    // Procesa los eventos completos que tenga el parser. Devuelve false si
    // hay que abortar la transferencia. final indica que es el fragmento que
    // quedó al terminar el flujo sin línea en blanco.
    const auto process_events = [&](bool final) {
        while (const std::optional<std::string> raw_event = parser.next_event()) {
            // Un error dentro del flujo puede repetir la key, como el HTTP.
            const Result<sse::Event> event =
                sse::decode_event(hide_secret(*raw_event, config.api_key));
            if (event.is_error()) {
                abort_error = event.error();
                aborted = true;
                return false;
            }
            if (event.value().type == sse::EventType::Done) {
                done = true;
                return true;
            }
            if (event.value().type != sse::EventType::Delta) {
                // Al final, un fragmento sin data que no es comentario es basura.
                if (final && !is_comment_only(*raw_event)) {
                    abort_error = ChatError{ErrorKind::BadResponse, 0,
                                            "El flujo terminó a mitad de un evento.",
                                            std::nullopt};
                    aborted = true;
                    return false;
                }
                continue;
            }
            // Sin herramientas no se piden los pedazos: el chat no cambia.
            const Result<std::optional<std::string>> delta = sse::decode_openai_chunk(
                event.value().data, &finish_reason, &reasoning, &chunk_key,
                with_tools ? &tool_chunks : nullptr, with_usage ? &usage : nullptr);
            if (delta.is_error()) {
                abort_error = delta.error();
                aborted = true;
                return false;
            }
            if (!reasoning.empty()) {
                if (!reasoning_key.has_value()) {
                    reasoning_key = chunk_key;
                }
                if (!deliver(StreamDelta::Kind::Reasoning, reasoning)) {
                    return false;
                }
            }
            if (delta.value().has_value() && !delta.value()->empty() &&
                !deliver(StreamDelta::Kind::Content, *delta.value())) {
                return false;
            }
            if (!tool_chunks.empty()) {
                // Ningún reintento después de un pedazo de llamada, aunque
                // todavía no tenga nombre ni haya salido ToolCallStarted.
                outcome.delivered_any = true;
            }
            for (const sse::ToolCallChunk& chunk : tool_chunks) {
                calls.add(chunk);
            }
            while (const std::optional<ToolCallAccumulator::Started> started =
                       calls.next_started()) {
                if (!deliver(StreamDelta::Kind::ToolCallStarted, started->name,
                             started->position)) {
                    return false;
                }
            }
        }
        return true;
    };

    // Para el volcado de depuración: lo que llegó, aunque la transferencia se
    // corte después (curl descarta el cuerpo parcial al abortar).
    const bool keep_raw = config.debug_sse_path.has_value();
    std::string raw_seen;
    int seen_status = 0;

    const HttpResponse response = transport.send_stream(
        request, [&](std::string_view raw, int chunk_status) {
            if (keep_raw) {
                raw_seen.append(raw);
                seen_status = chunk_status;
            }
            if (chunk_status < 200 || chunk_status > 299) {
                return true; // Error HTTP: se interpreta al final, no como flujo.
            }
            if (aborted || done) {
                return true;
            }
            parser.feed(raw);
            // Un trozo puede contener varios eventos: se procesan todos.
            return process_events(false);
        });
    if (response.status == 0 && seen_status != 0) {
        // La transferencia se cortó después de recibir datos (por ejemplo, un
        // evento de error dentro del flujo): se vuelca lo que llegó.
        append_debug_dump(config, attempt, seen_status, raw_seen,
                          "transferencia interrumpida: ", response.error);
    } else {
        append_debug_dump(config, attempt, response);
    }

    // Flujo 2xx completo que terminó sin línea en blanco: se cierra el último
    // evento y se procesa como cualquier otro ([DONE], chunk o basura).
    if (!aborted && !done && response.status >= 200 && response.status <= 299 &&
        parser.has_partial_data()) {
        parser.feed("\n\n");
        (void)process_events(true);
    }

    if (aborted) {
        outcome.result = Result<CompletionInfo>{*abort_error};
        return outcome;
    }
    if (response.status == 0) {
        // Red, timeout o cancelación desde el callback.
        outcome.result = transport_error(response);
        outcome.retryable = response.retryable;
        return outcome;
    }
    if (response.status < 200 || response.status > 299) {
        outcome.result = map_http_error(config, request, response);
        return outcome;
    }
    // Con [DONE], o sin él pero con el flujo completo y limpio: éxito. Solo
    // aquí salen las llamadas: con error o cancelación se descartan.
    outcome.result = CompletionInfo{finish_reason, calls.finish(messages),
                                    reasoning_key.value_or(ReasoningKey::ReasoningContent), usage};
    return outcome;
}

} // namespace

ChatClient::ChatClient(Config config, std::unique_ptr<Transport> transport)
    : ChatClient(std::move(config), std::move(transport), std::make_unique<RealSleeper>()) {}

ChatClient::ChatClient(Config config, std::unique_ptr<Transport> transport,
                       std::unique_ptr<Sleeper> sleeper)
    : config_(std::move(config)), transport_(std::move(transport)),
      sleeper_(std::move(sleeper)) {}

ChatClient::~ChatClient() = default;

Sleeper& ChatClient::sleeper() { return *sleeper_; }

std::vector<std::string> ChatClient::param_keys() const {
    return request_param_keys(config_.provider, config_.model_params);
}

Result<std::string> ChatClient::complete(const std::vector<Message>& messages,
                                         const CancelToken* cancel) {
    // Revalida la configuración: el cliente puede construirse con un Config
    // armado a mano (decisión del usuario: validar en ambos lados).
    if (const std::optional<ChatError> config_error = validate_config(config_)) {
        return *config_error;
    }

    const Result<std::string> body = build_request_body(config_, messages, false, RequestOptions{});
    if (body.is_error()) {
        return Result<std::string>{body.error()};
    }

    HttpRequest request;
    request.url = build_url(config_.base_url);
    request.body = body.value();
    request.api_key = config_.api_key;
    request.timeout = std::chrono::milliseconds(config_.timeout_seconds);
    request.cancel = cancel;

    const Result<std::string> response = send_with_retries(request, cancel);
    if (response.is_error()) {
        return Result<std::string>{response.error()};
    }
    return parse_success_response(response.value());
}

std::size_t ChatClient::request_bytes(const std::vector<Message>& messages,
                                      const RequestOptions& options) const {
    const Result<std::string> body = build_request_body(config_, messages, true, options);
    return body.is_ok() ? body.value().size() : 0;
}

Result<std::string> ChatClient::fetch_models(const CancelToken* cancel) {
    // Sin modelo: la lista sirve justo para elegirlo.
    if (const std::optional<ChatError> config_error = validate_connection(config_)) {
        return *config_error;
    }
    HttpRequest request;
    request.url = build_url(config_.base_url, "/models");
    request.method = HttpMethod::Get;
    request.api_key = config_.api_key;
    request.timeout = std::chrono::milliseconds(config_.timeout_seconds);
    request.cancel = cancel;

    return send_with_retries(request, cancel);
}

Result<std::vector<std::string>> ChatClient::list_models(const CancelToken* cancel) {
    const Result<std::string> response = fetch_models(cancel);
    if (response.is_error()) {
        return Result<std::vector<std::string>>{response.error()};
    }
    return parse_models_response(response.value());
}

std::optional<std::size_t> ChatClient::find_context_window(const CancelToken* cancel) {
    const Result<std::string> response = fetch_models(cancel);
    return response.is_ok() ? parse_context_window(response.value(), config_.model) : std::nullopt;
}

Result<std::string> ChatClient::send_with_retries(const HttpRequest& request,
                                                  const CancelToken* cancel) {
    for (int attempt = 0;; ++attempt) {
        if (is_cancelled(cancel)) {
            return cancelled_error();
        }
        const HttpResponse response = transport_->send(request);
        append_debug_dump(config_, attempt, response);
        // Una cancelación que llega durante el intento gana aunque haya
        // terminado bien: quien llama ya la pidió.
        if (is_cancelled(cancel)) {
            return cancelled_error();
        }

        // Sin respuesta HTTP: fallo de red, timeout de curl o cancelación.
        if (response.status == 0) {
            ChatError error = transport_error(response);
            if (attempt < kMaxRetries && is_retryable(error.kind) && response.retryable) {
                if (!sleeper().sleep_for(kBaseDelay * (1 << attempt), cancel)) {
                    return cancelled_error();
                }
                continue;
            }
            return error;
        }

        // 2xx: el cuerpo lo interpreta quien llamó.
        if (response.status >= 200 && response.status <= 299) {
            return response.body;
        }

        // Error HTTP: mapear y decidir si se reintenta.
        ChatError error = map_http_error(config_, request, response);
        if (attempt < kMaxRetries && is_retryable(error.kind)) {
            std::chrono::milliseconds wait{kBaseDelay * (1 << attempt)};
            if (error.retry_after.has_value()) {
                wait = *error.retry_after; // Ya viene acotada a kMaxDelay.
            }
            if (!sleeper().sleep_for(wait, cancel)) {
                return cancelled_error();
            }
            continue;
        }
        return error;
    }
}

Result<CompletionInfo> ChatClient::complete_stream(const std::vector<Message>& messages,
                                         const StreamDeltaCallback& on_delta,
                                         const CancelToken* cancel,
                                         const RequestOptions& options) {
    if (const std::optional<ChatError> config_error = validate_config(config_)) {
        return *config_error;
    }

    RequestOptions sent = options;
    sent.include_usage = options.include_usage && !usage_rejected_;
    const Result<std::string> body = build_request_body(config_, messages, true, sent);
    if (body.is_error()) {
        return Result<CompletionInfo>{body.error()};
    }

    HttpRequest request;
    request.url = build_url(config_.base_url);
    request.body = body.value();
    request.api_key = config_.api_key;
    request.timeout = std::chrono::milliseconds(config_.timeout_seconds);
    request.cancel = cancel;

    for (int attempt = 0;; ++attempt) {
        if (is_cancelled(cancel)) {
            return cancelled_error();
        }
        StreamAttemptOutcome outcome = run_stream_attempt(config_, attempt, request, *transport_,
                                                          on_delta, messages, !sent.tools.empty(),
                                                          sent.include_usage);
        if (is_cancelled(cancel)) {
            return cancelled_error(); // Igual que en complete(): la cancelación gana.
        }

        // Antes de que alguien lo tome por un problema de tamaño y recorte el historial. No cuenta
        // como reintento.
        if (sent.include_usage && !outcome.delivered_any && rejects_usage(outcome.result)) {
            usage_rejected_ = true;
            sent.include_usage = false;
            request.body = build_request_body(config_, messages, true, sent).value();
            --attempt;
            continue;
        }

        const bool can_retry = attempt < kMaxRetries &&
                               outcome.result.is_error() &&
                               is_retryable(outcome.result.error().kind) &&
                               outcome.retryable && !outcome.delivered_any;

        if (!can_retry) {
            return outcome.result;
        }

        const ChatError& error = outcome.result.error();
        std::chrono::milliseconds wait{kBaseDelay * (1 << attempt)};
        if (error.retry_after.has_value()) {
            wait = *error.retry_after;
        }
        if (!sleeper().sleep_for(wait, cancel)) {
            return cancelled_error();
        }
    }
}

} // namespace chatbot
