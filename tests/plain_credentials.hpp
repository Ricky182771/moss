#ifndef CHATBOT_TEST_PLAIN_CREDENTIALS_HPP
#define CHATBOT_TEST_PLAIN_CREDENTIALS_HPP

// credentials.json en claro (versión 1), para preparar y revisar pruebas sin llavero.

#include "chatbot/credentials.h"
#include "chatbot/error.h"
#include "chatbot/key_store.h"
#include "chatbot/result.h"

#include <optional>
#include <string>

namespace chatbot_test {

[[nodiscard]] inline chatbot::Result<chatbot::Credentials>
load_credentials(const std::string& path) {
    const chatbot::Result<chatbot::StoredKeys> stored =
        chatbot::KeyStore{path, chatbot::KeyVault{}}.load();
    if (stored.is_error()) {
        return stored.error();
    }
    return stored.value().credentials;
}

[[nodiscard]] inline std::optional<chatbot::ChatError>
save_credentials(const std::string& path, const chatbot::Credentials& credentials) {
    return chatbot::KeyStore{path, chatbot::KeyVault{}}
        .update([&credentials](chatbot::Credentials& saved) { saved = credentials; })
        .error;
}

} // namespace chatbot_test

#endif // CHATBOT_TEST_PLAIN_CREDENTIALS_HPP
