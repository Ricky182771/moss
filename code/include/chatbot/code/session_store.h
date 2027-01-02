#ifndef CHATBOT_CODE_SESSION_STORE_H
#define CHATBOT_CODE_SESSION_STORE_H

#include "chatbot/code/session_record.h"
#include "chatbot/code/tool.h"
#include "chatbot/platform.h"
#include "chatbot/result.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace chatbot::code {

inline constexpr int kSessionFormatVersion = 1;
/// Al pasarlo, las salidas de herramientas más viejas se guardan recortadas.
inline constexpr std::size_t kMaxSessionBytes = 64 * 1024 * 1024;
/// Un archivo mayor no se abre: los mensajes del usuario y las respuestas nunca se recortan, así que
/// una sesión puede pasarse un poco de kMaxSessionBytes.
inline constexpr std::size_t kMaxSessionFileBytes = 2 * kMaxSessionBytes;

/// El resultado de una llamada que estaba corriendo cuando Moss se cerró.
inline constexpr std::string_view kInterruptedCall =
    "Moss was closed before this finished. It may have run partly or completely: check the "
    "current state before repeating it.";

/// Lo que se guarda de una sesión. Nunca las instrucciones de sistema, el modo, las reglas, las
/// keys, los diffs ni lo de /deshacer.
struct StoredSession {
    std::string id{};
    std::string folder{}; ///< La raíz del proyecto, canónica.
    std::string title{};
    std::string provider{};
    std::string model{};
    std::int64_t created_at = 0; ///< Segundos desde 1970.
    std::int64_t updated_at = 0;
    SessionRecord record{}; ///< Su System va vacío.
    std::vector<TodoItem> todos{};
    std::vector<Compaction> compactions{};
    std::set<std::size_t> pruned{}; ///< ContextState::pruned.
    std::size_t pruned_total = 0;   ///< ContextUsage::pruned.
    std::string note{}; ///< Lo que Moss le dirá al modelo con el siguiente mensaje.
};

/// El archivo: un objeto JSON con los datos de la lista en la primera línea. Todo texto pasa por
/// hide_secret con secrets.
[[nodiscard]] std::string serialize_session(StoredSession session,
                                            const std::vector<std::string>& secrets,
                                            std::size_t max_bytes = kMaxSessionBytes);

/// Lo que había en el archivo, ya reparado para seguir: las llamadas sin resultado reciben uno que
/// lo dice, y un mensaje final del usuario sin respuesta sale del registro.
struct ResumedSession {
    StoredSession session{};
    std::string unsent{};        ///< Ese mensaje, para la caja.
    std::size_t interrupted = 0; ///< Cuántas llamadas estaban a medias.
};

/// Interpreta un archivo. Nada de lo que traiga es de fiar: el error dice por qué no vale.
[[nodiscard]] Result<ResumedSession> parse_session(const std::string& content);

/// Una sesión en la lista.
struct SessionSummary {
    std::string id;
    std::string title; ///< El nombre del archivo si no se puede leer.
    std::string model;
    std::int64_t updated_at = 0;
    std::size_t messages = 0; ///< Del usuario y respuestas, sin resultados de herramientas.
    std::string problem{};    ///< Por qué no se puede abrir; vacío si se puede.
};

/// Una sesión abierta: nadie más la puede abrir mientras viva lock.
struct OpenedSession {
    ResumedSession resumed;
    std::shared_ptr<FileLock> lock;
};

/// Los archivos <dir>/<id>.json. No crea nada: eso lo hace SessionSaver.
class SessionStore {
public:
    explicit SessionStore(std::string dir) : dir_(std::move(dir)) {}

    /// Las de folder, la más reciente primero, hasta limit, también las que no se pueden
    /// leer; al final, las que ya no dicen de qué carpeta o de cuándo son.
    [[nodiscard]] std::vector<SessionSummary> list(const std::string& folder,
                                                   std::size_t limit = 20) const;
    /// Error Config si no es de folder, está abierta en otra parte o no se puede leer.
    [[nodiscard]] Result<OpenedSession> open(const std::string& id,
                                             const std::string& folder) const;
    /// Borra una que se puede leer y que nadie tiene abierta; si no, el motivo.
    [[nodiscard]] std::optional<std::string> remove(const std::string& id,
                                                    const std::string& folder) const;

private:
    std::string dir_;
};

/// Guarda una sesión en su propio hilo: write_file_atomic hace fsync, y en un disco lento se nota.
/// Si llegan varias mientras escribe, guarda solo la última.
class SessionSaver {
public:
    /// Lo que pasó al guardar: un problema nuevo, o nullopt cuando vuelve a funcionar. Corre en el
    /// hilo que guarda, que tiene un candado de save: aquí solo se pasa el aviso a otro hilo.
    using Report = std::function<void(std::optional<std::string> problem)>;

    /// lock: el de una sesión que ya se abrió; nullptr: se toma al guardar por primera vez.
    SessionSaver(std::string dir, std::shared_ptr<FileLock> lock, Report report);
    /// flush(). Si el disco no responde, el hilo sigue solo hasta que termine.
    ~SessionSaver();
    SessionSaver(const SessionSaver&) = delete;
    SessionSaver& operator=(const SessionSaver&) = delete;
    SessionSaver(SessionSaver&&) = delete;
    SessionSaver& operator=(SessionSaver&&) = delete;

    void save(StoredSession session, std::vector<std::string> secrets);
    /// Espera a que lo último quede escrito. false si se acabó el tiempo.
    bool flush(std::chrono::milliseconds timeout = kSaveWait);

    static constexpr std::chrono::milliseconds kSaveWait{1500}; // Cerrar tarda menos de 2 s.

private:
    struct State;
    std::shared_ptr<State> state_;
    std::thread thread_;
};

} // namespace chatbot::code

#endif // CHATBOT_CODE_SESSION_STORE_H
