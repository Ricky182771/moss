#ifndef CHATBOT_KEY_STORE_H
#define CHATBOT_KEY_STORE_H

#include "chatbot/credentials.h"
#include "chatbot/error.h"
#include "chatbot/result.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>

// Dónde viven las API keys (sección 7): el único lugar que lo decide. Las pruebas cambian el
// llavero y DPAPI por unos falsos (KeyVault).

namespace chatbot {

/// Por qué no están las keys guardadas.
enum class KeyProblem {
    None,
    Missing,   ///< Confirmado: no están aquí (otra computadora, o se borraron). Se piden otra vez.
    NoKeyring, ///< No hay llavero, o falta libsecret.
    Locked,    ///< Bloqueado, y sin pantalla donde pedir la contraseña.
    Cancelled, ///< Se canceló el diálogo.
    TimedOut,
    Failed, ///< Otro error.
};

struct KeyringReply {
    KeyProblem problem = KeyProblem::None;
    std::string secret{};
};

/// El llavero del sistema: un elemento por id, con todas las keys.
class Keyring {
public:
    Keyring() = default;
    Keyring(const Keyring&) = delete;
    Keyring& operator=(const Keyring&) = delete;
    virtual ~Keyring() = default;
    /// Missing solo si es seguro que no está: con el llavero cerrado o el diálogo cancelado, no.
    [[nodiscard]] virtual KeyringReply lookup(const std::string& id) = 0;
    /// Crea el elemento o lo reemplaza completo.
    [[nodiscard]] virtual KeyProblem store(const std::string& id, const std::string& secret) = 0;
    /// Espera lo que un llavero puede tardar en escribir en el disco lo que ya contestó.
    virtual void settle() = 0;
    /// Lo borra si puede, sin abrir ningún diálogo.
    virtual void erase(const std::string& id) = 0;
};

/// Cifrado ligado a la cuenta del usuario (DPAPI). nullopt si no se pudo.
class KeyCipher {
public:
    KeyCipher() = default;
    KeyCipher(const KeyCipher&) = delete;
    KeyCipher& operator=(const KeyCipher&) = delete;
    virtual ~KeyCipher() = default;
    [[nodiscard]] virtual std::optional<std::string> protect(const std::string& plain) = 0;
    [[nodiscard]] virtual std::optional<std::string> unprotect(const std::string& sealed) = 0;
};

/// Lo que ofrece el sistema: uno de los dos, o ninguno (el archivo de siempre).
struct KeyVault {
    std::shared_ptr<Keyring> keyring{};
    std::shared_ptr<KeyCipher> cipher{};
};

/// Lo que se pudo leer.
struct StoredKeys {
    Credentials credentials{};
    KeyProblem problem = KeyProblem::None;
    std::string message{}; ///< De problem, para el usuario. Nunca lleva una key.
    /// Si problem es solo de algunas (DPAPI), cuáles; vacío: de todas.
    std::set<std::string> unreadable{};

    /// true si name no está en credentials por culpa de problem: no se puede decir "falta la key".
    [[nodiscard]] bool hides(std::string_view name) const;
};

/// CHAT_KEY_STORE=file. Otro valor deja un aviso en warning y se ignora.
[[nodiscard]] bool key_store_forces_file(std::string_view value, std::string& warning);

/// credentials.json y lo que lo protege:
/// - versión 1: las keys en claro, 0600 (sin llavero, o con CHAT_KEY_STORE=file);
/// - versión 2, "keyring": {"id", "names"}; las keys están en el llavero, en el elemento id;
/// - versión 2, "dpapi": {"keys"}, cada una cifrada y en base64.
/// Solo desde un hilo. El llavero puede abrir un diálogo del sistema y tardar en volver.
class KeyStore {
public:
    KeyStore(std::string path, KeyVault vault, bool force_file = false);
    KeyStore(const KeyStore&) = delete;
    KeyStore& operator=(const KeyStore&) = delete;

    /// Las keys guardadas. Que no haya archivo no es error. Error Config si el archivo tiene
    /// permisos abiertos, no es JSON válido o es de otra versión; lo del llavero va en problem.
    /// El llavero se abre una sola vez: después se recuerda lo leído, también si falló.
    [[nodiscard]] Result<StoredKeys> load();
    /// Olvida un fallo del llavero: el siguiente load lo intenta otra vez.
    void forget_problem();
    /// Las llaves guardadas en un llavero que todavía no se abre; vacío si load() no lo abriría.
    [[nodiscard]] std::set<std::string> closed_names() const;

    struct Saved {
        std::optional<ChatError> error{};
        std::string notice{}; ///< Si una key nueva quedó sin cifrar, lo dice; si no, vacío.
    };
    /// Lee, aplica change y guarda, con un candado entre procesos. Un archivo en claro con keys
    /// sigue en claro (lo pasa migrate); sin keys todavía, se intenta cifrar. Con error no cambió
    /// nada. Una llave que no se pudo abrir (DPAPI) llega a change vacía y, si sigue así, se
    /// conserva cifrada como estaba.
    [[nodiscard]] Saved update(const std::function<void(Credentials&)>& change);

    /// Al arrancar: pasa un archivo en claro al llavero o a DPAPI, o al revés con
    /// CHAT_KEY_STORE=file. El archivo solo se reemplaza después de leer de vuelta lo guardado y
    /// compararlo. Devuelve el aviso para el usuario, o "" si no hay nada que decir.
    [[nodiscard]] std::string migrate();

private:
    struct File;
    using Keys = std::map<std::string, std::string>;

    [[nodiscard]] StoredKeys open(const File& file);
    [[nodiscard]] KeyProblem protect(const Keys& keys, File& file);
    void discard(const File& file);
    [[nodiscard]] Saved update_protected(File file, const std::function<void(Credentials&)>& change);
    [[nodiscard]] Saved update_plain(const File& file,
                                     const std::function<void(Credentials&)>& change);
    [[nodiscard]] static Result<File> read_file(const std::string& path);
    [[nodiscard]] std::optional<ChatError> write_file(const File& file) const;

    std::string path_;
    KeyVault vault_;
    bool force_file_;
    KeyProblem not_protected_ = KeyProblem::None; ///< Por qué no se pudo cifrar, si se intentó.
    std::string opened_id_;            ///< El elemento de opened_.
    std::optional<StoredKeys> opened_; ///< Lo último que dio el llavero.
};

} // namespace chatbot

#endif // CHATBOT_KEY_STORE_H
