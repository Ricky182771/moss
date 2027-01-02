// El llavero de Linux: Secret Service por libsecret, cargada con dlopen la primera vez que se
// usa. Solo lo que dice la especificación, en la colección predeterminada: nada propio de GNOME
// Keyring ni de KWallet. Declarado a mano según los headers públicos de libsecret 0.20 y GLib 2.

#include "chatbot/system_key_vault.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include <dlfcn.h>
#include <unistd.h>

namespace chatbot {

namespace {

/// Con pantalla, el sistema puede estar pidiendo la contraseña.
constexpr std::chrono::seconds kPromptLimit{45};
constexpr std::chrono::seconds kQuietLimit{5};
/// Lo que se espera a que una cancelación termine antes de abandonar el hilo.
constexpr std::chrono::seconds kCancelGrace{2};
/// La especificación no dice cuándo se escribe en el disco, y ksecretd (KWallet) espera 5 s desde
/// el último cambio.
constexpr std::chrono::seconds kSettle{7};

constexpr const char* kLabel = "Moss: API keys";

// --- Lo que se usa de GLib y de libsecret ---

// Los objetos (GCancellable, SecretService, SecretCollection, SecretItem, GHashTable…) no se
// tocan por dentro: void*.
struct GError {
    std::uint32_t domain;
    int code;
    char* message;
};
struct GList {
    void* data;
    GList* next;
    GList* prev;
};

constexpr int kSessionBus = 2;        // G_BUS_TYPE_SESSION
constexpr int kOpenSession = 1 << 1;  // SECRET_SERVICE_OPEN_SESSION
constexpr int kSearchUnlock = 1 << 2; // SECRET_SEARCH_UNLOCK
constexpr int kSearchLoad = 1 << 3;   // SECRET_SEARCH_LOAD_SECRETS
constexpr const char* kDefault = "default"; // SECRET_COLLECTION_DEFAULT

struct Api {
    void* (*g_object_ref)(void*);
    void (*g_object_unref)(void*);
    void (*g_error_free)(GError*);
    void (*g_list_free)(GList*);
    unsigned (*g_str_hash)(const void*);
    int (*g_str_equal)(const void*, const void*);
    void* (*g_hash_table_new)(unsigned (*)(const void*), int (*)(const void*, const void*));
    int (*g_hash_table_insert)(void*, void*, void*);
    void (*g_hash_table_unref)(void*);
    void* (*g_cancellable_new)();
    void (*g_cancellable_cancel)(void*);
    void* (*g_bus_get_sync)(int, void*, GError**);
    void (*g_dbus_connection_set_exit_on_close)(void*, int);

