#ifndef CHATBOT_CODE_CODE_SESSION_H
#define CHATBOT_CODE_CODE_SESSION_H

#include "chatbot/chat_client.h"
#include "chatbot/code/code_limits.h"
#include "chatbot/code/context_usage.h"
#include "chatbot/code/permissions.h"
#include "chatbot/code/project_root.h"
#include "chatbot/code/sandbox.h"
#include "chatbot/code/session_record.h"
#include "chatbot/code/session_store.h"
#include "chatbot/code/system_prompt.h"
#include "chatbot/code/tool.h"
#include "chatbot/code/undo.h"
#include "chatbot/error.h"
#include "chatbot/types.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace chatbot::code {

/// Estado del ciclo del agente (guias/18-moss-code.md, sección 2).
enum class LoopState {
    Idle,             ///< Sin turno: send() acepta un mensaje.
    Requesting,       ///< Petición al modelo, en el hilo de trabajo.
    Checking,         ///< Decidiendo el permiso de una llamada, o preparando su cambio.
    Running,          ///< Herramienta en el hilo de trabajo.
    AwaitingApproval, ///< Esperando respond_approval; pending_approval() dice qué llamada.
    Compacting,       ///< El modelo resume lo viejo, en el hilo de trabajo.
};

/// Por qué terminó un turno.
enum class TurnEnd {
    Answered,      ///< Respuesta final sin llamadas (TurnOutcome::answer).
    Error,         ///< Error del modelo, o respuesta sin texto ni llamadas (TurnOutcome::error).
    Cancelled,     ///< cancel().
    StepLimit,     ///< CodeLimits::max_steps peticiones en el turno.
    RepeatedCalls, ///< La misma llamada CodeLimits::max_repeated_calls veces seguidas.
    InvalidCalls,  ///< CodeLimits::max_invalid_calls llamadas inválidas seguidas.
    ContextFull,   ///< Ni compactando cabe: la ventana es muy chica para la tarea.
};

/// La respuesta a una llamada que espera aprobación.
enum class ApprovalDecision {
    Allow,       ///< Aplica el cambio; con un plan, empieza en modo Preguntar.
    /// Lo mismo, y la sesión pasa a Aceptar ediciones. Con un comando, agrega CommandRequest::rules
    /// a .moss/settings.local.json y el modo no cambia.
    AllowAlways,
    Reject,      ///< No se aplica y el turno sigue; con un plan, se sigue planeando.
};

/// Una llamada del modelo, para la pantalla.
struct ToolCallInfo {
    std::size_t index = 0; ///< Su lugar en la respuesta (el de ToolCallStarted).
    std::string id;
    std::string name;    ///< El que quedó en el historial (un nombre inválido, cambiado).
    std::string label;   ///< "Leer"; vacío si la herramienta no existe.
    std::string summary; ///< ToolRegistry::summarize. Texto del modelo: md::sanitize al dibujar.
};

enum class ApprovalKind {
    Edit,   ///< Cambiar un archivo que existe (change).
    Create, ///< Crear un archivo (change).
    Plan,   ///< El plan de exit_plan_mode (plan).
    Command, ///< Un comando de bash (command).
    Other,  ///< Una herramienta que no cambia archivos.
};

/// El comando que pide correr el modelo. Su texto no viene limpio: hay que enseñarlo completo y sin
/// que nada se esconda.
struct CommandRequest {
    std::string command;
    std::string description; ///< Lo que dice el modelo que hace.
    std::string warning;     ///< PermissionDecision::warning: por qué hay que leerlo con cuidado.
    std::vector<std::string> rules; ///< PermissionDecision::offers; vacía: no se ofrece.
};

/// La pregunta que espera respuesta.
struct PendingApproval {
    ToolCallInfo call;
    ApprovalKind kind = ApprovalKind::Other;
    /// Exactamente lo que se va a escribir. Trae las keys sin ocultar (ToolResult::change).
    std::shared_ptr<const PreparedChange> change{};
    std::string plan{}; ///< En Markdown, sin keys. Texto del modelo: md::sanitize al dibujar.
    std::optional<CommandRequest> command{};
};

