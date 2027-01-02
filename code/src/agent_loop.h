#ifndef CHATBOT_CODE_SRC_AGENT_LOOP_H
#define CHATBOT_CODE_SRC_AGENT_LOOP_H

#include "chatbot/cancel_token.h"
#include "chatbot/chat_client.h"
#include "chatbot/code/code_session.h"
#include "chatbot/code/session_record.h"
#include "chatbot/code/tool.h"
#include "chatbot/result.h"
#include "chatbot/types.h"

#include "context_window.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace chatbot::code {

/// La máquina de estados de un turno (guias/18-moss-code.md, sección 2), en el hilo de la
/// interfaz. La petición al modelo y cada herramienta corren en un hilo de trabajo (uno a la
/// vez), que regresa por post. Usa lo que es de CodeSession (entorno, historial, estado de las
/// herramientas), que vive más que ella. La API es la de CodeSession.
class AgentLoop {
public:
    /// instructions: las de sistema, sin el bloque del modo. Pone el System de record.
    AgentLoop(CodeSessionEnvironment& env, const std::string& instructions,
              SessionRecord& record, ToolState& tools, CodeSession::Post post,
              CodeObserver observer);
    ~AgentLoop();

    AgentLoop(const AgentLoop&) = delete;
    AgentLoop& operator=(const AgentLoop&) = delete;
    AgentLoop(AgentLoop&&) = delete;
    AgentLoop& operator=(AgentLoop&&) = delete;

    bool send(std::string text, std::string shown);
    bool compact(const std::string& focus);
    void cancel();
    [[nodiscard]] LoopState state() const { return state_; }
    [[nodiscard]] std::optional<PendingApproval> pending_approval() const;
    [[nodiscard]] std::optional<UndoReport> undo();
    bool run_command(const std::string& command);
    [[nodiscard]] const Isolation& isolation() const { return isolation_; }
    bool respond_approval(ApprovalDecision decision, const std::string& reason);
    bool set_client(std::unique_ptr<ChatClient> client, std::vector<std::string> secrets,
                    ModelInfo model);
    [[nodiscard]] const ContextUsage& context() const { return usage_; }
    [[nodiscard]] const std::string& id() const { return stored_.id; }
    [[nodiscard]] const std::vector<Compaction>& compactions() const { return compactions_; }
    [[nodiscard]] const std::vector<std::string>& secrets() const { return known_secrets_; }
    [[nodiscard]] const std::vector<TodoItem>& todos() const { return todos_; }

private:
    /// Una llamada de la respuesta en curso.
    struct PendingCall {
        ToolCallInfo info;
        std::string raw_name;      ///< Tal como llegó.
        std::string raw_arguments; ///< Tal como llegó.
        bool valid_name = false;   ///< [A-Za-z0-9_-], 1 a 64 bytes.
        bool valid_arguments = false; ///< Un objeto JSON (o vacío).
    };

    /// Quién permitió un comando.
    enum class Permitted { ByUser, ByRule, ByMode };

    /// Prueba bwrap en el hilo de trabajo, una vez.
    void check_isolation();
    /// true si un comando permitido así corre aislado.
    [[nodiscard]] bool isolates(Permitted permitted) const;
    /// Corre command en el hilo de trabajo que llama; isolated: con bwrap.
    [[nodiscard]] ToolResult run_shell(const std::string& command,
                                       std::chrono::milliseconds timeout, Permitted permitted,
                                       bool isolated) const;
    /// Agrega las reglas que el usuario acaba de aceptar, en la sesión y en el disco.
    void remember(const std::vector<std::string>& rules);
    void say(std::string notice);

    /// La pregunta al proveedor por la ventana del modelo, en su propio hilo.
    struct WindowQuery {
        CancelToken cancel;
        std::thread thread;
    };

    /// Sigue donde iba la sesión guardada.
    void resume(OpenedSession opened);
    /// Manda a guardar la sesión como está ahora, si ya hay una respuesta del modelo.
    void save();

