#include "chatbot/code/permissions.h"

#include "glob_match.h"
#include "shell_command.h"
#include "tool_internal.h"

#include <algorithm>
#include <array>
#include <utility>
#include <variant>

namespace chatbot::code {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr std::array<std::string_view, 4> kReadOnlyTools{"read", "glob", "grep", "todo_write"};

bool is_read_only(std::string_view tool) {
    return std::find(kReadOnlyTools.begin(), kReadOnlyTools.end(), tool) != kReadOnlyTools.end();
}

bool is_edit(std::string_view tool) {
    return tool == "edit" || tool == "write";
}

PermissionDecision denied(std::string message, std::string display) {
    return PermissionDecision{Permission::Deny, std::move(message), std::move(display)};
}

PermissionDecision rule_denial(const PermissionRule& rule) {
    return denied("A permission rule of this project denies it: " + rule.text + " (" +
                      std::string{rule_file(rule.source)} + "). Do not try another way.",
                  "La regla " + rule.text + " no lo permite");
}

} // namespace

Permission decide_permission(const PermissionFacts& facts) {
    const bool plan_exit = facts.tool == kExitPlanTool;
    if (facts.path_refused || facts.denied) {
        return Permission::Deny;
    }
    if (is_read_only(facts.tool)) {
        return Permission::Allow;
    }
    if (facts.mode == PermissionMode::Plan && !plan_exit) {
        return Permission::Deny;
    }
    const bool command = facts.tool == kBashTool;
    if (!plan_exit && !facts.rules_broken && !(command && facts.always_asks)) {
        const bool free_edits =
            facts.mode == PermissionMode::AcceptEdits || facts.mode == PermissionMode::NoQuestions;
        const bool free_command = command && facts.mode == PermissionMode::NoQuestions &&
                                  (facts.isolated || facts.understood);
        if (facts.allowed || (free_edits && is_edit(facts.tool)) || free_command) {
            return Permission::Allow;
        }
    }
    return facts.interactive ? Permission::Ask : Permission::Deny;
}

struct PermissionEngine::Compiled {
    struct Rule {
        PermissionRule rule;
        std::string tool;
        std::optional<GlobPattern> pattern; ///< nullopt: todo.
        ShellRule command{};                ///< La de bash, en lugar de pattern.
        bool accepted = false;              ///< De with_rules: vale sin confiar en las demás.
    };
    std::vector<Rule> rules;

    /// La regla que cubre tool (read o edit) sobre relative (con '/'), o nullptr. Una deny
    /// también cubre lo que hay dentro de una carpeta que coincide, y no distingue mayúsculas.
    [[nodiscard]] const PermissionRule* find(bool deny, std::string_view tool,
                                             std::string_view relative) const {
        for (const Rule& candidate : rules) {
            if (candidate.rule.deny != deny || candidate.tool != tool) {
                continue;
            }
            if (!candidate.pattern || candidate.pattern->matches(relative)) {
                return &candidate.rule;
            }
            if (!deny) {
                continue;
            }
            const std::string& target = candidate.rule.link_target;
            if (!target.empty() &&
                (relative == target || relative.starts_with(target + "/"))) {
                return &candidate.rule;
            }
            if (relative.size() > GlobPattern::kMaxTextBytes) {
                return &candidate.rule; // No se puede comparar: se niega.
            }
            for (std::size_t slash = relative.find('/'); slash != std::string_view::npos;
                 slash = relative.find('/', slash + 1)) {
                if (candidate.pattern->matches(relative.substr(0, slash))) {
                    return &candidate.rule;
                }
            }
        }
        return nullptr;
    }

    /// La regla deny que toca el comando, o nullptr.
    [[nodiscard]] const PermissionRule*
    denies_command(std::string_view text, const std::optional<ShellCommand>& parsed) const {
        for (const Rule& candidate : rules) {
            if (candidate.rule.deny && candidate.tool == kBashTool &&
                rule_denies(candidate.command, text, parsed)) {
                return &candidate.rule;
            }
        }
        return nullptr;
    }

