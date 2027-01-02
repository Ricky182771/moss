#include "chatbot/code/tool.h"
#include "chatbot/hide_secret.h"
#include "chatbot/utf8.h"

#include "output_cap.h"
#include "tool_internal.h"
#include "tool_schema.h"

#include <string_view>
#include <utility>
#include <variant>

namespace chatbot::code {

namespace {

using json = nlohmann::json;

/// Tope de un nombre o una ruta del modelo en los mensajes.
constexpr std::size_t kMaxShownBytes = 200;

/// Los argumentos crudos como objeto JSON, o el error. Vacío cuenta como {} (algunos modelos lo
/// mandan así cuando no hay argumentos).
std::optional<std::string> parse_arguments(std::string_view raw, json& arguments) {
    if (raw.find_first_not_of(" \t\r\n") == std::string_view::npos) {
        arguments = json::object();
        return std::nullopt;
    }
    arguments = json::parse(raw, nullptr, false);
    if (arguments.is_discarded()) {
        return "Arguments are not valid JSON; send a JSON object that matches the tool's schema";
    }
    if (!arguments.is_object()) {
        return "Arguments must be a JSON object";
    }
    return std::nullopt;
}

ToolResult invalid_arguments(const Tool& tool, const std::string& message) {
    return ToolResult{"Invalid arguments for " + tool.name + ": " + message + ".",
                      "Argumentos inválidos", ToolStatus::InvalidArguments};
}

/// Los argumentos ya validados para tool, o el resultado de error.
std::variant<json, ToolResult>
checked_arguments(const Tool* tool, std::string_view name, std::string_view raw,
                  const std::vector<std::shared_ptr<const Tool>>& tools) {
    if (tool == nullptr) {
        std::string available;
        for (const auto& known : tools) {
            if (known->name == kExitPlanTool) {
                continue; // Fuera del modo Plan no existe.
            }
            available += available.empty() ? "" : ", ";
            available += known->name;
        }
        const std::string shown = shorten(name, kMaxShownBytes);
        return ToolResult{"Unknown tool: " + shown + ". Available tools: " + available + ".",
                          "Herramienta desconocida: " + shown, ToolStatus::UnknownTool};
    }
    json arguments;
    if (std::optional<std::string> error = parse_arguments(raw, arguments)) {
        return invalid_arguments(*tool, *error);
    }
    if (std::optional<std::string> error = validate_arguments(tool->schema, arguments)) {
        return invalid_arguments(*tool, *error);
    }
    if (std::optional<std::string> error =
            tool->validate ? tool->validate(arguments) : std::nullopt) {
        return invalid_arguments(*tool, *error);
    }
    // GCC 11 avisa de la conversión implícita de json al variant.
    return std::variant<json, ToolResult>{std::in_place_type<json>, std::move(arguments)};
}

ToolResult internal_error() {
    return ToolResult{"Internal error while running the tool.", "Error interno",
                      ToolStatus::Error};
}

} // namespace

std::string shorten(std::string_view text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) {
        return std::string{text};
    }
    return std::string{utf8::prefix(text, max_bytes)} + "\xE2\x80\xA6"; // …
}

ToolResult path_error_result(const PathError& error) {
    std::string display;
    switch (error.kind) {
    case PathErrorKind::Invalid:
        display = "Ruta inválida";
        break;
    case PathErrorKind::Outside:
        display = "Fuera del proyecto";
        break;
    case PathErrorKind::Blocked:
        display = "Carpeta de Moss: bloqueada";
        break;
    case PathErrorKind::Unresolvable:
        display = "No se pudo resolver la ruta";
        break;
    case PathErrorKind::WrongType:
        display = "No es un archivo";
        break;
    case PathErrorKind::ReadFailed:
        display = "No se pudo leer";
        break;
    case PathErrorKind::Protected:
        display = "Protegida: .git y .moss no se tocan";
        break;
    case PathErrorKind::Changed:
        display = "El archivo cambió desde que se leyó";
        break;
    case PathErrorKind::AlreadyExists:
        display = "El archivo ya existe";
        break;
    case PathErrorKind::WriteFailed:
        display = "No se pudo escribir";
        break;
    }
    return ToolResult{error.message, display, ToolStatus::Error};
}