    void* (*secret_service_get_sync)(int, void*, GError**);
    void (*secret_service_disconnect)();
    GList* (*secret_service_search_sync)(void*, const void*, void*, int, void*, GError**);
    int (*secret_service_unlock_sync)(void*, GList*, void*, GList**, GError**);
    int (*secret_service_store_sync)(void*, const void*, void*, const char*, const char*, void*,
                                     void*, GError**);
    int (*secret_service_clear_sync)(void*, const void*, void*, void*, GError**);
    void* (*secret_collection_for_alias_sync)(void*, const char*, int, void*, GError**);
    int (*secret_collection_get_locked)(void*);
    int (*secret_item_get_locked)(void*);
    void* (*secret_item_get_secret)(void*);
    void* (*secret_value_new)(const char*, std::ptrdiff_t, const char*);
    const char* (*secret_value_get)(void*, std::size_t*);
    void (*secret_value_unref)(void*);
};

/// nullopt si falta la biblioteca o cualquiera de los símbolos.
std::optional<Api> load_api() {
    // Por nombre, nunca por ruta. Nunca dlclose: GLib no lo aguanta. dlsym también busca en sus
    // dependencias (gio, gobject y glib).
    void* library = ::dlopen("libsecret-1.so.0", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        return std::nullopt;
    }
    Api api{};
    bool complete = true;
    const auto bind = [&](auto& function, const char* name) {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(
            ::dlsym(library, name));
        complete = complete && function != nullptr;
    };
    bind(api.g_object_ref, "g_object_ref");
    bind(api.g_object_unref, "g_object_unref");
    bind(api.g_error_free, "g_error_free");
    bind(api.g_list_free, "g_list_free");
    bind(api.g_str_hash, "g_str_hash");
    bind(api.g_str_equal, "g_str_equal");
    bind(api.g_hash_table_new, "g_hash_table_new");
    bind(api.g_hash_table_insert, "g_hash_table_insert");
    bind(api.g_hash_table_unref, "g_hash_table_unref");
    bind(api.g_cancellable_new, "g_cancellable_new");
    bind(api.g_cancellable_cancel, "g_cancellable_cancel");
    bind(api.g_bus_get_sync, "g_bus_get_sync");
    bind(api.g_dbus_connection_set_exit_on_close, "g_dbus_connection_set_exit_on_close");
    bind(api.secret_service_get_sync, "secret_service_get_sync");
    bind(api.secret_service_disconnect, "secret_service_disconnect");
    bind(api.secret_service_search_sync, "secret_service_search_sync");
    bind(api.secret_service_unlock_sync, "secret_service_unlock_sync");
    bind(api.secret_service_store_sync, "secret_service_store_sync");
    bind(api.secret_service_clear_sync, "secret_service_clear_sync");
    bind(api.secret_collection_for_alias_sync, "secret_collection_for_alias_sync");
    bind(api.secret_collection_get_locked, "secret_collection_get_locked");
    bind(api.secret_item_get_locked, "secret_item_get_locked");
    bind(api.secret_item_get_secret, "secret_item_get_secret");
    bind(api.secret_value_new, "secret_value_new");
    bind(api.secret_value_get, "secret_value_get");
    bind(api.secret_value_unref, "secret_value_unref");
    return complete ? std::optional{api} : std::nullopt;
}

const Api* api_of_process() {
    static const std::optional<Api> api = load_api();
    return api.has_value() ? &*api : nullptr;
}

bool has_variable(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0';
}

/// Sin pantalla nadie vería el diálogo de la contraseña (SSH).
bool has_display() { return has_variable("WAYLAND_DISPLAY") || has_variable("DISPLAY"); }

/// Sin bus de sesión, GLib intentaría arrancar uno con dbus-launch.
bool has_session_bus() {
    if (has_variable("DBUS_SESSION_BUS_ADDRESS")) {
        return true;
    }
    return has_variable("XDG_RUNTIME_DIR") &&
           ::access((std::string{std::getenv("XDG_RUNTIME_DIR")} + "/bus").c_str(), F_OK) == 0;
}

/// Un puntero de GLib con la función que lo suelta.
using Owned = std::unique_ptr<void, void (*)(void*)>;

/// Una conversación con el llavero, en el hilo que la atiende. Cada una abre y cierra lo suyo: no
/// queda ninguna conexión a D-Bus abierta después.
class Conversation {
public:
    Conversation(const Api& api, void* cancellable)
        : api_(api), cancellable_(cancellable), bus_(nullptr, api.g_object_unref),
          service_(nullptr, api.g_object_unref) {
        bus_.reset(api_.g_bus_get_sync(kSessionBus, cancellable_, nullptr));
        if (bus_ == nullptr) {
            return;
        }
        // Por defecto GLib termina el proceso si se cae el bus.
        api_.g_dbus_connection_set_exit_on_close(bus_.get(), 0);
        service_.reset(api_.secret_service_get_sync(kOpenSession, cancellable_, nullptr));
    }
    ~Conversation() {
        service_.reset();
        api_.secret_service_disconnect(); // libsecret guarda una copia.
    }
    Conversation(const Conversation&) = delete;
    Conversation& operator=(const Conversation&) = delete;

    /// false: nadie ofrece org.freedesktop.secrets.
    [[nodiscard]] bool ready() const { return service_ != nullptr; }

