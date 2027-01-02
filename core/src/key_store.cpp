#include "chatbot/key_store.h"

#include "chatbot/platform.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

namespace chatbot {

namespace {

using Json = nlohmann::ordered_json;

/// Otro Moss guardando: unos milisegundos, salvo que esté esperando un diálogo.
constexpr int kLockTries = 40;
constexpr std::chrono::milliseconds kLockPause{50};

constexpr std::string_view kBase64 =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

ChatError config_error(std::string message) {
    return ChatError{ErrorKind::Config, 0, std::move(message), std::nullopt};
}

std::string to_base64(std::string_view data) {
    std::string out;
    for (std::size_t i = 0; i < data.size(); i += 3) {
        std::uint32_t block = 0;
        for (std::size_t j = 0; j < 3; ++j) {
            block = (block << 8U) |
                    (i + j < data.size() ? static_cast<unsigned char>(data[i + j]) : 0U);
        }
        for (std::size_t j = 0; j < 4; ++j) {
            out += i + j <= data.size() ? kBase64[(block >> (18U - 6U * j)) & 63U] : '=';
        }
    }
    return out;
}

std::optional<std::string> from_base64(std::string_view text) {
    if (text.size() % 4 != 0) {
        return std::nullopt;
    }
    while (!text.empty() && text.back() == '=') {
        text.remove_suffix(1);
    }
    std::string out;
    std::uint32_t block = 0;
    unsigned bits = 0;
    for (const char c : text) {
        const std::size_t value = kBase64.find(c);
        if (value == std::string_view::npos) {
            return std::nullopt;
        }
        block = (block << 6U) | static_cast<std::uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((block >> bits) & 255U);
        }
    }
    return out;
}

/// 128 bits al azar en hexadecimal. Lanza si el sistema no da números al azar.
std::string random_id() {
    std::random_device device;
    std::string id;
    for (int i = 0; i < 32; ++i) {
        id += "0123456789abcdef"[device() & 15U];
    }
    return id;
}

std::string keys_to_secret(const std::map<std::string, std::string>& keys) {
    return Json(keys).dump(-1, ' ', false, Json::error_handler_t::replace);
}

std::optional<std::map<std::string, std::string>> secret_to_keys(const std::string& secret) {
    const Json value = Json::parse(secret, nullptr, false);
    if (!value.is_object()) {
        return std::nullopt;
    }
    std::map<std::string, std::string> keys;
    for (const auto& [name, key] : value.items()) {
        if (!key.is_string()) {
            return std::nullopt;
        }
        keys[name] = key.get<std::string>();
    }
    return keys;
}

constexpr std::string_view kTryAgain = " Abre la configuración para intentarlo otra vez.";

std::string problem_message(KeyProblem problem) {
    switch (problem) {
    case KeyProblem::None:
        break;
    case KeyProblem::Missing:
        return "Tus keys no están en el llavero de esta computadora: se borraron, o "
               "credentials.json viene de otra. Escríbelas otra vez en la configuración.";
    case KeyProblem::NoKeyring:
        return "Tus keys están en el llavero del sistema y aquí no hay uno. Mientras tanto puedes "
               "usar la variable CHAT_API_KEY.";
    case KeyProblem::Locked:
        return "El llavero del sistema está bloqueado y aquí no hay pantalla para pedir la "
               "contraseña. Desbloquéalo en tu sesión o usa la variable CHAT_API_KEY.";
    case KeyProblem::Cancelled:
        return "No se abrió el llavero del sistema porque se canceló." + std::string{kTryAgain};
    case KeyProblem::TimedOut:
        return "El llavero del sistema no respondió a tiempo." + std::string{kTryAgain};
    case KeyProblem::Failed:
        return "El llavero del sistema dio un error y no se pudieron leer tus keys." +
               std::string{kTryAgain};
    }
    return {};
}

/// CHAT_KEY_STORE=file pasó las keys a la versión 1.
std::string lowered_notice(bool from_keyring) {
    return std::string{"Tus API keys ahora están sin cifrar en credentials.json, por "
                       "CHAT_KEY_STORE=file."} +
           (from_keyring ? " En el llavero queda la copia anterior, \"Moss: API keys\"." : "");
}

/// La razón corta, para "… sin cifrar en credentials.json: <razón>".
std::string_view plain_reason(KeyProblem problem) {
    switch (problem) {
    case KeyProblem::Locked:
        return "el llavero del sistema está bloqueado.";
    case KeyProblem::Cancelled:
        return "se canceló el llavero del sistema.";
    case KeyProblem::TimedOut:
        return "el llavero del sistema no respondió a tiempo.";
    case KeyProblem::Failed:
        return "no se pudieron cifrar.";
    case KeyProblem::None:
        return "se cifrará al abrir Moss otra vez.";
    case KeyProblem::Missing:
    case KeyProblem::NoKeyring:
        break;
    }
    return "aquí no hay un llavero del sistema.";
}

std::unique_ptr<FileLock> lock_for(const std::string& path, int tries, std::string& error) {
    for (int i = 0; i < tries; ++i) {
        if (i > 0) {
            std::this_thread::sleep_for(kLockPause);
        }
        std::unique_ptr<FileLock> lock = FileLock::try_lock(path + ".lock", error);
        if (lock != nullptr || !error.empty()) {
            return lock;
        }
    }
    error = "otro Moss está guardando keys; inténtalo otra vez";
    return nullptr;
}

} // namespace

