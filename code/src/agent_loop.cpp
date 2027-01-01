#include "agent_loop.h"

#include "chatbot/hide_secret.h"
#include "chatbot/trimmed_completion.h"

#include "tool_internal.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string_view>
#include <utility>
#include <variant>

namespace chatbot::code {

namespace {

/// Tope de un nombre de función en la API de OpenAI.
constexpr std::size_t kMaxToolNameBytes = 64;
/// Lo que queda en el historial en lugar de un nombre que el servidor no aceptaría.
constexpr std::string_view kInvalidToolName = "invalid_tool_name";
/// Tope de la copia de los argumentos rotos que se le regresa al modelo.
constexpr std::size_t kMaxEchoedArgumentsBytes = 200;

constexpr std::string_view kRejected = "The user rejected this action.";

bool valid_tool_name(std::string_view name) {
    return !name.empty() && name.size() <= kMaxToolNameBytes &&
           std::all_of(name.begin(), name.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '_' || c == '-';
           });
}

/// true si raw es un objeto JSON (o vacío, que el registro toma como {}). stored: lo que va al
/// historial: raw si es un objeto; si no, "{}" (hay servidores que parsean los argumentos del
/// historial y responden 400).
bool object_arguments(std::string_view raw, std::string& stored) {
    if (raw.find_first_not_of(" \t\r\n") == std::string_view::npos) {
        stored = "{}";
        return true;
    }
    if (nlohmann::json::parse(raw, nullptr, false).is_object()) {
        stored = std::string{raw};
        return true;
    }
    stored = "{}";
    return false;
}

ToolResult rejected(const std::string& reason) {
    std::string text{kRejected};
    if (!reason.empty()) {
        text += " Reason: " + reason;
    }
    return ToolResult{std::move(text), "Rechazada", ToolStatus::Error};
}

/// El bloque final de las instrucciones de sistema.
std::string mode_block(PermissionMode mode, bool interactive) {
    std::string text = "\n# Permission mode\n\n";
    switch (mode) {
    case PermissionMode::Ask:
        text += interactive
                    ? "Ask: each edit and each new file is shown to the user, who approves or "
                      "rejects it before it is applied."
                    : "Ask: an edit or a new file needs the user's approval, and nobody can give "
                      "it in this session. If one is denied, describe the change instead.";
        break;
    case PermissionMode::AcceptEdits:
    case PermissionMode::NoQuestions:
        text += "Accept edits: your edits and new files are applied right away, without asking.";
        break;
    case PermissionMode::Plan:
        text += "Plan: nothing can be changed now, and `edit` and `write` are not available. "
                "Research with the other tools and work out a plan: what changes, in which files, "
                "and how to check it. ";
        text += interactive
                    ? "When it is ready, call `exit_plan_mode` with the plan in Markdown; the user "
                      "approves it or asks you to keep planning. Do not call it to answer a "
                      "question that needs no changes."
                    : "Give the plan as your final answer.";
        break;
    }
    return text + "\n";
}

bool same_todos(const std::vector<TodoItem>& a, const std::vector<TodoItem>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const TodoItem& x, const TodoItem& y) {
                          return x.content == y.content && x.status == y.status &&
                                 x.active_form == y.active_form;
                      });
}

} // namespace

AgentLoop::AgentLoop(CodeSessionEnvironment& env, const std::string& instructions,
                     std::vector<Message>& history, ToolState& tools, CodeSession::Post post,
                     CodeObserver observer)
    : env_(env), instructions_(instructions), history_(history), tools_(tools),
      post_(std::move(post)), observer_(std::move(observer)), options_{{}, true} {
    apply_mode();
}

AgentLoop::~AgentLoop() {
    *alive_ = false;
    if (worker_.joinable()) {
        token_->cancel();
        worker_.join();
    }
    // La invariante también al destruir: lo que no tiene resultado recibe el de cancelación.
    answer_rest(cancelled_result());
}

