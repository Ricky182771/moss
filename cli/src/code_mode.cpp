#include "code_mode.h"

#include "app_startup.h"
#include "command_parser.h"
#include "conversation_store.h"
#include "downloads.h"

#include "chatbot/chat_client.h"
#include "chatbot/credentials.h"
#include "chatbot/curl_transport.h"
#include "chatbot/hide_secret.h"
#include "chatbot/markdown/markdown.h"
#include "chatbot/platform.h"
#include "chatbot/providers.h"
#include "chatbot/utf8.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <memory>
#include <utility>

namespace chatbot::cli {

namespace {

namespace fs = std::filesystem;

// Los strings de la app son UTF-8; fs::path en Windows no lo es (string() usa la página ANSI).
fs::path path_of(const std::string& text) {
    std::u8string utf8(text.size(), u8'\0');
    for (std::size_t i = 0; i < text.size(); ++i) {
        utf8[i] = static_cast<char8_t>(static_cast<unsigned char>(text[i]));
    }
    return fs::path{utf8};
}

std::string utf8_of(const fs::path& path) {
    const std::u8string utf8 = path.u8string();
    std::string text(utf8.size(), '\0');
    for (std::size_t i = 0; i < utf8.size(); ++i) {
        text[i] = static_cast<char>(static_cast<unsigned char>(utf8[i]));
    }
    return text;
}

std::vector<TaskItem> task_items(const std::vector<code::TodoItem>& todos) {
    std::vector<TaskItem> tasks;
    tasks.reserve(todos.size());
    for (const code::TodoItem& todo : todos) {
        TaskState state = TaskState::Pending;
        if (todo.status == code::TodoStatus::InProgress) {
            state = TaskState::Active;
        } else if (todo.status == code::TodoStatus::Completed) {
            state = TaskState::Done;
        }
        tasks.push_back(TaskItem{state, todo.content, todo.active_form});
    }
    return tasks;
}

/// Una fila de /ayuda: la tecla y lo que hace en el modo código.
struct KeyHelp {
    std::string_view keys;
    std::string_view action;
};

constexpr std::array<KeyHelp, 12> kCodeKeys{{
    {"Enter", "envía el mensaje"},
    {"!comando + Enter", "corre tu comando aquí, sin preguntar; el modelo ve la salida después"},
    {"\\ + Enter o Alt+Enter", "salto de línea"},
    {"Esc", "detiene el turno (antes cierra el menú abierto)"},
    {"Shift+Tab", "cambia el modo: preguntar, aceptar ediciones o plan"},
    {"s, t, n", "contestan una pregunta: sí, siempre (dice qué), no (y por qué)"},
    {"Ctrl+O", "abre o cierra la salida completa de la última herramienta"},
    {"Clic en la línea de una herramienta", "abre o cierra su salida"},
    {"Ctrl+T", "abre o cierra el pensamiento"},
    {"F2", "configuración"},
    {"PgUp/PgDn, Home/End", "recorren el historial (Home/End con la caja vacía)"},
    {"Ctrl+C", "sale de Moss Code"},
}};

/// Caracteres que no se ven o que mueven lo que se ve: espacios raros, marcas de dirección,
/// selectores de variación, etiquetas y los demás que Unicode dice que se pueden ignorar.
bool is_hidden(std::uint32_t code) {
    struct Range {
        std::uint32_t first;
        std::uint32_t last;
    };
    constexpr std::array<Range, 23> kHidden{{
        {0x00A0, 0x00A0}, {0x00AD, 0x00AD}, {0x034F, 0x034F},   {0x061C, 0x061C},
        {0x115F, 0x1160}, {0x17B4, 0x17B5}, {0x180B, 0x180F},   {0x2000, 0x200F},
        {0x2028, 0x202F}, {0x205F, 0x206F}, {0x3164, 0x3164},   {0xE000, 0xF8FF},
        {0xFE00, 0xFE0F}, {0xFEFF, 0xFEFF}, {0xFFA0, 0xFFA0},   {0xFFF0, 0xFFFB},
        {0x1680, 0x1680}, {0x2800, 0x2800}, {0x3000, 0x3000},
        {0x1BCA0, 0x1BCA3}, {0x1D173, 0x1D17A}, {0xE0000, 0xE0FFF}, {0xF0000, 0x10FFFF},
    }};
    return std::any_of(kHidden.begin(), kHidden.end(), [code](const Range& range) {
        return code >= range.first && code <= range.last;
    });
}

/// Los dos que forman emojis (U+FE0F y U+200D) se dejan detrás de un símbolo.
bool joins_emoji(std::uint32_t code, std::uint32_t previous) {
    constexpr std::uint32_t kSelector = 0xFE0F;
    constexpr std::uint32_t kJoiner = 0x200D;
    const bool after_symbol = (previous >= 0x203C && previous <= 0x2BFF && previous != 0x2800) ||
                              (previous >= 0x1F000 && previous < 0x20000) || previous == kSelector;
    return after_symbol && ((code == kSelector && previous != kSelector) || code == kJoiner);
}

/// Texto externo en una línea y sin nada que no se vea (diff_rows).
std::string visible(std::string_view text) {
    constexpr std::string_view kDigits = "0123456789ABCDEF";
    const auto hex = [&](std::uint32_t code, int digits) {
        std::string out;
        for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4) {
            out += kDigits[(code >> static_cast<unsigned>(shift)) & 0xFU];
        }
        return out;
    };
    std::string out;
    std::uint32_t previous = 0;
    for (std::size_t i = 0; i < text.size();) {
        const std::size_t start = i;
        const std::optional<std::uint32_t> code = utf8::next_code_point(text, i);
        if (!code) {
            out += "\\x" + hex(static_cast<unsigned char>(text[start]), 2);
            i = start + 1;
        } else if (*code == '\t') {
            out += "    ";
        } else if (*code < 0x20U || (*code >= 0x7FU && *code < 0xA0U)) {
            out += "\\x" + hex(*code, 2);
        } else if (is_hidden(*code) && !joins_emoji(*code, previous)) {
            out += "\\u" + hex(*code, *code > 0xFFFFU ? 6 : 4);
        } else {
            out.append(text.substr(start, i - start));
        }
        previous = code.value_or(0);
    }
    return out;
}

/// Lo que manda /init. En pantalla solo se ve el comando.
constexpr std::string_view kInitPrompt =
    "Write an AGENTS.md at the root of this project: the instructions that a coding assistant "
    "reads at the start of every session here.\n\n"
    "First explore: the README, the build and package files, the CI configuration, the main source "
    "folders and some representative files and tests. Then write, in the language the project's "
    "documentation uses and in fewer than 150 lines:\n"
    "- What the project is, in two or three sentences.\n"
    "- Its structure: the main folders and what each one is for.\n"
    "- How to build it and how to run the tests, including a single test if that is possible.\n"
    "- The conventions that are visible in the code.\n\n"
    "Rules:\n"
    "- Only state what you saw in the files. Do not invent commands, conventions or goals, and leave "
    "out generic advice that applies to any project.\n"
    "- If you have the `bash` tool, run the build and test commands before writing them. In the "
    "file, say which commands you did not check.\n"
    "- If AGENTS.md already exists, read it and improve it with `edit`; do not replace it and do not "
    "drop what the user wrote.\n"
    "- If there is no AGENTS.md but there is a CLAUDE.md, use it as the starting point.\n"
    "- Change no other file.";

/// El comando de una llamada a bash guardada.
std::string command_of(const std::string& arguments) {
    const nlohmann::json parsed = nlohmann::json::parse(arguments, nullptr, false);
    const auto command = parsed.is_object() ? parsed.find("command") : parsed.end();
    return command != parsed.end() && command->is_string() ? command->get<std::string>()
                                                           : std::string{};
}

/// La salida de una herramienta para la pantalla: el aviso de read, que el modelo lee en inglés,
/// en español.
std::string shown_output(std::string_view tool, const std::string& text, bool is_error) {
    constexpr std::string_view kShowing = "\n(Showing lines ";
    const std::size_t at = text.rfind(kShowing);
    if (tool != "read" || is_error || at == std::string::npos || !text.ends_with(".)")) {
        return text;
    }
    // "1-125 of 654. Use offset=126 to continue.)"
    std::string range = text.substr(at + kShowing.size());
    range.resize(std::min(range.size(), range.find(". ")));
    const std::size_t dash = range.find('-');
    const std::size_t of = range.find(" of ");
    if (dash == std::string::npos || of == std::string::npos || dash > of) {
        return text;
    }
    return text.substr(0, at) + "\n(Líneas " + range.substr(0, dash) + "–" +
           range.substr(dash + 1, of - dash - 1) + " de " + range.substr(of + 4) + ")";
}

std::string shown_output(const code::ToolCallInfo& call, const code::ToolResult& result) {
    return result.command.empty() ? shown_output(call.name, result.text, result.is_error())
                                  : "$ " + result.command + "\n" + result.text;
}

SubmitOutcome outcome(SubmitOutcome::Type type, std::string status = {}, bool clear = false) {
    SubmitOutcome result;
    result.type = type;
    result.status = std::move(status);
    result.clear = clear;
    return result;
}

} // namespace

