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
    // Solo bash:
    bool always_asks = false; ///< Está en la lista que siempre pregunta (D15).
    bool isolated = false;    ///< Correría aislado (sandbox.h) si nadie lo aprueba.
    bool understood = false;  ///< Moss entendió el comando completo.
};

/// El orden de decisión; gana el primero que aplique:
/// 1. ruta que no se puede usar: no; 2. regla deny: no; 3. modo Plan y cambia algo: no;
/// 4. read, glob, grep y todo_write: sí; 5. exit_plan_mode, y bash en la lista que siempre
/// pregunta: pregunta; 6. Aceptar ediciones o Sin preguntar, con edit o write: sí; 7. regla allow
/// confiada: sí; 8. bash en Sin preguntar, si va aislado o se entendió completo: sí; 9. lo demás:
/// pregunta. Sin nadie a quien preguntarle, lo que pregunta se niega. Con las reglas rotas, 6, 7 y
/// 8 no aplican: una regla deny que no se entiende no puede acabar permitiendo.
[[nodiscard]] Permission decide_permission(const PermissionFacts& facts);

enum class RuleSource {
    Project, ///< .moss/settings.json
    Local,   ///< .moss/settings.local.json
    Session, ///< Solo esta sesión: no se pudo guardar.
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
/// herramienta o herramienta(patrón): read, edit (también write) y bash. El patrón es un glob
/// relativo a la raíz; sin '/', el nombre a cualquier nivel. El de bash es un comando,
/// "git status", o sus primeras palabras, "git status:*".
[[nodiscard]] PermissionSettings load_permission_settings(const ProjectRoot& root);

/// Quita rule (de RuleSource::Local) de .moss/settings.local.json, conservando lo demás del
/// archivo. Error en español, o nullopt.
[[nodiscard]] std::optional<std::string> remove_local_rule(const ProjectRoot& root,
                                                           const PermissionRule& rule);

/// Agrega rules ("bash(npm test:*)") a las allow de .moss/settings.local.json, que crea si no
/// existe: entonces lo anota en .git/info/exclude, si puede. Error en español, o nullopt.
[[nodiscard]] std::optional<std::string>
add_local_rules(const ProjectRoot& root, const std::vector<std::string>& rules);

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
    // Solo bash:
    bool by_rule = false; ///< Allow por una regla allow, no por el modo.
    /// Ask: por qué pregunta siempre, o que no se entendió. En español; vacía si no hay nada que
    /// decir.
    std::string warning{};
    /// Ask: las reglas ("bash(npm test:*)") que lo permitirían la próxima vez; vacía si no se
    /// puede ofrecer.
    std::vector<std::string> offers{};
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
    /// cambio ya se preparó; si no, la que resuelve root de arguments. isolated: un comando que
    /// nadie aprueba correría aislado.
    [[nodiscard]] PermissionDecision decide(const ProjectRoot& root, PermissionMode mode,
                                            bool interactive, std::string_view name,
                                            std::string_view arguments,
                                            const std::filesystem::path* prepared = nullptr,
                                            bool isolated = false) const;

    /// Otra igual que además permite rules, que el usuario acaba de aceptar: valen aunque las allow
    /// de los archivos no estén aceptadas.
    [[nodiscard]] PermissionEngine with_rules(const std::vector<std::string>& rules,
                                              RuleSource source) const;

    /// true si una regla deny prohíbe leer path (ya resuelta): también la aplica grep.
    [[nodiscard]] bool read_denied(const ProjectRoot& root,
                                   const std::filesystem::path& path) const;

    /// Lo que va entre paréntesis en las deny de read, y a dónde llevan las que nombran un enlace:
    /// el aislamiento tapa las que no traen comodines.
    [[nodiscard]] std::vector<std::string> denied_reads() const;

    [[nodiscard]] const PermissionSettings& settings() const { return settings_; }
    [[nodiscard]] bool trusted() const { return trusted_; }
    /// true si la regla allow rule vale: todas están aceptadas, o esta lo fue en la sesión.
    [[nodiscard]] bool accepts(const PermissionRule& rule) const;

private:
    struct Compiled;

    PermissionEngine(PermissionSettings settings, bool trusted, std::vector<std::string> accepted);
    [[nodiscard]] PermissionDecision decide_command(const ProjectRoot& root, PermissionFacts facts,
                                                    std::string_view arguments) const;

    PermissionSettings settings_;
    std::vector<std::string> accepted_; ///< Las de with_rules.
    bool trusted_ = false;
    Rule rule_;
    std::shared_ptr<const Compiled> compiled_;
};

} // namespace chatbot::code

#endif // CHATBOT_CODE_PERMISSIONS_H