bool AgentLoop::send(std::string text) {
    if (state_ != LoopState::Idle || text.empty()) {
        return false;
    }
    if (worker_.joinable()) {
        worker_.join(); // Ya terminó: su último aviso ya se atendió.
    }
    token_ = std::make_unique<CancelToken>();
    steps_ = 0;
    last_call_.clear();
    repeated_ = 0;
    invalid_ = 0;
    cancel_requested_ = false;
    rejected_ = false;
    undo_.start_turn();
    sent_note_ = std::exchange(undo_note_, {});
    history_.push_back(Message{Role::User, sent_note_ + text});
    start_request();
    return true;
}

void AgentLoop::cancel() {
    if (state_ == LoopState::AwaitingApproval) {
        answer(rejected({}));
        answer_rest(cancelled_result());
        finish(TurnOutcome{TurnEnd::Cancelled, {}, std::nullopt});
        return;
    }
    if (state_ != LoopState::Idle && !cancel_requested_) {
        cancel_requested_ = true;
        token_->cancel();
    }
}

std::optional<PendingApproval> AgentLoop::pending_approval() const {
    if (state_ != LoopState::AwaitingApproval) {
        return std::nullopt;
    }
    PendingApproval pending{calls_[next_].info, ApprovalKind::Other, change_, plan_};
    if (change_ != nullptr) {
        pending.kind = change_->creates ? ApprovalKind::Create : ApprovalKind::Edit;
    } else if (!plan_.empty()) {
        pending.kind = ApprovalKind::Plan;
    }
    return pending;
}

bool AgentLoop::respond_approval(ApprovalDecision decision, const std::string& reason) {
    if (state_ != LoopState::AwaitingApproval) {
        return false;
    }
    const bool plan = !plan_.empty();
    if (decision == ApprovalDecision::Reject) {
        ToolResult result = rejected(reason);
        if (plan) {
            result.text = "The user wants to keep planning; plan mode is still on.";
            result.text += reason.empty() ? "" : " Reason: " + reason;
            result.display = "Seguir planeando";
        }
        const bool stopped = record(result);
        rejected_ = true;
        if (!stopped) {
            next_call();
        }
        return true;
    }
    if (decision == ApprovalDecision::AllowAlways) {
        env_.mode = PermissionMode::AcceptEdits;
    }
    if (plan) {
        const bool ask = decision == ApprovalDecision::Allow;
        if (ask) {
            env_.mode = PermissionMode::Ask;
        }
        answer(ToolResult{std::string{"The user approved the plan. Plan mode is off: start now. "} +
                              (ask ? "Each edit is shown to the user for approval."
                                   : "Your edits are applied without asking."),
                          ask ? "Aprobado: se pregunta cada edición"
                              : "Aprobado: se aceptan las ediciones"});
        next_call();
    } else if (change_ != nullptr) {
        apply();
    } else {
        run_call();
    }
    return true;
}

std::optional<UndoReport> AgentLoop::undo() {
    if (state_ != LoopState::Idle) {
        return std::nullopt;
    }
    if (worker_.joinable()) {
        worker_.join(); // Ya terminó: nadie más toca tools_.
    }
    UndoReport report = undo_.undo(env_.root, tools_);
    std::string paths;
    for (const auto* list : {&report.restored, &report.deleted}) {
        for (const std::string& path : *list) {
            paths += (paths.empty() ? "" : ", ") + path;
        }
    }
    if (!paths.empty()) {
        undo_note_ = "[The user undid the file changes of the previous turn: " + paths + "]\n\n";
    }
    return report;
}

void AgentLoop::apply_mode() {
    history_.front().content = instructions_ + mode_block(env_.mode, env_.interactive);
    options_.tools = env_.registry.specs();
    const bool plan = env_.mode == PermissionMode::Plan;
    std::erase_if(options_.tools, [&](const ToolSpec& tool) {
        return tool.name == kExitPlanTool ? !plan || !env_.interactive
                                          : plan && env_.registry.changes_files(tool.name);
    });
}