std::string code_help_text() {
    std::string text = "Teclas:";
    for (const KeyHelp& key : kCodeKeys) {
        text += "\n  " + std::string{key.keys} + " · " + std::string{key.action};
    }
    text += "\nComandos:";
    for (const CommandInfo& command : kCommands) {
        if (!command_in_mode(command.mode, CommandMode::Code)) {
            continue;
        }
        text += "\n  " + std::string{command.name};
        if (!command.arguments.empty()) {
            text += " " + std::string{command.arguments};
        }
        text += " · " + std::string{command.description};
    }
    return text;
}

Result<CodeProject> open_code_project(const std::string& folder, const CodePaths& paths,
                                      std::function<std::time_t()> now) {
    // La raíz: la indicada o la actual; nunca la carpeta de Moss (configuración ni datos).
    std::error_code ignored;
    const std::string root_text = folder.empty() ? utf8_of(fs::current_path(ignored)) : folder;
    std::vector<std::string> blocked;
    for (const std::optional<std::string>& file : {paths.config_path, paths.credentials_path}) {
        if (file.has_value()) {
            blocked.push_back(utf8_of(path_of(*file).parent_path()));
        }
    }
    for (const std::optional<std::string>& dir :
         {paths.data_dir, paths.app_data_dir, paths.portable_dir}) {
        if (dir.has_value()) {
            blocked.push_back(*dir);
        }
    }
    const Result<code::ProjectRoot> root = code::ProjectRoot::open(root_text, blocked);
    if (root.is_error()) {
        return root.error();
    }
    std::vector<std::string> notices;
    if (!paths.home.empty() && root.value().is_same_directory(paths.home)) {
        notices.emplace_back("Aviso: la carpeta del proyecto es tu carpeta personal; el modelo "
                             "podrá leer todo lo que hay en ella, y los comandos, cambiarlo.");
    }

    // Límites e instrucciones personales (junto a config.json).
    code::CodeLimits limits;
    code::SystemPromptOptions prompt_options;
    prompt_options.now = std::move(now);
    if (paths.config_path.has_value()) {
        code::LoadedCodeLimits loaded = code::load_code_limits(*paths.config_path);
        limits = loaded.limits;
        std::move(loaded.warnings.begin(), loaded.warnings.end(), std::back_inserter(notices));
        prompt_options.personal_instructions =
            utf8_of(path_of(*paths.config_path).parent_path() / "AGENTS.md");
    }
    prompt_options.commands_available = code::commands_available();
    code::SandboxSettings sandbox;
    if (prompt_options.commands_available && paths.config_path.has_value()) {
        code::LoadedSandbox loaded = code::load_sandbox_settings(*paths.config_path, paths.home);
        sandbox = std::move(loaded.settings);
        std::move(loaded.warnings.begin(), loaded.warnings.end(), std::back_inserter(notices));
    }
    return CodeProject{root.value(), limits, std::move(sandbox), std::move(prompt_options),
                       std::move(notices)};
}

code::ToolRegistry code_registry() {
    return code::commands_available() ? code::ToolRegistry::with_commands()
                                      : code::ToolRegistry::standard();
}

std::string isolation_text(const code::Isolation& isolation) {
    using State = code::Isolation::State;
    std::string text = "Aislamiento: ";
    switch (isolation.state) {
    case State::Checking:
        return text + "comprobando…";
    case State::Works:
        return text + "funciona (bubblewrap)" +
               (isolation.network_cut ? "; sin red, porque este kernel no puede separar los "
                                        "programas de tu sesión (hace falta Linux 6.12)"
                                      : "");
    case State::Missing:
        return text + "no hay; instala bubblewrap";
    case State::Broken:
        return text + "bubblewrap no arranca: " + isolation.detail;
    case State::Disabled:
        break;
    }
    return text + "apagado en config.json (code.sandbox.mode)";
}

std::vector<std::string> code_secrets(const Config& config, const CodePaths& paths) {
    std::vector<std::string> secrets;
    const auto add = [&secrets](const std::string& secret) {
        if (!secret.empty() && std::find(secrets.begin(), secrets.end(), secret) == secrets.end()) {
            secrets.push_back(secret);
        }
    };
    add(config.api_key);
    for (const std::string& secret : paths.env_secrets) {
        add(secret);
    }
    std::shared_ptr<KeyStore> keys = paths.keys;
    if (keys == nullptr && paths.credentials_path.has_value()) {
        keys = std::make_shared<KeyStore>(*paths.credentials_path, KeyVault{});
    }
    // Con CHAT_API_KEY no se abre el llavero solo para esto: sus keys no se tapan, y tampoco
    // están en ningún archivo.
    if (keys != nullptr && keys->closed_names().empty()) {
        // Ilegible o con permisos abiertos: sin esas keys (la app tampoco las usa).
        const Result<StoredKeys> stored = keys->load();
        if (!stored.is_error()) {
            for (const auto& [name, key] : stored.value().credentials.keys) {
                add(key);
            }
        }
    }
    return secrets;
}

std::optional<std::string> default_app_data_dir() {
    const auto env = [](const char* name) -> std::optional<std::string> {
        const std::string_view value = process_env(name);
        return value.empty() ? std::nullopt : std::optional<std::string>{std::string{value}};
    };
    const std::optional<std::string> conversations =
        current_os() == Os::Windows
            ? resolve_windows_data_dir(std::nullopt, process_portable_data_dir(),
                                       known_folder(KnownFolder::LocalAppData),
                                       env("LOCALAPPDATA"))
            : resolve_data_dir(std::nullopt, process_portable_data_dir(), env("XDG_DATA_HOME"),
                               env("HOME"));
    if (!conversations.has_value()) {
        return std::nullopt;
    }
    return utf8_of(path_of(*conversations).parent_path());
}

std::string personal_home() {
    const std::string_view home = process_env("HOME");
    return std::string{home.empty() ? process_env("USERPROFILE") : home};
}

std::string instructions_notice(code::ProjectInstructions project) {
    switch (project) {
    case code::ProjectInstructions::AgentsMd:
        return "AGENTS.md cargado";
    case code::ProjectInstructions::ClaudeMd:
        return "CLAUDE.md cargado";
    case code::ProjectInstructions::None:
        break;
    }
    return "Sin AGENTS.md en esta carpeta";
}

std::string compaction_title(const code::Compaction& compaction) {
    return "Contexto compactado: " + std::to_string(compaction.before) + " % → " +
           std::to_string(compaction.after) + " %";
}

std::string code_activity(code::LoopState state, std::string_view tool) {
    switch (state) {
    case code::LoopState::Idle:
        return {};
    case code::LoopState::Requesting:
    case code::LoopState::Checking:
        return "Pensando…";
    case code::LoopState::AwaitingApproval:
        return "Esperando aprobación…";
    case code::LoopState::Compacting:
        return "Compactando…";
    case code::LoopState::Running:
        break;
    }
    if (tool == "read") {
        return "Leyendo…";
    }
    if (tool == "glob" || tool == "grep") {
        return "Buscando…";
    }
    if (tool == "todo_write") {
        return "Anotando tareas…";
    }
    if (tool == "edit") {
        return "Editando…";
    }
    if (tool == "write") {
        return "Escribiendo…";
    }
    return "Ejecutando…";
}

namespace {

/// "hace 2 h".
std::string ago(std::int64_t seconds) {
    const std::int64_t minutes = seconds / 60;
    if (minutes < 1) {
        return "hace un momento";
    }
    if (minutes < 60) {
        return "hace " + std::to_string(minutes) + " min";
    }
    if (minutes < 48 * 60) {
        return "hace " + std::to_string(minutes / 60) + " h";
    }
    return "hace " + std::to_string(minutes / (24 * 60)) + " días";
}

/// 23400 → "23 400".
std::string grouped(std::size_t number) {
    std::string text = std::to_string(number);
    for (std::size_t at = text.size(); at > 3;) {
        at -= 3;
        text.insert(at, " ");
    }
    return text;
}

} // namespace

