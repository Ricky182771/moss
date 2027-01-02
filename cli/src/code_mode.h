#ifndef CHATBOT_CLI_CODE_MODE_H
#define CHATBOT_CLI_CODE_MODE_H

#include "command_line.h"
#include "approval_keys.h"
#include "commands.h"
#include "conversation.h"
#include "session.h"
#include "task_list.h"

#include "chatbot/code/code_limits.h"
#include "chatbot/code/code_session.h"
#include "chatbot/code/session_store.h"
#include "chatbot/code/project_root.h"
#include "chatbot/code/system_prompt.h"
#include "chatbot/config.h"
#include "chatbot/error.h"
#include "chatbot/result.h"

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

/// La lógica del modo código sin FTXUI (guias/18-moss-code.md, secciones 1 y 9): al modo código
/// lo que Session es al chat. Solo existe con CHATBOT_BUILD_CODE.
namespace chatbot::cli {

/// El modo de permisos en la línea de estado: "Preguntar", "Aceptar ediciones", "Plan" o "Sin
/// preguntar".
[[nodiscard]] std::string_view mode_name(code::PermissionMode mode);
/// El modo con que empieza moss code (--modo y --sin-preguntar).
[[nodiscard]] code::PermissionMode start_mode(const CommandLine& line);
/// Aviso de arranque si AGENTS.md o CLAUDE.md se recortó (moss code -p y la pantalla).
inline constexpr std::string_view kInstructionsTruncated =
    "Aviso: AGENTS.md o CLAUDE.md es demasiado largo y se recortó.";

/// Las carpetas de Moss y los secretos del entorno: lo que necesita abrir un proyecto.
struct CodePaths {
    std::optional<std::string> config_path;      ///< default_config_path().
    std::optional<std::string> credentials_path; ///< default_credentials_path().
    std::optional<std::string> data_dir;         ///< default_data_dir().
    /// <datos>/moss por defecto (default_app_data_dir), aunque CHAT_DATA_DIR mande data_dir a
    /// otra parte: ninguna se puede abrir.
    std::optional<std::string> app_data_dir;
    std::optional<std::string> portable_dir; ///< process_portable_data_dir().
    std::string home; ///< La carpeta personal (HOME o USERPROFILE), para el aviso; vacía si no se sabe.
    /// CHAT_SEARCH_API_KEY: se tapa en lo que va al modelo.
    std::vector<std::string> env_secrets;
    std::shared_ptr<KeyStore> keys{}; ///< process_key_store(). Por defecto, solo el archivo.
};

/// Un proyecto abierto para el modo código.
struct CodeProject {
    code::ProjectRoot root;
    code::CodeLimits limits;       ///< config.json → "code".
    code::SandboxSettings sandbox; ///< config.json → "code"."sandbox".
    /// Reloj, instrucciones personales y si aquí hay comandos.
    code::SystemPromptOptions prompt_options;
    /// Avisos de arranque en español, en orden: carpeta personal y límites ignorados.
    std::vector<std::string> notices;
    code::PermissionMode mode = code::PermissionMode::Ask; ///< start_mode.
};

/// Las herramientas del modo código en este sistema: con bash donde se pueden correr comandos.
[[nodiscard]] code::ToolRegistry code_registry();

/// "Aislamiento: funciona (bubblewrap)…" o por qué no; para /permisos y el arranque de -p.
[[nodiscard]] std::string isolation_text(const code::Isolation& isolation);

/// Las reglas de .moss/ del proyecto, leídas ahora.
struct CodeRules {
    code::PermissionSettings settings;
    bool trusted = false; ///< El usuario ya aceptó sus reglas allow (o no hay ninguna).