TurnOutcome AgentLoop::unsent(TurnOutcome outcome) {
    // Si el último mensaje es el User, no hubo ningún asistente en el turno.
    if (!history_.empty() && history_.back().role == Role::User) {
        outcome.unsent_input = history_.back().content.substr(sent_note_.size());
        undo_note_ = std::exchange(sent_note_, {});
        history_.pop_back();
    }
    return outcome;
}

bool AgentLoop::set_client(std::unique_ptr<ChatClient> client, std::vector<std::string> secrets) {
    if (state_ != LoopState::Idle || client == nullptr) {
        return false;
    }
    // En Idle el hilo de trabajo ya mandó su último aviso; el join garantiza que nada suyo siga
    // vivo cuando se destruya el cliente viejo. Cada petición y herramienta toma env_.client y
    // env_.secrets al empezar: no queda ninguna copia vieja.
    if (worker_.joinable()) {
        worker_.join();
    }
    env_.client = std::move(client);
    env_.secrets = std::move(secrets);
    return true;
}

void AgentLoop::start_request() {
    if (steps_ >= env_.limits.max_steps) {
        stop(TurnEnd::StepLimit, {},
             "Se detuvo el turno: llegó al límite de " + std::to_string(env_.limits.max_steps) +
                 " peticiones al modelo (code.max_steps).");
        return;
    }
    ++steps_;
    apply_mode();
    set_state(LoopState::Requesting);
    launch([self = this, alive = alive_, observer = &observer_, post = post_,
            &client = *env_.client, history = history_, limit = env_.limits.history_limit_bytes,
            &options = options_, &token = *token_] {
        std::string text;
        std::string reasoning;
        const auto deliver = [&](const StreamDelta& delta) {
            std::string piece{delta.text}; // Copia: el string_view deja de valer al regresar.
            if (delta.kind == StreamDelta::Kind::Content) {
                text += piece;
            } else if (delta.kind == StreamDelta::Kind::Reasoning) {
                reasoning += piece;
            }
            post([alive, observer, kind = delta.kind, index = delta.tool_index,
                  piece = std::move(piece)] {
                if (!*alive) {
                    return;
                }
                if (kind == StreamDelta::Kind::ToolCallStarted) {
                    if (observer->on_tool_call_started) {
                        observer->on_tool_call_started(index, piece);
                    }
                } else if (observer->on_delta) {
                    observer->on_delta(kind, piece);
                }
            });
            return true;
        };
        TrimmedCompletion done = complete_trimmed(client, history, limit, deliver, &token, options);
        post([self, alive, result = std::move(done.result), text = std::move(text),
              reasoning = std::move(reasoning)]() mutable {
            if (*alive) {
                self->on_request_done(std::move(result), std::move(text), std::move(reasoning));
            }
        });
    });
}