/// Cómo terminó un turno.
struct TurnOutcome {
    TurnEnd reason = TurnEnd::Answered;
    std::string answer;             ///< Answered: la respuesta final.
    std::optional<ChatError> error; ///< Error: el del modelo.
    /// Si la primera petición del turno se canceló o falló (sin ningún asistente guardado), el
    /// mensaje del usuario sale del historial, como en Session: nunca quedan dos User seguidos
    /// (plantillas estrictas responden 400). Aquí regresa, para la caja; vacío en los demás casos.
    std::string unsent_input{};
};

/// Avisos a la interfaz. Siempre corren en el hilo de la interfaz, por post y en el orden en que
/// pasaron, nunca dentro de una llamada a CodeSession: desde ellos se puede llamar a send, cancel
/// o respond_approval. Cualquiera puede ir vacío. Lo que traen del modelo (texto, nombres,
/// resúmenes, display) se pasa por md::sanitize al dibujar.
struct CodeObserver {
    /// Texto (Content) o pensamiento (Reasoning) conforme llega.
    std::function<void(StreamDelta::Kind kind, const std::string& text)> on_delta;
    /// Empezó a llegar una llamada (ToolCallStarted): su índice y el nombre que mandó el modelo.
    std::function<void(std::size_t index, const std::string& name)> on_tool_call_started;
    /// Una llamada está lista: antes de revisar su permiso y de ejecutarla.
    std::function<void(const ToolCallInfo& call)> on_tool_ready;
    /// Una llamada recibió su resultado: también rechazada, cancelada o sin ejecutar.
    std::function<void(const ToolCallInfo& call, const ToolResult& result)> on_tool_result;
    /// Las últimas líneas de la salida del comando en curso, sin keys, y el tiempo que lleva
    /// ("12 s"): del modelo (bash) o del usuario. Como mucho 10 veces por segundo.
    std::function<void(const std::vector<std::string>& lines, const std::string& elapsed)>
        on_command_output;
    /// Terminó un comando del usuario (run_command).
    std::function<void(const ToolResult& result)> on_user_command;
    /// Ya se sabe si los comandos se pueden aislar.
    std::function<void(const Isolation& isolation)> on_isolation;
    /// Cambió la lista de tareas (todo_write).
    std::function<void(const std::vector<TodoItem>& todos)> on_todos;
    std::function<void(LoopState state)> on_state;
    /// Cambió cuánto contexto va, o la ventana.
    std::function<void(const ContextUsage& usage)> on_context;
    /// Se compactó: lo viejo ya no se manda, y compaction trae el resumen que va en su lugar.
    std::function<void(const Compaction& compaction)> on_compaction;
    /// Aviso en español para el usuario (por qué se detuvo el turno).
    std::function<void(const std::string& notice)> on_notice;
    /// Fin del turno, después de su último on_state(Idle).
    std::function<void(const TurnOutcome& outcome)> on_turn_end;
};

/// Lo que CodeSession necesita del mundo, inyectable para las pruebas. root va primero porque no
/// tiene valor por defecto: se arma con inicializadores designados.
struct CodeSessionEnvironment {
    ProjectRoot root;
    /// El cliente del modelo (CurlTransport en la app); obligatorio para send().
    std::unique_ptr<ChatClient> client{};
    ToolRegistry registry = ToolRegistry::standard();
    /// Para build_code_system_prompt (reloj, instrucciones personales, git). Su run_process es
    /// también el de las herramientas (git y rg).
    SystemPromptOptions prompt_options{};
    /// Se ocultan en todo resultado de herramienta (hide_secret): la key del modelo y las demás.
    std::vector<std::string> secrets{};
    CodeLimits limits{};
    PermissionEngine permissions{};
    PermissionMode mode = PermissionMode::Ask; ///< El modo con que empieza la sesión.
    bool no_questions = false; ///< set_mode acepta NoQuestions (--sin-preguntar).
    /// false (moss code -p): lo que haya que preguntar se rechaza sin esperar.
    bool interactive = true;
    /// El aislamiento de los comandos (registry con bash) y la carpeta personal, que tapa en parte.
    SandboxSettings sandbox{};
    std::string home{};
    ModelInfo model{};        ///< El de client.
    std::string trust_file{}; ///< Para las reglas que agrega AllowAlways; vacía: no se recuerdan.
    /// Dónde se guarda la sesión (SessionStore), después de cada mensaje y desde la primera
    /// respuesta del modelo; vacía: no se guarda.
    std::string sessions_dir{};
    /// La sesión que se reanuda. No trae modo, reglas ni archivos leídos: eso empieza de nuevo.
    std::optional<OpenedSession> resumed{};
};