std::string context_percent(const code::ContextUsage& usage) {
    return (usage.estimated ? "~" : "") + std::to_string(usage.percent()) + " %";
}

std::string context_amount(const code::ContextUsage& usage) {
    return context_percent(usage) + " (" + (usage.estimated ? "~" : "") + grouped(usage.tokens) +
           " tokens)";
}

std::optional<std::size_t> ask_context_window(const Config& config, const CancelToken& cancel) {
    return ChatClient{config, std::make_unique<CurlTransport>()}.find_context_window(&cancel);
}

code::ModelInfo model_info(
    const Config& config,
    const std::function<std::optional<std::size_t>(const Config&, const CancelToken&)>& find_window) {
    code::ModelInfo info{.provider = config.provider, .model = config.model};
    if (config.model_params.context_window) {
        info.context_window = static_cast<std::size_t>(*config.model_params.context_window);
    }
    if (find_window) {
        info.find_window = [find_window, config](const CancelToken& cancel) {
            return find_window(config, cancel);
        };
    }
    return info;
}

CodeStatus code_status(code::PermissionMode mode, code::LoopState state, std::string_view tool,
                       std::string_view model) {
    return CodeStatus{.mode = std::string{mode_name(mode)},
                      .warn = mode == code::PermissionMode::NoQuestions,
                      .activity = code_activity(state, tool),
                      .model = std::string{model}};
}

std::string_view mode_name(code::PermissionMode mode) {
    switch (mode) {
    case code::PermissionMode::Ask:
        break;
    case code::PermissionMode::AcceptEdits:
        return "Aceptar ediciones";
    case code::PermissionMode::Plan:
        return "Plan";
    case code::PermissionMode::NoQuestions:
        return "Sin preguntar";
    }
    return "Preguntar";
}

code::PermissionMode start_mode(const CommandLine& line) {
    if (line.no_questions) {
        return code::PermissionMode::NoQuestions;
    }
    if (line.mode == "aceptar") {
        return code::PermissionMode::AcceptEdits;
    }
    return line.mode == "plan" ? code::PermissionMode::Plan : code::PermissionMode::Ask;
}

std::optional<std::string> code_trust_file(const CodePaths& paths) {
    std::optional<std::string> folder = paths.app_data_dir;
    if (paths.data_dir.has_value() &&
        (!folder || path_of(*paths.data_dir).parent_path() != path_of(*folder))) {
        folder = paths.data_dir; // CHAT_DATA_DIR.
    }
    if (!folder) {
        return std::nullopt;
    }
    return utf8_of(path_of(*folder) / "code" / "trust.json");
}

std::optional<std::string> code_sessions_dir(const CodePaths& paths) {
    const std::optional<std::string> trust = code_trust_file(paths);
    return trust ? std::optional{utf8_of(path_of(*trust).parent_path() / "sessions")}
                 : std::nullopt;
}

Result<std::optional<code::OpenedSession>> open_last_session(const code::ProjectRoot& root,
                                                             const CodePaths& paths) {
    using Opened = std::optional<code::OpenedSession>;
    const code::SessionStore store{code_sessions_dir(paths).value_or(std::string{})};
    const std::string folder = utf8_of(root.path());
    const std::vector<code::SessionSummary> found = store.list(folder, 1);
    if (found.empty() || (!found.front().problem.empty() && found.front().updated_at == 0)) {
        return Opened{};
    }
    if (const code::SessionSummary& last = found.front(); !last.problem.empty()) {
        return ChatError{ErrorKind::Config, 0,
                         "La última sesión de esta carpeta no se puede leer (" + last.title + ": " +
                             last.problem + "). Abre moss code sin --continuar: /reanudar enseña las "
                             "demás.",
                         std::nullopt};
    }
    const Result<code::OpenedSession> opened = store.open(found.front().id, folder);
    return opened.is_error() ? Result<Opened>{opened.error()} : Result<Opened>{opened.value()};
}

std::string resumed_notice(const code::StoredSession& session, std::int64_t elapsed,
                           const Config& config) {
    std::string text = "Sesión reanudada, de " + ago(elapsed) +
                       ". Los archivos pudieron cambiar: el modelo los lee otra vez antes de "
                       "editar. /deshacer empieza vacío.";
    if (session.provider != config.provider || session.model != config.model) {
        text += "\nEsta sesión usaba " + session.provider + " · " + session.model +
                "; ahora se usa " + config.provider + " · " + config.model + ".";
    }
    return md::sanitize(text); // Trae texto del archivo.
}

CodeRules load_code_rules(const code::ProjectRoot& root, const CodePaths& paths) {
    CodeRules rules{code::load_permission_settings(root)};
    const std::vector<std::string> accepted = rules.settings.trust_rules();
    const std::optional<std::string> trust = code_trust_file(paths);
    rules.trusted = accepted.empty() || (trust && code::is_trusted(*trust, root, accepted));
    return rules;
}

std::shared_ptr<const std::vector<DiffRow>> diff_rows(const code::PreparedChange& change,
                                                      const std::vector<std::string>& secrets) {
    // El '\r' de las líneas solo se enseña si no lo llevan todas o si el archivo es nuevo.
    bool with_cr = false;
    bool without_cr = change.creates;
    for (const code::DiffHunk& hunk : change.diff.hunks) {
        for (const code::DiffLine& line : hunk.lines) {
            (line.text.ends_with('\r') ? with_cr : without_cr) = true;
        }
    }
    auto rows = std::make_shared<std::vector<DiffRow>>();
    for (const code::DiffHunk& hunk : change.diff.hunks) {
        if (!rows->empty()) {
            rows->push_back(DiffRow{DiffRow::Kind::Gap, 0, {}});
        }
        for (const code::DiffLine& line : hunk.lines) {
            DiffRow row;
            row.line = line.new_line;
            if (line.kind == code::DiffLineKind::Added) {
                row.kind = DiffRow::Kind::Added;
            } else if (line.kind == code::DiffLineKind::Removed) {
                row.kind = DiffRow::Kind::Removed;
                row.line = line.old_line;
            }
            std::string_view text = line.text;
            const bool cr = text.ends_with('\r');
            text.remove_suffix(cr ? 1 : 0);
            std::string hidden{text};
            for (const std::string& secret : secrets) {
                hidden = hide_secret(std::move(hidden), secret);
            }
            row.text = visible(hidden) + (cr && with_cr && without_cr ? "\\r" : "");
            rows->push_back(std::move(row));
            if (line.no_newline) {
                rows->push_back(
                    DiffRow{DiffRow::Kind::Note, 0, "(sin salto de línea al final)"});
            }
        }
    }
    return rows;
}

namespace {

/// Una fila de espacios empuja lo que sigue fuera de la vista: se dice cuántos hay.
std::string mark_gaps(std::string_view line) {
    constexpr std::size_t kMaxGap = 40;
    std::string text;
    while (!line.empty()) {
        const std::size_t gap = std::min(line.find_first_not_of(" \t"), line.size());
        text += gap > kMaxGap ? " [" + std::to_string(gap) + " espacios] "
                              : std::string{line.substr(0, gap)};
        line.remove_prefix(gap);
        const std::size_t word = std::min(line.find_first_of(" \t"), line.size());
        text += line.substr(0, word);
        line.remove_prefix(word);
    }
    return text;
}

} // namespace

std::shared_ptr<const std::vector<DiffRow>> command_rows(const std::string& command,
                                                         const std::vector<std::string>& secrets) {
    std::string hidden = command;
    for (const std::string& secret : secrets) {
        hidden = hide_secret(std::move(hidden), secret);
    }
    auto rows = std::make_shared<std::vector<DiffRow>>();
    std::string_view rest{hidden};
    for (bool more = true; more;) {
        const std::size_t end = rest.find('\n');
        more = end != std::string_view::npos;
        rows->push_back(DiffRow{DiffRow::Kind::Context, rows->size() + 1,
                                visible(mark_gaps(rest.substr(0, end)))});
        rest.remove_prefix(more ? end + 1 : rest.size());
    }
    return rows;
}

std::string change_summary(const code::ToolCallInfo& call, const code::PreparedChange& change) {
    return call.label + " " + visible(change.shown);
}

