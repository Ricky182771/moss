#include "chatbot/code/session_store.h"

#include "chatbot/stored_id.h"
#include "chatbot/tool_history.h"
#include "chatbot/utf8.h"
#include "tool_internal.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string_view>
#include <system_error>
#include <utility>

namespace chatbot::code {

namespace {

using json = nlohmann::json;
using ordered = nlohmann::ordered_json;
namespace fs = std::filesystem;

/// Lo que queda de una salida vieja cuando la sesión no cabe.
constexpr std::size_t kTrimmedOutputBytes = 1000;
constexpr std::string_view kTrimmedOutput =
    "\n[The rest of this output was not kept when the session was saved.]";
/// Más llamadas que estas en un mensaje no son de un modelo.
constexpr std::size_t kMaxCallsPerMessage = 4096;
/// La primera línea de un archivo nuestro nunca llega a esto.
constexpr std::size_t kMaxHeaderBytes = 64 * 1024;
/// Cuánto se lee completo al listar. shortcut: después de esto, una sesión rota se descubre hasta
/// abrirla; haría falta listar en otro hilo.
constexpr std::uintmax_t kMaxListedBytes = 32 * 1024 * 1024;

ChatError problem(std::string message) {
    return ChatError{ErrorKind::Config, 0, std::move(message), std::nullopt};
}

std::string dump(const ordered& value) {
    return value.dump(-1, ' ', false, ordered::error_handler_t::replace);
}

std::string_view status_name(TodoStatus status) {
    switch (status) {
    case TodoStatus::InProgress:
        return "in_progress";
    case TodoStatus::Completed:
        return "completed";
    case TodoStatus::Pending:
        break;
    }
    return "pending";
}

ordered message_json(const Message& message, const MessageNote& note,
                     const std::vector<std::string>& secrets) {
    const auto clean = [&secrets](const std::string& text) { return hide_secrets(text, secrets); };
    ordered out;
    out["role"] = message.role == Role::User        ? "user"
                  : message.role == Role::Assistant ? "assistant"
                                                    : "tool";
    out["content"] = clean(message.content);
    if (!message.reasoning.empty()) {
        out["reasoning"] = clean(message.reasoning);
        out["reasoning_key"] = message.reasoning_key == ReasoningKey::Reasoning
                                   ? "reasoning"
                                   : "reasoning_content";
    }
    for (const ToolCall& call : message.tool_calls) {
        out["tool_calls"].push_back(ordered{
            {"id", call.id}, {"name", call.name}, {"arguments", clean(call.arguments)}});
    }
    if (!message.tool_call_id.empty()) {
        out["tool_call_id"] = message.tool_call_id;
    }
    if (!note.shown.empty()) {
        out["shown"] = clean(note.shown);
    }
    if (note.error) {
        out["error"] = true;
    }
    return out;
}

// --- Leer ---

/// Un valor del tipo equivocado: lo atrapa parse_session.
struct BadField {
    std::string message;
};

std::string text_at(const json& object, const char* key, bool required = false) {
    const auto found = object.find(key);
    if (found == object.end() && !required) {
        return {};
    }
    if (found == object.end() || !found->is_string()) {
        throw BadField{std::string{"\""} + key + "\" no es texto"};
    }
    return found->get<std::string>();
}

std::uint64_t number_at(const json& object, const char* key) {
    const auto found = object.find(key);
    if (found == object.end()) {
        return 0;
    }
    if (!found->is_number_unsigned()) {
        throw BadField{std::string{"\""} + key + "\" no es un número válido"};
    }
    return found->get<std::uint64_t>();
}

bool flag_at(const json& object, const char* key) {
    const auto found = object.find(key);
    return found != object.end() && found->is_boolean() && found->get<bool>();
}

/// object[key] si es una lista de objetos; vacía si falta.
std::vector<const json*> objects_at(const json& object, const char* key) {
    std::vector<const json*> items;
    const auto found = object.find(key);
    if (found == object.end()) {
        return items;
    }
    if (!found->is_array()) {
        throw BadField{std::string{"\""} + key + "\" no es una lista"};
    }
    items.reserve(found->size());
    for (const json& item : *found) {
        if (!item.is_object()) {
            throw BadField{std::string{"\""} + key + "\" trae algo que no es un objeto"};
        }
        items.push_back(&item);
    }
    return items;
}

std::int64_t time_at(const json& object, const char* key) {
    constexpr std::uint64_t kYear3000 = 32503680000;
    return static_cast<std::int64_t>(std::min(number_at(object, key), kYear3000));
}

void read_message(const json& item, SessionRecord& record) {
    Message message{Role::User, text_at(item, "content", true)};
    const std::string role = text_at(item, "role", true);
    if (role == "assistant") {
        message.role = Role::Assistant;
        message.reasoning = text_at(item, "reasoning");
        if (text_at(item, "reasoning_key") == "reasoning") {
            message.reasoning_key = ReasoningKey::Reasoning;
        }
        for (const json* call : objects_at(item, "tool_calls")) {
            ToolCall read{text_at(*call, "id", true), text_at(*call, "name", true),
                          text_at(*call, "arguments", true)};
            if (!json::parse(read.arguments, nullptr, false).is_object()) {
                read.arguments = "{}"; // Hay servidores que los parsean y responden 400.
            }
            message.tool_calls.push_back(std::move(read));
        }
        if (message.tool_calls.size() > kMaxCallsPerMessage) {
            throw BadField{"un mensaje trae demasiadas llamadas"};
        }
        if (message.tool_calls.empty() && message.content.empty()) {
            throw BadField{"hay una respuesta vacía"};
        }
    } else if (role == "tool") {
        message.role = Role::Tool;
        message.tool_call_id = text_at(item, "tool_call_id", true);
        if (message.content.empty()) {
            throw BadField{"hay un resultado vacío"};
        }
    } else if (role != "user") {
        throw BadField{"hay un mensaje con un rol desconocido"};
    }
    const Role previous = record.messages.back().role;
    if (message.role == Role::User ? previous == Role::User : previous == Role::System) {
        throw BadField{"los mensajes no van en orden"};
    }
    record.add(std::move(message), MessageNote{text_at(item, "shown"), flag_at(item, "error")});
}

/// Los datos de la lista. Error (BadField) si no es un archivo nuestro o es de otra versión.
void read_header(const json& document, StoredSession& session) {
    if (!document.is_object()) {
        throw BadField{"no es JSON válido"};
    }
    const std::uint64_t version = number_at(document, "version");
    if (version > kSessionFormatVersion) {
        // Para saber de qué carpeta es y si es la última.
        session.folder = text_at(document, "folder");
        session.updated_at = session.folder.empty() ? 0 : time_at(document, "updated_at");
        throw BadField{"es de una versión más nueva de Moss"};
    }
    if (version != kSessionFormatVersion) {
        throw BadField{"no es una sesión de Moss Code"};
    }
    session.id = text_at(document, "id", true);
    session.folder = text_at(document, "folder", true);
    session.title = text_at(document, "title");
    session.provider = text_at(document, "provider");
    session.model = text_at(document, "model");
    session.created_at = time_at(document, "created_at");
    session.updated_at = time_at(document, "updated_at");
}

void read_todos(const json& document, StoredSession& session) {
    for (const json* item : objects_at(document, "todos")) {
        const std::string status = text_at(*item, "status");
        session.todos.push_back(TodoItem{text_at(*item, "content", true),
                                         status == "completed"     ? TodoStatus::Completed
                                         : status == "in_progress" ? TodoStatus::InProgress
                                                                   : TodoStatus::Pending,
                                         text_at(*item, "active_form")});
    }
}

/// Responde las llamadas del final que se quedaron sin resultado.
std::size_t answer_interrupted(SessionRecord& record) {
    std::size_t at = record.messages.size();
    while (at > 0 && record.messages[at - 1].role == Role::Tool) {
        --at;
    }
    if (at == 0) {
        return 0;
    }
    const std::vector<ToolCall> calls = record.messages[at - 1].tool_calls;
    std::size_t missing = 0;
    for (std::size_t next = record.messages.size() - at; next < calls.size(); ++next, ++missing) {
        Message message{Role::Tool, std::string{kInterruptedCall}};
        message.tool_call_id = calls[next].id;
        record.add(std::move(message), MessageNote{"Interrumpida", true});
    }
    return missing;
}

/// Lo que se podó y lo compactado, ya con el registro completo.
void read_context(const json& document, StoredSession& session) {
    const std::vector<Message>& messages = session.record.messages;
    for (const json* item : objects_at(document, "compactions")) {
        Compaction compaction{number_at(*item, "at"),
                              {text_at(*item, "text", true), number_at(*item, "from")},
                              number_at(*item, "before"),
                              number_at(*item, "after")};
        const std::size_t from = compaction.summary.from;
        // Con el último mensaje fuera (sin respuesta), from puede quedar justo al final.
        if (from < 1 || from > messages.size() || compaction.at < from ||
            compaction.at > messages.size() + 1 || compaction.summary.text.empty() ||
            (from < messages.size() && messages[from].role == Role::Tool)) {
            throw BadField{"el resumen no corresponde a los mensajes"};
        }
        session.compactions.push_back(std::move(compaction));
    }
    const auto pruned = document.find("pruned");
    if (pruned != document.end() && pruned->is_array()) {
        for (const json& item : *pruned) {
            if (item.is_number_unsigned() && item.get<std::uint64_t>() < messages.size() &&
                messages[item.get<std::size_t>()].role == Role::Tool) {
                session.pruned.insert(item.get<std::size_t>());
            }
        }
    }
    session.pruned_total = std::max<std::size_t>(number_at(document, "pruned_total"),
                                                 session.pruned.size());
    session.note = text_at(document, "note");
}

ResumedSession read_session(const json& document) {
    ResumedSession out;
    read_header(document, out.session);
    SessionRecord& record = out.session.record;
    for (const json* item : objects_at(document, "messages")) {
        read_message(*item, record);
    }
    if (record.messages.size() < 2) {
        throw BadField{"no tiene mensajes"};
    }
    out.interrupted = answer_interrupted(record);
    if (record.messages.back().role == Role::User) {
        out.unsent = record.notes.back().shown;
        record.drop_last();
    }
    if (const std::optional<ChatError> invalid = validate_tool_history(record.messages)) {
        throw BadField{invalid->message};
    }
    read_todos(document, out.session);
    read_context(document, out.session);
    return out;
}

fs::path path_of(const std::string& text) {
    return fs::path{std::u8string{text.begin(), text.end()}};
}

/// El contenido de un archivo normal (no un enlace) de hasta max_bytes, o solo su primera línea.
struct FileText {
    std::string text;
    std::string problem;
    std::uintmax_t size = 0;
};

FileText read_text(const fs::path& path, bool only_header) {
    FileText out;
    std::error_code error;
    if (fs::symlink_status(path, error).type() != fs::file_type::regular) {
        out.problem = "no es un archivo normal";
        return out;
    }
    out.size = fs::file_size(path, error);
    if (error || out.size > kMaxSessionFileBytes) {
        out.problem = error ? "no se pudo leer" : "es demasiado grande";
        return out;
    }
    std::ifstream file{path, std::ios::binary};
    if (only_header) {
        out.text.resize(static_cast<std::size_t>(std::min<std::uintmax_t>(out.size, kMaxHeaderBytes)));
        file.read(out.text.data(), static_cast<std::streamsize>(out.text.size()));
        out.text.resize(static_cast<std::size_t>(std::max<std::streamsize>(file.gcount(), 0)));
        out.text.resize(std::min(out.text.size(), out.text.find('\n')));
        if (out.text.ends_with(',')) {
            out.text.back() = '}';
        }
    } else {
        out.text.assign(std::istreambuf_iterator<char>{file}, {});
    }
    if (out.text.empty() || file.bad()) {
        out.problem = "no se pudo leer";
    }
    return out;
}

/// La sesión completa de path, que tiene que llamarse como dice por dentro.
Result<ResumedSession> load(const fs::path& path) {
    const FileText file = read_text(path, false);
    if (!file.problem.empty()) {
        return problem(file.problem);
    }
    Result<ResumedSession> parsed = parse_session(file.text);
    if (parsed.is_ok() && parsed.value().session.id != utf8_text(path.stem())) {
        return problem("el id no coincide con el nombre del archivo");
    }
    return parsed;
}

} // namespace

std::string serialize_session(StoredSession session, const std::vector<std::string>& secrets,
                              std::size_t max_bytes) {
    std::vector<std::string> messages;
    std::size_t total = 0;
    std::size_t spoken = 0;
    for (std::size_t i = 1; i < session.record.messages.size(); ++i) {
        messages.push_back(
            dump(message_json(session.record.messages[i], session.record.notes[i], secrets)));
        total += messages.back().size() + 2;
        spoken += session.record.messages[i].role != Role::Tool ? 1 : 0;
    }
    for (std::size_t i = 1; i <= messages.size() && total > max_bytes; ++i) {
        Message& message = session.record.messages[i];
        if (message.role != Role::Tool || message.content.size() <= 2 * kTrimmedOutputBytes) {
            continue;
        }
        // Primero sin keys: recortada a la mitad, una ya no se reconoce.
        const std::string clean = hide_secrets(std::move(message.content), secrets);
        message.content = std::string{utf8::prefix(clean, kTrimmedOutputBytes)};
        message.content += kTrimmedOutput;
        const std::size_t before = messages[i - 1].size();
        messages[i - 1] = dump(message_json(message, session.record.notes[i], secrets));
        total -= before - messages[i - 1].size();
    }

    const auto clean = [&secrets](std::string& text) {
        return hide_secrets(std::move(text), secrets);
    };
    std::string out = dump(ordered{{"version", kSessionFormatVersion},
                                   {"id", session.id},
                                   {"folder", session.folder},
                                   {"title", clean(session.title)},
                                   {"provider", session.provider},
                                   {"model", session.model},
                                   {"created_at", session.created_at},
                                   {"updated_at", session.updated_at},
                                   {"message_count", spoken}});
    out.back() = ',';
    ordered todos = ordered::array();
    for (TodoItem& item : session.todos) {
        todos.push_back(ordered{{"content", clean(item.content)},
                                {"status", status_name(item.status)},
                                {"active_form", clean(item.active_form)}});
    }
    ordered compactions = ordered::array();
    for (Compaction& compaction : session.compactions) {
        compactions.push_back(ordered{{"at", compaction.at},
                                      {"from", compaction.summary.from},
                                      {"before", compaction.before},
                                      {"after", compaction.after},
                                      {"text", clean(compaction.summary.text)}});
    }
    out += "\n\"todos\":" + dump(todos) + ",\n\"compactions\":" + dump(compactions) +
           ",\n\"pruned\":" + dump(ordered(session.pruned)) +
           ",\n\"pruned_total\":" + std::to_string(session.pruned_total) +
           ",\n\"note\":" + dump(ordered(clean(session.note))) + ",\n\"messages\":[";
    out.reserve(out.size() + total + 8);
    for (std::size_t i = 0; i < messages.size(); ++i) {
        out += (i == 0 ? "\n" : ",\n") + messages[i];
    }
    return out + "\n]}\n";
}

Result<ResumedSession> parse_session(const std::string& content) {
    try {
        return read_session(json::parse(content, nullptr, false));
    } catch (const BadField& bad) {
        return problem(bad.message);
    } catch (const std::exception&) { // Memoria, o un tipo que no se previó.
        return problem("no se pudo leer");
    }
}

std::vector<SessionSummary> SessionStore::list(const std::string& folder,
                                               std::size_t limit) const {
    std::vector<SessionSummary> readable;
    std::vector<SessionSummary> broken;
    std::error_code error;
    fs::directory_iterator files{path_of(dir_), error};
    for (; !error && files != fs::directory_iterator{}; files.increment(error)) {
        const fs::path& path = files->path();
        if (path.extension() != ".json") {
            continue;
        }
        SessionSummary summary;
        summary.id = utf8_text(path.stem());
        StoredSession header;
        FileText first = read_text(path, true);
        try {
            if (!first.problem.empty()) {
                throw BadField{first.problem};
            }
            json document = json::parse(first.text, nullptr, false);
            if (document.is_discarded()) { // Alguien lo reescribió: se lee completo.
                first = read_text(path, false);
                document = json::parse(first.text, nullptr, false);
            }
            read_header(document, header);
            if (header.folder != folder) {
                continue;
            }
            if (!is_stored_id(summary.id) || header.id != summary.id) {
                header.updated_at = 0; // Una copia no le quita el lugar a la original.
                throw BadField{"el id no coincide con el nombre del archivo"};
            }
            summary.messages = number_at(document, "message_count");
        } catch (const BadField& bad) {
            if (!header.folder.empty() && header.folder != folder) {
                continue;
            }
            summary.problem = bad.message;
        } catch (const std::exception&) {
            summary.problem = "no se pudo leer";
        }
        summary.title = summary.problem.empty() ? header.title : utf8_text(path.filename());
        summary.model = header.model;
        summary.updated_at = header.updated_at;
        (summary.problem.empty() ? readable : broken).push_back(std::move(summary));
    }
    const auto newer = [](const SessionSummary& a, const SessionSummary& b) {
        return std::pair{a.updated_at, a.id} > std::pair{b.updated_at, b.id};
    };
    std::sort(readable.begin(), readable.end(), newer);
    readable.resize(std::min(readable.size(), limit));
    std::uintmax_t left = kMaxListedBytes;
    for (auto summary = readable.begin(); summary != readable.end();) {
        const fs::path path = path_of(dir_) / (summary->id + ".json");
        const std::uintmax_t size = fs::file_size(path, error);
        if (error || size > left) {
            break;
        }
        left -= size;
        const Result<ResumedSession> whole = load(path);
        if (whole.is_ok()) {
            ++summary;
            continue;
        }
        summary->problem = whole.error().message;
        summary->title = summary->id + ".json";
        broken.push_back(std::move(*summary));
        summary = readable.erase(summary);
    }
    // Las ilegibles van en su lugar; las que no dicen ni su fecha, al final.
    std::move(broken.begin(), broken.end(), std::back_inserter(readable));
    std::sort(readable.begin(), readable.end(), newer);
    readable.resize(std::min(readable.size(), limit));
    return readable;
}

Result<OpenedSession> SessionStore::open(const std::string& id, const std::string& folder) const {
    if (!is_stored_id(id)) {
        return problem("El id de la sesión no es válido.");
    }
    const fs::path path = path_of(dir_) / (id + ".json");
    std::error_code error;
    if (!fs::exists(path, error)) {
        return problem("Esa sesión ya no existe.");
    }
    std::string failure;
    std::shared_ptr<FileLock> lock =
        FileLock::try_lock(utf8_text(path_of(dir_) / (id + ".lock")), failure);
    if (lock == nullptr) {
        return problem(failure.empty() ? "Esa sesión está abierta en otra terminal."
                                       : "No se pudo abrir la sesión: " + failure);
    }
    const Result<ResumedSession> loaded = load(path);
    if (loaded.is_error()) {
        return problem("No se pudo abrir la sesión: " + loaded.error().message + " (" +
                       utf8_text(path) + ").");
    }
    if (loaded.value().session.folder != folder) {
        return problem("Esa sesión es de otra carpeta.");
    }
    // Lo que quedó de un guardado a medias: nadie más lo puede estar escribiendo.
    fs::path temporary = path;
    temporary += ".tmp";
    fs::remove(temporary, error);
    return OpenedSession{loaded.value(), std::move(lock)};
}

std::optional<std::string> SessionStore::remove(const std::string& id,
                                                const std::string& folder) const {
    // Abrirla comprueba que es de esta carpeta, que se entiende y que nadie la usa.
    const Result<OpenedSession> opened = open(id, folder);
    if (opened.is_error()) {
        return opened.error().message;
    }
    std::error_code error;
    if (!fs::remove(path_of(dir_) / (id + ".json"), error)) {
        return "No se pudo borrar la sesión: " + error.message();
    }
    fs::remove(path_of(dir_) / (id + ".lock"), error); // En Windows sigue abierto: se queda vacío.
    return std::nullopt;
}

// --- SessionSaver ---

struct SessionSaver::State {
    std::string dir;
    std::shared_ptr<FileLock> lock; ///< Solo el hilo que guarda.

