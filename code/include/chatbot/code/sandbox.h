#ifndef CHATBOT_CODE_SANDBOX_H
#define CHATBOT_CODE_SANDBOX_H

#include <string>
#include <vector>

namespace chatbot::code {

/// Qué comandos corren aislados con bubblewrap (guias/18-moss-code.md, sección 4.2).
enum class SandboxMode {
    Auto,   ///< Los que corren sin que nadie los apruebe: Sin preguntar o una regla allow.
    Always, ///< También los que aprueba el usuario. Sin aislamiento no corre ninguno.
    Off,    ///< Ninguno.
};

/// config.json → "code"."sandbox". Nada de .moss/ lo puede cambiar: un repo ajeno no decide si se
/// aísla.
struct SandboxSettings {
    SandboxMode mode = SandboxMode::Auto;
    bool network = true;
    /// Carpetas de fuera del proyecto en las que se puede escribir; "~/" es la personal.
    std::vector<std::string> writable{"~/.cache/ccache"};
    std::vector<std::string> hidden{}; ///< Lo que se tapa además de lo de siempre.
};

/// Lo que dio load_sandbox_settings.
struct LoadedSandbox {
    SandboxSettings settings;
    std::vector<std::string> warnings; ///< En español, para mostrar al arrancar.
};

/// Lee "code"."sandbox" de config.json. Ausente: los valores por defecto. Un mode que no se entiende
/// es "auto", nunca "off"; lo demás que no se entiende usa su valor por defecto; siempre con aviso.
/// Una carpeta de writable que es o contiene la raíz del sistema, home, algo que se tapa o una
/// carpeta del PATH se ignora.
/// No lanza excepciones.
[[nodiscard]] LoadedSandbox load_sandbox_settings(const std::string& config_path,
                                                  const std::string& home);

/// Si los comandos se pueden aislar en esta sesión.
struct Isolation {
    enum class State {
        Checking,  ///< Todavía se está probando bwrap.
        Works,
        Missing,   ///< No está instalado.
        Broken,    ///< Está, pero no arranca: detail dice qué respondió.
        Disabled,  ///< SandboxMode::Off.
    };
    State state = State::Checking;
    std::string detail{};
    /// El kernel no puede separar los sockets abstractos (X11) y hay alguno: sin red.
    bool network_cut = false;

    [[nodiscard]] bool works() const { return state == State::Works; }
};

} // namespace chatbot::code

#endif // CHATBOT_CODE_SANDBOX_H