std::string change_counts(const code::PreparedChange& change) {
    std::string text = "+" + std::to_string(change.diff.added);
    if (!change.creates) {
        text += " −" + std::to_string(change.diff.removed);
    }
    return text;
}

std::string code_title(const std::string& folder, const std::string& home,
                       std::string_view model) {
    // display_path deja la carpeta personal completa; aquí es "~".
    const std::string shown = !home.empty() && folder == home ? "~" : display_path(folder, home);
    std::string title = "Moss Code — " + shown;
    if (!model.empty()) {
        title += " — " + std::string{model};
    }
    return title;
}

CodePaths code_paths(const CodeModeEnvironment& environment) {
    const SessionEnvironment& session = environment.session;
    CodePaths paths{
        .config_path = session.config_path,
        .credentials_path = session.credentials_path,
        .data_dir = session.data_dir.empty() ? std::nullopt
                                             : std::optional<std::string>{session.data_dir},
        .app_data_dir = environment.app_data_dir,
        .portable_dir = environment.portable_dir,
        .home = environment.home,
        .env_secrets = {},
        .keys = session.keys,
    };
    if (session.env) {
        paths.env_secrets.emplace_back(session.env("CHAT_SEARCH_API_KEY"));
    }
    return paths;
}

CodeModeEnvironment app_code_mode_environment() {
    return CodeModeEnvironment{
        .session = app_session_environment(),
        .app_data_dir = default_app_data_dir(),
        .portable_dir = process_portable_data_dir(),
        .home = personal_home(),
        .find_window = ask_context_window,
    };
}

// --- CodeMode ---

CodeMode::CodeMode(CodeModeEnvironment environment, Config initial, CodeProject project,
                   Post post, OnFinished on_finished,
                   std::optional<code::OpenedSession> resumed)
    : env_(std::move(environment)), project_(std::move(project)), post_(std::move(post)),
      on_finished_(std::move(on_finished)),
      // Nunca envía: su OnFinished no llega.
      session_(env_.session, std::move(initial), post_, [](Session::Finished) {}),
      shown_provider_(session_.config().provider), shown_model_(session_.model()) {
    const bool fresh = !resumed;
    restart(project_.mode, std::move(resumed));
    if (fresh) {
        add_recent_session();
    }
}

CodeMode::~CodeMode() = default;

std::unique_ptr<code::CodeSession>
CodeMode::make_code_session(code::PermissionMode mode,
                            std::optional<code::OpenedSession> resumed) {
    const Config& config = session_.config();
    std::unique_ptr<ChatClient> client;
    if (session_.configured()) {
        client = env_.session.make_client(config);
    }
    return std::make_unique<code::CodeSession>(
        code::CodeSessionEnvironment{
            .root = project_.root,
            .client = std::move(client),
            .registry = code_registry(),
            .prompt_options = project_.prompt_options,
            .secrets = code_secrets(config, code_paths(env_)),
            .limits = project_.limits,
            .permissions = rules_.engine(),
            .mode = mode,
            .no_questions = project_.mode == code::PermissionMode::NoQuestions,
            .sandbox = project_.sandbox,
            .home = env_.home,
            .model = model_info(config, env_.find_window),
            .trust_file = code_trust_file(code_paths(env_)).value_or(std::string{}),
            .sessions_dir = code_sessions_dir(code_paths(env_)).value_or(std::string{}),
            .resumed = std::move(resumed),
        },
        post_, observer());
}

void CodeMode::add_startup_entries() {
    const code::CodeSystemPrompt& loaded = code_->instructions();
    add_entry(EntryKind::Notice, instructions_notice(loaded.project));
    for (const std::string& warning : session_.config().warnings) {
        add_entry(EntryKind::Notice, md::sanitize(warning)); // Texto de config.json.
    }
    for (const std::string& notice : project_.notices) {
        add_entry(EntryKind::Notice, md::sanitize(notice));
    }
    if (loaded.instructions_truncated) {
        add_entry(EntryKind::Notice, std::string{kInstructionsTruncated});
    }
    add_rules_entries();
}

void CodeMode::add_rules_entries() {
    for (const std::string& warning : rules_.settings.warnings) {
        add_entry(EntryKind::Notice, "Aviso: " + visible(warning));
    }
    if (rules_.trusted) {
        return;
    }
    std::string text = "Este proyecto trae reglas que permiten cosas sin preguntar:";
    for (const code::PermissionRule& rule : rules_.settings.rules) {
        text += std::string{rule.deny ? "\n  negar " : "\n  permitir "} + visible(rule.text) + " · " +
                std::string{code::rule_file(rule.source)};
    }
    add_entry(EntryKind::Notice, std::move(text));
    open_question({.kind = CodeQuestion::Kind::Trust,
                   .subject = {},
                   .text = "¿Confiar en estas reglas? (s/n)",
                   .options = {},
                   .always = false});
}

void CodeMode::open_question(CodeQuestion question) {
    question.number = ++questions_;
    question_ = std::move(question);
}

void CodeMode::ask_approval() {
    const std::optional<code::PendingApproval> pending = code_->pending_approval();
    if (!pending) {
        return; // Se canceló antes de que llegara el aviso.
    }
    ToolLine& line = tool_entry(pending->call.index, pending->call.name).tool;
    line.asking = true;
    line.result = "Esperando tu respuesta";
    CodeQuestion question;
    if (pending->change != nullptr) {
        line.diff = diff_rows(*pending->change, code_->secrets());
        line.summary = change_summary(pending->call, *pending->change);
        line.result = change_counts(*pending->change);
        question.subject = line.summary + "  " + line.result;
        question.text = "¿Aplicar este cambio?";
        question.options = {"[s] Sí", "[t] Sí, y no preguntar más por ediciones",
                            "[n] No, y decirle qué hacer"};
    } else if (pending->kind == code::ApprovalKind::Plan) {
        question.kind = CodeQuestion::Kind::Plan;
        question.text = "¿Empezar con este plan?";
        question.options = {"[s] Sí, preguntando cada edición", "[t] Sí, y aceptar las ediciones",
                            "[n] No, seguir planeando"};
        // El plan va arriba de su línea: "Aprobado" se lee después de él. line ya no vale.
        const std::size_t at = tool_entries_[pending->call.index];
        Entry plan;
        plan.kind = EntryKind::Assistant;
        plan.text = pending->plan; // En Markdown.
        entries_.insert(entries_.begin() + static_cast<std::ptrdiff_t>(at), std::move(plan));
        for (auto& [index, position] : tool_entries_) {
            position += position >= at ? 1 : 0;
        }
    } else if (pending->command) {
        const code::CommandRequest& request = *pending->command;
        line.command = true;
        line.summary = "Ejecutar";
        line.result = visible(request.description);
        line.diff = command_rows(request.command, code_->secrets());
        question.kind = CodeQuestion::Kind::Command;
        question.subject = "Comando de " + std::to_string(line.diff->size()) +
                           (line.diff->size() == 1 ? " línea" : " líneas") +
                           (request.command.size() > 1000
                                ? " y " + std::to_string(request.command.size()) + " bytes"
                                : "");
        question.warning = visible(request.warning);
        question.text = "¿Ejecutar este comando?";
        question.always = !request.rules.empty();
        question.options = {"[s] Sí", "[n] No, y decirle qué hacer"};
        if (question.always) {
            std::string rules;
            for (const std::string& rule : request.rules) {
                // "bash(npm test:*)" se lee "npm test:*".
                std::string_view shown{rule};
                if (shown.starts_with("bash(") && shown.ends_with(')')) {
                    shown.remove_prefix(5);
                    shown.remove_suffix(1);
                }
                rules += (rules.empty() ? "" : ", ") + visible(shown);
            }
            question.options.insert(question.options.begin() + 1,
                                    "[t] Siempre en este proyecto: " + rules);
        }
    } else {
        question.kind = CodeQuestion::Kind::Tool;
        question.subject = line.summary;
        question.text = "¿Ejecutarla?";
        question.options = {"[s] Sí", "[n] No, y decirle qué hacer"};
        question.always = false;
    }
    open_question(std::move(question));
}

