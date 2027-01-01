// La herramienta bash. Quién la permite, si va aislada y su salida en vivo lo pone el ciclo del
// agente en ToolContext::run_command.

#include "command_runner.h"
#include "tool_internal.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace chatbot::code {

namespace {

using json = nlohmann::json;

/// La pregunta lo enseña completo: más que esto no se lee.
constexpr std::size_t kMaxCommandBytes = 32 * 1024;
constexpr std::ptrdiff_t kMaxCommandLines = 500;

std::optional<std::string> command_problem(std::string_view command) {
    if (command.find_first_not_of(" \t\r\n") == std::string_view::npos) {
        return "command is empty";
    }
    if (command.find('\0') != std::string_view::npos) {
        return "command contains a NUL character"; // bash correría solo lo de antes.
    }
    if (command.size() > kMaxCommandBytes ||
        std::count(command.begin(), command.end(), '\n') >= kMaxCommandLines) {
        return "command is too long (32 KiB or 500 lines at most): write a script file and run it";
    }
    return std::nullopt;
}

} // namespace

std::shared_ptr<const Tool> make_bash_tool() {
    Tool tool;
    tool.name = std::string{kBashTool};
    tool.label = "Ejecutar";
    tool.description =
        "Runs a command with `bash -c` in the project root and returns its output (stdout and "
        "stderr together) and its exit code. Use it to build, run tests and use git. There is no "
        "terminal: nothing interactive works, and processes left in the background are killed. "
        "Each call starts in the project root; `cd` does not persist. To read, search or change "
        "files use the other tools, not cat, find, grep or sed. The user may have to approve the "
        "command, so keep it simple and give it one purpose.";
    tool.schema = json{
        {"type", "object"},
        {"properties",
         {{"command", {{"type", "string"}, {"description", "The command, as in a bash script."}}},
          {"description",
           {{"type", "string"},
            {"description",
             "What it does, in 5 to 10 words and in the user's language, for the approval."}}},
          {"timeout_ms",
           {{"type", "integer"},
            {"description", "Time limit in milliseconds: 120000 by default, 600000 at most."}}}}},
        {"required", json::array({"command", "description"})}};
    tool.summarize = [](const json& arguments) {
        // En una línea; la pregunta lo enseña completo.
        std::string command = arguments.at("command").get<std::string>();
        for (std::size_t at = 0; (at = command.find('\n', at)) != std::string::npos;) {
            command.replace(at, 1, " \\n ");
        }
        return shorten(command, 200);
    };
    tool.validate = [](const json& arguments) {
        return command_problem(arguments.at("command").get_ref<const std::string&>());
    };
    tool.run = [](const json& arguments, ToolContext& context) {
        if (!context.run_command) {
            return ToolResult{"Commands cannot run in this session.", "No disponible",
                              ToolStatus::Error};
        }
        const std::int64_t asked =
            arguments.value("timeout_ms", std::int64_t{kDefaultCommandTimeout.count()});
        constexpr std::int64_t kShortest = 1000;
        const std::int64_t limit =
            std::clamp(asked, kShortest, std::int64_t{kMaxCommandTimeout.count()});
        ToolResult result = context.run_command(
            arguments.at("command").get<std::string>(), std::chrono::milliseconds{limit});
        if (limit != asked) {
            result.text += "\n(timeout_ms was adjusted to " + std::to_string(limit) + ".)";
        }
        return result;
    };
    return std::make_shared<const Tool>(std::move(tool));
}

} // namespace chatbot::code