class AgentLoop;

/// Una sesión del modo código: al modo código lo que Session es al chat. Se usa solo desde el
/// hilo de la interfaz. Arma las instrucciones de sistema una vez (build_code_system_prompt; las
/// del chat no aplican) y es dueña del historial, del estado de las herramientas y del ciclo del
/// agente: la petición al modelo y cada herramienta corren en un hilo de trabajo, uno a la vez,
/// y regresan por post. Invariante: cada llamada del modelo recibe exactamente un mensaje tool,
/// justo después de su asistente, pase lo que pase (también al cancelar o destruir la sesión);
/// el historial pasa la validación del núcleo cada vez que puede mandarse. Con sessions_dir se guarda
/// en disco, en su propio hilo; al destruirla espera hasta 2 s a que quede escrita.
class CodeSession {
public:
    using Task = std::function<void()>;
    /// Pasa una tarea al hilo de la interfaz (como RequestRunner::Post). Se llama desde el hilo
    /// de trabajo y desde el de la interfaz: debe ser segura entre hilos. Las tareas que corran
    /// después de destruir la sesión no hacen nada.
    using Post = std::function<void(Task)>;

    /// Arma las instrucciones de sistema (corre git con su tiempo límite corto).
    CodeSession(CodeSessionEnvironment environment, Post post, CodeObserver observer);
    /// Cancela lo que esté en curso y espera al hilo de trabajo (< 2 s); las llamadas sin
    /// resultado reciben el de cancelación. No avisa al observador.
    ~CodeSession();

    CodeSession(const CodeSession&) = delete;
    CodeSession& operator=(const CodeSession&) = delete;
    CodeSession(CodeSession&&) = delete;
    CodeSession& operator=(CodeSession&&) = delete;

    /// Agrega el mensaje del usuario y empieza un turno. false si hay uno en curso, el texto está
    /// vacío o no hay cliente. shown: lo que se ve en su lugar en la pantalla, en el título y si
    /// regresa a la caja (un comando como /init); vacío, text.
    [[nodiscard]] bool send(std::string text, std::string shown = {});

    /// Cancela el turno: en Requesting se descarta la respuesta a medias; en Running la
    /// herramienta recibe la cancelación, salvo un cambio que ya se está escribiendo, que se
    /// termina y se reporta; en ambos, el turno termina cuando regresa el hilo de trabajo. En AwaitingApproval termina ya: la llamada queda rechazada. Las llamadas sin
    /// resultado reciben "Cancelled by the user.".
    void cancel();

    /// Arma otra vez las instrucciones de sistema (AGENTS.md cambió); valen desde la siguiente
    /// petición. Nada con un turno en curso.
    void reload_instructions();

    /// Resume lo que va de la conversación (/compact); focus: en qué fijarse, o vacío. cancel() lo
    /// detiene y todo queda como estaba. Termina con on_state(Idle), después de on_compaction o de
    /// un aviso si no salió. false con un turno en curso, sin cliente o sin nada nuevo que resumir.
    [[nodiscard]] bool compact(std::string focus = {});

    /// true desde send() hasta el fin del turno.
    [[nodiscard]] bool busy() const;
    [[nodiscard]] LoopState state() const;