void AgentLoop::on_request_done(Result<CompletionInfo> result, std::string text,
                                std::string reasoning) {
    // La respuesta a medias se descarta: nunca queda un asistente incompleto.
    if (cancel_requested_ || (result.is_error() && result.error().kind == ErrorKind::Cancelled)) {
        finish(unsent(TurnOutcome{TurnEnd::Cancelled, {}, std::nullopt}));
        return;
    }
    if (result.is_error()) {
        finish(unsent(TurnOutcome{TurnEnd::Error, {}, result.error()}));
        return;
    }
    const CompletionInfo& info = result.value();
    Message assistant{Role::Assistant, std::move(text)};
    assistant.reasoning = std::move(reasoning);
    assistant.reasoning_key = info.reasoning_key;
    if (info.tool_calls.empty()) {
        if (assistant.content.empty()) {
            // Un asistente vacío rompería todas las peticiones siguientes: no se guarda.
            finish(unsent(TurnOutcome{TurnEnd::Error,
                                                {},
                                                ChatError{ErrorKind::BadResponse, 0,
                                                          "El modelo respondió sin texto ni "
                                                          "llamadas a herramientas.",
                                                          std::nullopt}}));
            return;
        }
        std::string answer_text = assistant.content;
        history_.push_back(std::move(assistant));
        finish(TurnOutcome{TurnEnd::Answered, std::move(answer_text), std::nullopt});
        return;
    }
    calls_.clear();
    next_ = 0;
    for (std::size_t index = 0; index < info.tool_calls.size(); ++index) {
        const ToolCall& call = info.tool_calls[index];
        PendingCall pending;
        pending.raw_name = call.name;
        pending.raw_arguments = call.arguments;
        pending.valid_name = valid_tool_name(call.name);
        std::string stored_arguments;
        pending.valid_arguments = object_arguments(call.arguments, stored_arguments);
        pending.info.index = index;
        pending.info.id = call.id;
        pending.info.name = pending.valid_name ? call.name : std::string{kInvalidToolName};
        pending.info.label = env_.registry.label(call.name).value_or(std::string{});
        pending.info.summary = env_.registry.summarize(call.name, call.arguments);
        assistant.tool_calls.push_back(
            ToolCall{call.id, pending.info.name, std::move(stored_arguments)});
        calls_.push_back(std::move(pending));
    }
    history_.push_back(std::move(assistant));
    next_call();
}

void AgentLoop::next_call() {
    while (next_ < calls_.size()) {
        const PendingCall& call = calls_[next_];
        notify([info = call.info](const CodeObserver& observer) {
            if (observer.on_tool_ready) {
                observer.on_tool_ready(info);
            }
        });
        std::string signature = call.raw_name;
        signature += '\0';
        signature += call.raw_arguments;
        repeated_ = signature == last_call_ ? repeated_ + 1 : 1;
        last_call_ = std::move(signature);
        if (repeated_ >= env_.limits.max_repeated_calls) {
            const std::string times = std::to_string(repeated_);
            stop(TurnEnd::RepeatedCalls,
                 "the same call was repeated " + times + " times in a row, so the turn was stopped.",
                 rejected_ ? "Se detuvo el turno: el modelo insistió en lo que rechazaste. Dile qué "
                             "quieres en su lugar."
                           : "Se detuvo el turno: el modelo repitió la misma llamada " + times +
                                 " veces seguidas.");
            return;
        }
        set_state(LoopState::Checking);
        if (!call.valid_name || !call.valid_arguments || !env_.registry.label(call.raw_name)) {
            if (record(invalid_call_result(call))) {
                return;
            }
            continue;
        }
        if (call.raw_name == kExitPlanTool && env_.mode != PermissionMode::Plan) {
            if (record(ToolResult{"Plan mode is off, so there is no plan to approve: go on with "
                                  "the task.",
                                  "No hay modo Plan", ToolStatus::Error})) {
                return;
            }
            continue;
        }
        const PermissionDecision decision = decide(nullptr);
        if (decision.permission == Permission::Deny) {
            if (record(ToolResult{decision.message, decision.display, ToolStatus::Error})) {
                return;
            }
            continue;
        }
        if (env_.registry.changes_files(call.raw_name)) {
            prepare_call(); // Primero se calcula el cambio: la pregunta lo enseña.
            return;
        }
        if (call.raw_name == kExitPlanTool) {
            ToolContext context = tool_context();
            ToolResult plan =
                env_.registry.execute(call.raw_name, call.raw_arguments, context);
            if (plan.is_error()) {
                if (record(plan)) {
                    return;
                }
                continue;
            }
            plan_ = std::move(plan.text);
        }
        if (decision.permission == Permission::Ask) {
            set_state(LoopState::AwaitingApproval);
        } else {
            run_call();
        }
        return;
    }
    start_request();
}