    /// true si una allow cubre part. trusted: también cuentan las de los archivos. moved: después
    /// de un cd, "make" o "bash build.sh" son otros archivos que los que se aceptaron: solo cubre
    /// una regla de prefijo, y git (que ejecuta lo que diga la configuración del repositorio que
    /// encuentre ahí) solo bash sola.
    [[nodiscard]] bool allows_part(const ShellPart& part, bool trusted, bool moved) const {
        return std::any_of(rules.begin(), rules.end(), [&](const Rule& candidate) {
            return !candidate.rule.deny && candidate.tool == kBashTool &&
                   (trusted || candidate.accepted) && rule_allows(candidate.command, part) &&
                   (!moved || candidate.command.words.empty() ||
                    (candidate.command.prefix && candidate.command.words.front() != "git"));
        });
    }
};

namespace {

/// "cd carpeta" al principio del comando, a una carpeta de la raíz: no cambia nada. Más adelante ya
/// no se sabe desde dónde parte.
bool enters_project_folder(const ShellPart& part, const ProjectRoot& root) {
    const std::vector<ShellWord>& words = part.words();
    return words.size() == 2 && !part.redirects && words[0].text == "cd" && !words[1].expands &&
           !words[1].text.starts_with('-') && !words[1].text.empty() &&
           std::holds_alternative<fs::path>(root.resolve(words[1].text));
}

bool changes_folder(const ShellPart& part) {
    return part.words().front().text == "cd";
}

/// "./x.sh" es otro archivo después de un cd.
bool depends_on_folder(const ShellPart& part) {
    const std::string& program = part.words().front().text;
    return !program.starts_with('/') && program.find('/') != std::string::npos;
}

constexpr std::size_t kMaxOffers = 3;
/// La pregunta enseña las reglas completas.
constexpr std::size_t kMaxOfferBytes = 120;

} // namespace

PermissionEngine::PermissionEngine() : PermissionEngine(PermissionSettings{}, false) {}

PermissionEngine::PermissionEngine(PermissionSettings settings, bool trusted)
    : PermissionEngine(std::move(settings), trusted, {}) {}

PermissionEngine::PermissionEngine(PermissionSettings settings, bool trusted,
                                   std::vector<std::string> accepted)
    : settings_(std::move(settings)), accepted_(std::move(accepted)), trusted_(trusted) {
    Compiled compiled;
    for (const PermissionRule& rule : settings_.rules) {
        const std::optional<RuleParts> parts = parse_rule(rule.text);
        if (!parts) {
            settings_.broken = settings_.broken || rule.deny; // load_permission_settings no las da.
            continue;
        }
        Compiled::Rule entry{rule, parts->tool, std::nullopt};
        entry.accepted =
            !rule.deny &&
            std::find(accepted_.begin(), accepted_.end(), rule.text) != accepted_.end();
        if (parts->tool == kBashTool) {
            // parse_rule ya comprobó que se entiende.
            entry.command = parts->pattern ? parse_shell_rule(*parts->pattern).value_or(ShellRule{})
                                           : ShellRule{};
        } else if (parts->pattern) {
            entry.pattern.emplace(*parts->pattern, rule.deny || current_os() == Os::Windows);
        }
        compiled.rules.push_back(std::move(entry));
    }
    compiled_ = std::make_shared<const Compiled>(std::move(compiled));
}

PermissionEngine::PermissionEngine(Rule rule) : PermissionEngine() {
    rule_ = std::move(rule);
}

PermissionEngine PermissionEngine::with_rules(const std::vector<std::string>& rules,
                                              RuleSource source) const {
    PermissionSettings settings = settings_;
    std::vector<std::string> accepted = accepted_;
    for (const std::string& rule : rules) {
        settings.rules.push_back(PermissionRule{rule, false, source});
        accepted.push_back(rule);
    }
    return PermissionEngine{std::move(settings), trusted_, std::move(accepted)};
}