    [[nodiscard]] code::PermissionEngine engine() const {
        return code::PermissionEngine{settings, trusted};
    }
};
[[nodiscard]] CodeRules load_code_rules(const code::ProjectRoot& root, const CodePaths& paths);

/// Dónde se recuerda la confianza: code/trust.json en la carpeta de datos de Moss (app_data_dir)
/// o, si CHAT_DATA_DIR la cambió, en esa. nullopt si no hay ninguna.
[[nodiscard]] std::optional<std::string> code_trust_file(const CodePaths& paths);

/// Dónde se guardan las sesiones: code/sessions, junto a trust.json. nullopt si no hay carpeta.
[[nodiscard]] std::optional<std::string> code_sessions_dir(const CodePaths& paths);

/// Lo de --continuar: la última sesión de root, o vacía si no hay ninguna. Error si está abierta en
/// otra terminal.
[[nodiscard]] Result<std::optional<code::OpenedSession>>
open_last_session(const code::ProjectRoot& root, const CodePaths& paths);
/// Lo que dice --continuar cuando no hay ninguna.
inline constexpr std::string_view kNoSessions =
    "No hay sesiones guardadas de esta carpeta: empieza una nueva.";
/// Lo que se avisa al reanudar session, guardada hace elapsed segundos.
[[nodiscard]] std::string resumed_notice(const code::StoredSession& session, std::int64_t elapsed,
                                         const Config& config);

/// Las filas de change para dibujarlo: cada línea sin secrets (hide_secret) y con los controles y
/// los caracteres de dirección a la vista ("\x1B", "\u202E"): lo que se aprueba es lo que se ve.
[[nodiscard]] std::shared_ptr<const std::vector<DiffRow>>
diff_rows(const code::PreparedChange& change, const std::vector<std::string>& secrets);
/// Las líneas de command para la pregunta, completas y numeradas, con visible() como las de un
/// cambio: nada puede esconderse.
[[nodiscard]] std::shared_ptr<const std::vector<DiffRow>>
command_rows(const std::string& command, const std::vector<std::string>& secrets);
/// "Editar src/util.cpp", con la ruta real: la que pidió el modelo puede ser un enlace.
[[nodiscard]] std::string change_summary(const code::ToolCallInfo& call,
                                         const code::PreparedChange& change);
/// "+12 −3"; un archivo nuevo, "+12".
[[nodiscard]] std::string change_counts(const code::PreparedChange& change);

/// El arranque que comparten moss code -p y la pantalla: la carpeta (folder o, vacía, la actual)
/// con ProjectRoot::open y las carpetas de Moss bloqueadas, el aviso si es la carpeta personal,
/// los límites de config.json e instrucciones personales (junto a config.json). El error de
/// ProjectRoot::open (Config) si no se puede abrir.
[[nodiscard]] Result<CodeProject> open_code_project(const std::string& folder,
                                                    const CodePaths& paths,
                                                    std::function<std::time_t()> now);

/// Lo que no debe llegar al modelo: la key del modelo, las del entorno y todas las
/// guardadas que se pudieron leer (la búsqueda, otros proveedores y cualquier otra). Sin vacíos ni repetidos.
[[nodiscard]] std::vector<std::string> code_secrets(const Config& config, const CodePaths& paths);

/// La carpeta de datos de la app por defecto, sin CHAT_DATA_DIR: el padre de las conversaciones.
[[nodiscard]] std::optional<std::string> default_app_data_dir();
/// HOME o, si falta, USERPROFILE (Windows); vacía si no hay ninguna.
[[nodiscard]] std::string personal_home();

/// "AGENTS.md cargado", "CLAUDE.md cargado" o "Sin AGENTS.md en esta carpeta".
[[nodiscard]] std::string instructions_notice(code::ProjectInstructions project);

/// El centro de la línea de estado: "Pensando…" (Requesting, Checking), "Leyendo…" (read),
/// "Buscando…" (glob, grep), "Anotando tareas…" (todo_write), "Editando…" (edit), "Escribiendo…"
/// (write), "Ejecutando…" (otra herramienta),
/// "Esperando aprobación…", "Compactando…" y vacío en Idle. tool: la herramienta en curso.
[[nodiscard]] std::string code_activity(code::LoopState state, std::string_view tool);

/// "Contexto compactado: 82 % → 14 %".
[[nodiscard]] std::string compaction_title(const code::Compaction& compaction);

/// Lo que dice la línea de estado del modo código.
struct CodeStatus {
    std::string mode;     ///< mode_name.
    bool warn = false;    ///< Sin preguntar: el modo va en el color de error.
    std::string activity; ///< code_activity.
    std::string model;    ///< El de la configuración; vacío sin configurar.
    std::string alert{};  ///< "Sin aislamiento", en Sin preguntar sin bwrap; con el modo.
    std::string context{}; ///< context_percent; vacío antes de la primera petición.
    enum class Level { Normal, Warning, High };
    Level context_level = Level::Normal; ///< Warning desde el 60 %, High desde el 80 %.
};
/// "18 %", o "~18 %" si es una estimación.
[[nodiscard]] std::string context_percent(const code::ContextUsage& usage);
/// "18 % (23 400 tokens)", con "~" en los dos números si es una estimación.
[[nodiscard]] std::string context_amount(const code::ContextUsage& usage);
[[nodiscard]] CodeStatus code_status(code::PermissionMode mode, code::LoopState state,
                                     std::string_view tool, std::string_view model);

/// Una pregunta que espera respuesta: todo evento es de ella (approval_keys.h).
struct CodeQuestion {
    enum class Kind {
        Trust,  ///< ¿Confiar en las reglas del proyecto? Solo sí o no.
        Change, ///< ¿Aplicar este cambio?
        Plan,   ///< ¿Empezar con este plan?
        Command, ///< ¿Ejecutar este comando? always dice si [t] vale.
        Tool,   ///< Otra herramienta.
        Delete, ///< ¿Borrar esta sesión? Solo sí o no.
    };
    Kind kind = Kind::Change;
    std::size_t number = 0; ///< Distinto en cada pregunta (ApprovalGuard).
    std::string subject;    ///< "Editar src/util.cpp  +1 −1"; puede ir vacío. Texto externo.
    std::string text;       ///< "¿Aplicar este cambio?"
    std::vector<std::string> options; ///< "[s] Sí"…
    std::string warning{}; ///< Por qué hay que leerlo con cuidado; puede ir vacío.
    bool always = true;    ///< Si [t] es una respuesta.

