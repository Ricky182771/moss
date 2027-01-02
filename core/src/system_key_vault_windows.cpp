#include "chatbot/system_key_vault.h"

namespace chatbot {

KeyVault system_key_vault() { return {nullptr, make_dpapi_cipher()}; }

} // namespace chatbot