PermissionDecision PermissionEngine::decide_command(const ProjectRoot& root, PermissionFacts facts,
                                                    std::string_view arguments) const {
    std::string text;
    const json parsed_arguments = json::parse(arguments, nullptr, false);
    if (const auto field = parsed_arguments.is_object() ? parsed_arguments.find("command")
                                                        : parsed_arguments.end();
        parsed_arguments.is_object() && field != parsed_arguments.end() && field->is_string()) {
        text = field->get<std::string>();
    }
    const std::optional<ShellCommand> command = parse_shell_command(text);
    if (const PermissionRule* deny = compiled_->denies_command(text, command)) {
        return rule_denial(*deny);
    }
    const std::optional<std::string_view> always = always_ask_reason(text, command);
    facts.always_asks = always.has_value();
    facts.understood = command.has_value();
    std::vector<const ShellPart*> missing; // Las partes que no cubre ninguna regla.
    if (command) {
        bool moved = false; // Ya pasó un cd, a donde sea.
        for (const ShellPart& part : *command) {
            const bool elsewhere = moved || git_elsewhere(part);
            if (!(&part == &command->front() && enters_project_folder(part, root)) &&
                ((moved && depends_on_folder(part)) ||
                 !compiled_->allows_part(part, trusted_, elsewhere))) {
                missing.push_back(&part);
            }
            moved = moved || changes_folder(part);
        }
        facts.allowed = missing.empty();
    }
    PermissionDecision decision{decide_permission(facts)};
    decision.by_rule = decision.permission == Permission::Allow && facts.allowed;
    if (always) {
        decision.warning = "Siempre pregunta: " + std::string{*always} + ".";
    } else if (!command) {
        decision.warning = "Moss no puede analizar este comando; léelo completo.";
    }
    if (decision.permission == Permission::Ask && !always && command && !settings_.broken) {
        const bool enters = enters_project_folder(command->front(), root);
        for (const ShellPart* part : missing) {
            const std::optional<std::string> pattern = suggested_pattern(*part);
            const std::string rule = "bash(" + pattern.value_or("") + ")";
            // Lo que se ofrece tiene que cubrir de verdad esta parte la próxima vez.
            const std::optional<ShellRule> parsed =
                pattern ? parse_shell_rule(*pattern) : std::nullopt;
            if (!parsed || !rule_allows(*parsed, *part) || rule.size() > kMaxOfferBytes ||
                changes_folder(*part) || git_elsewhere(*part) ||
                (enters && (depends_on_folder(*part) || !parsed->prefix))) {
                decision.offers.clear();
                return decision;
            }
            if (std::find(decision.offers.begin(), decision.offers.end(), rule) ==
                decision.offers.end()) {
                decision.offers.push_back(rule);
            }
        }
        if (decision.offers.size() > kMaxOffers) {
            decision.offers.clear();
        }
    }
    if (decision.permission != Permission::Deny || facts.mode == PermissionMode::Plan) {
        return decision;
    }
    // No hay a quién preguntarle.
    if (always) {
        decision.message =
            "This command is on the list that always needs the user's approval (it deletes, "
            "publishes, changes git history or the system, or runs downloaded code), and nobody "
            "can give it in non-interactive mode. Do not try another way: leave it to the user.";
        decision.display = decision.warning;
    } else if (!command && facts.mode == PermissionMode::NoQuestions && !settings_.broken) {
        decision.message =
            "Moss could not analyze this command, and without isolation it only runs commands it "
            "understands. Use plain commands joined with && || ; or |, without $, backticks, "
            "subshells, heredocs, loops or `bash -c`.";
        decision.display = "No se pudo analizar y no hay aislamiento";
    }
    return decision;
}

bool PermissionEngine::read_denied(const ProjectRoot& root, const fs::path& path) const {
    return compiled_->find(true, "read", generic_text(path.lexically_relative(root.path()))) !=
           nullptr;
}

bool PermissionEngine::accepts(const PermissionRule& rule) const {
    return trusted_ ||
           std::find(accepted_.begin(), accepted_.end(), rule.text) != accepted_.end();
}