    [[nodiscard]] KeyringReply lookup(const std::string& id) {
        // Primero la colección: con ella abierta, una búsqueda vacía quiere decir que no está.
        // Cerrada, también sale vacía si se cancela el diálogo.
        bool exists = false;
        if (const KeyProblem problem = open_collection(exists); problem != KeyProblem::None) {
            return {problem};
        }
        const Owned attributes = attributes_of(id);
        GError* error = nullptr;
        GList* found = api_.secret_service_search_sync(
            service_.get(), nullptr, attributes.get(),
            kSearchLoad | (has_display() ? kSearchUnlock : 0), cancellable_, &error);
        if (failed(error)) {
            return {KeyProblem::Failed};
        }
        if (found == nullptr) {
            return {KeyProblem::Missing};
        }
        KeyringReply reply{KeyProblem::Failed};
        if (api_.secret_item_get_locked(found->data) != 0) {
            // En otra colección, que sigue cerrada.
            reply.problem = has_display() ? KeyProblem::Cancelled : KeyProblem::Locked;
        } else if (const Owned value{api_.secret_item_get_secret(found->data),
                                     api_.secret_value_unref}) {
            std::size_t size = 0;
            const char* text = api_.secret_value_get(value.get(), &size);
            reply = {KeyProblem::None, std::string{text, size}};
        }
        for (const GList* item = found; item != nullptr; item = item->next) {
            api_.g_object_unref(item->data);
        }
        api_.g_list_free(found);
        return reply;
    }

    [[nodiscard]] KeyProblem store(const std::string& id, const std::string& secret) {
        bool exists = false;
        if (const KeyProblem problem = open_collection(exists); problem != KeyProblem::None) {
            return problem;
        }
        if (!exists && !has_display()) {
            return KeyProblem::Locked; // Crearla pide una contraseña nueva.
        }
        const Owned attributes = attributes_of(id);
        const Owned value{api_.secret_value_new(secret.data(),
                                                static_cast<std::ptrdiff_t>(secret.size()),
                                                "text/plain"),
                          api_.secret_value_unref};
        GError* error = nullptr;
        const bool stored =
            api_.secret_service_store_sync(service_.get(), nullptr, attributes.get(), kDefault,
                                           kLabel, value.get(), cancellable_, &error) != 0;
        if (!failed(error) && stored) {
            return KeyProblem::None;
        }
        return exists ? KeyProblem::Failed : KeyProblem::Cancelled;
    }

    void erase(const std::string& id) {
        GError* error = nullptr;
        const Owned collection = default_collection(&error);
        if (failed(error) || collection == nullptr ||
            api_.secret_collection_get_locked(collection.get()) != 0) {
            return;
        }
        const Owned attributes = attributes_of(id);
        (void)api_.secret_service_clear_sync(service_.get(), nullptr, attributes.get(),
                                             cancellable_, &error);
        (void)failed(error);
    }

private:
    /// true si hubo error; lo libera. Su texto no se usa.
    [[nodiscard]] bool failed(GError* error) const {
        if (error == nullptr) {
            return false;
        }
        api_.g_error_free(error);
        return true;
    }

    [[nodiscard]] Owned default_collection(GError** error) const {
        return {api_.secret_collection_for_alias_sync(service_.get(), kDefault, 0, cancellable_,
                                                      error),
                api_.g_object_unref};
    }

    /// Deja abierta la colección predeterminada, pidiendo la contraseña si hace falta y hay dónde.
    [[nodiscard]] KeyProblem open_collection(bool& exists) const {
        GError* error = nullptr;
        const Owned collection = default_collection(&error);
        if (failed(error)) {
            return KeyProblem::Failed;
        }
        exists = collection != nullptr;
        if (!exists || api_.secret_collection_get_locked(collection.get()) == 0) {
            return KeyProblem::None;
        }
        if (!has_display()) {
            return KeyProblem::Locked;
        }
        GList objects{collection.get(), nullptr, nullptr};
        const int unlocked = api_.secret_service_unlock_sync(service_.get(), &objects,
                                                             cancellable_, nullptr, &error);
        if (failed(error)) {
            return KeyProblem::Failed;
        }
        // Cancelar el diálogo no es un error: solo no abre nada.
        return unlocked > 0 ? KeyProblem::None : KeyProblem::Cancelled;
    }

