#include "chatbot/code/permissions.h"

#include "glob_match.h"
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
    if (!plan_exit && !facts.rules_broken) {
        const bool free_edits =
            facts.mode == PermissionMode::AcceptEdits || facts.mode == PermissionMode::NoQuestions;
        if (facts.allowed || (free_edits && is_edit(facts.tool))) {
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
    };
    std::vector<Rule> rules;

    /// La regla que cubre tool (read, edit o bash) sobre relative (con '/'), o nullptr. Una deny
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
};

PermissionEngine::PermissionEngine() : PermissionEngine(PermissionSettings{}, false) {}

PermissionEngine::PermissionEngine(PermissionSettings settings, bool trusted)
    : settings_(std::move(settings)), trusted_(trusted) {
    Compiled compiled;
    for (const PermissionRule& rule : settings_.rules) {
        const std::optional<RuleParts> parts = parse_rule(rule.text);
        if (!parts) {
            settings_.broken = settings_.broken || rule.deny; // load_permission_settings no las da.
            continue;
        }
        Compiled::Rule entry{rule, parts->tool, std::nullopt};
        if (parts->pattern) {
            entry.pattern.emplace(*parts->pattern, rule.deny || current_os() == Os::Windows);
        }
        compiled.rules.push_back(std::move(entry));
    }
    compiled_ = std::make_shared<const Compiled>(std::move(compiled));
}

PermissionEngine::PermissionEngine(Rule rule) : PermissionEngine() {
    rule_ = std::move(rule);
}

bool PermissionEngine::read_denied(const ProjectRoot& root, const fs::path& path) const {
    return compiled_->find(true, "read", generic_text(path.lexically_relative(root.path()))) !=
           nullptr;
}

PermissionDecision PermissionEngine::decide(const ProjectRoot& root, PermissionMode mode,
                                            bool interactive, std::string_view name,
                                            std::string_view arguments,
                                            const fs::path* prepared) const {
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
            return denied("A permission rule of this project denies it: " + deny->text + " (" +
                              std::string{rule_file(deny->source)} + "). Do not try another way.",
                          "La regla " + deny->text + " no lo permite");
        }
        facts.allowed = trusted_ && compiled_->find(false, group, relative) != nullptr;
    }
    PermissionDecision decision{decide_permission(facts)};
    if (decision.permission != Permission::Deny) {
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
                  "Describe the change instead.",
                  "Necesita aprobación (--modo aceptar o --sin-preguntar)");
}

} // namespace chatbot::code
