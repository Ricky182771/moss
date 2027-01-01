// Las reglas de .moss/ y la confianza en ellas: leer, quitar y recordar.

#include "chatbot/code/permissions.h"
#include "chatbot/platform.h"

#include "glob_match.h"
#include "shell_command.h"
#include "tool_internal.h"

#include <algorithm>
#include <array>
#include <exception>
#include <fstream>
#include <set>
#include <system_error>
#include <utility>
#include <variant>

namespace chatbot::code {

namespace fs = std::filesystem;
using ordered_json = nlohmann::ordered_json;

namespace {

constexpr std::size_t kMaxSettingsBytes = 256 * 1024;
constexpr std::size_t kMaxShownRuleBytes = 200;
constexpr int kTrustVersion = 1;

std::string in_quotes(std::string_view text) {
    return "\"" + shorten(text, kMaxShownRuleBytes) + "\"";
}

/// El archivo de source: su contenido, nullopt si no existe, o por qué no se puede leer.
std::variant<std::optional<std::string>, PathError> read_settings(const ProjectRoot& root,
                                                                  RuleSource source) {
    const fs::path path = root.path() / fs::path{std::string{rule_file(source)}};
    // Antes que nada: en Windows, mirar dentro de un .moss que apunta a un servidor ya conecta.
    const ResolvedPath resolved = root.resolve(rule_file(source));
    if (const auto* problem = std::get_if<PathError>(&resolved)) {
        return *problem;
    }
    std::error_code error;
    if (fs::symlink_status(std::get<fs::path>(resolved), error).type() ==
        fs::file_type::not_found) {
        return std::optional<std::string>{};
    }
    // Por un enlace, las reglas serían un archivo común del proyecto, que el modelo sí puede editar.
    if (std::get<fs::path>(resolved) != path) {
        return PathError{PathErrorKind::Protected, "Settings behind a link are not read."};
    }
    ReadResult read = root.read_file(path, kMaxSettingsBytes);
    if (const auto* problem = std::get_if<PathError>(&read)) {
        return *problem;
    }
    FileContent& content = std::get<FileContent>(read);
    if (content.truncated) {
        return PathError{PathErrorKind::ReadFailed, "Settings file is too large."};
    }
    return std::optional<std::string>{std::move(content.bytes)};
}

/// El JSON de un archivo de reglas; null si no se entiende o repite una llave (nlohmann se
/// quedaría con la última y las reglas de la primera se perderían en silencio).
ordered_json parse_settings(const std::string& text) {
    std::vector<std::set<std::string>> keys;
    bool repeated = false;
    const ordered_json parsed = ordered_json::parse(
        text,
        [&](int, ordered_json::parse_event_t event, ordered_json& value) {
            if (event == ordered_json::parse_event_t::object_start) {
                keys.emplace_back();
            } else if (event == ordered_json::parse_event_t::object_end) {
                keys.pop_back();
            } else if (event == ordered_json::parse_event_t::key) {
                repeated = !keys.back().insert(value.get<std::string>()).second || repeated;
            }
            return true;
        },
        false);
    return parsed.is_object() && !repeated ? parsed : ordered_json(nullptr);
}

/// Un patrón de ruta sin comodines que nombra un enlace: la ruta real, relativa a la raíz; si no,
/// vacío. nullopt si el enlace no se puede seguir: no se sabe qué hay que negar.
std::optional<std::string> link_target(const ProjectRoot& root, std::string_view rule) {
    const std::optional<RuleParts> parts = parse_rule(rule);
    if (!parts || !parts->pattern || parts->tool == "bash") {
        return std::string{};
    }
    std::string path = *parts->pattern;
    if (path.ends_with("/**")) {
        path.resize(path.size() - 3);
    }
    if (path.find_first_of("*?[{\\") != std::string::npos) {
        return std::string{};
    }
    const ResolvedPath resolved = root.resolve(path);
    if (const auto* error = std::get_if<PathError>(&resolved)) {
        return error->kind == PathErrorKind::Unresolvable ? std::nullopt
                                                          : std::optional{std::string{}};
    }
    std::string target =
        generic_text(std::get<fs::path>(resolved).lexically_relative(root.path()));
    return target == path ? std::string{} : target;
}

void load_file(const ProjectRoot& root, RuleSource source, PermissionSettings& settings) {
    const std::string file{rule_file(source)};
    const auto warn = [&settings, &file](const std::string& text, bool breaks) {
        settings.warnings.push_back(file + ": " + text);
        settings.broken = settings.broken || breaks;
    };
    const auto content = read_settings(root, source);
    if (const auto* error = std::get_if<PathError>(&content)) {
        warn("no se pudo leer (" + path_error_result(*error).display + ").", true);
        return;
    }
    const std::optional<std::string>& text = std::get<std::optional<std::string>>(content);
    if (!text) {
        return;
    }
    const ordered_json parsed = parse_settings(*text);
    if (parsed.is_null()) {
        warn("no es JSON válido o repite una llave.", true);
        return;
    }
    for (const auto& [key, value] : parsed.items()) {
        if (key != "permissions") {
            // Una lista o un objeto puede traer las deny de quien escribió mal "permissions".
            warn("la llave " + in_quotes(key) + " no se conoce y se ignora.",
                 value.is_structured());
        }
    }
    const auto permissions = parsed.find("permissions");
    if (permissions == parsed.end()) {
        return;
    }
    if (!permissions->is_object()) {
        warn("\"permissions\" no es un objeto.", true);
        return;
    }
    for (const auto& [key, list] : permissions->items()) {
        const bool deny = key == "deny";
        if (!deny && key != "allow") {
            warn("la llave " + in_quotes(key) + " no se conoce (solo allow y deny).", true);
            continue;
        }
        if (!list.is_array()) {
            warn("\"" + key + "\" no es una lista.", true);
            continue;
        }
        for (const ordered_json& item : list) {
            const std::string rule = item.is_string() ? item.get<std::string>() : item.dump();
            if (!item.is_string() || !parse_rule(rule)) {
                warn("la regla " + key + " " + in_quotes(rule) + " no se entiende" +
                         (deny ? " y no niega nada." : " y se ignora."),
                     deny);
                continue;
            }
            const std::optional<std::string> target =
                deny ? link_target(root, rule) : std::string{};
            if (!target) {
                warn("la regla deny " + in_quotes(rule) +
                         " nombra un enlace que no se puede seguir.",
                     true);
            }
            settings.rules.push_back(PermissionRule{rule, deny, source, target.value_or("")});
        }
    }
}

/// Las reglas aceptadas por carpeta: {"version": 1, "projects": {"<raíz>": ["edit", ...]}}. Un
/// objeto vacío si no existe; null si no se entiende.
ordered_json read_trust(const std::string& trust_file) {
    const fs::path path{std::u8string{trust_file.begin(), trust_file.end()}};
    std::error_code error;
    if (!fs::exists(path, error) && !error) {
        return ordered_json{{"version", kTrustVersion}, {"projects", ordered_json::object()}};
    }
    std::ifstream file{path, std::ios::binary};
    ordered_json parsed = ordered_json::parse(file, nullptr, false);
    if (!parsed.is_object() || parsed.value("version", ordered_json{}) != kTrustVersion ||
        !parsed.contains("projects") || !parsed["projects"].is_object()) {
        return nullptr;
    }
    return parsed;
}

} // namespace

std::optional<RuleParts> parse_rule(std::string_view text) {
    constexpr std::array<std::string_view, 3> kTools{"read", "edit", "bash"};
    const std::size_t open = text.find('(');
    RuleParts parts{std::string{text.substr(0, open)}, std::nullopt};
    if (std::find(kTools.begin(), kTools.end(), parts.tool) == kTools.end()) {
        return std::nullopt;
    }
    if (open == std::string_view::npos) {
        return parts;
    }
    if (!text.ends_with(')')) {
        return std::nullopt;
    }
    std::string pattern{text.substr(open + 1, text.size() - open - 2)};
    if (pattern.find_first_not_of(' ') == std::string::npos) {
        return std::nullopt;
    }
    if (parts.tool == kBashTool) {
        if (!parse_shell_rule(pattern)) {
            return std::nullopt;
        }
    } else {
        if (current_os() == Os::Windows && pattern.find('\\') != std::string::npos) {
            return std::nullopt; // "secretos\clave.txt": en un glob la '\' es escape.
        }
        if (pattern.starts_with("./")) {
            pattern.erase(0, 2);
        }
        if (pattern.ends_with('/')) {
            pattern += "**"; // "secretos/": lo que hay dentro.
        }
        // Las rutas se comparan relativas a la raíz y con '/': estos nunca coincidirían.
        const bool absolute =
            pattern.starts_with('/') || pattern.starts_with('~') ||
            (pattern.size() > 1 && pattern[1] == ':');
        const std::string inside = "/" + pattern + "/";
        if (absolute || inside.find("/../") != std::string::npos ||
            inside.find("/./") != std::string::npos || inside.find("//") != std::string::npos ||
            !GlobPattern{pattern, false}.complete()) {
            return std::nullopt;
        }
    }
    parts.pattern = std::move(pattern);
    return parts;
}

std::string_view rule_file(RuleSource source) {
    switch (source) {
    case RuleSource::Project:
        return ".moss/settings.json";
    case RuleSource::Local:
        return ".moss/settings.local.json";
    case RuleSource::Session:
        break;
    }
    return "solo esta sesión";
}

std::vector<std::string> PermissionSettings::trust_rules() const {
    std::set<std::string> allow;
    std::set<std::string> deny;
    for (const PermissionRule& rule : rules) {
        (rule.deny ? deny : allow).insert(rule.text);
    }
    std::vector<std::string> all{allow.begin(), allow.end()};
    if (!all.empty()) {
        for (const std::string& text : deny) {
            all.push_back("deny " + text);
        }
    }
    return all;
}

PermissionSettings load_permission_settings(const ProjectRoot& root) {
    PermissionSettings settings;
    for (const RuleSource source : {RuleSource::Project, RuleSource::Local}) {
        try {
            load_file(root, source, settings);
        } catch (const std::exception&) {
            settings.warnings.push_back(std::string{rule_file(source)} + ": no se pudo leer.");
            settings.broken = true;
        }
    }
    if (settings.broken) {
        settings.warnings.push_back(
            "Hasta que se arregle, toda edición pregunta y las reglas allow no valen. Leer no "
            "pregunta: lo que una regla rota quería negar se puede leer.");
    }
    return settings;
}

std::optional<std::string> remove_local_rule(const ProjectRoot& root, const PermissionRule& rule) {
    const std::string file{rule_file(RuleSource::Local)};
    try {
        const auto content = read_settings(root, RuleSource::Local);
        const auto* text = std::get_if<std::optional<std::string>>(&content);
        if (text == nullptr || !*text) {
            return "No se pudo leer " + file + ".";
        }
        ordered_json parsed = parse_settings(**text);
        const std::string key = rule.deny ? "deny" : "allow";
        if (!parsed.is_object() || !parsed.contains("permissions") ||
            !parsed["permissions"].is_object() || !parsed["permissions"].contains(key) ||
            !parsed["permissions"][key].is_array()) {
            return file + " cambió: la regla ya no está.";
        }
        ordered_json& list = parsed["permissions"][key];
        const auto found = std::find(list.begin(), list.end(), ordered_json(rule.text));
        if (found == list.end()) {
            return file + " cambió: la regla ya no está.";
        }
        list.erase(found);
        const WriteResult written = root.write_local_settings(parsed.dump(2) + "\n", **text);
        if (const auto* error = std::get_if<PathError>(&written)) {
            return "No se pudo guardar " + file + " (" + path_error_result(*error).display + ").";
        }
        return std::nullopt;
    } catch (const std::exception&) {
        return "No se pudo cambiar " + file + ".";
    }
}

std::optional<std::string> add_local_rules(const ProjectRoot& root,
                                           const std::vector<std::string>& rules) {
    const std::string file{rule_file(RuleSource::Local)};
    try {
        const auto content = read_settings(root, RuleSource::Local);
        const auto* text = std::get_if<std::optional<std::string>>(&content);
        ordered_json parsed = text == nullptr ? ordered_json(nullptr)
                              : *text         ? parse_settings(**text)
                                              : ordered_json::object();
        if (!parsed.is_object()) {
            return "No se pudo leer " + file + ".";
        }
        ordered_json& permissions = parsed["permissions"];
        if (permissions.is_null()) {
            permissions = ordered_json::object();
        }
        if (!permissions.is_object() ||
            (permissions.contains("allow") && !permissions["allow"].is_array())) {
            return file + " tiene un error.";
        }
        for (const std::string& rule : rules) {
            permissions["allow"].push_back(rule);
        }
        const bool creates = !text->has_value();
        const WriteResult written = root.write_local_settings(
            parsed.dump(2) + "\n",
            creates ? std::nullopt : std::optional<std::string_view>{**text});
        if (const auto* error = std::get_if<PathError>(&written)) {
            return "No se pudo guardar " + file + " (" + path_error_result(*error).display + ").";
        }
        if (creates) {
            root.exclude_local_settings();
        }
        return std::nullopt;
    } catch (const std::exception&) {
        return "No se pudo cambiar " + file + ".";
    }
}

bool is_trusted(const std::string& trust_file, const ProjectRoot& root,
                const std::vector<std::string>& rules) {
    try {
        const ordered_json trust = read_trust(trust_file);
        if (trust.is_null()) {
            return false;
        }
        const ordered_json& projects = trust.at("projects");
        const auto project = projects.find(utf8_text(root.path()));
        return project != projects.end() && *project == ordered_json(rules);
    } catch (const std::exception&) {
        return false;
    }
}

std::optional<std::string> save_trust(const std::string& trust_file, const ProjectRoot& root,
                                      const std::vector<std::string>& rules) {
    try {
        ordered_json trust = read_trust(trust_file);
        if (trust.is_null()) {
            return "No se pudo recordar la confianza: " + trust_file +
                   " no se puede leer o no se entiende.";
        }
        trust["projects"][utf8_text(root.path())] = rules;
        return write_file_atomic(trust_file, trust.dump(2) + "\n", FilePrivacy::Private,
                                 FolderPrivacy::PrivateIfNew);
    } catch (const std::exception&) {
        // Una ruta que no es UTF-8 no se puede escribir en JSON.
        return "No se pudo recordar la confianza en esta carpeta.";
    }
}

} // namespace chatbot::code
