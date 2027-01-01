#ifndef CHATBOT_CODE_SRC_COMMAND_RUNNER_H
#define CHATBOT_CODE_SRC_COMMAND_RUNNER_H

#include "chatbot/cancel_token.h"
#include "chatbot/code/tool.h"

#include "sandbox_mounts.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chatbot::code {

inline constexpr std::chrono::milliseconds kDefaultCommandTimeout{2 * 60 * 1000};
inline constexpr std::chrono::milliseconds kMaxCommandTimeout{10 * 60 * 1000};
/// Líneas de la salida que se ven bajo ● mientras corre o si falló.
inline constexpr std::size_t kPreviewLines = 5;

/// Un comando que ya se permitió: del modelo o de un "!comando" del usuario.
struct CommandRun {
    std::string command;
    std::chrono::milliseconds timeout = kDefaultCommandTimeout;
    std::filesystem::path directory;
    std::vector<std::string> secrets{};
    const CancelToken* cancel = nullptr; ///< Esc: con tiempo para que termine.
    const CancelToken* kill = nullptr;   ///< Al cerrar la sesión: ya.
    /// Aislado con estos montajes; nullopt: sin aislar.
    std::optional<SandboxMounts> mounts{};
    /// Las últimas líneas completas, sin keys ni escapes, y el tiempo que lleva ("12 s"), desde el
    /// hilo que llama: como mucho 10 veces por segundo, y cada segundo aunque no haya nada nuevo.
    std::function<void(std::vector<std::string> lines, std::string elapsed)> on_lines{};
};

/// Corre bash -c "<command>" en directory (process::run_command) y arma el resultado: la salida, sin
/// keys, y al final una línea que dice cómo terminó. El tope lo pone finished(). Solo en Linux.
[[nodiscard]] ToolResult run_shell_command(const CommandRun& run);

/// La salida de un programa como se vería en una terminal sin colores: sin secuencias de escape ni
/// controles, de una línea con '\r' solo lo último, y U+FFFD en lo que no es UTF-8.
[[nodiscard]] std::string terminal_text(std::string_view raw);

/// "0.4 s", "12 s", "2 min 5 s".
[[nodiscard]] std::string shown_duration(std::chrono::milliseconds elapsed);

} // namespace chatbot::code

#endif // CHATBOT_CODE_SRC_COMMAND_RUNNER_H