ToolRegistry ToolRegistry::standard() {
    return ToolRegistry{
        {make_read_tool(), make_glob_tool(), make_grep_tool(), make_todo_write_tool(),
         make_edit_tool(), make_write_tool(), make_exit_plan_tool()}};
}

ToolRegistry ToolRegistry::with_commands() {
    ToolRegistry registry = standard();
    registry.tools_.push_back(make_bash_tool());
    return registry;
}

bool commands_available() {
    return process::commands_supported() && process::find_in_path("bash").has_value();
}

const Tool* ToolRegistry::find(std::string_view name) const {
    for (const auto& tool : tools_) {
        if (tool->name == name) {
            return tool.get();
        }
    }
    return nullptr;
}

std::vector<ToolSpec> ToolRegistry::specs() const {
    std::vector<ToolSpec> specs;
    for (const auto& tool : tools_) {
        specs.push_back(ToolSpec{tool->name, tool->description, tool->schema.dump()});
    }
    return specs;
}

std::optional<std::string> ToolRegistry::label(std::string_view name) const {
    const Tool* tool = find(name);
    if (tool == nullptr) {
        return std::nullopt;
    }
    return tool->label;
}

std::string ToolRegistry::summarize(std::string_view name, std::string_view raw_arguments) const {
    const Tool* tool = find(name);
    if (tool == nullptr) {
        return "Herramienta desconocida: " + shorten(name, kMaxShownBytes);
    }
    try {
        json arguments;
        if (parse_arguments(raw_arguments, arguments) ||
            validate_arguments(tool->schema, arguments) || !tool->summarize) {
            return tool->label;
        }
        const std::string detail = tool->summarize(arguments);
        return detail.empty() ? tool->label : tool->label + " " + detail;
    } catch (...) {
        return tool->label;
    }
}

bool ToolRegistry::changes_files(std::string_view name) const {
    const Tool* tool = find(name);
    return tool != nullptr && tool->prepare != nullptr;
}

std::optional<ToolResult> ToolRegistry::check(std::string_view name,
                                              std::string_view raw_arguments,
                                              const ToolContext& context) const {
    try {
        auto arguments = checked_arguments(find(name), name, raw_arguments, tools_);
        if (auto* error = std::get_if<ToolResult>(&arguments)) {
            return finished(std::move(*error), context);
        }
        return std::nullopt;
    } catch (...) {
        return internal_error();
    }
}

PrepareResult ToolRegistry::prepare(std::string_view name, std::string_view raw_arguments,
                                    ToolContext& context) const {
    try {
        const Tool* tool = find(name);
        auto arguments = checked_arguments(tool, name, raw_arguments, tools_);
        if (auto* error = std::get_if<ToolResult>(&arguments)) {
            return finished(std::move(*error), context);
        }
        if (!tool->prepare) {
            return internal_error();
        }
        PrepareResult result = tool->prepare(std::get<json>(arguments), context);
        if (auto* answer = std::get_if<ToolResult>(&result)) {
            return finished(std::move(*answer), context);
        }
        return result;
    } catch (...) {
        return internal_error();
    }
}

ToolResult ToolRegistry::execute(std::string_view name, std::string_view raw_arguments,
                                 ToolContext& context) const {
    if (changes_files(name)) {
        PrepareResult prepared = prepare(name, raw_arguments, context);
        if (auto* answer = std::get_if<ToolResult>(&prepared)) {
            return std::move(*answer);
        }
        return apply_change(std::get<std::shared_ptr<const PreparedChange>>(std::move(prepared)),
                            context);
    }
    try {
        const Tool* tool = find(name);
        auto arguments = checked_arguments(tool, name, raw_arguments, tools_);
        if (auto* error = std::get_if<ToolResult>(&arguments)) {
            return finished(std::move(*error), context);
        }
        return finished(tool->run(std::get<json>(arguments), context), context);
    } catch (...) {
        return internal_error();
    }
}

std::string hide_secrets(std::string text, const std::vector<std::string>& secrets) {
    for (const std::string& secret : secrets) {
        text = hide_secret(std::move(text), secret);
    }
    return text;
}

ToolResult finished(ToolResult result, const ToolContext& context) {
    result.text = hide_secrets(std::move(result.text), context.secrets);
    result.display = hide_secrets(std::move(result.display), context.secrets);
    if (result.text.empty()) {
        result.text = "(no output)";
    }
    result.text = cap_tool_output(result.text);
    return result;
}

} // namespace chatbot::code
