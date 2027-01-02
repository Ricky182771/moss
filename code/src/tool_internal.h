#ifndef CHATBOT_CODE_SRC_TOOL_INTERNAL_H
#define CHATBOT_CODE_SRC_TOOL_INTERNAL_H

#include "chatbot/code/project_root.h"
#include "chatbot/code/tool.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace chatbot::code {

/// Una herramienta del registro. summarize y run reciben los argumentos ya validados contra
/// schema (y normalizados: "100" ya es 100).
struct Tool {
    std::string name;        ///< En inglés, para el modelo.
    std::string description; ///< En inglés, para el modelo.
    nlohmann::json schema;   ///< Subconjunto de JSON Schema que entiende validate_arguments.
    std::string label;       ///< En español, para la pantalla ("Leer").
    /// Lo que sigue a la etiqueta en el resumen ("cli/src/main.cpp (1–200)"); vacío: solo etiqueta.
    std::function<std::string(const nlohmann::json& arguments)> summarize;
    /// Las que cambian archivos la dejan vacía y ponen prepare.
    std::function<ToolResult(const nlohmann::json& arguments, ToolContext& context)> run;
    std::function<PrepareResult(const nlohmann::json& arguments, ToolContext& context)> prepare{};
    /// Lo que el esquema no dice: por qué no valen los argumentos, en inglés, o nullopt.
    std::function<std::optional<std::string>(const nlohmann::json& arguments)> validate{};
};

[[nodiscard]] std::shared_ptr<const Tool> make_read_tool();
[[nodiscard]] std::shared_ptr<const Tool> make_glob_tool();
[[nodiscard]] std::shared_ptr<const Tool> make_grep_tool();
[[nodiscard]] std::shared_ptr<const Tool> make_todo_write_tool();
[[nodiscard]] std::shared_ptr<const Tool> make_edit_tool();
[[nodiscard]] std::shared_ptr<const Tool> make_write_tool();
[[nodiscard]] std::shared_ptr<const Tool> make_exit_plan_tool();
[[nodiscard]] std::shared_ptr<const Tool> make_bash_tool();

/// La herramienta que presenta el plan: solo existe en modo Plan.
inline constexpr std::string_view kExitPlanTool = "exit_plan_mode";
/// La que corre comandos: solo en Linux (ToolRegistry::with_commands).
inline constexpr std::string_view kBashTool = "bash";

/// glob y grep con los programas en estas rutas absolutas (nullopt: sin git, se recorre la
/// carpeta; sin rg, solo la búsqueda propia). Las herramientas los llaman con find_program; las
/// pruebas, con lo que necesiten. arguments ya validados.
[[nodiscard]] ToolResult run_glob(const nlohmann::json& arguments, ToolContext& context,
                                  const std::optional<std::string>& git_path);
[[nodiscard]] ToolResult run_grep(const nlohmann::json& arguments, ToolContext& context,
                                  const std::optional<std::string>& rg_path,
                                  const std::optional<std::string>& git_path);

/// process::find_in_path (que ya salta las entradas vacías y relativas del PATH), y además
/// comprueba que la ruta sea absoluta. Nunca uno de la raíz del proyecto (canónica), aunque el PATH
/// lleve una de sus carpetas: lo pudo escribir un comando. En Windows, nullopt.
[[nodiscard]] std::optional<std::string> find_program(std::string_view name,
                                                      const std::filesystem::path& root);

/// Opciones para lanzar git y rg: timeout, cancel y el entorno sin ninguna CHAT_* (las keys), con
/// LC_ALL=C (la salida de git no depende del idioma), GIT_TERMINAL_PROMPT=0 y
/// GIT_OPTIONAL_LOCKS=0.
[[nodiscard]] process::ProcessOptions helper_options(std::chrono::milliseconds timeout,
                                                     const CancelToken& cancel);

/// El único lugar que lanza git: git_path (ruta absoluta) con args (el subcomando y lo suyo) en la
/// raíz, con helper_options y sin lo que un .git/config ajeno puede ejecutar al leer el índice o
/// el estado: `git --no-optional-locks -c core.fsmonitor= -c core.hooksPath=/dev/null -C <raíz>
/// <args>`.
[[nodiscard]] process::ProcessResult run_git(const ProcessLauncher& launch,
                                             const std::string& git_path, const ProjectRoot& root,
                                             const std::vector<std::string>& args,
                                             std::chrono::milliseconds timeout,
                                             const CancelToken& cancel);

/// Filtro de list_project_files: la ruta relativa a la carpeta base, con '/'.
using RelativeFilter = std::function<bool(std::string_view relative)>;
using ProjectFiles = std::variant<std::vector<WalkFile>, PathError>;

/// Los archivos normales bajo base (carpeta ya resuelta) que acepta keep, para glob y grep: los
/// de `git ls-files --cached --others --exclude-standard` (respeta .gitignore) o, si git no se
/// puede usar, recorriendo la carpeta sin .git, node_modules ni build*. Error solo si base no se
/// puede recorrer. git_path: ruta absoluta de git (nullopt: se recorre directamente). Si se
/// cancela, la lista puede quedar incompleta: quien llama lo revisa.
[[nodiscard]] ProjectFiles list_project_files(ToolContext& context,
                                              const std::filesystem::path& base,
                                              const RelativeFilter& keep,
                                              const std::optional<std::string>& git_path);

/// Una regla de .moss/ separada: "edit(tests/**)" es {"edit", "tests/**"}; "edit", {"edit"}.
struct RuleParts {
    std::string tool;
    std::optional<std::string> pattern;
};

/// nullopt si la regla no se entiende: otra herramienta, sin cerrar, patrón vacío o uno que nunca
/// coincidiría con una ruta del proyecto (absoluto, con "..", o que se pasa de los topes de
/// GlobPattern). "carpeta/" es "carpeta/**". El de bash, si parse_shell_rule no lo entiende.
[[nodiscard]] std::optional<RuleParts> parse_rule(std::string_view text);

/// La ruta en UTF-8 (en POSIX, los bytes tal cual), con separadores nativos o con '/'.
[[nodiscard]] std::string utf8_text(const std::filesystem::path& path);
[[nodiscard]] std::string generic_text(const std::filesystem::path& path);

/// "Cancelled by the user." (Error).
[[nodiscard]] ToolResult cancelled_result();

/// Texto del modelo para mostrar: como mucho max_bytes (sin partir un carácter), con "…" si se
/// corta.
[[nodiscard]] std::string shorten(std::string_view text, std::size_t max_bytes);

/// text sin ninguna de secrets. Antes de recortar: de una key a medias ya no se reconoce nada.
[[nodiscard]] std::string hide_secrets(std::string text, const std::vector<std::string>& secrets);

/// Lo último de todo resultado: sin keys (hide_secret con context.secrets), nunca vacío y con
/// cap_tool_output.
[[nodiscard]] ToolResult finished(ToolResult result, const ToolContext& context);

/// Error de ruta como resultado: el mensaje (inglés) tal cual y un display en español.
[[nodiscard]] ToolResult path_error_result(const PathError& error);

} // namespace chatbot::code

#endif // CHATBOT_CODE_SRC_TOOL_INTERNAL_H