void CodeMode::answer(ApprovalKey key, const std::string& reason) {
    if (!question_ || key == ApprovalKey::Ignore) {
        return;
    }
    if (key == ApprovalKey::Always && !question_->always) {
        return;
    }
    const CodeQuestion::Kind kind = question_->kind;
    if (kind == CodeQuestion::Kind::Delete) {
        question_.reset();
        if (key != ApprovalKey::Yes) {
            add_entry(EntryKind::Notice, "No se borró la sesión.");
            return;
        }
        const std::optional<std::string> problem =
            sessions().remove(deleting_, utf8_of(project_.root.path()));
        add_entry(EntryKind::Notice, problem ? md::sanitize(*problem) : "Sesión borrada.");
        return;
    }
    if (kind == CodeQuestion::Kind::Trust) {
        question_.reset();
        if (key != ApprovalKey::Yes) {
            add_entry(EntryKind::Notice, "Las reglas que permiten se ignoran en esta sesión.");
            return;
        }
        rules_.trusted = true;
        (void)code_->set_permissions(rules_.engine());
        const std::optional<std::string> file = code_trust_file(code_paths(env_));
        const std::optional<std::string> problem =
            file ? code::save_trust(*file, project_.root, rules_.settings.trust_rules())
                 : std::optional<std::string>{"No hay carpeta de datos donde recordarlo."};
        add_entry(EntryKind::Notice, problem ? "Las reglas valen en esta sesión. " + *problem
                                             : "Reglas aceptadas; /permisos las muestra.");
        return;
    }
    question_.reset();
    if (key == ApprovalKey::Cancel) {
        code_->cancel();
        return;
    }
    code::ApprovalDecision decision = code::ApprovalDecision::Reject;
    if (key == ApprovalKey::Yes) {
        decision = code::ApprovalDecision::Allow;
    } else if (key == ApprovalKey::Always) {
        decision = code::ApprovalDecision::AllowAlways;
    }
    (void)code_->respond_approval(decision, reason);
    if (kind == CodeQuestion::Kind::Command && decision == code::ApprovalDecision::AllowAlways) {
        const code::PermissionEngine& engine = code_->permissions();
        rules_ = CodeRules{engine.settings(), engine.trusted()};
    }
}

void CodeMode::next_mode() {
    using Mode = code::PermissionMode;
    Mode next = Mode::Ask;
    switch (code_->mode()) {
    case Mode::Ask:
        next = Mode::AcceptEdits;
        break;
    case Mode::AcceptEdits:
        next = Mode::Plan;
        break;
    case Mode::Plan:
        next = project_.mode == Mode::NoQuestions ? Mode::NoQuestions : Mode::Ask;
        break;
    case Mode::NoQuestions:
        break;
    }
    (void)code_->set_mode(next);
}

std::string CodeMode::permissions_text() const {
    std::string text =
        "Modo: " + std::string{mode_name(code_->mode())} + " (Shift+Tab lo cambia)\nReglas:";
    int number = 0;
    for (const code::PermissionRule& rule : rules_.settings.rules) {
        text += "\n  ";
        if (rule.source == code::RuleSource::Local) {
            text += std::to_string(++number) + ". ";
        }
        text += (rule.deny ? "negar " : "permitir ") + visible(rule.text) + " · " +
                std::string{code::rule_file(rule.source)};
        if (rule.text.starts_with("bash") && !code::commands_available()) {
            text += " · sin efecto: aquí no hay comandos";
        } else if (!rule.deny && rules_.settings.broken) {
            text += " · ignorada: hay un error en las reglas";
        } else if (!rule.deny && !code_->permissions().accepts(rule)) {
            text += " · ignorada: no la has aceptado (/clear vuelve a preguntar)";
        }
    }
    if (rules_.settings.rules.empty()) {
        text += " ninguna (.moss/settings.json y .moss/settings.local.json)";
    }
    if (code::commands_available()) {
        text += "\n" + visible(isolation_text(code_->isolation()));
    }
    for (const std::string& warning : rules_.settings.warnings) {
        text += "\n  Aviso: " + visible(warning);
    }
    if (number > 0) {
        text += "\n/permisos quitar <número> quita una de .moss/settings.local.json.";
    }
    return text;
}

SubmitOutcome CodeMode::permissions_command(std::optional<int> remove) {
    if (!remove) {
        close_answer(); // A medio turno, lo que siga llegando va debajo.
        add_entry(EntryKind::Notice, permissions_text());
        return outcome(SubmitOutcome::Type::Done, {}, true);
    }
    if (busy()) {
        return outcome(SubmitOutcome::Type::Status, std::string{kWaitOrCancel});
    }
    int number = 0;
    for (const code::PermissionRule& rule : rules_.settings.rules) {
        if (rule.source != code::RuleSource::Local || ++number != *remove) {
            continue;
        }
        const std::string removed = visible(rule.text);
        if (std::optional<std::string> problem = code::remove_local_rule(project_.root, rule)) {
            return outcome(SubmitOutcome::Type::Status, std::move(*problem));
        }
        // Si ya eran aceptadas, las mismas sin esta siguen aceptadas; cualquier otro cambio, no.
        code::PermissionSettings expected = rules_.settings;
        std::erase(expected.rules, rule);
        const bool was_trusted = rules_.trusted;
        const CodePaths paths = code_paths(env_);
        rules_ = load_code_rules(project_.root, paths);
        const std::vector<std::string> after = rules_.settings.trust_rules();
        if (was_trusted && !rules_.trusted && after == expected.trust_rules()) {
            rules_.trusted = true;
            if (const std::optional<std::string> file = code_trust_file(paths)) {
                (void)code::save_trust(*file, project_.root, after); // Si falla, se pregunta otra vez.
            }
        }
        (void)code_->set_permissions(rules_.engine());
        add_entry(EntryKind::Notice,
                  "Se quitó " + removed + " de .moss/settings.local.json.\n" + permissions_text());
        return outcome(SubmitOutcome::Type::Done, {}, true);
    }
    return outcome(SubmitOutcome::Type::Status,
                   "No hay una regla " + std::to_string(*remove) +
                       " en .moss/settings.local.json; /permisos las muestra.");
}

SubmitOutcome CodeMode::undo_command() {
    if (busy()) {
        return outcome(SubmitOutcome::Type::Status, std::string{kWaitOrCancel});
    }
    const std::optional<code::UndoReport> report = code_->undo();
    constexpr std::string_view kNotUndone =
        "Lo que hicieron los comandos no se puede deshacer.";
    if (!report || report->nothing()) {
        std::string text = "No hay cambios que deshacer.";
        if (report && report->commands) {
            text += " " + std::string{kNotUndone};
        }
        return outcome(SubmitOutcome::Type::Status, std::move(text), true);
    }
    std::string text = "Cambios del último turno:";
    for (const std::string& path : report->restored) {
        text += "\n  restaurado " + visible(path);
    }
    for (const std::string& path : report->deleted) {
        text += "\n  borrado " + visible(path);
    }
    for (const auto& [path, why] : report->failed) {
        text += "\n  sin tocar " + visible(path) + ": " + why;
    }
    if (report->commands) {
        text += "\n" + std::string{kNotUndone};
    }
    add_entry(EntryKind::Notice, std::move(text));
    return outcome(SubmitOutcome::Type::Done, {}, true);
}

void CodeMode::add_entry(EntryKind kind, std::string text) {
    Entry entry;
    entry.kind = kind;
    entry.text = std::move(text);
    entries_.push_back(std::move(entry));
}

