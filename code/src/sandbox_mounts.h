#ifndef CHATBOT_CODE_SRC_SANDBOX_MOUNTS_H
#define CHATBOT_CODE_SRC_SANDBOX_MOUNTS_H

#include "chatbot/cancel_token.h"
#include "chatbot/code/project_root.h"
#include "chatbot/code/sandbox.h"
#include "chatbot/code/tool.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace chatbot::code {

/// Lo que ve un comando aislado, con rutas canónicas que existen. Lo que no está aquí queda en solo
/// lectura; /tmp, /var/tmp, /run, /dev, los procesos y la memoria compartida son otros.
struct SandboxMounts {
    struct Hidden {
        std::filesystem::path path;
        bool directory = false;
        bool operator==(const Hidden&) const = default;
    };
    std::filesystem::path root;
    std::vector<Hidden> hidden;                   ///< No se puede leer ni cambiar.
    std::vector<std::filesystem::path> writable;  ///< Además de la raíz.
    /// Montaje aparte: se escribe, no se mueve. Ordenadas: la de afuera, antes.
    std::vector<std::filesystem::path> own;
    std::vector<std::filesystem::path> read_only; ///< Dentro de la raíz.
    std::vector<std::filesystem::path> empty;     ///< Carpetas que faltan: se escribe en el aire.
    bool network = true;
};

/// Lo que se sabe del proyecto para aislar. Las referencias viven durante la llamada.
struct SandboxProject {
    const ProjectRoot& root;
    const SandboxSettings& settings;
    const std::string& home;               ///< La carpeta personal; vacía si no se sabe.
    const std::vector<std::string>& denied; ///< Patrones de las deny de read, como en la regla.
    /// El usuario aprobó el comando, o lo permite su regla y solo es git: puede escribir en .git,
    /// salvo hooks y config. Un "cmake --build" con regla no: su script dejaría ahí algo que git
    /// ejecuta después (rebase-merge/git-rebase-todo).
    bool git_writable = false;
};

/// Mira el disco ahora: lo que se tapa es lo que existe en este momento. Lanza si no se pudo revisar:
/// entonces el comando no debe correr.
[[nodiscard]] SandboxMounts find_mounts(const SandboxProject& project);

/// Los argumentos de bwrap para correr command (un programa y sus argumentos) con mounts. Pura.
[[nodiscard]] std::vector<std::string> bwrap_arguments(const std::string& bwrap,
                                                       const SandboxMounts& mounts,
                                                       const std::vector<std::string>& command);

/// Variables que un comando aislado no recibe, para CommandOptions::env_remove_prefixes: las que
/// llevan a sockets y agentes de la sesión del usuario.
[[nodiscard]] std::vector<std::string> sandbox_removed_variables();
/// Y las que por su nombre llevan una credencial, para env_remove_containing.
[[nodiscard]] std::vector<std::string> sandbox_secret_names();

/// Busca bwrap en el PATH y corre true aislado, sin nada del proyecto. Hasta 5 s.
[[nodiscard]] Isolation check_isolation(const SandboxProject& project,
                                        const ProcessLauncher& launch, const CancelToken& cancel);

} // namespace chatbot::code

#endif // CHATBOT_CODE_SRC_SANDBOX_MOUNTS_H