    /// Agrega env_.secrets a known_secrets_.
    void remember_secrets();
    /// Para el hilo de trabajo, antes de correr o escribir algo: espera a que lo anterior quede en
    /// el disco. Si se corta la luz después, al reanudar se sabe que se pidió. false: se
    /// canceló sin alcanzar a guardar, y no hay que correrlo.
    [[nodiscard]] std::function<bool()> wait_saved() const;
    /// Al quedar en Idle: espera a que lo último se guarde y, si no alcanza, lo dice una vez.
    void finish_saving();

    /// Un resumen que está pidiendo el hilo de trabajo.
    struct Compacting {
        std::size_t from = 1;
        std::size_t before = 0; ///< Porcentaje del contexto.
        bool turn = true;       ///< A medio turno, que después sigue; si no, /compact.
        std::optional<ChatError> overflow{}; ///< Si fue porque el servidor dijo que no cabe.
    };

    void start_request();
    /// Poda y compacta si la siguiente petición pasa de los umbrales. false si no hay que mandarla
    /// ahora: se está compactando o el turno terminó.
    [[nodiscard]] bool fit_context();
    /// Los tokens de la siguiente petición.
    [[nodiscard]] std::size_t next_tokens();
    /// Pide el resumen de lo que va antes de job.from; capacity: los tokens que de verdad caben.
    void start_compaction(Compacting job, const std::string& focus, std::size_t capacity);
    void on_compacted(const Result<CompletionInfo>& result, const std::string& text);
    /// Termina lo que no es un turno (/compact).
    void finish_idle();
    /// Avisa, una vez por ventana, si las instrucciones y las herramientas ya ocupan la mitad.
    void check_fixed_context();
    /// Los mensajes de la siguiente petición: la vista, con el recorte de history_limit_bytes.
    [[nodiscard]] std::vector<Message> outgoing();
    /// Empieza a contar la ventana de env_.model desde cero y le pregunta al proveedor si hace falta.
    void watch_window();
    /// La petición no cupo: se aprende la ventana, si el servidor la dijo.
    void learn_window(const ContextOverflow& overflow);
    /// Actualiza usage_ y, si cambió, avisa.
    void update_context(std::size_t tokens, bool estimated);
    void on_request_done(Result<CompletionInfo> result, std::string text, std::string reasoning);
    /// Atiende las llamadas desde next_ hasta que una tenga que esperar (hilo de trabajo o
    /// aprobación); con todas respondidas, la siguiente petición.
    void next_call();
    void run_call(Permitted permitted);
    /// Calcula el cambio de la llamada actual en el hilo de trabajo, sin escribir nada.
    void prepare_call();
    void on_prepared(PrepareResult result);
    /// Escribe change_ en el hilo de trabajo.
    void apply();
    /// Decide el permiso de la llamada actual; prepared: la ruta que se va a escribir.
    [[nodiscard]] PermissionDecision decide(const std::filesystem::path* prepared) const;
    [[nodiscard]] ToolContext tool_context() const;
    /// Las instrucciones y las herramientas según el modo de este momento.
    void apply_mode();
    /// Fin de turno sin respuesta: si fue en la primera petición, el User sale del registro y
    /// regresa en unsent_input.
    [[nodiscard]] TurnOutcome unsent(TurnOutcome outcome);
    void on_tool_done(ToolResult result, std::vector<TodoItem> todos);
    /// La llamada actual (nombre o argumentos inválidos, herramienta desconocida) sin ejecutar
    /// nada: el error que da el registro.
    [[nodiscard]] ToolResult invalid_call_result(const PendingCall& call);
    /// Responde la llamada actual y cuenta las inválidas seguidas; true si eso detuvo el turno.
    bool record(const ToolResult& result);
    void answer(const ToolResult& result);
    void answer_rest(const ToolResult& result);
    /// Responde lo pendiente con "Not run: <model_note>", avisa y termina el turno.
    void stop(TurnEnd reason, const std::string& model_note, std::string notice);
    void finish(TurnOutcome outcome);
    void set_state(LoopState state);
    void notify(std::function<void(const CodeObserver&)> call);
    /// Corre job en el hilo de trabajo (antes, join del anterior, que ya terminó).
    void launch(std::function<void()> job);