code::CodeObserver CodeMode::observer() {
    code::CodeObserver callbacks;
    callbacks.on_delta = [this](StreamDelta::Kind kind, const std::string& text) {
        on_delta(kind, text);
    };
    callbacks.on_tool_call_started = [this](std::size_t index, const std::string& name) {
        tool_entry(index, name);
    };
    callbacks.on_tool_ready = [this](const code::ToolCallInfo& call) {
        current_tool_ = call.name;
        current_call_ = call.index;
        Entry& entry = tool_entry(call.index, call.name);
        if (!call.summary.empty()) {
            entry.tool.summary = call.summary;
        }
        entry.tool.tasks = call.name == "todo_write";
        // Dos todo_write seguidos son un solo bloque "Tareas": queda el último.
        const std::size_t at = tool_entries_[call.index];
        if (entry.tool.tasks && at > turn_start_ && entries_[at - 1].tool.tasks &&
            entries_[at - 1].tool.state == ToolState::Done) {
            entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(at - 1));
            for (auto& [index, position] : tool_entries_) {
                position -= position >= at ? 1 : 0;
            }
        }
    };
    callbacks.on_tool_result = [this](const code::ToolCallInfo& call,
                                      const code::ToolResult& result) {
        ToolLine& line = tool_entry(call.index, call.name).tool;
        line.state = result.is_error() ? ToolState::Failed : ToolState::Done;
        line.result = result.display;
        line.output = shown_output(call, result);
        line.asking = false;
        if (line.command || !result.command.empty()) {
            line.command = true;
            line.diff = nullptr; // La pregunta ya se contestó: queda el resumen.
            line.summary = call.summary;
            line.preview = result.preview;
        }
        if (result.change != nullptr) {
            line.summary = change_summary(call, *result.change);
        }
        if (result.change != nullptr && line.diff == nullptr) {
            line.diff = diff_rows(*result.change, code_->secrets());
        }
    };
    callbacks.on_todos = [this](const std::vector<code::TodoItem>& todos) {
        tasks_ = task_items(todos);
    };
    callbacks.on_command_output = [this](const std::vector<std::string>& lines,
                                         const std::string& elapsed) {
        if (ToolLine* line = command_line()) {
            line->preview = lines;
            line->result = elapsed;
        }
    };
    callbacks.on_user_command = [this](const code::ToolResult& result) {
        if (ToolLine* line = command_line()) {
            line->state = result.is_error() ? ToolState::Failed : ToolState::Done;
            line->result = result.display;
            line->output = shown_output({}, result);
            line->preview = result.preview;
        }
        user_command_.reset();
    };
    callbacks.on_state = [this](code::LoopState state) { on_state(state); };
    callbacks.on_compaction = [this](const code::Compaction& compaction) {
        close_answer();
        add_compaction(compaction);
    };
    callbacks.on_notice = [this](const std::string& notice) {
        close_answer();
        add_entry(EntryKind::Notice, notice);
    };
    callbacks.on_turn_end = [this](const code::TurnOutcome& outcome) { on_turn_end(outcome); };
    return callbacks;
}

ToolLine* CodeMode::command_line() {
    if (user_command_) {
        return &entries_[*user_command_].tool;
    }
    const auto found = tool_entries_.find(current_call_);
    return found == tool_entries_.end() ? nullptr : &entries_[found->second].tool;
}

SubmitOutcome CodeMode::user_command(const std::string& command) {
    const auto status = [](std::string_view message) {
        return outcome(SubmitOutcome::Type::Status, std::string{message});
    };
    if (!code::commands_available()) {
        return status("Aquí no se pueden correr comandos: por ahora, solo en Linux.");
    }
    if (command.find_first_not_of(" \t\n") == std::string::npos) {
        return status("Escribe un comando después de !, por ejemplo: !git status");
    }
    if (busy() || question_) {
        return status(kWaitOrCancel);
    }
    close_answer();
    Entry entry;
    entry.kind = EntryKind::Tool;
    entry.tool.command = true;
    entry.tool.summary = "! " + command;
    entries_.push_back(std::move(entry));
    user_command_ = entries_.size() - 1;
    if (!code_->run_command(command)) {
        entries_.pop_back();
        user_command_.reset();
        return status(kWaitOrCancel);
    }
    return outcome(SubmitOutcome::Type::Done, {}, true);
}

void CodeMode::close_answer() {
    if (answer_.has_value()) {
        entries_[*answer_].in_progress = false;
        answer_.reset();
    }
}

Entry& CodeMode::tool_entry(std::size_t index, const std::string& name) {
    const auto found = tool_entries_.find(index);
    if (found != tool_entries_.end()) {
        return entries_[found->second];
    }
    close_answer();
    Entry entry;
    entry.kind = EntryKind::Tool;
    entry.tool.summary = name; // Hasta que llegue el resumen.
    entries_.push_back(std::move(entry));
    tool_entries_[index] = entries_.size() - 1;
    return entries_.back();
}

void CodeMode::on_delta(StreamDelta::Kind kind, const std::string& text) {
    if (!answer_.has_value()) {
        Entry entry;
        entry.kind = EntryKind::Assistant;
        entry.in_progress = true;
        entries_.push_back(std::move(entry));
        answer_ = entries_.size() - 1;
    }
    Entry& answer = entries_[*answer_];
    (kind == StreamDelta::Kind::Reasoning ? answer.reasoning : answer.text) += text;
}

void CodeMode::on_state(code::LoopState state) {
    state_ = state;
    if (state == code::LoopState::Running) {
        if (ToolLine* line = command_line(); line != nullptr && line->command) {
            line->asking = false; // Aprobado: ya corre.
            line->diff = nullptr;
            line->result.clear();
        }
    }
    if (state == code::LoopState::Requesting) {
        // Un paso nuevo: su texto y sus llamadas van en entradas nuevas.
        close_answer();
        tool_entries_.clear();
        current_tool_.clear();
    } else if (state == code::LoopState::AwaitingApproval) {
        ask_approval();
    }
}

void CodeMode::on_turn_end(const code::TurnOutcome& outcome) {
    const bool cancelled = outcome.reason == code::TurnEnd::Cancelled;
    // Llamadas que se quedaron a medias (la respuesta se descartó): nunca siguen "en curso".
    for (std::size_t i = turn_start_; i < entries_.size(); ++i) {
        ToolLine& line = entries_[i].tool;
        if (entries_[i].kind == EntryKind::Tool && line.state == ToolState::Running) {
            line.state = ToolState::Failed;
            line.asking = false;
            line.preview.clear();
            line.result = cancelled ? "Cancelado" : "Sin terminar";
        }
    }
    if (answer_.has_value()) {
        Entry& answer = entries_[*answer_];
        answer.cancelled = cancelled;
        answer.incomplete = outcome.reason == code::TurnEnd::Error;
    } else if (cancelled) {
        add_entry(EntryKind::Notice, "Respuesta cancelada.");
    }
    close_answer();
    if (outcome.reason == code::TurnEnd::Error) {
        ChatError error;
        error.kind = ErrorKind::BadResponse;
        error.message = std::string{kEmptyAnswer};
        if (outcome.error.has_value()) {
            error = *outcome.error;
        }
        add_entry(EntryKind::Error,
                  "[" + std::string{error_kind_label(error.kind)} + "] " + error.message);
    }
    tool_entries_.clear();
    current_tool_.clear();
    state_ = code::LoopState::Idle;
    turn_open_ = false;
    std::optional<std::string> restored;
    if (!outcome.unsent_input.empty()) {
        // No llegó nada al modelo: el mensaje sale de la pantalla y vuelve a la caja.
        if (user_entry_.has_value() && *user_entry_ < entries_.size()) {
            entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(*user_entry_));
        }
        restored = outcome.unsent_input;
    }
    user_entry_.reset();
    if (const std::optional<FileStamp> before = std::exchange(init_before_, std::nullopt);
        before && *before != instructions_stamp()) {
        code_->reload_instructions();
        add_entry(EntryKind::Notice, "AGENTS.md cambió: la sesión ya usa el nuevo.");
    }
    if (on_finished_) {
        on_finished_(std::move(restored));
    }
}

bool CodeMode::config_changed() {
    if (busy()) {
        return false;
    }
    const Config& config = session_.config();
    std::string key_notice = session_.take_key_notice();
    // session_.model() es el del cliente: vacío sin configurar, así que también cuenta la key
    // que faltaba.
    if (config.provider != shown_provider_ || session_.model() != shown_model_) {
        shown_provider_ = config.provider;
        shown_model_ = session_.model();
        // El proveedor o el modelo solo cambian con save_provider (F2, /model y su selector),
        // que deja su aviso al final de la conversación de la Session de apoyo.
        const std::vector<Entry>& notices = session_.conversation().entries();
        if (!notices.empty() && notices.back().kind == EntryKind::Notice) {
            close_answer();
            add_entry(EntryKind::Notice, notices.back().text);
            key_notice.clear(); // Ya lo trae.
        }
    }
    if (!key_notice.empty()) {
        close_answer();
        add_entry(EntryKind::Notice, std::move(key_notice));
    }
    if (!session_.configured()) {
        return false;
    }
    return code_->set_client(env_.session.make_client(config),
                             code_secrets(config, code_paths(env_)),
                             model_info(config, env_.find_window));
}