    std::mutex mutex;
    Report report;
    std::condition_variable changed;
    std::optional<std::pair<StoredSession, std::vector<std::string>>> waiting;
    bool writing = false;
    bool stop = false;
    bool failing = false; ///< Solo el hilo que guarda.
    bool waited = false;  ///< Ya se esperó kSaveWait a lo último: el destructor no espera otra vez.

    std::optional<std::string> write(StoredSession session,
                                     const std::vector<std::string>& secrets) {
        const std::string path = utf8_text(path_of(dir) / (session.id + ".json"));
        if (lock == nullptr) {
            if (std::optional<std::string> error =
                    create_private_directory(dir, FolderPrivacy::Private)) {
                return error;
            }
            std::string error;
            lock = FileLock::try_lock(utf8_text(path_of(dir) / (session.id + ".lock")), error);
            if (lock == nullptr) {
                return error.empty() ? "otro Moss la está usando" : error;
            }
        }
        return write_file_atomic(path, serialize_session(std::move(session), secrets),
                                 FilePrivacy::Private, FolderPrivacy::Private);
    }

    void run() {
        std::unique_lock<std::mutex> held(mutex);
        for (;;) {
            changed.wait(held, [this] { return stop || waiting; });
            if (!waiting) {
                return;
            }
            auto [session, secrets] = *std::exchange(waiting, std::nullopt);
            writing = true;
            held.unlock();
            std::optional<std::string> error;
            try {
                error = write(std::move(session), secrets);
            } catch (const std::exception& failure) { // Memoria.
                error = failure.what();
            }
            held.lock();
            if (error.has_value() != failing) {
                failing = error.has_value();
                if (report) {
                    report(std::move(error));
                }
            }
            writing = false;
            changed.notify_all();
        }
    }
};

SessionSaver::SessionSaver(std::string dir, std::shared_ptr<FileLock> lock, Report report)
    : state_(std::make_shared<State>()) {
    state_->dir = std::move(dir);
    state_->lock = std::move(lock);
    state_->report = std::move(report);
    thread_ = std::thread([state = state_] { state->run(); });
}

SessionSaver::~SessionSaver() {
    const bool written = flush(state_->waited ? std::chrono::milliseconds{0} : kSaveWait);
    {
        const std::lock_guard<std::mutex> held(state_->mutex);
        state_->stop = true;
        state_->report = nullptr; // A quien avisaba ya no existe.
    }
    state_->changed.notify_all();
    written ? thread_.join() : thread_.detach();
}

void SessionSaver::save(StoredSession session, std::vector<std::string> secrets) {
    {
        const std::lock_guard<std::mutex> held(state_->mutex);
        state_->waiting.emplace(std::move(session), std::move(secrets));
        state_->waited = false;
    }
    state_->changed.notify_all();
}

bool SessionSaver::flush(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> held(state_->mutex);
    const bool written = state_->changed.wait_for(
        held, timeout, [this] { return !state_->waiting && !state_->writing; });
    state_->waited = state_->waited || (!written && timeout >= kSaveWait);
    return written;
}

} // namespace chatbot::code
