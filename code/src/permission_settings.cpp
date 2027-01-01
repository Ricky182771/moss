// Las reglas de .moss/ y la confianza en ellas: leer, quitar y recordar.

#include "chatbot/code/permissions.h"
#include "chatbot/platform.h"

#include "glob_match.h"
#include "tool_internal.h"

#include <algorithm>
#include <array>
#include <exception>
#include <fstream>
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
    std::error_code error;
    if (fs::symlink_status(path, error).type() == fs::file_type::not_found) {
        return std::optional<std::string>{};
    }
    const ResolvedPath resolved = root.resolve(rule_file(source));
    if (const auto* problem = std::get_if<PathError>(&resolved)) {
        return *problem;
    }
    ReadResult read = root.read_file(std::get<fs::path>(resolved), kMaxSettingsBytes);
    if (const auto* problem = std::get_if<PathError>(&read)) {
        return *problem;
    }
    FileContent& content = std::get<FileContent>(read);
    if (content.truncated) {
        return PathError{PathErrorKind::ReadFailed, "Settings file is too large."};
    }
    return std::optional<std::string>{std::move(content.bytes)};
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
    const ordered_json parsed = ordered_json::parse(*text, nullptr, false);
    if (!parsed.is_object()) {
        warn("no es JSON válido.", true);
        return;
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
            warn("la llave " + in_quotes(key) + " no se conoce (solo allow y deny).", false);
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
                         (deny ? ": las ediciones preguntan y las reglas allow no valen hasta que "
                                 "se arregle."
                               : " y se ignora."),
                     deny);
                continue;
            }
            settings.rules.push_back(PermissionRule{rule, deny, source});
        }
    }
}

/// Las reglas aceptadas por carpeta: {"version": 1, "projects": {"<raíz>": ["edit", ...]}}. Un
/// objeto vacío si no existe; nullopt si no se entiende.
std::optional<ordered_json> read_trust(const std::string& trust_file) {
    const fs::path path{std::u8string{trust_file.begin(), trust_file.end()}};
    std::error_code error;
    if (!fs::exists(path, error) && !error) {
        return ordered_json{{"version", kTrustVersion}, {"projects", ordered_json::object()}};
    }
    std::ifstream file{path, std::ios::binary};
    ordered_json parsed = ordered_json::parse(file, nullptr, false);
    if (!parsed.is_object() || parsed.value("version", ordered_json{}) != kTrustVersion ||
        !parsed.contains("projects") || !parsed["projects"].is_object()) {
        return std::nullopt;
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
    if (parts.tool != "bash") {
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
    return source == RuleSource::Project ? ".moss/settings.json" : ".moss/settings.local.json";
}

std::vector<std::string> PermissionSettings::allow_rules() const {
    std::vector<std::string> allow;
    for (const PermissionRule& rule : rules) {
        if (!rule.deny) {
            allow.push_back(rule.text);
        }
    }
    std::sort(allow.begin(), allow.end());
    allow.erase(std::unique(allow.begin(), allow.end()), allow.end());
    return allow;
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
        ordered_json parsed = ordered_json::parse(**text, nullptr, false);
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

bool is_trusted(const std::string& trust_file, const ProjectRoot& root,
                const std::vector<std::string>& allow_rules) {
    try {
        const std::optional<ordered_json> trust = read_trust(trust_file);
        if (!trust) {
            return false;
        }
        const ordered_json& projects = trust->at("projects");
        const auto project = projects.find(utf8_text(root.path()));
        return project != projects.end() && *project == ordered_json(allow_rules);
    } catch (const std::exception&) {
        return false;
    }
}

std::optional<std::string> save_trust(const std::string& trust_file, const ProjectRoot& root,
                                      const std::vector<std::string>& allow_rules) {
    try {
        std::optional<ordered_json> trust = read_trust(trust_file);
        if (!trust) {
            return "No se pudo recordar la confianza: " + trust_file +
                   " no se puede leer o no se entiende.";
        }
        (*trust)["projects"][utf8_text(root.path())] = allow_rules;
        return write_file_atomic(trust_file, trust->dump(2) + "\n", FilePrivacy::Private,
                                 FolderPrivacy::PrivateIfNew);
    } catch (const std::exception&) {
        // Una ruta que no es UTF-8 no se puede escribir en JSON.
        return "No se pudo recordar la confianza en esta carpeta.";
    }
}

} // namespace chatbot::code
