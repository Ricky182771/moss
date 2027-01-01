#ifndef CHATBOT_CODE_PERMISSIONS_H
#define CHATBOT_CODE_PERMISSIONS_H

#include "chatbot/code/project_root.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chatbot::code {

/// Modo de permisos de la sesión (guias/18-moss-code.md, sección 5.1).
enum class PermissionMode {
    Ask,         ///< Preguntar: cada edición espera aprobación.
    AcceptEdits, ///< Aceptar ediciones: edit y write, libres dentro de la raíz.
    Plan,        ///< Plan: el modelo investiga y propone; no puede cambiar nada.
    NoQuestions, ///< Sin preguntar: solo con --sin-preguntar.
};

/// Qué hacer con una llamada antes de ejecutarla.
enum class Permission {
    Allow, ///< Se ejecuta sin preguntar.
    Ask,   ///< Se pregunta.
    Deny,  ///< Se rechaza sin preguntar.
};

/// Lo que decide un permiso, ya calculado.
struct PermissionFacts {
    std::string_view tool;
    PermissionMode mode = PermissionMode::Ask;
    /// La ruta no se puede usar: inválida, fuera de la raíz, de Moss o, para edit y write, protegida.
    bool path_refused = false;
    bool denied = false;       ///< Una regla deny la cubre.
    bool allowed = false;      ///< Una regla allow en la que el usuario confía la cubre.
    bool rules_broken = false; ///< PermissionSettings::broken.
    bool interactive = true;   ///< Hay alguien a quien preguntarle.
};

/// El orden de decisión; gana el primero que aplique:
/// 1. ruta que no se puede usar: no; 2. regla deny: no; 3. modo Plan y cambia algo: no;
/// 4. read, glob, grep y todo_write: sí; 5. exit_plan_mode: pregunta;
/// 6. Aceptar ediciones o Sin preguntar, con edit o write: sí; 7. regla allow confiada: sí;
/// 8. lo demás: pregunta. Sin nadie a quien preguntarle, lo que pregunta se niega. Con las reglas
/// rotas, 6 y 7 no aplican: una regla deny que no se entiende no puede acabar permitiendo.
[[nodiscard]] Permission decide_permission(const PermissionFacts& facts);

enum class RuleSource {
    Project, ///< .moss/settings.json
    Local,   ///< .moss/settings.local.json
};

/// Una regla que se entendió.
struct PermissionRule {
    std::string text; ///< Como está en el archivo: "edit(tests/**)".
    bool deny = false;
    RuleSource source = RuleSource::Project;
    /// En una deny que nombra un enlace: a dónde lleva, relativo a la raíz. También se niega.
    std::string link_target{};
    bool operator==(const PermissionRule&) const = default;
};

/// Las reglas de .moss/ tal como se leyeron.
struct PermissionSettings {
    std::vector<PermissionRule> rules;
    std::vector<std::string> warnings; ///< En español; traen texto del archivo.
    /// Un archivo que no se puede leer o no es válido, o una regla deny que no se entiende: hasta
    /// que se arregle, nada se edita sin preguntar. Leer no pregunta nunca.
    bool broken = false;

    /// En lo que se confía: las allow de los dos archivos y luego las deny ("deny edit(x)"), cada
    /// grupo ordenado y sin repetir. Las deny cuentan porque quitar una permite más. Vacío si no
    /// hay ninguna allow.
    [[nodiscard]] std::vector<std::string> trust_rules() const;
};

/// Nombre del archivo de una regla, relativo a la raíz.
[[nodiscard]] std::string_view rule_file(RuleSource source);

/// Lee .moss/settings.json y .moss/settings.local.json con ProjectRoot::read_file (hasta 256 KiB).
/// Que falten no es un error. {"permissions": {"allow": [...], "deny": [...]}}, con reglas
/// herramienta o herramienta(patrón): read, edit (también write) y bash (se valida, pero no hace
/// nada hasta C4). El patrón es un glob relativo a la raíz; sin '/', el nombre a cualquier nivel.
[[nodiscard]] PermissionSettings load_permission_settings(const ProjectRoot& root);

/// Quita rule (de RuleSource::Local) de .moss/settings.local.json, conservando lo demás del
/// archivo. Error en español, o nullopt.
[[nodiscard]] std::optional<std::string> remove_local_rule(const ProjectRoot& root,
                                                           const PermissionRule& rule);

/// true si el usuario ya aceptó justo estas reglas (trust_rules) para root. trust_file es
/// <datos de Moss>/code/trust.json, en UTF-8; lo calcula quien llama.
[[nodiscard]] bool is_trusted(const std::string& trust_file, const ProjectRoot& root,
                              const std::vector<std::string>& rules);

/// Guarda que el usuario las aceptó (0600, atómico), en lugar de las que hubiera para root. Un
/// archivo que no se entiende no se reescribe. Error en español, o nullopt.
[[nodiscard]] std::optional<std::string> save_trust(const std::string& trust_file,
                                                    const ProjectRoot& root,
                                                    const std::vector<std::string>& rules);

/// Lo que se decidió de una llamada. Si es Deny, message (en inglés, para el modelo) y display (en
/// español, para la pantalla) dicen por qué.
struct PermissionDecision {
    Permission permission = Permission::Ask;
    std::string message{};
    std::string display{};
};

/// Decide el permiso de cada llamada con las reglas de la sesión. Inmutable y barata de copiar; la
/// decisión se toma sobre la ruta ya resuelta por ProjectRoot; las deny miran además la pedida, por
/// si nombran un enlace.
class PermissionEngine {
public:
    /// Sin reglas.
    PermissionEngine();
    /// trusted: el usuario confía en las reglas allow de settings. Las deny valen siempre.
    explicit PermissionEngine(PermissionSettings settings, bool trusted);
    /// Para probar el ciclo con herramientas falsas: rule decide en lugar de todo lo demás.
    using Rule = std::function<Permission(std::string_view name, std::string_view arguments)>;
    explicit PermissionEngine(Rule rule);

    /// name y arguments tal como los mandó el modelo. prepared: la ruta que se va a escribir, si el
    /// cambio ya se preparó; si no, la que resuelve root de arguments.
    [[nodiscard]] PermissionDecision decide(const ProjectRoot& root, PermissionMode mode,
                                            bool interactive, std::string_view name,
                                            std::string_view arguments,
                                            const std::filesystem::path* prepared = nullptr) const;

    /// true si una regla deny prohíbe leer path (ya resuelta): también la aplica grep.
    [[nodiscard]] bool read_denied(const ProjectRoot& root,
                                   const std::filesystem::path& path) const;

    [[nodiscard]] const PermissionSettings& settings() const { return settings_; }
    [[nodiscard]] bool trusted() const { return trusted_; }

private:
    struct Compiled;

    PermissionSettings settings_;
    bool trusted_ = false;
    Rule rule_;
    std::shared_ptr<const Compiled> compiled_;
};

} // namespace chatbot::code

#endif // CHATBOT_CODE_PERMISSIONS_H