std::vector<std::string> PermissionEngine::denied_reads() const {
    std::vector<std::string> patterns;
    for (const PermissionRule& rule : settings_.rules) {
        const std::optional<RuleParts> parts = parse_rule(rule.text);
        if (rule.deny && parts && parts->tool == "read" && parts->pattern) {
            patterns.push_back(*parts->pattern);
            if (!rule.link_target.empty()) {
                patterns.push_back(rule.link_target + "/**");
            }
        }
    }
    return patterns;
}

PermissionDecision PermissionEngine::decide(const ProjectRoot& root, PermissionMode mode,
                                            bool interactive, std::string_view name,
                                            std::string_view arguments, const fs::path* prepared,
                                            bool isolated) const {
    if (rule_) {
        Permission permission = rule_(name, arguments);
        if (permission == Permission::Ask && mode == PermissionMode::AcceptEdits) {
            permission = Permission::Allow; // Las herramientas falsas cuentan como ediciones.
        }
        return permission == Permission::Ask && !interactive
                   ? PermissionDecision{Permission::Deny, "Nobody can approve it.", "Sin aprobar"}
                   : PermissionDecision{permission, "Denied.", "Denegada"};
    }
    PermissionFacts facts{.tool = name,
                          .mode = mode,
                          .rules_broken = settings_.broken,
                          .interactive = interactive};
    const bool edits = is_edit(name);
    std::optional<fs::path> path;
    std::string requested; // La pedida, sin resolver enlaces, relativa a la raíz.
    if (prepared != nullptr) {
        path = *prepared;
    } else if (edits || (is_read_only(name) && name != "todo_write")) {
        // Sin una ruta de texto no hay nada que resolver: la herramienta dirá qué falta.
        const json parsed = json::parse(arguments, nullptr, false);
        if (const auto field = parsed.is_object() ? parsed.find("path") : parsed.end();
            parsed.is_object() && field != parsed.end() && field->is_string()) {
            const auto& text = field->get_ref<const std::string&>();
            const ResolvedPath resolved = root.resolve(text);
            if (const auto* error = std::get_if<PathError>(&resolved)) {
                const ToolResult result = path_error_result(*error);
                return denied(result.text, result.display);
            }
            path = std::get<fs::path>(resolved);
            requested = generic_text((root.path() / fs::path{std::u8string{text.begin(), text.end()}})
                                         .lexically_normal()
                                         .lexically_relative(root.path()));
        }
    }
    if (path) {
        if (const std::optional<PathError> error =
                edits ? root.check_writable(*path) : std::nullopt) {
            const ToolResult result = path_error_result(*error);
            return denied(result.text, result.display);
        }
        const std::string relative = generic_text(path->lexically_relative(root.path()));
        const std::string_view group = edits ? "edit" : "read";
        // glob solo da nombres: una regla deny de read no lo toca.
        const PermissionRule* deny = nullptr;
        if (name != "glob") {
            deny = compiled_->find(true, group, relative);
            if (deny == nullptr && !requested.empty()) {
                deny = compiled_->find(true, group, requested);
            }
        }
        if (deny != nullptr) {
            return rule_denial(*deny);
        }
        facts.allowed = trusted_ && compiled_->find(false, group, relative) != nullptr;
    }
    facts.isolated = isolated;
    PermissionDecision decision = name == kBashTool
                                      ? decide_command(root, facts, arguments)
                                      : PermissionDecision{decide_permission(facts)};
    if (decision.permission != Permission::Deny || !decision.message.empty()) {
        return decision;
    }
    if (mode == PermissionMode::Plan && name != kExitPlanTool) {
        return denied("Plan mode is on: nothing can be changed. Research and propose a plan.",
                      "En modo Plan no se cambia nada");
    }
    if (settings_.broken) {
        return denied("The permission rules in .moss/ have an error, so nothing can be changed "
                      "without the user's approval, and nobody can give it in non-interactive "
                      "mode. Tell the user to fix them.",
                      "Las reglas de .moss/ tienen un error: nada se cambia sin aprobación");
    }
    return denied("It needs the user's approval and nobody can approve it in non-interactive mode. "
                  "Describe it instead.",
                  "Necesita aprobación (--modo aceptar o --sin-preguntar)");
}

} // namespace chatbot::code
