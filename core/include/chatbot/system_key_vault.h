#ifndef CHATBOT_SYSTEM_KEY_VAULT_H
#define CHATBOT_SYSTEM_KEY_VAULT_H

#include "chatbot/key_store.h"

#include <memory>

namespace chatbot {

/// El llavero de verdad: Secret Service en Linux, DPAPI en Windows. No lo toca hasta usarlo.
/// Está en su propia biblioteca (chatbot::key_vault): las pruebas enlazan en su lugar
/// tests/forbidden_key_vault.cpp, que termina el programa.
[[nodiscard]] KeyVault system_key_vault();

/// Solo Windows: CryptProtectData, ligado al usuario y sin ventanas.
[[nodiscard]] std::shared_ptr<KeyCipher> make_dpapi_cipher();

} // namespace chatbot

#endif // CHATBOT_SYSTEM_KEY_VAULT_H