/// credentials.json ya validado.
struct KeyStore::File {
    enum class Kind { Plain, Keyring, Dpapi };
    Kind kind = Kind::Plain; ///< Plain también sin archivo.
    std::string raw{};       ///< Tal como está en el disco; vacío sin archivo.
    Keys keys{};             ///< Plain: en claro. Dpapi: cifradas (binario).
    std::string id{};
    std::set<std::string> names{}; ///< Keyring.
};

bool StoredKeys::hides(std::string_view name) const {
    return problem != KeyProblem::None &&
           (unreadable.empty() || unreadable.contains(std::string{name}));
}

bool key_store_forces_file(std::string_view value, std::string& warning) {
    if (!value.empty() && value != "file") {
        warning = "CHAT_KEY_STORE solo acepta \"file\"; se ignora.";
    }
    return value == "file";
}

KeyStore::KeyStore(std::string path, KeyVault vault, bool force_file)
    : path_(std::move(path)), vault_(std::move(vault)), force_file_(force_file) {}

Result<KeyStore::File> KeyStore::read_file(const std::string& path) {
    File file;
    switch (check_secret_file(path)) {
    case SecretFileState::Missing:
        return file; // Sin archivo: no hay keys guardadas.
    case SecretFileState::Unreadable:
        return config_error("No se pudo leer " + path + ".");
    case SecretFileState::OpenAccess:
        // Solo en POSIX; en Windows lo protege la ACL del perfil.
        return config_error("credentials.json tiene permisos demasiado abiertos; corre chmod 600 " +
                            path);
    case SecretFileState::Private:
        break;
    }
    std::ifstream stream{path, std::ios::binary};
    std::ostringstream content;
    content << stream.rdbuf();
    if (!stream) {
        return config_error("No se pudo leer " + path + ".");
    }
    file.raw = content.str();
    // Los mensajes nunca citan el contenido: podría ser una key.
    const Json document = Json::parse(file.raw, nullptr, false);
    if (document.is_discarded()) {
        return config_error(path + " no es JSON válido.");
    }
    const auto text = [&document](const char* name) {
        const auto it = document.find(name);
        return it != document.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    const auto version = document.find("version");
    const bool numbered =
        document.is_object() && version != document.end() && version->is_number_integer();
    const bool protected_file = numbered && *version == 2;
    if (protected_file && text("store") == "keyring") {
        file.kind = File::Kind::Keyring;
    } else if (protected_file && text("store") == "dpapi") {
        file.kind = File::Kind::Dpapi;
    } else if (!numbered || *version != 1) {
        return config_error(path + " no es un archivo de credenciales que este Moss entienda.");
    }
    if (file.kind == File::Kind::Keyring) {
        file.id = text("id");
        if (file.id.empty()) {
            return config_error(path + ": falta \"id\".");
        }
        const auto names = document.find("names");
        if (names != document.end() && names->is_array()) {
            for (const Json& name : *names) {
                if (name.is_string()) {
                    file.names.insert(name.get<std::string>());
                }
            }
        }
        return file;
    }
    const auto keys = document.find("keys");
    if (keys == document.end()) {
        return file;
    }
    if (!keys->is_object()) {
        return config_error(path + ": \"keys\" debe ser un objeto.");
    }
    for (const auto& [name, value] : keys->items()) {
        if (!value.is_string()) {
            return config_error(path + ": la key de \"" + name + "\" debe ser una cadena.");
        }
        std::optional<std::string> key = value.get<std::string>();
        if (file.kind == File::Kind::Dpapi) {
            key = from_base64(*key);
            if (!key.has_value()) {
                return config_error(path + ": la key de \"" + name + "\" no es base64 válido.");
            }
        }
        file.keys[name] = std::move(*key);
    }
    return file;
}

std::optional<ChatError> KeyStore::write_file(const File& file) const {
    Json document;
    document["version"] = file.kind == File::Kind::Plain ? 1 : 2;
    if (file.kind == File::Kind::Keyring) {
        document["store"] = "keyring";
        document["id"] = file.id;
        document["names"] = file.names;
    } else {
        if (file.kind == File::Kind::Dpapi) {
            document["store"] = "dpapi";
        }
        document["keys"] = Json::object();
        for (const auto& [name, key] : file.keys) {
            document["keys"][name] = file.kind == File::Kind::Dpapi ? to_base64(key) : key;
        }
    }
    const std::string content = document.dump(4, ' ', false, Json::error_handler_t::replace) + "\n";
    if (const std::optional<std::string> error =
            write_file_atomic(path_, content, FilePrivacy::Private, FolderPrivacy::Private)) {
        return config_error("No se pudieron guardar las credenciales: " + *error);
    }
    return std::nullopt;
}

StoredKeys KeyStore::open(const File& file) {
    StoredKeys stored;
    if (file.kind == File::Kind::Plain) {
        stored.credentials.keys = file.keys;
        return stored;
    }
    if (file.kind == File::Kind::Dpapi) {
        if (vault_.cipher == nullptr) {
            stored.problem = KeyProblem::NoKeyring;
            stored.message = "Tus keys están cifradas con una cuenta de Windows y aquí no se "
                             "pueden abrir. Mientras tanto puedes usar la variable CHAT_API_KEY.";
            return stored;
        }
        std::string list;
        for (const auto& [name, sealed] : file.keys) {
            if (std::optional<std::string> key = vault_.cipher->unprotect(sealed)) {
                stored.credentials.keys[name] = std::move(*key);
            } else {
                stored.unreadable.insert(name);
                list += (list.empty() ? "" : ", ") + name;
            }
        }
        if (!stored.unreadable.empty()) {
            stored.problem = KeyProblem::Missing;
            stored.message = "Windows no puede abrir estas keys (" + list +
                             "): vienen de otra computadora, o se restableció tu contraseña. "
                             "Escríbelas otra vez en la configuración.";
        }
        return stored;
    }
    if (opened_.has_value() && opened_id_ == file.id) {
        return *opened_;
    }
    KeyringReply reply{KeyProblem::NoKeyring};
    if (vault_.keyring != nullptr) {
        reply = vault_.keyring->lookup(file.id);
    }
    if (reply.problem == KeyProblem::None) {
        if (std::optional<Keys> keys = secret_to_keys(reply.secret)) {
            stored.credentials.keys = std::move(*keys);
        } else {
            reply.problem = KeyProblem::Failed;
        }
    }
    stored.problem = reply.problem;
    stored.message = problem_message(reply.problem);
    opened_id_ = file.id;
    opened_ = stored;
    return stored;
}

Result<StoredKeys> KeyStore::load() {
    const Result<File> file = read_file(path_);
    if (file.is_error()) {
        return file.error();
    }
    return open(file.value());
}

void KeyStore::forget_problem() {
    if (opened_.has_value() && opened_->problem != KeyProblem::None) {
        opened_.reset();
    }
}

std::set<std::string> KeyStore::closed_names() const {
    const Result<File> file = read_file(path_);
    if (file.is_error() || file.value().kind != File::Kind::Keyring ||
        (opened_.has_value() && opened_id_ == file.value().id)) {
        return {};
    }
    return file.value().names;
}

/// Guarda keys donde diga el sistema, las lee de vuelta y las compara. file queda listo para
/// escribirse; credentials.json no se toca.
KeyProblem KeyStore::protect(const Keys& keys, File& file) {
    if (vault_.keyring != nullptr) {
        file.kind = File::Kind::Keyring;
        try {
            file.id = random_id();
        } catch (const std::exception&) {
            return KeyProblem::Failed;
        }
        for (const auto& [name, key] : keys) {
            file.names.insert(name);
        }
        KeyProblem problem = vault_.keyring->store(file.id, keys_to_secret(keys));
        if (problem != KeyProblem::None && problem != KeyProblem::Failed) {
            return problem; // Ni llavero ni nada que borrar.
        }
        if (problem == KeyProblem::None) {
            const KeyringReply back = vault_.keyring->lookup(file.id);
            if (back.problem == KeyProblem::None && secret_to_keys(back.secret) == keys) {
                return KeyProblem::None;
            }
            problem = back.problem == KeyProblem::None || back.problem == KeyProblem::Missing
                          ? KeyProblem::Failed
                          : back.problem;
        }
        vault_.keyring->erase(file.id);
        return problem;
    }
    if (vault_.cipher == nullptr) {
        return KeyProblem::NoKeyring;
    }
    file.kind = File::Kind::Dpapi;
    for (const auto& [name, key] : keys) {
        std::optional<std::string> sealed = vault_.cipher->protect(key);
        if (!sealed.has_value() || vault_.cipher->unprotect(*sealed) != key) {
            return KeyProblem::Failed;
        }
        file.keys[name] = std::move(*sealed);
    }
    return KeyProblem::None;
}

/// Borra el elemento de file, que ya no va a usarse, salvo que credentials.json apunte a él.
void KeyStore::discard(const File& file) {
    if (file.kind != File::Kind::Keyring || vault_.keyring == nullptr) {
        return;
    }
    const Result<File> now = read_file(path_);
    if (now.is_ok() && now.value().id != file.id) {
        vault_.keyring->erase(file.id);
    }
}

KeyStore::Saved KeyStore::update(const std::function<void(Credentials&)>& change) {
    const std::string folder = std::filesystem::path{path_}.parent_path().string();
    if (!folder.empty()) {
        if (const auto error = create_private_directory(folder, FolderPrivacy::Private)) {
            return {config_error("No se pudieron guardar las credenciales: " + *error)};
        }
    }
    std::string why;
    const std::unique_ptr<FileLock> lock = lock_for(path_, kLockTries, why);
    if (lock == nullptr) {
        return {config_error("No se pudieron guardar las credenciales: " + why + ".")};
    }
    const Result<File> file = read_file(path_);
    if (file.is_error()) {
        return {file.error()};
    }
    return file.value().kind == File::Kind::Plain || force_file_
               ? update_plain(file.value(), change)
               : update_protected(file.value(), change);
}

KeyStore::Saved KeyStore::update_protected(File file,
                                           const std::function<void(Credentials&)>& change) {
    opened_.reset(); // Lo de ahora, no lo recordado: otro Moss pudo cambiarlo.
    const StoredKeys before = open(file);
    if (before.problem != KeyProblem::None && before.problem != KeyProblem::Missing) {
        return {config_error("No se guardó nada. " + before.message)};
    }
    Credentials after = before.credentials;
    for (const std::string& name : before.unreadable) {
        after.keys[name]; // Vacía: change puede quitarla o poner otra.
    }
    change(after);
    if (file.kind == File::Kind::Dpapi) {
        Keys sealed;
        for (const auto& [name, key] : after.keys) {
            const auto old = before.credentials.keys.find(name);
            const bool same = old != before.credentials.keys.end()
                                  ? old->second == key
                                  : before.unreadable.contains(name) && key.empty();
            if (same) {
                sealed[name] = file.keys.at(name);
                continue;
            }
            const std::optional<std::string> fresh = vault_.cipher->protect(key);
            if (!fresh.has_value() || vault_.cipher->unprotect(*fresh) != key) {
                return {config_error("No se guardó nada: Windows no pudo cifrar la key.")};
            }
            sealed[name] = *fresh;
        }
        if (sealed == file.keys) {
            return {};
        }
        file.keys = std::move(sealed);
        return {write_file(file)};
    }
    if (after.keys == before.credentials.keys) {
        return {};
    }
    KeyProblem problem = vault_.keyring->store(file.id, keys_to_secret(after.keys));
    if (problem == KeyProblem::None) {
        opened_.reset();
        const StoredKeys back = open(file);
        if (back.problem != KeyProblem::None || back.credentials.keys != after.keys) {
            problem = KeyProblem::Failed;
            if (before.problem == KeyProblem::None) {
                (void)vault_.keyring->store(file.id, keys_to_secret(before.credentials.keys));
            }
        }
    }
    if (problem != KeyProblem::None) {
        opened_.reset();
        return {config_error("No se pudo guardar en el llavero del sistema.")};
    }
    std::set<std::string> names;
    for (const auto& [name, key] : after.keys) {
        names.insert(name);
    }
    if (names != file.names) {
        file.names = std::move(names);
        // Solo es la lista de nombres: las keys ya están guardadas.
        (void)write_file(file);
    }
    return {};
}

KeyStore::Saved KeyStore::update_plain(const File& file,
                                       const std::function<void(Credentials&)>& change) {
    opened_.reset();
    const StoredKeys before = open(file); // Con CHAT_KEY_STORE=file puede venir de la versión 2.
    Credentials after = before.credentials;
    change(after);
    if (file.kind == File::Kind::Plain && after.keys == file.keys) {
        return {};
    }
    std::string notice;
    if (!force_file_) {
        if (file.keys.empty()) {
            File sealed;
            not_protected_ = protect(after.keys, sealed);
            if (not_protected_ == KeyProblem::None) {
                if (const auto error = write_file(sealed)) {
                    discard(sealed);
                    return {error};
                }
                return {};
            }
        }
        const bool added = std::any_of(after.keys.begin(), after.keys.end(), [&](const auto& key) {
            const auto old = before.credentials.keys.find(key.first);
            return old == before.credentials.keys.end() || old->second != key.second;
        });
        if (added) {
            const bool none = vault_.keyring == nullptr && vault_.cipher == nullptr;
            notice = "La key quedó sin cifrar en credentials.json: " +
                     std::string{plain_reason(none ? KeyProblem::NoKeyring : not_protected_)};
        }
    }
    if (force_file_ && file.kind != File::Kind::Plain) {
        notice = lowered_notice(file.kind == File::Kind::Keyring);
    }
    if (before.problem != KeyProblem::None) {
        // CHAT_KEY_STORE=file y no todo se pudo abrir: sin este archivo, esas keys se perderían.
        std::string kept;
        int i = 0;
        do {
            kept = path_ + ".v2-" + std::to_string(++i);
        } while (check_secret_file(kept) != SecretFileState::Missing && i < 100);
        if (i == 100 || write_file_atomic(kept, file.raw, FilePrivacy::Private,
                                          FolderPrivacy::Private)) {
            return {config_error("No se guardó nada: no se pudo conservar el credentials.json "
                                 "anterior.")};
        }
        notice = "Hay keys que no se pudieron abrir; el archivo anterior quedó en " + kept + ".";
    }
    File plain;
    plain.keys = std::move(after.keys);
    return {write_file(plain), std::move(notice)};
}

std::string KeyStore::migrate() {
    const auto pending = [this](const Result<File>& file) {
        return file.is_ok() &&
               (force_file_ ? file.value().kind != File::Kind::Plain
                            : file.value().kind == File::Kind::Plain && !file.value().keys.empty());
    };
    if ((vault_.keyring == nullptr && vault_.cipher == nullptr) || !pending(read_file(path_))) {
        return {};
    }
    std::string why;
    const std::unique_ptr<FileLock> lock = lock_for(path_, 1, why);
    if (lock == nullptr) {
        return {}; // Otro Moss lo está haciendo; si no, en el próximo arranque.
    }
    const Result<File> before = read_file(path_);
    if (!pending(before)) {
        return {};
    }
    File after;
    if (force_file_) {
        const StoredKeys stored = open(before.value());
        if (stored.problem != KeyProblem::None) {
            return {}; // Lo dice load().
        }
        after.keys = stored.credentials.keys;
    } else {
        not_protected_ = protect(before.value().keys, after);
        if (not_protected_ == KeyProblem::NoKeyring) {
            return {}; // Como siempre; se dice al guardar una key.
        }
        if (not_protected_ != KeyProblem::None) {
            return "Tus API keys siguen sin cifrar en credentials.json: " +
                   std::string{plain_reason(not_protected_)};
        }
        if (after.kind == File::Kind::Keyring) {
            // Un corte de luz no puede encontrar el archivo ya sin keys y el llavero sin escribir.
            vault_.keyring->settle();
        }
    }
    // Un Moss anterior no usa el candado.
    const Result<File> now = read_file(path_);
    if (now.is_error() || now.value().raw != before.value().raw) {
        discard(after);
        return "Tus API keys cambiaron mientras se cifraban; se intentará al abrir Moss otra vez.";
    }
    if (const auto error = write_file(after)) {
        discard(after);
        return error->message;
    }
    if (force_file_) {
        return lowered_notice(before.value().kind == File::Kind::Keyring);
    }
    if (after.kind == File::Kind::Keyring) {
        // Ya se leyeron: closed_names() no debe darlas por cerradas (code_secrets no las taparía).
        opened_id_ = after.id;
        opened_ = StoredKeys{};
        opened_->credentials.keys = before.value().keys;
    }
    return after.kind == File::Kind::Keyring
               ? "Tus API keys ahora están en el llavero del sistema."
               : "Tus API keys ahora están cifradas con tu cuenta de Windows.";
}

} // namespace chatbot