    CodeSessionEnvironment& env_;
    const std::string& instructions_;
    SessionRecord& record_;
    ContextState context_; ///< Lo que cambia entre el registro y lo que se manda.
    ToolState& tools_; ///< Solo lo toca el hilo de trabajo mientras corre una herramienta.
    CodeSession::Post post_;
    CodeObserver observer_;
    RequestOptions options_;
    /// false desde el destructor: las tareas que sigan en la cola no hacen nada. Solo se lee y
    /// escribe en el hilo de la interfaz.
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

    LoopState state_ = LoopState::Idle;
    std::vector<PendingCall> calls_; ///< Las de la última respuesta.
    std::size_t next_ = 0;           ///< La primera sin resultado.
    std::size_t steps_ = 0;          ///< Peticiones en este turno.
    std::string last_call_;          ///< Nombre y argumentos de la llamada anterior.
    std::size_t repeated_ = 0;
    std::size_t invalid_ = 0;
    bool cancel_requested_ = false;
    bool rejected_ = false; ///< El usuario rechazó la llamada anterior.
    std::shared_ptr<const PreparedChange> change_; ///< El de la llamada actual, ya preparado.
    std::string plan_;                             ///< El de exit_plan_mode, esperando respuesta.
    std::optional<CommandRequest> command_;        ///< El de bash, en la llamada actual.
    Isolation isolation_;
    UndoLog undo_;
    /// Lo que se deshizo y los comandos del usuario, para el siguiente mensaje.
    std::string next_note_;
    std::string sent_note_; ///< La que lleva el User de este turno.
    std::string running_note_; ///< Lo que se guarda del !comando que está corriendo.
    /// Las keys de toda la sesión: cada guardado reescribe lo que se dijo con una ya cambiada.
    std::vector<std::string> known_secrets_;
    bool slow_disk_ = false; ///< Ya se avisó que guardar tarda.
    ContextMeter meter_;
    ContextUsage usage_;
    std::size_t sent_bytes_ = 0; ///< El cuerpo de la petición en curso.
    std::optional<Compacting> compacting_;
    bool can_prune_ = true;          ///< false tras podar, hasta volver a bajar del umbral.
    bool compacted_ = false;         ///< Ya se compactó en este turno.
    bool overflow_retried_ = false;  ///< La petición que no cupo ya se compactó y repitió.
    std::size_t compact_again_ = 0;  ///< Tras un resumen que falló, el porcentaje para otro intento.
    std::size_t warned_window_ = 0;  ///< La ventana de la que ya avisó check_fixed_context.
    std::size_t dropped_ = 0;    ///< Mensajes que quitó history_limit_bytes la última vez.
    /// La última es la del modelo en uso. Una cancelada se une hasta el destructor: no traba.
    std::vector<std::unique_ptr<WindowQuery>> window_queries_;
    std::vector<TodoItem> todos_; ///< Copia para la interfaz.
    std::vector<Compaction> compactions_;
    /// Lo que no cambia de la sesión guardada (id, carpeta, título, creación); sin id todavía si no
    /// se ha guardado. Lo demás se llena en cada save().
    StoredSession stored_;
    std::unique_ptr<SessionSaver> saver_; ///< nullptr sin sessions_dir.

    /// Un token por turno. Vive hasta el siguiente send() o el destructor, que antes hacen join.
    std::unique_ptr<CancelToken> token_ = std::make_unique<CancelToken>();
    CancelToken kill_; ///< Solo el destructor: un comando no tiene tiempo para terminar.
    std::thread worker_;
};

} // namespace chatbot::code

#endif // CHATBOT_CODE_SRC_AGENT_LOOP_H