    /// true si un "no" no lleva motivo: no se le contesta al modelo.
    [[nodiscard]] bool yes_no() const { return kind == Kind::Trust || kind == Kind::Delete; }
};

/// "Moss Code — <carpeta> — <modelo>", la carpeta con "~" (display_path con home, que en
/// Windows va vacía: ruta completa); sin modelo, sin la última parte.
[[nodiscard]] std::string code_title(const std::string& folder, const std::string& home,
                                     std::string_view model);

/// El aviso de /ayuda: las teclas del modo código y sus comandos de kCommands, uno por línea.
[[nodiscard]] std::string code_help_text();

/// Lo que CodeMode necesita del mundo, inyectable para las pruebas.
struct CodeModeEnvironment {
    /// El de la Session de apoyo (configuración, make_client, reloj y home de display_home).
    /// Sus config_path, credentials_path, data_dir y env (las CHAT_* secretas) también arman
    /// los CodePaths.
    SessionEnvironment session;
    std::optional<std::string> app_data_dir; ///< default_app_data_dir().
    std::optional<std::string> portable_dir; ///< process_portable_data_dir().
    std::string home;                        ///< personal_home(), para el aviso.
    /// ask_context_window. Vacía (pruebas): no se pregunta.
    std::function<std::optional<std::size_t>(const Config&, const CancelToken&)> find_window{};
};

/// La ventana del modelo de config, preguntada a su proveedor con un cliente propio.
[[nodiscard]] std::optional<std::size_t> ask_context_window(const Config& config,
                                                            const CancelToken& cancel);
/// El ModelInfo de config; find_window puede ir vacía.
[[nodiscard]] code::ModelInfo model_info(
    const Config& config,
    const std::function<std::optional<std::size_t>(const Config&, const CancelToken&)>& find_window);

/// Los CodePaths de environment.
[[nodiscard]] CodePaths code_paths(const CodeModeEnvironment& environment);

/// CodeModeEnvironment con el sistema real (app_session_environment y lo demás).
[[nodiscard]] CodeModeEnvironment app_code_mode_environment();

/// El modo código. Se usa solo desde el hilo de la interfaz. Es dueño de una code::CodeSession
/// y traduce sus avisos a las entradas, las tareas y el estado que dibuja la pantalla. Tiene una
/// Session solo para la configuración (F2, /model): nunca envía ni guarda conversación por ella,
/// y la configuración vigente es siempre session().config(). En disco solo
/// escribe la confianza en las reglas y lo que quita /permisos.
class CodeMode {
public:
    using Post = code::CodeSession::Post;
    /// Terminó un turno (ya con sus entradas). restored: si no llegó nada al modelo, el texto
    /// para regresar a la caja (como Session::Finished::restored); si no, nullopt. Corre dentro
    /// de un aviso de la CodeSession: desde aquí no se llama a clear().
    using OnFinished = std::function<void(std::optional<std::string> restored)>;