    /// La tabla apunta a id, que tiene que vivir más que ella.
    [[nodiscard]] Owned attributes_of(const std::string& id) const {
        Owned table{api_.g_hash_table_new(api_.g_str_hash, api_.g_str_equal),
                    api_.g_hash_table_unref};
        const auto insert = [&](const char* name, const char* value) {
            (void)api_.g_hash_table_insert(table.get(), const_cast<char*>(name),
                                           const_cast<char*>(value));
        };
        insert("xdg:schema", "io.github.ricky182771.moss.ApiKeys");
        insert("id", id.c_str());
        return table;
    }

    const Api& api_;
    void* cancellable_;
    Owned bus_;
    Owned service_;
};

/// Lo que comparten quien espera y el hilo que habla con el llavero.
struct Exchange {
    std::mutex mutex;
    std::condition_variable ready;
    std::optional<KeyringReply> reply;
};

using Operation = std::function<KeyringReply(Conversation&)>;

/// Corre operation con tope de tiempo. Al llegar, la cancela (cierra el diálogo); si ni así
/// responde, deja el hilo solo, con todo lo que usa en su poder.
KeyringReply converse(Operation operation) {
    const Api* api = api_of_process();
    if (api == nullptr || !has_session_bus()) {
        return {KeyProblem::NoKeyring};
    }
    const auto exchange = std::make_shared<Exchange>();
    const Owned cancellable{api->g_cancellable_new(), api->g_object_unref};
    try {
        // La otra referencia es del hilo.
        std::shared_ptr<void> shared{api->g_object_ref(cancellable.get()), api->g_object_unref};
        std::thread([api, exchange, shared, operation = std::move(operation)] {
            KeyringReply reply{KeyProblem::NoKeyring};
            try {
                Conversation conversation{*api, shared.get()};
                if (conversation.ready()) {
                    reply = operation(conversation);
                }
            } catch (const std::exception&) {
                reply = {KeyProblem::Failed};
            }
            const std::lock_guard<std::mutex> lock(exchange->mutex);
            exchange->reply = std::move(reply);
            exchange->ready.notify_all();
        }).detach();
    } catch (const std::system_error&) {
        return {KeyProblem::Failed};
    }
    const auto replied = [&] { return exchange->reply.has_value(); };
    std::unique_lock<std::mutex> lock(exchange->mutex);
    if (exchange->ready.wait_for(lock, has_display() ? kPromptLimit : kQuietLimit, replied)) {
        return std::move(*exchange->reply);
    }
    lock.unlock();
    api->g_cancellable_cancel(cancellable.get());
    lock.lock();
    if (exchange->ready.wait_for(lock, kCancelGrace, replied) &&
        exchange->reply->problem == KeyProblem::None) {
        return std::move(*exchange->reply); // Terminó justo antes de cancelarla.
    }
    return {KeyProblem::TimedOut};
}

class LibsecretKeyring : public Keyring {
public:
    KeyringReply lookup(const std::string& id) override {
        return converse([id](Conversation& conversation) { return conversation.lookup(id); });
    }
    KeyProblem store(const std::string& id, const std::string& secret) override {
        return converse([id, secret](Conversation& conversation) {
                   return KeyringReply{conversation.store(id, secret)};
               })
            .problem;
    }
    void settle() override { std::this_thread::sleep_for(kSettle); }
    void erase(const std::string& id) override {
        (void)converse([id](Conversation& conversation) {
            conversation.erase(id);
            return KeyringReply{};
        });
    }
};

} // namespace

KeyVault system_key_vault() { return {std::make_shared<LibsecretKeyring>(), nullptr}; }

} // namespace chatbot
