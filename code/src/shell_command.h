#ifndef CHATBOT_CODE_SRC_SHELL_COMMAND_H
#define CHATBOT_CODE_SRC_SHELL_COMMAND_H

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chatbot::code {

// Entender un comando de bash sin ejecutarlo (guias/18-moss-code.md, secciones 5.2 y 5.4). No es un
// shell: reconoce con certeza un subconjunto simple y de todo lo demás dice que no lo entiende.
// Un analizador así siempre tiene huecos: la lista y las reglas son comodidad y red de seguridad; la
// protección de verdad es la aprobación y el aislamiento.

/// Una palabra, ya sin comillas.
struct ShellWord {
    std::string text;
    /// bash la cambiaría: trae *, ? o [ sin comillas, o empieza con ~.
    bool expands = false;
};

/// Un comando simple de la línea, entre las uniones && || ; | y salto de línea.
struct ShellPart {
    /// El comando tal cual y, si es un envoltorio (env, timeout, xargs…), el de adentro, y el de
    /// adentro de ese. Nunca vacío, y ninguno está vacío.
    std::vector<std::vector<ShellWord>> commands;
    bool redirects = false;    ///< A un archivo: cualquiera salvo 2>&1, >/dev/null y 2>/dev/null.
    bool piped = false;        ///< Recibe por una tubería la salida de la parte anterior.
    bool unknown_args = false; ///< Va dentro de xargs: recibe argumentos que no se ven.

    [[nodiscard]] const std::vector<ShellWord>& words() const { return commands.front(); }
};
using ShellCommand = std::vector<ShellPart>;

/// Un comando de más bytes no se entiende.
inline constexpr std::size_t kMaxShellCommandBytes = 8 * 1024;

/// Las partes de text, o nullopt si trae algo que no entiende con seguridad.
[[nodiscard]] std::optional<ShellCommand> parse_shell_command(std::string_view text);

/// Por qué text siempre pregunta (D15), en español y para seguir a "Siempre pregunta: "; nullopt si
/// no está en la lista. parsed: lo que dio parse_shell_command; si no se entendió, basta con que un
/// nombre de la lista aparezca suelto en el texto.
[[nodiscard]] std::optional<std::string_view>
always_ask_reason(std::string_view text, const std::optional<ShellCommand>& parsed);

/// Lo que va entre paréntesis en una regla bash(…).
struct ShellRule {
    std::vector<std::string> words; ///< Vacía: bash sin paréntesis, todo.
    bool prefix = false;            ///< "git status:*": lo que empiece con esas palabras.
};

/// nullopt si no es un comando simple: traería uniones, redirecciones o comodines que no harían lo
/// que parece.
[[nodiscard]] std::optional<ShellRule> parse_shell_rule(std::string_view pattern);

/// true si rule permite part, comparando palabra por palabra. Nunca una con redirección.
[[nodiscard]] bool rule_allows(const ShellRule& rule, const ShellPart& part);

/// true si rule niega el comando: coincide con una parte o con lo de adentro de un envoltorio, por el
/// nombre del programa (/usr/bin/git es git). Si no se entendió, si sus palabras aparecen en orden.
[[nodiscard]] bool rule_denies(const ShellRule& rule, std::string_view text,
                               const std::optional<ShellCommand>& parsed);

/// true si part corre git, también por su ruta o dentro de un envoltorio.
[[nodiscard]] bool runs_git(const ShellPart& part);

/// true si part es git con opciones globales que pueden llevarlo a otro repositorio (-C, --git-dir,
/// --work-tree): ejecuta lo que diga la configuración de ese.
[[nodiscard]] bool git_elsewhere(const ShellPart& part);

/// true si el comando se entiende y cada parte es git en el repositorio del proyecto, sin
/// envoltorios.
[[nodiscard]] bool only_git(std::string_view text);

/// El patrón que se le ofrece al usuario para permitir part siempre: "cmake --build:*", o el comando
/// exacto si el programa puede ejecutar cualquier otra cosa. nullopt si no se puede ofrecer.
[[nodiscard]] std::optional<std::string> suggested_pattern(const ShellPart& part);

} // namespace chatbot::code

#endif // CHATBOT_CODE_SRC_SHELL_COMMAND_H