    /// initial: la de load_startup_config (puede faltar la key o el modelo: entonces la
    /// CodeSession queda sin cliente y configured() es false). Crea la CodeSession (corre git
    /// hasta 3 s) y las entradas de arranque.
    /// resumed: la sesión que sigue (--continuar).
    CodeMode(CodeModeEnvironment environment, Config initial, CodeProject project, Post post,
             OnFinished on_finished = {}, std::optional<code::OpenedSession> resumed = {});
    ~CodeMode();

    CodeMode(const CodeMode&) = delete;
    CodeMode& operator=(const CodeMode&) = delete;
    CodeMode(CodeMode&&) = delete;
    CodeMode& operator=(CodeMode&&) = delete;

    // --- Configuración ---
    /// La Session de apoyo, para SettingsScreen y ModelPicker. Solo su configuración.
    [[nodiscard]] Session& session() { return session_; }
    [[nodiscard]] bool configured() const { return session_.configured(); }
    /// Lo que se muestra sin configuración (Session::setup_problem).
    [[nodiscard]] std::string setup_problem() const { return session_.setup_problem(); }
    /// Después de guardar en F2 o cambiar con /model: el cliente y los secretos se rehacen desde
    /// session().config() para el siguiente turno; el historial se conserva. Si cambió el
    /// proveedor o el modelo, una entrada Notice con el aviso de Session ("Ahora se usa …").
    /// false, sin cambiar nada, con un turno en curso (la pantalla no abre F2 ni /model
    /// entonces); false sin configuración completa.
    bool config_changed();

    // --- Turno ---
    /// Lo que hace Enter con el texto de la caja, comandos incluidos (parse_command con
    /// CommandMode::Code; los del chat son texto normal). Como Session::submit: Started,
    /// Ignored (turno en curso o caja vacía), Status (el texto se queda), Done (/clear, /ayuda o
    /// /model que cambió, ya con su entrada) u OpenModelPicker (/model sin modelo).
    [[nodiscard]] SubmitOutcome submit(const std::string& text);
    /// Para el menú de "/": configured, busy y model_locked.
    [[nodiscard]] CommandContext command_context() const;
    /// Empieza un turno. false (sin entrada nueva) sin configuración, con un turno en curso o
    /// con el texto vacío.
    /// shown: lo que se ve en lugar de text (/init); vacío, text.
    [[nodiscard]] bool send(const std::string& text, const std::string& shown = {});
    /// La pregunta abierta, o nullopt.
    [[nodiscard]] const std::optional<CodeQuestion>& question() const { return question_; }
    /// La contesta. reason: con No, lo que se le dice al modelo. Ignore, o Always en la de
    /// confianza, no hacen nada.
    void answer(ApprovalKey key, const std::string& reason = {});
    /// Shift+Tab: Preguntar, Aceptar ediciones, Plan (y Sin preguntar, si arrancó así). Nada con
    /// una pregunta abierta.
    void next_mode();