PermissionDecision AgentLoop::decide(const std::filesystem::path* prepared) const {
    const PendingCall& call = calls_[next_];
    PermissionDecision decision =
        env_.permissions.decide(env_.root, env_.mode, env_.interactive, call.raw_name,
                                call.raw_arguments, prepared);
    if (decision.permission == Permission::Deny) {
        // Trae texto del modelo (la ruta) y del archivo de reglas.
        ToolResult result = finished(
            ToolResult{std::move(decision.message), std::move(decision.display)}, tool_context());
        decision.message = std::move(result.text);
        decision.display = std::move(result.display);
    }
    return decision;
}

ToolContext AgentLoop::tool_context() const {
    return ToolContext{env_.root, *token_, tools_, env_.secrets, env_.prompt_options.run_process,
                       [this](const std::filesystem::path& path) {
                           return env_.permissions.read_denied(env_.root, path);
                       }};
}

void AgentLoop::run_call() {
    const PendingCall& call = calls_[next_];
    set_state(LoopState::Running);
    launch([self = this, alive = alive_, post = post_, &registry = env_.registry,
            context = tool_context(), name = call.raw_name,
            arguments = call.raw_arguments]() mutable {
        ToolResult result = registry.execute(name, arguments, context);
        post([self, alive, result = std::move(result), todos = context.state.todos]() mutable {
            if (*alive) {
                self->on_tool_done(std::move(result), std::move(todos));
            }
        });
    });
}

void AgentLoop::prepare_call() {
    const PendingCall& call = calls_[next_];
    launch([self = this, alive = alive_, post = post_, &registry = env_.registry,
            context = tool_context(), name = call.raw_name,
            arguments = call.raw_arguments]() mutable {
        PrepareResult result = registry.prepare(name, arguments, context);
        post([self, alive, result = std::move(result)]() mutable {
            if (*alive) {
                self->on_prepared(std::move(result));
            }
        });
    });
}

void AgentLoop::on_prepared(PrepareResult result) {
    if (cancel_requested_) {
        answer_rest(cancelled_result());
        finish(TurnOutcome{TurnEnd::Cancelled, {}, std::nullopt});
        return;
    }
    if (const auto* answered = std::get_if<ToolResult>(&result)) {
        if (!record(*answered)) {
            next_call();
        }
        return;
    }
    change_ = std::get<std::shared_ptr<const PreparedChange>>(std::move(result));
    // Otra vez, sobre la ruta que se va a escribir y con el modo de ahora.
    const PermissionDecision decision = decide(&change_->path);
    switch (decision.permission) {
    case Permission::Allow:
        apply();
        return;
    case Permission::Ask:
        set_state(LoopState::AwaitingApproval);
        return;
    case Permission::Deny:
        if (!record(ToolResult{decision.message, decision.display, ToolStatus::Error})) {
            next_call();
        }
        return;
    }
}

void AgentLoop::apply() {
    if (!undo_.fits(*change_)) {
        notify([notice = "/deshacer no podrá revertir " + change_->shown +
                         ": los cambios de este turno pasan de 64 MiB."](
                   const CodeObserver& observer) {
            if (observer.on_notice) {
                observer.on_notice(notice);
            }
        });
    }
    set_state(LoopState::Running);
    launch([self = this, alive = alive_, post = post_, context = tool_context(),
            change = change_]() mutable {
        ToolResult result = apply_change(std::move(change), context);
        post([self, alive, result = std::move(result), todos = context.state.todos]() mutable {
            if (*alive) {
                self->on_tool_done(std::move(result), std::move(todos));
            }
        });
    });
}

void AgentLoop::on_tool_done(ToolResult result, std::vector<TodoItem> todos) {
    if (!same_todos(todos, todos_)) {
        todos_ = std::move(todos);
        notify([list = todos_](const CodeObserver& observer) {
            if (observer.on_todos) {
                observer.on_todos(list);
            }
        });
    }
    if (result.change != nullptr) {
        undo_.add(result.change, std::move(result.created_folders));
    }
    if (cancel_requested_) {
        if (change_ != nullptr) {
            answer(result); // Una escritura no se cancela a la mitad: lo que de verdad pasó.
        }
        answer_rest(cancelled_result());
        finish(TurnOutcome{TurnEnd::Cancelled, {}, std::nullopt});
        return;
    }
    if (!record(result)) {
        next_call();
    }
}

