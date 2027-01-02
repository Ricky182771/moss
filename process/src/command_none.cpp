// run_command donde Moss Code no corre comandos: Windows y lo que no es Linux con glibc.

#include "chatbot/child_process.h"

namespace chatbot::process {

CommandResult run_command(const std::vector<std::string>& /*argv*/,
                          const CommandOptions& /*options*/) {
    return CommandResult{};
}

bool commands_supported() {
    return false;
}

void without_abstract_sockets(const std::function<void(bool scoped)>& work) {
    work(false);
}

bool abstract_sockets_listening() {
    return false;
}

} // namespace chatbot::process
