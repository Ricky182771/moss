#include "chatbot/code/code_session.h"

#include "agent_loop.h"

#include <utility>

namespace chatbot::code {

namespace {

CodeSystemPrompt initial_prompt(const CodeSessionEnvironment& env) {
    const CancelToken cancel; // git ya tiene su tiempo límite corto.
    return build_code_system_prompt(env.root, env.prompt_options, cancel);
}

} // namespace

CodeSession::CodeSession(CodeSessionEnvironment environment, Post post, CodeObserver observer)
    : env_(std::move(environment)), instructions_(initial_prompt(env_)),
      loop_(std::make_unique<AgentLoop>(env_, instructions_.text, record_, tools_,
                                        std::move(post), std::move(observer))) {}

CodeSession::~CodeSession() = default;

bool CodeSession::send(std::string text, std::string shown) {
    return env_.client != nullptr && loop_->send(std::move(text), std::move(shown));
}

void CodeSession::reload_instructions() {
    if (!busy()) {
        instructions_ = initial_prompt(env_);
    }
}

bool CodeSession::compact(std::string focus) {
    return env_.client != nullptr && loop_->compact(focus);
}

void CodeSession::cancel() {
    loop_->cancel();
}

bool CodeSession::busy() const {
    return loop_->state() != LoopState::Idle;
}

LoopState CodeSession::state() const {
    return loop_->state();
}

bool CodeSession::set_mode(PermissionMode mode) {
    if (state() == LoopState::AwaitingApproval ||
        (mode == PermissionMode::NoQuestions && !env_.no_questions)) {
        return false;
    }
    env_.mode = mode;
    return true;
}

bool CodeSession::set_permissions(PermissionEngine permissions) {
    if (busy()) {
        return false; // grep la usa desde el hilo de trabajo.
    }
    env_.permissions = std::move(permissions);
    return true;
}

bool CodeSession::run_command(const std::string& command) {
    return loop_->run_command(command);
}

const Isolation& CodeSession::isolation() const {
    return loop_->isolation();
}

std::optional<UndoReport> CodeSession::undo() {
    return loop_->undo();
}

std::optional<PendingApproval> CodeSession::pending_approval() const {
    return loop_->pending_approval();
}

bool CodeSession::respond_approval(ApprovalDecision decision, const std::string& reason) {
    return loop_->respond_approval(decision, reason);
}

bool CodeSession::set_client(std::unique_ptr<ChatClient> client,
                             std::vector<std::string> secrets, ModelInfo model) {
    return loop_->set_client(std::move(client), std::move(secrets), std::move(model));
}

const std::vector<Compaction>& CodeSession::compactions() const {
    return loop_->compactions();
}

const std::vector<std::string>& CodeSession::secrets() const {
    return loop_->secrets();
}

const std::string& CodeSession::id() const {
    return loop_->id();
}

const ContextUsage& CodeSession::context() const {
    return loop_->context();
}

const std::vector<TodoItem>& CodeSession::todos() const {
    return loop_->todos();
}

} // namespace chatbot::code