ToolResult AgentLoop::invalid_call_result(const PendingCall& call) {
    // El registro responde sin ejecutar nada: herramienta desconocida o argumentos que no son
    // un objeto. tools_ no se toca (y el hilo de trabajo no corre).
    ToolContext context = tool_context();
    ToolResult result = env_.registry.execute(call.raw_name, call.raw_arguments, context);
    if (!call.valid_arguments && result.status == ToolStatus::InvalidArguments) {
        std::string echoed = shorten(call.raw_arguments, kMaxEchoedArgumentsBytes);
        for (const std::string& secret : env_.secrets) {
            echoed = hide_secret(std::move(echoed), secret);
        }
        result.text += " Received: " + echoed;
    }
    return result;
}

bool AgentLoop::record(const ToolResult& result) {
    answer(result);
    const bool invalid = result.status == ToolStatus::InvalidArguments ||
                         result.status == ToolStatus::UnknownTool;
    invalid_ = invalid ? invalid_ + 1 : 0;
    if (invalid_ >= env_.limits.max_invalid_calls) {
        const std::string times = std::to_string(invalid_);
        stop(TurnEnd::InvalidCalls,
             times + " calls in a row were invalid, so the turn was stopped.",
             "Se detuvo el turno: el modelo mandó " + times +
                 " llamadas seguidas con argumentos inválidos o a herramientas que no existen.");
        return true;
    }
    return false;
}

void AgentLoop::answer(const ToolResult& result) {
    const ToolCallInfo& info = calls_[next_].info;
    Message message{Role::Tool, result.text};
    message.tool_call_id = info.id;
    history_.push_back(std::move(message));
    notify([info, result](const CodeObserver& observer) {
        if (observer.on_tool_result) {
            observer.on_tool_result(info, result);
        }
    });
    ++next_;
    change_ = nullptr;
    plan_.clear();
    rejected_ = false;
}

void AgentLoop::answer_rest(const ToolResult& result) {
    while (next_ < calls_.size()) {
        answer(result);
    }
}

void AgentLoop::stop(TurnEnd reason, const std::string& model_note, std::string notice) {
    answer_rest(ToolResult{"Not run: " + model_note, "No se ejecutó", ToolStatus::Error});
    notify([notice = std::move(notice)](const CodeObserver& observer) {
        if (observer.on_notice) {
            observer.on_notice(notice);
        }
    });
    finish(TurnOutcome{reason, {}, std::nullopt});
}

void AgentLoop::finish(TurnOutcome outcome) {
    calls_.clear();
    next_ = 0;
    cancel_requested_ = false;
    set_state(LoopState::Idle);
    notify([outcome = std::move(outcome)](const CodeObserver& observer) {
        if (observer.on_turn_end) {
            observer.on_turn_end(outcome);
        }
    });
}

void AgentLoop::set_state(LoopState state) {
    state_ = state;
    notify([state](const CodeObserver& observer) {
        if (observer.on_state) {
            observer.on_state(state);
        }
    });
}

void AgentLoop::notify(std::function<void(const CodeObserver&)> call) {
    if (!*alive_) {
        return;
    }
    // Siempre por post, también desde el hilo de la interfaz: el observador nunca corre a la
    // mitad de un cambio de estado y puede llamar a la API sin reentrar.
    post_([alive = alive_, observer = &observer_, call = std::move(call)] {
        if (*alive) {
            call(*observer);
        }
    });
}

void AgentLoop::launch(std::function<void()> job) {
    if (worker_.joinable()) {
        worker_.join(); // El anterior ya mandó su último aviso.
    }
    worker_ = std::thread(std::move(job));
}

} // namespace chatbot::code
