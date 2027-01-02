#ifndef CHATBOT_CLI_COMMAND_LINE_H
#define CHATBOT_CLI_COMMAND_LINE_H

#include <optional>
#include <string>
#include <vector>

/// La línea de comandos de moss: sin argumentos, la interfaz; --help;
/// --version; y moss code. Sin FTXUI.
namespace chatbot::cli {

/// Códigos de salida de moss (los de sysexits.h donde aplica).
inline constexpr int kExitUsage = 2;        ///< Argumentos que no se entienden.
inline constexpr int kExitUnavailable = 69; ///< EX_UNAVAILABLE: sin Moss Code en la compilación.

struct CommandLine {
    enum class Kind {
        Interface, ///< Sin argumentos: la interfaz de siempre.
        Help,      ///< --help o -h.
        Version,   ///< --version: "moss X.Y.Z", sin leer configuración.
        Code,      ///< moss code: Moss Code (folder, prompt, mode y no_questions).
        Usage,     ///< Otra cosa: problem dice qué.
    };
    Kind kind = Kind::Interface;
    std::string problem;               ///< Solo con Usage.
    std::string folder;                ///< Solo con Code: vacía, la actual.
    std::optional<std::string> prompt; ///< Solo con Code: el texto de -p.
    /// Solo con Code: el de --modo ("preguntar", "aceptar" o "plan"); vacío, preguntar.
    std::string mode;
    bool no_questions = false; ///< Solo con Code: --sin-preguntar (nunca junto con --modo).
    bool resume = false;       ///< Solo con Code: --continuar.
};

/// Interpreta los argumentos (sin argv[0]).
[[nodiscard]] CommandLine parse_command_line(const std::vector<std::string>& args);

/// El texto de --help.
[[nodiscard]] std::string usage_text();

/// Atiende la línea de comandos: nullopt si hay que abrir una pantalla (el
/// chat o, con moss code sin -p, la de Moss Code); si no, el código de salida
/// (la ayuda, la versión, un error de uso, moss code -p).
[[nodiscard]] std::optional<int> run_command_line(const std::vector<std::string>& args);

} // namespace chatbot::cli

#endif // CHATBOT_CLI_COMMAND_LINE_H