    /// Esc: cancela la petición o la herramienta en curso; el turno termina limpio.
    void cancel();
    /// true desde send() hasta que se procesa el fin del turno (on_turn_end), aunque el motor ya
    /// esté en Idle: F2, /model, clear() y otro send() esperan.
    [[nodiscard]] bool busy() const;
    [[nodiscard]] code::LoopState state() const;
    /// /clear: sesión nueva en la misma carpeta y con el mismo modo, con las instrucciones y las
    /// reglas leídas otra vez y las entradas de arranque. false con un turno en curso. Nunca desde un aviso del
    /// observador de la CodeSession (la destruye): la pantalla lo llama desde la caja.
    bool clear();
    /// Un aviso más en la pantalla.
    void add_notice(std::string text) { add_entry(EntryKind::Notice, std::move(text)); }
    /// El mensaje sin respuesta de la sesión que se acaba de reanudar, para la caja; una sola vez.
    [[nodiscard]] std::optional<std::string> take_unsent() {
        return std::exchange(unsent_, std::nullopt);
    }

    // --- Pantalla ---
    [[nodiscard]] const std::vector<Entry>& entries() const { return entries_; }
    /// La lista de tareas visible (vacía: escondida).
    [[nodiscard]] const std::vector<TaskItem>& tasks() const { return tasks_; }
    [[nodiscard]] CodeStatus status() const;
    [[nodiscard]] std::string title() const;
    /// Clic en la línea del pensamiento de la entrada index, y Ctrl+T (todas).
    void toggle_reasoning(std::size_t index) { chatbot::cli::toggle_reasoning(entries_, index); }
    void toggle_all_reasoning() { chatbot::cli::toggle_all_reasoning(entries_); }
    /// Clic en la línea ● de la entrada index: abre o cierra su salida. false si no es Tool.
    bool toggle_tool(std::size_t index);
    /// Ctrl+O: abre o cierra la salida de la última herramienta con salida. false si no hay.
    bool toggle_last_tool();

    // --- Para las pruebas y el diagnóstico ---
    [[nodiscard]] const std::vector<Message>& history() const;
    [[nodiscard]] const code::CodeSystemPrompt& instructions() const;

private:
    [[nodiscard]] std::unique_ptr<code::CodeSession>
    make_code_session(code::PermissionMode mode, std::optional<code::OpenedSession> resumed);
    /// Cierra la sesión y abre otra, nueva o guardada, con todo leído otra vez.
    void restart(code::PermissionMode mode, std::optional<code::OpenedSession> resumed);
    /// Las entradas de la sesión que abre: las de arranque y lo que ya había pasado.
    void add_session_entries(bool resumed);
    void add_record_entries();
    void add_compaction(const code::Compaction& compaction);
    [[nodiscard]] SubmitOutcome init_command();
    [[nodiscard]] SubmitOutcome compact_command(const std::string& focus);
    /// Fecha y tamaño de un archivo; sin él, los de error.
    using FileStamp = std::pair<std::filesystem::file_time_type, std::uintmax_t>;
    [[nodiscard]] FileStamp instructions_stamp() const;
    /// "Hay una sesión de hace 2 h": la última de esta carpeta, si es de las últimas 24 horas.
    void add_recent_session();
    [[nodiscard]] code::SessionStore sessions() const;
    [[nodiscard]] std::int64_t now() const;
    [[nodiscard]] std::string sessions_text();
    /// /reanudar <number> y /reanudar borrar <number>.
    [[nodiscard]] SubmitOutcome resume_command(int number, bool remove);
    [[nodiscard]] code::CodeObserver observer();
    void add_startup_entries();
    void add_entry(EntryKind kind, std::string text);
    /// Cierra la respuesta del asistente en curso: lo que llegue después va en otra entrada.
    void close_answer();
    /// La entrada Tool de la llamada index de la respuesta en curso, creándola si hace falta.
    Entry& tool_entry(std::size_t index, const std::string& name);