SubmitOutcome CodeMode::submit(const std::string& text) {
    using Type = ParsedCommand::Type;
    const auto status = [](std::string_view message) {
        return outcome(SubmitOutcome::Type::Status, std::string{message});
    };
    if (text.starts_with('!')) {
        return user_command(text.substr(1));
    }
    const ParsedCommand command = parse_command(
        text,
        [this](std::string_view id) {
            const Result<ProviderSettings> form = session_.provider_form();
            return form.is_ok() && form.value().find_provider(endpoint_provider(id)).has_value();
        },
        CommandMode::Code);
    SubmitOutcome result;
    switch (command.type) {
    case Type::Model:
    case Type::ModelUsage:
        // La Session de apoyo nunca está ocupada: el turno en curso se revisa aquí, en el
        // orden del chat (uso, CHAT_MODEL, turno en curso).
        if (command.type == Type::Model && !session_.model_locked() && busy()) {
            result = status(kWaitOrCancel);
        } else {
            // /model es igual en los dos modos: Session::submit lo parsea y lo corre igual.
            result = session_.submit(text);
            if (result.type == SubmitOutcome::Type::Done) {
                (void)config_changed(); // Cambió directo: el cliente y su aviso.
            }
        }
        break;
    case Type::Clear:
        result = clear() ? outcome(SubmitOutcome::Type::Done, {}, true) : status(kWaitOrCancel);
        break;
    case Type::ClearUsage:
        result = status(kClearUsage);
        break;
    case Type::Permissions:
        result = permissions_command(command.block);
        break;
    case Type::PermissionsUsage:
        result = status(kPermissionsUsage);
        break;
    case Type::Undo:
        result = undo_command();
        break;
    case Type::UndoUsage:
        result = status(kUndoUsage);
        break;
    case Type::Compact:
        result = compact_command(command.text);
        break;
    case Type::Init:
        result = init_command();
        break;
    case Type::InitUsage:
        result = status(kInitUsage);
        break;
    case Type::Resume:
    case Type::ResumeDelete:
        if (busy()) {
            result = status(kWaitOrCancel);
        } else if (command.block) {
            result = resume_command(*command.block, command.type == Type::ResumeDelete);
        } else {
            close_answer();
            add_entry(EntryKind::Notice, sessions_text());
            result = outcome(SubmitOutcome::Type::Done, {}, true);
        }
        break;
    case Type::ResumeUsage:
        result = status(kResumeUsage);
        break;
    case Type::Context:
        close_answer();
        add_entry(EntryKind::Notice, context_text());
        result = outcome(SubmitOutcome::Type::Done, {}, true);
        break;
    case Type::ContextUsage:
        result = status(kContextUsage);
        break;
    case Type::Help:
        close_answer();
        add_entry(EntryKind::Notice, code_help_text());
        result = outcome(SubmitOutcome::Type::Done, {}, true);
        break;
    case Type::HelpUsage:
        result = status(kHelpUsage);
        break;
    default:
        if (command.text.empty()) {
            break; // Solo espacios: como la caja vacía del chat (Ignored).
        }
        if (!configured()) {
            result = status(setup_problem());
        } else if (send(text)) {
            result = outcome(SubmitOutcome::Type::Started, {}, true);
        }
        break; // Turno en curso o caja vacía: Ignored, el texto se queda.
    }
    result.command = command.type;
    return result;
}

CommandContext CodeMode::command_context() const {
    CommandContext context;
    context.configured = configured();
    context.busy = busy();
    context.model_locked = session_.model_locked();
    return context;
}

SubmitOutcome CodeMode::compact_command(const std::string& focus) {
    if (busy()) {
        return outcome(SubmitOutcome::Type::Status, std::string{kWaitOrCancel});
    }
    if (!configured()) {
        return outcome(SubmitOutcome::Type::Status, setup_problem());
    }
    return code_->compact(focus)
               ? outcome(SubmitOutcome::Type::Done, {}, true)
               : outcome(SubmitOutcome::Type::Status, "No hay nada nuevo que compactar.", true);
}

CodeMode::FileStamp CodeMode::instructions_stamp() const {
    const std::filesystem::path path = project_.root.path() / "AGENTS.md";
    std::error_code error; // Sin el archivo, los valores de error: también sirven para comparar.
    const auto time = std::filesystem::last_write_time(path, error);
    return {time, std::filesystem::file_size(path, error)};
}

SubmitOutcome CodeMode::init_command() {
    if (busy()) {
        return outcome(SubmitOutcome::Type::Status, std::string{kWaitOrCancel});
    }
    if (!configured()) {
        return outcome(SubmitOutcome::Type::Status, setup_problem());
    }
    if (code_->mode() == code::PermissionMode::Plan) {
        return outcome(SubmitOutcome::Type::Status,
                       "/init escribe AGENTS.md y en modo Plan no se cambia nada: cambia el modo con "
                       "Shift+Tab.");
    }
    const FileStamp before = instructions_stamp();
    if (!send(std::string{kInitPrompt}, std::string{kInitCommand})) {
        return outcome(SubmitOutcome::Type::Ignored);
    }
    init_before_ = before;
    return outcome(SubmitOutcome::Type::Started, {}, true);
}

bool CodeMode::send(const std::string& text, const std::string& shown) {
    if (!configured() || busy() || question_ || !code_->send(text, shown)) {
        return false;
    }
    turn_open_ = true;
    tasks_ = tasks_for_new_turn(std::move(tasks_));
    turn_start_ = entries_.size();
    add_entry(EntryKind::User, shown.empty() ? text : shown);
    user_entry_ = entries_.size() - 1;
    return true;
}

void CodeMode::cancel() {
    code_->cancel();
}

bool CodeMode::busy() const {
    return turn_open_ || code_->busy();
}

code::LoopState CodeMode::state() const {
    return code_->state();
}

bool CodeMode::clear() {
    if (busy()) {
        return false;
    }
    restart(code_->mode(), std::nullopt);
    return true;
}

void CodeMode::restart(code::PermissionMode mode, std::optional<code::OpenedSession> resumed) {
    code_.reset(); // Primero: su hilo de trabajo y sus avisos.
    question_.reset();
    rules_ = load_code_rules(project_.root, code_paths(env_));
    entries_.clear();
    tasks_.clear();
    state_ = code::LoopState::Idle;
    current_tool_.clear();
    tool_entries_.clear();
    answer_.reset();
    user_entry_.reset();
    user_command_.reset();
    turn_start_ = 0;
    unsent_.reset();
    init_before_.reset();
    resumed_notice_.clear();
    if (resumed) {
        const code::ResumedSession& loaded = resumed->resumed;
        if (!loaded.unsent.empty()) {
            // Un !comando nunca queda sin respuesta: si lo dice el archivo, que no corra con Enter.
            unsent_ = (loaded.unsent.starts_with('!') ? " " : "") + md::sanitize(loaded.unsent);
        }
        resumed_notice_ = resumed_notice(loaded.session, now() - loaded.session.updated_at,
                                         session_.config());
    }
    const bool with_record = resumed.has_value();
    code_ = make_code_session(mode, std::move(resumed));
    add_session_entries(with_record);
}

void CodeMode::add_session_entries(bool resumed) {
    add_startup_entries();
    if (resumed) {
        add_record_entries();
        add_entry(EntryKind::Notice, resumed_notice_);
        tasks_ = task_items(code_->todos());
    }
}

void CodeMode::add_compaction(const code::Compaction& compaction) {
    Entry entry;
    entry.kind = EntryKind::Tool;
    entry.tool.state = ToolState::Done;
    entry.tool.summary = compaction_title(compaction);
    entry.tool.result = "Resumen";
    entry.tool.output = compaction.summary.text;
    entries_.push_back(std::move(entry));
}

void CodeMode::add_record_entries() {
    const code::SessionRecord& record = code_->record();
    const code::ToolRegistry registry = code_registry();
    auto compaction = code_->compactions().begin();
    const auto add_compactions = [&](std::size_t at) {
        for (; compaction != code_->compactions().end() && compaction->at <= at; ++compaction) {
            add_compaction(*compaction);
        }
    };
    std::map<std::string, std::size_t> lines; // Id de la llamada → su entrada.
    for (std::size_t at = 1; at < record.messages.size(); ++at) {
        add_compactions(at);
        const Message& message = record.messages[at];
        const code::MessageNote& note = record.notes[at];
        if (message.role == Role::User) {
            add_entry(EntryKind::User, note.shown.empty() ? message.content : note.shown);
            continue;
        }
        if (message.role == Role::Tool) {
            const auto found = lines.find(message.tool_call_id);
            if (found == lines.end()) {
                continue;
            }
            ToolLine& line = entries_[found->second].tool;
            line.state = note.error ? ToolState::Failed : ToolState::Done;
            line.result = note.shown;
            line.output = line.output.empty()
                              ? shown_output(line.tasks ? "todo_write" : "read", message.content,
                                             note.error)
                              : line.output + message.content;
            continue;
        }
        if (!message.content.empty() || !message.reasoning.empty()) {
            add_entry(EntryKind::Assistant, message.content);
            entries_.back().reasoning = message.reasoning;
        }
        for (const ToolCall& call : message.tool_calls) {
            Entry entry;
            entry.kind = EntryKind::Tool;
            entry.tool.summary = registry.summarize(call.name, call.arguments);
            if (entry.tool.summary.empty()) {
                entry.tool.summary = call.name;
            }
            entry.tool.tasks = call.name == "todo_write";
            if (call.name == "bash") {
                entry.tool.command = true;
                entry.tool.output = "$ " + command_of(call.arguments) + "\n";
            }
            if (entry.tool.tasks && !entries_.empty() && entries_.back().tool.tasks) {
                entries_.pop_back(); // Como en vivo: queda la última lista.
            }
            entries_.push_back(std::move(entry));
            lines[call.id] = entries_.size() - 1;
        }
    }
    add_compactions(record.messages.size());
}

