#ifndef CHATBOT_CREDENTIALS_H
#define CHATBOT_CREDENTIALS_H

#include <map>
#include <string>
#include <string_view>

namespace chatbot {

/// API keys guardadas por el usuario (KeyStore las lee y las guarda, sección 7): una por
/// proveedor (los endpoints, por su "custom:<id>"). Nunca se escriben en
/// config.json, logs, volcados ni mensajes de error (sección 9).
struct Credentials {
    std::map<std::string, std::string> keys; ///< Llave (ver credentials_key) → API key.
};

/// Llave de credentials.json: el id del proveedor ("nvidia", "custom:<id>").
[[nodiscard]] std::string credentials_key(std::string_view provider);

} // namespace chatbot

#endif // CHATBOT_CREDENTIALS_H
