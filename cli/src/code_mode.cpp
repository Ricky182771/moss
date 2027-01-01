#include "code_mode.h"

#include "app_startup.h"
#include "command_parser.h"
#include "conversation_store.h"
#include "downloads.h"

#include "chatbot/credentials.h"
#include "chatbot/hide_secret.h"
#include "chatbot/markdown/markdown.h"
#include "chatbot/platform.h"
#include "chatbot/providers.h"
#include "chatbot/utf8.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <iterator>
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

constexpr std::array<KeyHelp, 11> kCodeKeys{{
    {"Enter", "envía el mensaje"},
    {"\\ + Enter o Alt+Enter", "salto de línea"},
    {"Esc", "detiene el turno (antes cierra el menú abierto)"},
    {"Shift+Tab", "cambia el modo: preguntar, aceptar ediciones o plan"},
    {"s, t, n", "contestan una pregunta: sí, sí a todas las ediciones, no (y por qué)"},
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

/// La salida de una herramienta para la pantalla: el aviso de read, que el modelo lee en inglés,
/// en español.
std::string shown_output(const code::ToolCallInfo& call, const code::ToolResult& result) {
    constexpr std::string_view kShowing = "\n(Showing lines ";
    const std::size_t at = result.text.rfind(kShowing);
    if (call.name != "read" || result.is_error() || at == std::string::npos ||
        !result.text.ends_with(".)")) {
        return result.text;
    }
    // "1-125 of 654. Use offset=126 to continue.)"
    std::string range = result.text.substr(at + kShowing.size());
    range.resize(std::min(range.size(), range.find(". ")));
    const std::size_t dash = range.find('-');
    const std::size_t of = range.find(" of ");
    if (dash == std::string::npos || of == std::string::npos || dash > of) {
        return result.text;
    }
    return result.text.substr(0, at) + "\n(Líneas " + range.substr(0, dash) + "–" +
           range.substr(dash + 1, of - dash - 1) + " de " + range.substr(of + 4) + ")";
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
                             "podrá leer todo lo que hay en ella.");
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
    return CodeProject{root.value(), limits, std::move(prompt_options), std::move(notices)};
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
    if (paths.credentials_path.has_value()) {
        // Ilegible o con permisos abiertos: sin esas keys (la app tampoco las usa).
        const Result<Credentials> stored = load_credentials(*paths.credentials_path);
        if (!stored.is_error()) {
            for (const auto& [name, key] : stored.value().keys) {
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

std::string code_activity(code::LoopState state, std::string_view tool) {
    switch (state) {
    case code::LoopState::Idle:
        return {};
    case code::LoopState::Requesting:
    case code::LoopState::Checking:
        return "Pensando…";
    case code::LoopState::AwaitingApproval:
        return "Esperando aprobación…";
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

CodeStatus code_status(code::PermissionMode mode, code::LoopState state, std::string_view tool,
                       std::string_view model) {
    return CodeStatus{std::string{mode_name(mode)}, mode == code::PermissionMode::NoQuestions,
                      code_activity(state, tool), std::string{model}};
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
    };
    if (session.env) {
        for (const char* name : {"CHAT_SEARCH_API_KEY", "CHAT_TELEGRAM_TOKEN"}) {
            paths.env_secrets.emplace_back(session.env(name));
        }
    }
    return paths;
}

CodeModeEnvironment app_code_mode_environment() {
    return CodeModeEnvironment{
        .session = app_session_environment(),
        .app_data_dir = default_app_data_dir(),
        .portable_dir = process_portable_data_dir(),
        .home = personal_home(),
    };
}

// --- CodeMode ---

CodeMode::CodeMode(CodeModeEnvironment environment, Config initial, CodeProject project,
                   Post post, OnFinished on_finished)
    : env_(std::move(environment)), project_(std::move(project)), post_(std::move(post)),
      on_finished_(std::move(on_finished)),
      // Nunca envía: su OnFinished no llega.
      session_(env_.session, std::move(initial), post_, [](Session::Finished) {}),
      shown_provider_(session_.config().provider), shown_model_(session_.model()) {
    rules_ = load_code_rules(project_.root, code_paths(env_));
    code_ = make_code_session(project_.mode);
    add_startup_entries();
}

CodeMode::~CodeMode() = default;

std::unique_ptr<code::CodeSession> CodeMode::make_code_session(code::PermissionMode mode) {
    const Config& config = session_.config();
    std::unique_ptr<ChatClient> client;
    if (session_.configured()) {
        client = env_.session.make_client(config);
    }
    return std::make_unique<code::CodeSession>(
        code::CodeSessionEnvironment{
            .root = project_.root,
            .client = std::move(client),
            .prompt_options = project_.prompt_options,
            .secrets = code_secrets(config, code_paths(env_)),
            .limits = project_.limits,
            .permissions = rules_.engine(),
            .mode = mode,
            .no_questions = project_.mode == code::PermissionMode::NoQuestions,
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
                   .options = {}});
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
        line.diff = diff_rows(*pending->change, code_secrets(session_.config(), code_paths(env_)));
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
        add_entry(EntryKind::Assistant, pending->plan); // En Markdown.
    } else {
        question.kind = CodeQuestion::Kind::Tool;
        question.subject = line.summary;
        question.text = "¿Ejecutarla?";
        question.options = {"[s] Sí", "[n] No, y decirle qué hacer"};
    }
    open_question(std::move(question));
}

void CodeMode::answer(ApprovalKey key, const std::string& reason) {
    if (!question_ || key == ApprovalKey::Ignore) {
        return;
    }
    const CodeQuestion::Kind kind = question_->kind;
    if (kind == CodeQuestion::Kind::Trust) {
        if (key == ApprovalKey::Always) {
            return;
        }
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
    if (kind == CodeQuestion::Kind::Tool && key == ApprovalKey::Always) {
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
        if (rule.text.starts_with("bash")) {
            text += " · sin efecto: todavía no hay comandos";
        } else if (!rule.deny && rules_.settings.broken) {
            text += " · ignorada: hay un error en las reglas";
        } else if (!rule.deny && !rules_.trusted) {
            text += " · ignorada: no la has aceptado (/clear vuelve a preguntar)";
        }
    }
    if (rules_.settings.rules.empty()) {
        text += " ninguna (.moss/settings.json y .moss/settings.local.json)";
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
    if (!report || report->nothing()) {
        return outcome(SubmitOutcome::Type::Status, "No hay cambios que deshacer.", true);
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
        if (result.change != nullptr) {
            line.summary = change_summary(call, *result.change);
        }
        if (result.change != nullptr && line.diff == nullptr) {
            line.diff = diff_rows(*result.change,
                                  code_secrets(session_.config(), code_paths(env_)));
        }
    };
    callbacks.on_todos = [this](const std::vector<code::TodoItem>& todos) {
        tasks_ = task_items(todos);
    };
    callbacks.on_state = [this](code::LoopState state) { on_state(state); };
    callbacks.on_notice = [this](const std::string& notice) {
        close_answer();
        add_entry(EntryKind::Notice, notice);
    };
    callbacks.on_turn_end = [this](const code::TurnOutcome& outcome) { on_turn_end(outcome); };
    return callbacks;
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
    if (on_finished_) {
        on_finished_(std::move(restored));
    }
}

bool CodeMode::config_changed() {
    if (busy()) {
        return false;
    }
    const Config& config = session_.config();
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
        }
    }
    if (!session_.configured()) {
        return false;
    }
    return code_->set_client(env_.session.make_client(config),
                             code_secrets(config, code_paths(env_)));
}

SubmitOutcome CodeMode::submit(const std::string& text) {
    using Type = ParsedCommand::Type;
    const auto status = [](std::string_view message) {
        return outcome(SubmitOutcome::Type::Status, std::string{message});
    };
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

bool CodeMode::send(const std::string& text) {
    if (!configured() || busy() || question_ || !code_->send(text)) {
        return false;
    }
    turn_open_ = true;
    tasks_ = tasks_for_new_turn(std::move(tasks_));
    turn_start_ = entries_.size();
    add_entry(EntryKind::User, text);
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
    const code::PermissionMode mode = code_->mode();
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
    turn_start_ = 0;
    code_ = make_code_session(mode);
    add_startup_entries();
    return true;
}

CodeStatus CodeMode::status() const {
    return code_status(code_->mode(), state_, current_tool_, session_.config().model);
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
    return {std::make_unique<CodeMode>(std::move(environment), config.value(), std::move(project),
                                       std::move(post), std::move(on_finished)),
            std::nullopt};
}

} // namespace chatbot::cli