code::SessionStore CodeMode::sessions() const {
    return code::SessionStore{code_sessions_dir(code_paths(env_)).value_or(std::string{})};
}

std::int64_t CodeMode::now() const {
    const std::function<std::time_t()>& clock = project_.prompt_options.now;
    return static_cast<std::int64_t>(clock ? clock() : std::time(nullptr));
}

void CodeMode::add_recent_session() {
    std::vector<code::SessionSummary> found = sessions().list(utf8_of(project_.root.path()), 1);
    constexpr std::int64_t kDay = 24 * 60 * 60;
    if (found.empty() || !found.front().problem.empty() ||
        now() - found.front().updated_at > kDay) {
        return;
    }
    add_entry(EntryKind::Notice,
              md::sanitize("Hay una sesión de " + ago(now() - found.front().updated_at) + ": «" +
                           found.front().title + "». /reanudar 1 la abre."));
    listed_ = std::move(found);
}

std::string CodeMode::sessions_text() {
    listed_ = sessions().list(utf8_of(project_.root.path()));
    if (listed_.empty()) {
        return "No hay sesiones guardadas de esta carpeta.";
    }
    std::string text = "Sesiones de esta carpeta:";
    int number = 0;
    for (const code::SessionSummary& session : listed_) {
        text += "\n  " + std::to_string(++number) + ". " + session.title;
        if (!session.problem.empty()) {
            text += " · ilegible: " + session.problem;
            continue;
        }
        text += " · " + ago(now() - session.updated_at) + " · " + session.model + " · " +
                std::to_string(session.messages) +
                (session.messages == 1 ? " mensaje" : " mensajes") +
                (session.id == code_->id() ? " · es esta" : "");
    }
    return md::sanitize(text + "\n/reanudar <número> la abre; /reanudar borrar <número> la borra.");
}

SubmitOutcome CodeMode::resume_command(int number, bool remove) {
    const auto status = [](std::string message) {
        return outcome(SubmitOutcome::Type::Status, std::move(message));
    };
    if (number < 1 || static_cast<std::size_t>(number) > listed_.size()) {
        return status("No hay una sesión con ese número: /reanudar enseña la lista.");
    }
    const code::SessionSummary chosen = listed_[static_cast<std::size_t>(number) - 1];
    if (chosen.id == code_->id()) {
        return status(remove ? "Es la sesión en la que estás; /clear empieza otra."
                             : "Ya estás en esa sesión.");
    }
    if (remove) {
        if (!chosen.problem.empty()) {
            return status("Moss no borra lo que no entiende; bórrala a mano: " +
                          md::sanitize(chosen.title));
        }
        close_answer();
        deleting_ = chosen.id;
        open_question({.kind = CodeQuestion::Kind::Delete,
                       .subject = {},
                       .text = "¿Borrar la sesión «" + md::sanitize(chosen.title) + "»? (s/n)",
                       .options = {},
                       .always = false});
        return outcome(SubmitOutcome::Type::Done, {}, true);
    }
    Result<code::OpenedSession> opened =
        sessions().open(chosen.id, utf8_of(project_.root.path()));
    if (opened.is_error()) {
        return status(md::sanitize(opened.error().message));
    }
    restart(project_.mode, opened.value());
    return outcome(SubmitOutcome::Type::Done, {}, true);
}

CodeStatus CodeMode::status() const {
    CodeStatus status = code_status(code_->mode(), state_,
                                    user_command_ ? std::string_view{} : current_tool_,
                                    session_.config().model);
    const code::Isolation& isolation = code_->isolation();
    if (status.warn && code::commands_available() && !isolation.works() &&
        isolation.state != code::Isolation::State::Checking) {
        status.alert = "Sin aislamiento";
    }
    if (const code::ContextUsage& usage = code_->context(); usage.tokens > 0) {
        status.context = context_percent(usage);
        status.context_level = usage.percent() >= 80   ? CodeStatus::Level::High
                               : usage.percent() >= 60 ? CodeStatus::Level::Warning
                                                       : CodeStatus::Level::Normal;
    }
    return status;
}

std::string CodeMode::context_text() const {
    const code::ContextUsage& usage = code_->context();
    std::string text = "Contexto: " + context_amount(usage) + ".\nVentana: " +
                       grouped(usage.window) + " tokens, ";
    switch (usage.source) {
    case code::WindowSource::Config:
        text += "la que pusiste en la configuración del modelo.";
        break;
    case code::WindowSource::Error:
        text += "la que dijo el servidor al rechazar una petición.";
        break;
    case code::WindowSource::Provider:
        text += "la que anuncia el proveedor.";
        break;
    case code::WindowSource::Default:
        text += "un supuesto: el proveedor no la dice. Puedes ponerla en F2 → Configuración del "
                "modelo.";
        break;
    }
    return text + "\nResultados viejos quitados: " + std::to_string(usage.pruned) +
           ". Veces que se compactó: " + std::to_string(usage.compactions) + ".";
}

std::string CodeMode::title() const {
    return code_title(utf8_of(project_.root.path()), env_.session.home, session_.config().model);
}

bool CodeMode::toggle_tool(std::size_t index) {
    if (index >= entries_.size() || entries_[index].kind != EntryKind::Tool) {
        return false;
    }
    entries_[index].tool.expanded = !entries_[index].tool.expanded;
    return true;
}

bool CodeMode::toggle_last_tool() {
    for (auto entry = entries_.rbegin(); entry != entries_.rend(); ++entry) {
        if (entry->kind == EntryKind::Tool &&
            (!entry->tool.output.empty() || entry->tool.diff != nullptr)) {
            entry->tool.expanded = !entry->tool.expanded;
            return true;
        }
    }
    return false;
}

const std::vector<Message>& CodeMode::history() const {
    return code_->history();
}

const code::CodeSystemPrompt& CodeMode::instructions() const {
    return code_->instructions();
}

OpenedCodeMode open_code_mode(const CommandLine& line, CodeMode::Post post,
                              CodeMode::OnFinished on_finished, bool require_complete) {
    // Primero la configuración: prepara el modo portable, del que dependen las rutas.
    const Result<Config> config = load_startup_config();
    if (config.is_error()) {
        return {nullptr, config.error()};
    }
    CodeModeEnvironment environment = app_code_mode_environment();
    const Result<CodeProject> opened =
        open_code_project(line.folder, code_paths(environment), environment.session.now);
    if (opened.is_error()) {
        return {nullptr, opened.error()};
    }
    CodeProject project = opened.value();
    project.mode = start_mode(line);
    // Antes de crear la CodeSession, que corre git.
    if (require_complete) {
        if (std::optional<ChatError> incomplete = validate_config(config.value())) {
            return {nullptr, std::move(incomplete)};
        }
    }
    std::optional<code::OpenedSession> resumed;
    if (line.resume) {
        const Result<std::optional<code::OpenedSession>> last =
            open_last_session(project.root, code_paths(environment));
        if (last.is_error()) {
            return {nullptr, last.error()};
        }
        resumed = last.value();
    }
    const bool missing = line.resume && !resumed;
    auto mode = std::make_unique<CodeMode>(std::move(environment), config.value(),
                                           std::move(project), std::move(post),
                                           std::move(on_finished), std::move(resumed));
    if (missing) {
        mode->add_notice(std::string{kNoSessions});
    }
    return {std::move(mode), std::nullopt};
}

} // namespace chatbot::cli
