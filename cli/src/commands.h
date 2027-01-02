#ifndef CHATBOT_CLI_COMMANDS_H
#define CHATBOT_CLI_COMMANDS_H

#include "command_mode.h"
#include "command_parser.h"

#include <array>
#include <string_view>
#include <vector>

namespace chatbot::cli {

/// Nombres de los comandos: los usan el registro (kCommands) y parse_command.
inline constexpr std::string_view kSearchCommand = "/buscar";
inline constexpr std::string_view kCopyCommand = "/copiar";
inline constexpr std::string_view kSaveCommand = "/guardar";
inline constexpr std::string_view kExportCommand = "/exportar";
inline constexpr std::string_view kModelCommand = "/model";
inline constexpr std::string_view kClearCommand = "/clear";
inline constexpr std::string_view kHelpCommand = "/ayuda";
inline constexpr std::string_view kPermissionsCommand = "/permisos";
inline constexpr std::string_view kUndoCommand = "/deshacer";
inline constexpr std::string_view kContextCommand = "/contexto";
inline constexpr std::string_view kResumeCommand = "/reanudar";
inline constexpr std::string_view kCompactCommand = "/compact";
inline constexpr std::string_view kInitCommand = "/init";

/// Un comando de la caja, como lo muestra el menú de comandos.
struct CommandInfo {
    std::string_view name;        ///< "/buscar" (siempre en minúsculas).
    std::string_view arguments;   ///< "<consulta>", "[número de bloque]" o "".
    std::string_view description; ///< Corta, para unas 50 columnas.
    bool needs_argument;          ///< Sin argumento, el comando no sirve (/buscar).
    CommandMode mode;             ///< El modo (chat o código) en que existe.
};

/// Registro de los comandos, en el orden en que los muestra el menú. Es la
/// única lista: los argumentos coinciden con los avisos de uso
/// (kSearchUsage, kCopyUsage, kSaveUsage, kModelUsage), y las pruebas lo revisan.
/// Cada pantalla (y el RPC, que es el chat) solo usa los de su modo (command_in_mode).
inline constexpr std::array<CommandInfo, 13> kCommands = {{
    {kSearchCommand, "<consulta>", "Busca en la web y responde con fuentes citadas", true,
     CommandMode::Chat},
    {kCopyCommand, "[número de bloque]", "Copia un bloque de código; sin número, el último",
     false, CommandMode::Chat},
    {kSaveCommand, "[número de bloque [nombre]]", "Guarda un bloque de código en un archivo",
     false, CommandMode::Chat},
    {kExportCommand, "", "Exporta la conversación a Markdown", false, CommandMode::Chat},
    {kModelCommand, "[proveedor] [modelo]", "Cambia de modelo o de proveedor", false,
     CommandMode::Both},
    {kClearCommand, "", "Empieza una sesión nueva en esta carpeta", false, CommandMode::Code},
    {kResumeCommand, "[número | borrar <número>]", "Lista, abre o borra las sesiones de esta carpeta",
     false, CommandMode::Code},
    {kPermissionsCommand, "[quitar <número>]", "Muestra el modo y las reglas de permisos", false,
     CommandMode::Code},
    {kUndoCommand, "", "Deshace los cambios del último turno", false, CommandMode::Code},
    {kContextCommand, "", "Muestra cuánto contexto va y cuánto cabe", false, CommandMode::Code},
    {kCompactCommand, "[en qué fijarse]", "Resume lo viejo para liberar contexto", false,
     CommandMode::Code},
    {kInitCommand, "", "Explora el proyecto y escribe su AGENTS.md", false, CommandMode::Code},
    {kHelpCommand, "", "Muestra las teclas y los comandos", false, CommandMode::Code},
}};

/// El comando del registro con ese nombre exacto, o nullptr.
[[nodiscard]] const CommandInfo* find_command(std::string_view name);

/// Nombre del comando que produce un tipo de parse_command (vacío para
/// Normal). Con un tipo nuevo sin caso, el switch no compila (-Wswitch).
[[nodiscard]] std::string_view command_name(ParsedCommand::Type type);

/// Lo que hace falta saber para decir qué comandos se pueden usar ahora.
struct CommandContext {
    bool configured = false;      ///< Hay proveedor y modelo (hay runner).
    bool has_search_key = false;  ///< Hay key de búsqueda web.
    bool has_code_blocks = false; ///< La conversación tiene bloques de código.
    bool has_turns = false;       ///< Hay al menos un par pregunta/respuesta.
    bool busy = false;            ///< Hay una respuesta en curso.
    bool model_locked = false;    ///< CHAT_MODEL está definida (/model no sirve).
};

/// Si un comando se puede usar ahora y, si no, una nota corta del porqué.
struct CommandAvailability {
    bool available = true;
    std::string_view note; ///< Vacía si available.
};

/// Disponibilidad de cada comando de kCommands, en el mismo orden. Un
/// comando no disponible se puede elegir igual: al enviarlo aparece el
/// aviso o el error de uso de siempre.
[[nodiscard]] std::vector<CommandAvailability> command_availability(
    const CommandContext& context);

} // namespace chatbot::cli

#endif // CHATBOT_CLI_COMMANDS_H
