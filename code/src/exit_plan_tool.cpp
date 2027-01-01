#include "tool_internal.h"

#include <memory>
#include <string>
#include <string_view>

namespace chatbot::code {

namespace {

using json = nlohmann::json;

constexpr std::string_view kDescription =
    "Presents your plan to the user and asks for approval to start. Only in plan mode, once you "
    "have researched enough. plan is Markdown: what changes, in which files, and how to check "
    "it. The user approves it or asks you to keep planning.";

constexpr std::string_view kSchema = R"({
    "type": "object",
    "properties": {
        "plan": {"type": "string", "description": "The complete plan, in Markdown."}
    },
    "required": ["plan"]
})";

/// El plan ya validado: el ciclo lo enseña y espera la respuesta.
ToolResult run_exit_plan(const json& arguments, ToolContext&) {
    std::string plan = arguments.at("plan").get<std::string>();
    if (plan.find_first_not_of(" \t\r\n") == std::string::npos) {
        return ToolResult{"Invalid arguments for exit_plan_mode: plan must not be empty.",
                          "Argumentos inválidos", ToolStatus::InvalidArguments};
    }
    return ToolResult{std::move(plan), "Plan"};
}

} // namespace

std::shared_ptr<const Tool> make_exit_plan_tool() {
    return std::make_shared<const Tool>(Tool{std::string{kExitPlanTool}, std::string{kDescription},
                                             json::parse(kSchema), "Plan", {}, run_exit_plan});
}

} // namespace chatbot::code
