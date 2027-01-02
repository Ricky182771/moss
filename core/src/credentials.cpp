#include "chatbot/credentials.h"

namespace chatbot {

std::string credentials_key(std::string_view provider) { return std::string{provider}; }

} // namespace chatbot
