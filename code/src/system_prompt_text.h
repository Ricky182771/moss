#ifndef CHATBOT_CODE_SYSTEM_PROMPT_TEXT_H
#define CHATBOT_CODE_SYSTEM_PROMPT_TEXT_H

#include <string_view>

namespace chatbot::code {

/// system_prompt.md tal cual, con sus partes "with commands" y "without commands".
[[nodiscard]] std::string_view system_prompt_source();

} // namespace chatbot::code

#endif // CHATBOT_CODE_SYSTEM_PROMPT_TEXT_H