    void on_delta(StreamDelta::Kind kind, const std::string& text);
    void on_state(code::LoopState state);
    /// Abre la pregunta de la aprobación pendiente, con su cambio o su plan en las entradas.
    void ask_approval();
    /// Las entradas de las reglas y, si hay allow sin aceptar, la pregunta de confianza.
    void add_rules_entries();
    void open_question(CodeQuestion question);
    [[nodiscard]] std::string permissions_text() const;
    [[nodiscard]] SubmitOutcome permissions_command(std::optional<int> remove);
    [[nodiscard]] SubmitOutcome undo_command();
    /// Lo que dice /contexto.
    [[nodiscard]] std::string context_text() const;
    /// "!git status": corre un comando del usuario.
    [[nodiscard]] SubmitOutcome user_command(const std::string& command);
    /// La línea ● del comando en curso, del modelo o del usuario; nullptr si no hay.
    [[nodiscard]] ToolLine* command_line();
    void on_turn_end(const code::TurnOutcome& outcome);

    CodeModeEnvironment env_;
    CodeProject project_;
    Post post_;
    OnFinished on_finished_;
    Session session_;
    std::vector<Entry> entries_;
    std::vector<TaskItem> tasks_;
    CodeRules rules_;
    std::vector<code::SessionSummary> listed_; ///< La última lista que se enseñó.
    /// AGENTS.md antes del /init en curso (fecha y tamaño), para saber si cambió.
    std::optional<FileStamp> init_before_;
    std::string deleting_;                     ///< La sesión de la pregunta Delete.
    std::optional<std::string> unsent_;
    /// Para el aviso de la sesión que se reanuda, que sale después de sus entradas.
    std::string resumed_notice_;
    std::optional<CodeQuestion> question_;
    std::size_t questions_ = 0; ///< Cuántas se han abierto.
    code::LoopState state_ = code::LoopState::Idle;
    std::string current_tool_; ///< Nombre de la herramienta en curso (on_tool_ready).
    std::size_t current_call_ = 0;            ///< Su índice, para tool_entries_.
    std::optional<std::size_t> user_command_; ///< Entrada del "!comando" en curso.
    /// Índice de llamada → entrada, de la respuesta en curso.
    std::map<std::size_t, std::size_t> tool_entries_;
    std::optional<std::size_t> answer_;     ///< Entrada del asistente que sigue llegando.
    std::optional<std::size_t> user_entry_; ///< Entrada del mensaje del turno en curso.
    std::size_t turn_start_ = 0;            ///< Primera entrada del turno en curso.
    /// De send() a on_turn_end. El motor pasa a Idle antes de que llegue su on_turn_end (va por
    /// post): en ese hueco una tecla ya en la cola no debe ver el turno cerrado.
    bool turn_open_ = false;
    /// El proveedor y el modelo del cliente (Session::model) de la última config_changed o
    /// del arranque.
    std::string shown_provider_;
    std::string shown_model_;
    /// Al final: se destruye primero (sus avisos apuntan a lo de arriba).
    std::unique_ptr<code::CodeSession> code_;
};

/// open_code_mode: el modo o por qué no se pudo abrir.
struct OpenedCodeMode {
    std::unique_ptr<CodeMode> mode;
    /// load_startup_config, open_code_project o, con require_complete, validate_config.
    std::optional<ChatError> error;
};

/// El modo código con el sistema real: load_startup_config, app_code_mode_environment y
/// open_code_project con line.folder (vacía: la actual) y start_mode(line). require_complete (sin terminal no hay F2):
/// que falte la key o el modelo es error, antes de crear la CodeSession.
[[nodiscard]] OpenedCodeMode open_code_mode(const CommandLine& line, CodeMode::Post post,
                                            CodeMode::OnFinished on_finished,
                                            bool require_complete);

} // namespace chatbot::cli

#endif // CHATBOT_CLI_CODE_MODE_H
