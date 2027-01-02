#include "app_startup.h"

#include "clipboard.h"
#include "conversation_store.h"
#include "downloads.h"

#include "chatbot/chat_client.h"
#include "chatbot/curl_transport.h"
#include "chatbot/platform.h"
#include "chatbot/system_key_vault.h"
#include "chatbot/tavily_search.h"

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace chatbot::cli {

const std::shared_ptr<KeyStore>& process_key_store() {
    static const std::shared_ptr<KeyStore> store = []() -> std::shared_ptr<KeyStore> {
        const std::optional<std::string> path = default_credentials_path();
        std::string ignored; // El aviso lo da load_startup_config.
        return path.has_value()
                   ? std::make_shared<KeyStore>(
                         *path, system_key_vault(),
                         key_store_forces_file(process_env("CHAT_KEY_STORE"), ignored))
                   : nullptr;
    }();
    return store;
}

Result<Config> load_startup_config() {
    // Modo portable (moss.portable junto al ejecutable): la configuración,
    // la key y las conversaciones van a datos/. Si no se puede escribir ahí,
    // es un error; nunca se usa en silencio la carpeta del usuario.
    const std::optional<std::string>& portable_dir = process_portable_data_dir();
    if (portable_dir.has_value()) {
        if (std::optional<ChatError> error = prepare_portable_data_dir(*portable_dir)) {
            return std::move(*error);
        }
    }
    ConfigOptions options;
    options.allow_missing_key_and_model = true;
    std::string key_store_warning;
    (void)key_store_forces_file(process_env("CHAT_KEY_STORE"), key_store_warning);
    KeyStore* keys = process_key_store().get();
    options.keys = keys;
    const Result<Config> loaded = load_config(options);
    if (loaded.is_error()) {
        return loaded;
    }
    Config config = loaded.value();
    // Ya con la configuración cargada: si falla, no habría dónde dar el aviso.
    std::string migrated = keys != nullptr ? keys->migrate() : std::string{};
    for (std::string* warning : {&key_store_warning, &migrated}) {
        if (!warning->empty()) {
            config.warnings.push_back(std::move(*warning));
        }
    }
    return config;
}

std::string_view process_env(std::string_view name) {
    const char* value = std::getenv(std::string{name}.c_str());
    return value != nullptr ? std::string_view{value} : std::string_view{};
}

SessionEnvironment app_session_environment() {
    SessionEnvironment environment;
    environment.config_path = default_config_path();
    environment.credentials_path = default_credentials_path();
    environment.keys = process_key_store();
    environment.data_dir = default_data_dir().value_or("");
    environment.env = process_env;
    environment.make_client = [](const Config& complete) {
        return std::make_unique<ChatClient>(complete, std::make_unique<CurlTransport>());
    };
    environment.make_search = [](const std::string& key) -> std::shared_ptr<SearchProvider> {
        return std::make_shared<TavilySearch>(key, std::make_unique<CurlTransport>());
    };
    environment.now = [] { return std::time(nullptr); };
    environment.download_base = [] { return default_download_dir(environment_value); };
    environment.home = display_home(environment_value, current_os());
    return environment;
}

int report_startup_error(const ChatError& error) {
    std::cerr << "[" << error_kind_label(error.kind) << "] " << error.message << '\n';
    if (console_closes_on_exit()) {
        std::cerr << "\nPresiona Enter para cerrar esta ventana." << std::flush;
        // Un carácter, no una línea: sin ENABLE_PROCESSED_INPUT
        // (ConsoleInputScope) la consola no convierte Enter en "\r\n" y
        // getline esperaría un "\n" que nunca llega. Con ENABLE_LINE_INPUT
        // la lectura regresa al presionar Enter.
        (void)std::cin.get();
    }
    return 1;
}

} // namespace chatbot::cli