    /// El modo de permisos. Se puede cambiar a medio turno: vale desde la siguiente decisión, y las
    /// herramientas y las instrucciones cambian en la siguiente petición. false, sin cambiar nada,
    /// con una pregunta abierta o al pedir NoQuestions sin CodeSessionEnvironment::no_questions.
    [[nodiscard]] PermissionMode mode() const { return env_.mode; }
    [[nodiscard]] bool set_mode(PermissionMode mode);

    /// Corre un comando del usuario ("!git status"): sin preguntar, sin aislar y sin pasar por el
    /// modelo, que recibe el comando y su salida con el siguiente mensaje. cancel() lo detiene.
    /// false con un turno en curso o si la sesión no corre comandos.
    [[nodiscard]] bool run_command(const std::string& command);

    /// Si los comandos se pueden aislar; Checking hasta on_isolation.
    [[nodiscard]] const Isolation& isolation() const;

    /// Las reglas de la sesión. set_permissions las cambia; false si hay un turno en curso.
    [[nodiscard]] const PermissionEngine& permissions() const { return env_.permissions; }
    [[nodiscard]] bool set_permissions(PermissionEngine permissions);

    /// Deshace los cambios de archivos del último turno que cambió algo (undo.h); el siguiente
    /// mensaje se lo dice al modelo. nullopt si hay un turno en curso; nothing() si no hay nada.
    [[nodiscard]] std::optional<UndoReport> undo();

    /// La pregunta que espera respuesta, solo en AwaitingApproval.
    [[nodiscard]] std::optional<PendingApproval> pending_approval() const;

    /// Responde la aprobación pendiente. Reject le dice al modelo "The user rejected this
    /// action." (y " Reason: <reason>" si no está vacío) y el turno sigue. false si no hay
    /// ninguna pendiente.
    bool respond_approval(ApprovalDecision decision, const std::string& reason = {});

    /// Cuánto contexto va; on_context avisa cuando cambia.
    [[nodiscard]] const ContextUsage& context() const;

    /// Cambia el cliente del modelo, lo que se sabe de él y la lista de secretos (reemplaza la anterior: pasa todos
    /// los que deban ocultarse) desde el siguiente turno, al guardar en F2 o con /model. No toca
    /// el historial, las tareas, las instrucciones ni los límites. false, sin cambiar nada, si
    /// hay un turno en curso (busy(), también en AwaitingApproval) o client es nulo; en ese caso
    /// client se destruye.
    [[nodiscard]] bool set_client(std::unique_ptr<ChatClient> client,
                                  std::vector<std::string> secrets, ModelInfo model = {});

    /// El registro completo (session_record.h); lo que se manda al modelo es su vista.
    [[nodiscard]] const std::vector<Message>& history() const { return record_.messages; }
    [[nodiscard]] const SessionRecord& record() const { return record_; }
    /// Las veces que se compactó, en orden.
    [[nodiscard]] const std::vector<Compaction>& compactions() const;
    /// Las keys que se tapan: las de ahora y las que ya cambiaron en esta sesión.
    [[nodiscard]] const std::vector<std::string>& secrets() const;
    /// El id de la sesión guardada; vacío si no se ha guardado.
    [[nodiscard]] const std::string& id() const;
    [[nodiscard]] const std::vector<TodoItem>& todos() const;
    /// Las instrucciones de sistema y qué archivos se cargaron. El mensaje System del historial es
    /// este texto más el bloque del modo de permisos.
    [[nodiscard]] const CodeSystemPrompt& instructions() const { return instructions_; }

private:
    CodeSessionEnvironment env_;
    CodeSystemPrompt instructions_;
    SessionRecord record_;
    ToolState tools_;
    /// Al final: se destruye primero, mientras lo demás sigue vivo.
    std::unique_ptr<AgentLoop> loop_;
};

} // namespace chatbot::code

#endif // CHATBOT_CODE_CODE_SESSION_H
