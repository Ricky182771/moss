// El ciclo del agente (CodeSession y AgentLoop) con FakeTransport y guiones SSE de varios pasos:
// la invariante de un mensaje tool por llamada, la cancelación en cada estado, los límites, los
// errores del modelo y los permisos. post es una cola que la prueba vacía en su hilo (TaskQueue),
// así el orden es determinista; nada espera con sleep.

#include "chatbot/code/code_session.h"

#include "blocking_transport.hpp"
#include "env_guard.hpp"
#include "fake_transport.hpp"
#include "performance.hpp"
#include "project_root_fixture.hpp"
#include "tool_internal.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using chatbot::ErrorKind;
using chatbot::HttpResponse;
using chatbot::Message;
using chatbot::Role;
using chatbot::code::CodeLimits;
using chatbot::code::CodeObserver;
using chatbot::code::CodeSession;
using chatbot::code::CodeSessionEnvironment;
using chatbot::code::CommandRequest;
using chatbot::code::Isolation;
using chatbot::code::LoopState;
using chatbot::code::Permission;
using chatbot::code::PendingApproval;
using chatbot::code::PermissionEngine;
using chatbot::code::PermissionMode;
using chatbot::code::ProjectInstructions;
using chatbot::code::SandboxMode;
using chatbot::code::TodoItem;
using chatbot::code::TodoStatus;
using chatbot::code::Tool;
using chatbot::code::ToolCallInfo;
using chatbot::code::ToolContext;
using chatbot::code::ToolRegistry;
using chatbot::code::ToolResult;
using chatbot::code::ToolStatus;
using chatbot::code::TurnEnd;
using chatbot::code::TurnOutcome;
using chatbot::code::ApprovalDecision;
using chatbot::code::ApprovalKind;
using chatbot_test::kThreadTimeout;
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

// --- Guiones SSE ---

std::string chunk(json delta) {
    json choice = json::object();
    choice["delta"] = std::move(delta);
    json body = json::object();
    body["choices"] = json::array({choice});
    return "data: " + body.dump() + "\n\n";
}

const std::string kDone = "data: [DONE]\n\n";

HttpResponse ok(std::string body) {
    return HttpResponse{200, std::move(body), std::nullopt, false, ""};
}

HttpResponse answer_response(const std::string& text) {
    return ok(chunk({{"content", text}}) + kDone);
}

/// Una respuesta con su "usage".
HttpResponse measured(const std::string& text, std::size_t input, std::size_t output) {
    const json usage{{"prompt_tokens", input}, {"completion_tokens", output}};
    return ok(chunk({{"content", text}}) +
              "data: " + json{{"choices", json::array()}, {"usage", usage}}.dump() + "\n\n" + kDone);
}

struct Call {
    std::string id;
    std::string name; ///< Vacío: el pedazo no trae nombre.
    std::string arguments;
};

/// Una respuesta con pensamiento y texto opcionales y estas llamadas, cada una en un pedazo.
HttpResponse calls_response(const std::vector<Call>& calls, const std::string& text = {},
                            const std::string& reasoning_key = {},
                            const std::string& reasoning = {}) {
    std::string flow;
    if (!reasoning.empty()) {
        flow += chunk({{reasoning_key, reasoning}});
    }
    if (!text.empty()) {
        flow += chunk({{"content", text}});
    }
    for (std::size_t index = 0; index < calls.size(); ++index) {
        json function = json::object();
        if (!calls[index].name.empty()) {
            function["name"] = calls[index].name;
        }
        function["arguments"] = calls[index].arguments;
        json call = json::object();
        call["index"] = index;
        call["id"] = calls[index].id;
        call["type"] = "function";
        call["function"] = function;
        flow += chunk({{"tool_calls", json::array({call})}});
    }
    return ok(flow + "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n" +
              kDone);
}

/// FakeTransport que puede dejar una petición esperando la cancelación (como el callback de
/// progreso de curl), después de entregar un pedazo; esa no gasta respuesta de inner. Lo usa solo
/// el hilo de trabajo; la prueba lo lee después de que ese hilo avisó por la cola.
class GatedTransport final : public chatbot::Transport {
public:
    chatbot_test::FakeTransport inner;
    std::size_t block_at = static_cast<std::size_t>(-1); ///< Número de la petición que espera.
    std::string chunk_before_block; ///< Se entrega con 200 antes de esperar.
    chatbot::CancelToken blocked;   ///< Aviso: una petición está esperando.

    [[nodiscard]] HttpResponse send(const chatbot::HttpRequest& request) override {
        return inner.send(request);
    }

    [[nodiscard]] HttpResponse send_stream(const chatbot::HttpRequest& request,
                                           const chatbot::StreamCallback& on_chunk) override {
        if (handled_++ != block_at) {
            return inner.send_stream(request, on_chunk);
        }
        inner.requests.push_back(request);
        HttpResponse cancelled;
        cancelled.error = "cancelado";
        cancelled.cancelled = true;
        cancelled.retryable = false;
        if (!chunk_before_block.empty() && !on_chunk(chunk_before_block, 200)) {
            return cancelled;
        }
        blocked.cancel();
        const auto deadline = Clock::now() + 2 * kThreadTimeout;
        while (request.cancel != nullptr &&
               !request.cancel->wait_for(std::chrono::milliseconds{20}) &&
               Clock::now() < deadline) {
        }
        return cancelled;
    }

private:
    std::size_t handled_ = 0;
};

// --- Herramientas de prueba ---

/// Lo que comparten las herramientas de prueba (corren en el hilo de trabajo) y la prueba.
struct Probe {
    std::mutex mutex;
    std::vector<std::string> counted_arguments; ///< Los argumentos de cada count, en orden.
    chatbot::CancelToken block_started;         ///< Aviso: block empezó.

    std::vector<std::string> counted() {
        const std::lock_guard<std::mutex> lock(mutex);
        return counted_arguments;
    }
};

const json kAnyObject = json::parse(R"({"type": "object"})");

/// Cuenta sus llamadas.
std::shared_ptr<const Tool> count_tool(const std::shared_ptr<Probe>& probe) {
    return std::make_shared<const Tool>(
        Tool{"count", "Counts.", kAnyObject, "Contar", {},
             [probe](const json& arguments, ToolContext&) {
                 const std::lock_guard<std::mutex> lock(probe->mutex);
                 probe->counted_arguments.push_back(arguments.dump());
                 return ToolResult{"count " + std::to_string(probe->counted_arguments.size()),
                                   "contado", ToolStatus::Ok};
             }});
}

/// Siempre falla.
std::shared_ptr<const Tool> fail_tool() {
    return std::make_shared<const Tool>(
        Tool{"fail", "Fails.", kAnyObject, "Fallar", {}, [](const json&, ToolContext&) {
                 return ToolResult{"Something failed.", "falló", ToolStatus::Error};
             }});
}

/// Se queda esperando hasta que la cancelan.
std::shared_ptr<const Tool> block_tool(const std::shared_ptr<Probe>& probe) {
    return std::make_shared<const Tool>(
        Tool{"block", "Blocks.", kAnyObject, "Esperar", {},
             [probe](const json&, ToolContext& context) {
                 probe->block_started.cancel();
                 const auto deadline = Clock::now() + 2 * kThreadTimeout;
                 while (!context.cancel.wait_for(std::chrono::milliseconds{20}) &&
                        Clock::now() < deadline) {
                 }
                 return chatbot::code::cancelled_result();
             }});
}

/// Regresa size caracteres, en una línea que dice cuál llamada es.
std::shared_ptr<const Tool> big_tool() {
    return std::make_shared<const Tool>(
        Tool{"big", "Big.", kAnyObject, "Leer mucho", {}, [](const json& arguments, ToolContext&) {
                 const std::string name = arguments.at("name").get<std::string>();
                 return ToolResult{name + ":" + std::string(arguments.at("size").get<std::size_t>(), 'x'),
                                   "mucho", ToolStatus::Ok};
             }});
}

chatbot::code::SystemPromptOptions no_git_options() {
    chatbot::code::SystemPromptOptions options;
    options.now = [] { return std::time_t{1700000000}; };
    options.git_path = "/fake/git";
    options.run_process = [](const std::vector<std::string>&,
                             const chatbot::process::ProcessOptions&) {
        chatbot::process::ProcessResult result;
        result.status = chatbot::process::ProcessResult::Status::NotFound;
        return result;
    };
    return options;
}

Permission allow_all(std::string_view, std::string_view) {
    return Permission::Allow;
}

struct Options {
    CodeLimits limits{};
    PermissionEngine::Rule rule = allow_all;
    bool interactive = true;
    std::vector<std::string> secrets{};
    bool with_read = false; ///< Agrega la herramienta read de verdad.
    bool with_big = false;  ///< Agrega big.
    /// Las herramientas y la decisión de verdad (con este motor), en lugar de las falsas.
    std::optional<PermissionEngine> standard{};
    PermissionMode mode = PermissionMode::Ask;
    bool commands = false; ///< Con standard: también bash.
    chatbot::code::SandboxSettings sandbox{};
    chatbot::code::ModelInfo model{};
    bool saved = false; ///< Con sessions_dir.
    std::optional<chatbot::code::OpenedSession> resumed{};
};

/// Un cliente sobre un GatedTransport nuevo; transport apunta a él mientras viva el cliente.
std::unique_ptr<chatbot::ChatClient> make_client(GatedTransport*& transport) {
    auto gated = std::make_unique<GatedTransport>();
    transport = gated.get();
    return std::make_unique<chatbot::ChatClient>(chatbot_test::test_config(), std::move(gated),
                                                 std::make_unique<chatbot_test::FakeSleeper>());
}

/// Una sesión de código sobre un proyecto temporal, con su cola y lo que vio el observador.
struct Harness {
    project_root_test::Project project;
    chatbot_test::TaskQueue queue;
    std::shared_ptr<Probe> probe = std::make_shared<Probe>();
    GatedTransport* transport = nullptr; ///< Es del cliente, que es de la sesión.
    std::thread::id ui_thread = std::this_thread::get_id();

    bool off_thread = false; ///< Algún aviso corrió fuera del hilo de la prueba.
    std::vector<std::string> texts;
    std::string reasoning;
    std::vector<std::pair<std::size_t, std::string>> started;
    std::vector<ToolCallInfo> ready;
    std::vector<std::pair<ToolCallInfo, ToolResult>> results;
    std::vector<std::vector<TodoItem>> todo_lists;
    std::vector<LoopState> states;
    std::vector<chatbot::code::ContextUsage> contexts; ///< on_context.
    std::vector<std::string> notices;
    std::vector<chatbot::code::Compaction> compactions; ///< on_compaction.
    std::vector<TurnOutcome> turns;
    std::vector<std::vector<std::string>> live; ///< on_command_output.
    std::vector<ToolResult> user_commands;
    /// Gancho de la prueba después de cada on_tool_result.
    std::function<void(const ToolCallInfo&)> after_result;

    std::unique_ptr<CodeSession> session; ///< Al final: se destruye primero.

    void open(const Options& options = {}) {
        std::vector<std::shared_ptr<const Tool>> tools{count_tool(probe), fail_tool(),
                                                       block_tool(probe),
                                                       chatbot::code::make_todo_write_tool()};
        if (options.with_read) {
            tools.push_back(chatbot::code::make_read_tool());
        }
        if (options.with_big) {
            tools.push_back(big_tool());
        }
        session = std::make_unique<CodeSession>(
            CodeSessionEnvironment{
                .root = project_root_test::open_root(project.proy, {project.moss}),
                .client = make_client(transport),
                .registry = options.commands   ? ToolRegistry::with_commands()
                            : options.standard ? ToolRegistry::standard()
                                               : ToolRegistry{std::move(tools)},
                .prompt_options = no_git_options(),
                .secrets = options.secrets,
                .limits = options.limits,
                .permissions = options.standard.value_or(PermissionEngine{options.rule}),
                .mode = options.mode,
                .interactive = options.interactive,
                .sandbox = options.sandbox,
                .home = project_root_test::utf8(project.temp.path() / "home"),
                .model = options.model,
                .trust_file = project_root_test::utf8(project.moss / "code" / "trust.json"),
                .sessions_dir = options.saved ? project_root_test::utf8(sessions()) : std::string{},
                .resumed = options.resumed,
            },
            [this](CodeSession::Task task) { queue.post(std::move(task)); }, observer());
    }

    [[nodiscard]] std::filesystem::path sessions() const {
        return project.moss / "code" / "sessions";
    }
    [[nodiscard]] chatbot::code::SessionStore store() const {
        return chatbot::code::SessionStore{project_root_test::utf8(sessions())};
    }
    [[nodiscard]] std::string folder() const {
        return project_root_test::utf8(
            project_root_test::open_root(project.proy, {project.moss}).path());
    }
    /// La única sesión guardada, abierta otra vez (la de antes tiene que estar cerrada).
    [[nodiscard]] chatbot::code::OpenedSession reopen() const {
        const std::vector<chatbot::code::SessionSummary> found = store().list(folder());
        REQUIRE(found.size() == 1);
        const auto opened = store().open(found[0].id, folder());
        if (opened.is_error()) {
            UNSCOPED_INFO(opened.error().message);
        }
        REQUIRE(opened.is_ok());
        return opened.value();
    }

    void mark() { off_thread |= std::this_thread::get_id() != ui_thread; }

    CodeObserver observer() {
        CodeObserver callbacks;
        callbacks.on_delta = [this](chatbot::StreamDelta::Kind kind, const std::string& text) {
            mark();
            if (kind == chatbot::StreamDelta::Kind::Content) {
                texts.push_back(text);
            } else {
                reasoning += text;
            }
        };
        callbacks.on_context = [this](const chatbot::code::ContextUsage& usage) {
            mark();
            contexts.push_back(usage);
        };
        callbacks.on_tool_call_started = [this](std::size_t index, const std::string& name) {
            mark();
            started.emplace_back(index, name);
        };
        callbacks.on_tool_ready = [this](const ToolCallInfo& call) {
            mark();
            ready.push_back(call);
        };
        callbacks.on_tool_result = [this](const ToolCallInfo& call, const ToolResult& result) {
            mark();
            results.emplace_back(call, result);
            if (after_result) {
                after_result(call);
            }
        };
        callbacks.on_todos = [this](const std::vector<TodoItem>& todos) {
            mark();
            todo_lists.push_back(todos);
        };
        callbacks.on_compaction = [this](const chatbot::code::Compaction& compaction) {
            mark();
            compactions.push_back(compaction);
        };
        callbacks.on_state = [this](LoopState state) {
            mark();
            states.push_back(state);
        };
        callbacks.on_notice = [this](const std::string& notice) {
            mark();
            notices.push_back(notice);
        };
        callbacks.on_command_output = [this](const std::vector<std::string>& lines,
                                             const std::string& elapsed) {
            mark();
            CHECK(elapsed.ends_with(" s"));
            live.push_back(lines);
        };
        callbacks.on_user_command = [this](const ToolResult& result) {
            mark();
            user_commands.push_back(result);
        };
        callbacks.on_turn_end = [this](const TurnOutcome& outcome) {
            mark();
            turns.push_back(outcome);
        };
        return callbacks;
    }

    /// Lo que se contesta desde la siguiente petición (FakeTransport sigue un índice).
    void respond(const std::vector<HttpResponse>& responses) {
        transport->inner.responses.assign(transport->inner.requests.size(), HttpResponse{});
        transport->inner.responses.insert(transport->inner.responses.end(), responses.begin(),
                                          responses.end());
    }

    /// Vacía la cola hasta que done() (con límite de tiempo).
    bool drain_until(const std::function<bool()>& done) { return queue.run_until(done); }

    /// Vacía la cola hasta el fin del turno número count + 1.
    bool wait_turn(std::size_t count) {
        return drain_until([this, count] { return turns.size() > count; });
    }

    TurnOutcome run_turn(const std::string& text) {
        const std::size_t count = turns.size();
        REQUIRE(session->send(text));
        REQUIRE(wait_turn(count));
        return turns.back();
    }

    /// Espera (vaciando la cola) a que la herramienta block esté corriendo.
    void wait_block_running() {
        REQUIRE(drain_until([this] {
            return !ready.empty() && ready.back().name == "block" &&
                   session->state() == LoopState::Running;
        }));
        REQUIRE(probe->block_started.wait_for(kThreadTimeout));
    }

    [[nodiscard]] json body(std::size_t request) const {
        REQUIRE(request < transport->inner.requests.size());
        return json::parse(transport->inner.requests[request].body);
    }

    [[nodiscard]] std::vector<std::string> tool_contents() const {
        std::vector<std::string> contents;
        for (const Message& message : session->history()) {
            if (message.role == Role::Tool) {
                contents.push_back(message.content);
            }
        }
        return contents;
    }
};

/// Cada llamada tiene exactamente un resultado tool, con su id, no vacío, justo después de su
/// asistente y en orden; y no hay ningún tool suelto.
bool one_result_per_call(const std::vector<Message>& history) {
    for (std::size_t at = 0; at < history.size(); ++at) {
        const Message& message = history[at];
        if (message.role == Role::Tool) {
            return false;
        }
        for (std::size_t call = 0; call < message.tool_calls.size(); ++call) {
            const std::size_t result = at + 1 + call;
            if (result >= history.size() || history[result].role != Role::Tool ||
                history[result].tool_call_id != message.tool_calls[call].id ||
                history[result].content.empty()) {
                return false;
            }
        }
        at += message.tool_calls.size();
    }
    return true;
}

/// true si la petición trae dos mensajes user seguidos (plantillas estrictas responden 400).
bool has_consecutive_users(const json& messages) {
    for (std::size_t at = 1; at < messages.size(); ++at) {
        if (messages[at - 1]["role"] == "user" && messages[at]["role"] == "user") {
            return true;
        }
    }
    return false;
}

/// Después de un turno que se cortó: un mensaje nuevo produce una petición que el núcleo valida y
/// manda, sin dos user seguidos, y el historial sigue cumpliendo la invariante.
void check_next_message_works(Harness& harness) {
    const std::size_t requests = harness.transport->inner.requests.size();
    harness.transport->inner.responses.push_back(answer_response("Sigo aquí."));
    const TurnOutcome next = harness.run_turn("¿sigues?");
    CHECK(next.reason == TurnEnd::Answered);
    CHECK(next.answer == "Sigo aquí.");
    CHECK(next.unsent_input.empty());
    REQUIRE(harness.transport->inner.requests.size() == requests + 1);
    CHECK_FALSE(has_consecutive_users(harness.body(requests)["messages"]));
    CHECK(one_result_per_call(harness.session->history()));
}

const std::string kCancelled = "Cancelled by the user.";

} // namespace

TEST_CASE("code session: respuesta de solo texto, con las instrucciones y las herramientas",
          "[code_session]") {
    Harness harness;
    project_root_test::write_file(harness.project.proy / "AGENTS.md", "Usa tabuladores.");
    harness.open();
    harness.respond({answer_response("Hola.")});

    CHECK_FALSE(harness.session->send(""));
    const TurnOutcome turn = harness.run_turn("hola");
    CHECK(turn.reason == TurnEnd::Answered);
    CHECK(turn.answer == "Hola.");
    CHECK_FALSE(turn.error.has_value());
    CHECK_FALSE(harness.session->busy());

    CHECK(harness.session->instructions().project == ProjectInstructions::AgentsMd);
    const std::vector<Message>& history = harness.session->history();
    REQUIRE(history.size() == 3);
    CHECK(history[0].role == Role::System);
    CHECK(history[0].content.starts_with(harness.session->instructions().text));
    CHECK(history[0].content.find("# Permission mode\n\nAsk: ") != std::string::npos);
    CHECK(history[0].content.find("Usa tabuladores.") != std::string::npos);
    CHECK(history[1].content == "hola");
    CHECK(history[2].role == Role::Assistant);
    CHECK(history[2].content == "Hola.");

    const json body = harness.body(0);
    CHECK(body["tool_choice"] == "auto");
    REQUIRE(body["tools"].size() == 4);
    CHECK(body["tools"][0]["function"]["name"] == "count");
    CHECK(body["messages"][0]["content"] == history[0].content);

    CHECK(harness.texts == std::vector<std::string>{"Hola."});
    CHECK(harness.states ==
          std::vector<LoopState>{LoopState::Requesting, LoopState::Idle});
    CHECK_FALSE(harness.off_thread);
}

TEST_CASE("code session: llamadas encadenadas, con el pensamiento y los tool en la petición",
          "[code_session]") {
    Harness harness;
    harness.open();
    harness.respond({
        calls_response({{"call_1", "count", R"({"n":1})"}}, "Voy", "reasoning", "pienso"),
        calls_response({{"call_2", "count", R"({"n":2})"}}),
        answer_response("Listo."),
    });

    const TurnOutcome turn = harness.run_turn("cuenta");
    CHECK(turn.reason == TurnEnd::Answered);
    CHECK(turn.answer == "Listo.");
    REQUIRE(harness.transport->inner.requests.size() == 3);

    const json second = harness.body(1)["messages"];
    REQUIRE(second.size() == 4);
    CHECK(second[2]["role"] == "assistant");
    CHECK(second[2]["content"] == "Voy");
    CHECK(second[2]["reasoning"] == "pienso"); // Con la llave en que llegó.
    CHECK_FALSE(second[2].contains("reasoning_content"));
    REQUIRE(second[2]["tool_calls"].size() == 1);
    CHECK(second[2]["tool_calls"][0]["id"] == "call_1");
    CHECK(second[2]["tool_calls"][0]["function"]["name"] == "count");
    CHECK(second[2]["tool_calls"][0]["function"]["arguments"] == R"({"n":1})");
    CHECK(second[3] == json{{"role", "tool"}, {"tool_call_id", "call_1"}, {"content", "count 1"}});

    const json third = harness.body(2)["messages"];
    REQUIRE(third.size() == 6);
    CHECK(third[4]["content"].is_null());
    CHECK(third[5]["tool_call_id"] == "call_2");
    CHECK(third[5]["content"] == "count 2");

    CHECK(harness.session->history().size() == 7);
    CHECK(one_result_per_call(harness.session->history()));
    CHECK(harness.probe->counted() == std::vector<std::string>{R"({"n":1})", R"({"n":2})"});
    CHECK(harness.reasoning == "pienso");
    CHECK(harness.started ==
          std::vector<std::pair<std::size_t, std::string>>{{0, "count"}, {0, "count"}});
    REQUIRE(harness.ready.size() == 2);
    CHECK(harness.ready[0].id == "call_1");
    CHECK(harness.ready[0].label == "Contar");
    CHECK(harness.ready[0].summary == "Contar");
    REQUIRE(harness.results.size() == 2);
    CHECK(harness.results[1].first.id == "call_2");
    CHECK(harness.results[1].second.display == "contado");
    CHECK_FALSE(harness.off_thread);
}

TEST_CASE("code session: varias llamadas en una respuesta, en orden", "[code_session]") {
    Harness harness;
    harness.open();
    harness.respond({
        calls_response({{"c1", "count", R"({"n":1})"}, {"c2", "fail", "{}"},
                        {"c3", "count", R"({"n":2})"}}),
        answer_response("Hecho."),
    });

    CHECK(harness.run_turn("varias").reason == TurnEnd::Answered);
    CHECK(harness.tool_contents() ==
          std::vector<std::string>{"count 1", "Something failed.", "count 2"});
    CHECK(harness.probe->counted() == std::vector<std::string>{R"({"n":1})", R"({"n":2})"});
    REQUIRE(harness.ready.size() == 3);
    CHECK(harness.ready[2].index == 2);
    REQUIRE(harness.results.size() == 3);
    CHECK(harness.results[1].second.status == ToolStatus::Error);
    CHECK(harness.results[2].second.status == ToolStatus::Ok);
    CHECK(one_result_per_call(harness.session->history()));
}

TEST_CASE("code session: cancelar durante la primera petición descarta la respuesta a medias "
          "y regresa el mensaje",
          "[code_session][cancelar]") {
    Harness harness;
    harness.open();
    harness.transport->block_at = 0;
    harness.transport->chunk_before_block = chunk({{"content", "a medias"}});

    REQUIRE(harness.session->send("hola"));
    REQUIRE(harness.transport->blocked.wait_for(kThreadTimeout));
    CHECK(harness.session->busy());
    CHECK(harness.session->state() == LoopState::Requesting);
    CHECK_FALSE(harness.session->send("otro")); // Ocupada.

    const auto start = Clock::now();
    harness.session->cancel();
    REQUIRE(harness.wait_turn(0));
    chatbot_test::report_latency("cancelar durante la petición", Clock::now() - start);
    CHECK(harness.turns.back().reason == TurnEnd::Cancelled);
    CHECK(harness.turns.back().unsent_input == "hola");
    // Como antes del send: sin asistente a medias y sin el mensaje del usuario.
    REQUIRE(harness.session->history().size() == 1);
    CHECK(harness.session->history()[0].role == Role::System);

    check_next_message_works(harness);
}

TEST_CASE("code session: cancelar en la petición del segundo paso no quita el mensaje",
          "[code_session][cancelar]") {
    Harness harness;
    harness.open();
    harness.transport->block_at = 1;
    harness.respond({calls_response({{"c1", "count", "{}"}})});

    REQUIRE(harness.session->send("cuenta"));
    REQUIRE(harness.drain_until([&] {
        return harness.results.size() == 1 && harness.session->state() == LoopState::Requesting;
    }));
    REQUIRE(harness.transport->blocked.wait_for(kThreadTimeout));
    harness.session->cancel();
    REQUIRE(harness.wait_turn(0));

    CHECK(harness.turns.back().reason == TurnEnd::Cancelled);
    CHECK(harness.turns.back().unsent_input.empty());
    REQUIRE(harness.session->history().size() == 4); // Sistema, usuario, asistente y su tool.
    CHECK(harness.session->history()[3].content == "count 1");

    check_next_message_works(harness);
}

TEST_CASE("code session: cancelar durante una herramienta con otras pendientes",
          "[code_session][cancelar]") {
    Harness harness;
    harness.open();
    harness.respond({calls_response(
        {{"c1", "count", "{}"}, {"c2", "block", "{}"}, {"c3", "count", R"({"n":3})"}})});

    REQUIRE(harness.session->send("corre"));
    harness.wait_block_running();
    const auto start = Clock::now();
    harness.session->cancel();
    REQUIRE(harness.wait_turn(0));
    chatbot_test::report_latency("cancelar durante una herramienta", Clock::now() - start);

    CHECK(harness.turns.back().reason == TurnEnd::Cancelled);
    CHECK(harness.tool_contents() == std::vector<std::string>{"count 1", kCancelled, kCancelled});
    CHECK(harness.probe->counted().size() == 1);
    CHECK(one_result_per_call(harness.session->history()));

    check_next_message_works(harness);
}

TEST_CASE("code session: cancelar esperando aprobación termina el turno ya",
          "[code_session][cancelar]") {
    Harness harness;
    Options options;
    options.rule = [](std::string_view name, std::string_view) {
        return name == "count" ? Permission::Ask : Permission::Allow;
    };
    harness.open(options);
    harness.respond({calls_response({{"c1", "count", "{}"}, {"c2", "count", R"({"n":2})"}})});

    REQUIRE(harness.session->send("corre"));
    REQUIRE(harness.drain_until(
        [&] { return harness.session->state() == LoopState::AwaitingApproval; }));
    const std::optional<PendingApproval> pending = harness.session->pending_approval();
    REQUIRE(pending.has_value());
    CHECK(pending->kind == ApprovalKind::Other);
    CHECK(pending->call.id == "c1");
    CHECK(pending->call.name == "count");

    harness.session->cancel();
    CHECK_FALSE(harness.session->busy());
    CHECK_FALSE(harness.session->pending_approval().has_value());
    REQUIRE(harness.wait_turn(0));
    CHECK(harness.turns.back().reason == TurnEnd::Cancelled);
    CHECK(harness.tool_contents() ==
          std::vector<std::string>{"The user rejected this action.", kCancelled});
    CHECK(harness.probe->counted().empty());
    CHECK(one_result_per_call(harness.session->history()));

    check_next_message_works(harness);
}

TEST_CASE("code session: cancelar entre dos llamadas", "[code_session][cancelar]") {
    Harness harness;
    harness.open();
    harness.respond({calls_response({{"c1", "count", R"({"n":1})"},
                                     {"c2", "count", R"({"n":2})"},
                                     {"c3", "count", R"({"n":3})"}})});
    // El aviso del primer resultado llega cuando la segunda ya salió al hilo de trabajo.
    harness.after_result = [&](const ToolCallInfo& call) {
        if (call.id == "c1") {
            harness.session->cancel();
        }
    };

    CHECK(harness.run_turn("corre").reason == TurnEnd::Cancelled);
    CHECK(harness.tool_contents() == std::vector<std::string>{"count 1", kCancelled, kCancelled});
    CHECK(one_result_per_call(harness.session->history()));

    harness.after_result = {};
    check_next_message_works(harness);
}

TEST_CASE("code session: argumentos rotos se guardan como {} y el modelo corrige",
          "[code_session]") {
    const std::string broken =
        GENERATE(std::string{R"({"n": 1)"}, std::string{"[1, 2]"}, std::string{R"("texto")"});
    Harness harness;
    harness.open();
    harness.respond({
        calls_response({{"c1", "count", broken}}),
        calls_response({{"c2", "count", R"({"n":1})"}}),
        answer_response("Listo."),
    });

    CHECK(harness.run_turn("cuenta").reason == TurnEnd::Answered);
    const std::vector<Message>& history = harness.session->history();
    REQUIRE(history.size() >= 4);
    REQUIRE(history[2].tool_calls.size() == 1);
    CHECK(history[2].tool_calls[0].arguments == "{}");
    CHECK(history[3].content.starts_with("Invalid arguments for count: "));
    CHECK(history[3].content.ends_with(" Received: " + broken));
    CHECK(harness.body(1)["messages"][2]["tool_calls"][0]["function"]["arguments"] == "{}");
    REQUIRE_FALSE(harness.results.empty());
    CHECK(harness.results[0].second.status == ToolStatus::InvalidArguments);
    CHECK(harness.probe->counted() == std::vector<std::string>{R"({"n":1})"});
    CHECK(one_result_per_call(history));
}

TEST_CASE("code session: nombre inválido o vacío se guarda con un nombre válido",
          "[code_session]") {
    Harness harness;
    harness.open();
    harness.respond({
        calls_response({{"c1", "rm -rf /", "{}"}, {"c2", "", R"({"a":1})"}}),
        answer_response("Listo."),
    });

    CHECK(harness.run_turn("borra").reason == TurnEnd::Answered);
    const std::vector<Message>& history = harness.session->history();
    REQUIRE(history[2].tool_calls.size() == 2);
    CHECK(history[2].tool_calls[0].name == "invalid_tool_name");
    CHECK(history[2].tool_calls[1].name == "invalid_tool_name");
    CHECK(history[2].tool_calls[1].arguments == R"({"a":1})");
    const std::string available = " Available tools: count, fail, block, todo_write.";
    CHECK(history[3].content == "Unknown tool: rm -rf /." + available);
    CHECK(history[4].content == "Unknown tool: ." + available);
    const json sent = harness.body(1)["messages"][2]["tool_calls"];
    CHECK(sent[0]["function"]["name"] == "invalid_tool_name");
    CHECK(sent[1]["function"]["name"] == "invalid_tool_name");
    REQUIRE(harness.ready.size() == 2);
    CHECK(harness.ready[0].summary == "Herramienta desconocida: rm -rf /");
    CHECK(harness.ready[0].label.empty());
    CHECK(harness.results[0].second.status == ToolStatus::UnknownTool);
    CHECK(one_result_per_call(history));
}

TEST_CASE("code session: herramienta desconocida", "[code_session]") {
    Harness harness;
    harness.open();
    harness.respond({calls_response({{"c1", "nope", "{}"}}), answer_response("Listo.")});

    CHECK(harness.run_turn("usa nope").reason == TurnEnd::Answered);
    const std::vector<Message>& history = harness.session->history();
    CHECK(history[2].tool_calls[0].name == "nope");
    CHECK(history[3].content ==
          "Unknown tool: nope. Available tools: count, fail, block, todo_write.");
    REQUIRE(harness.results.size() == 1);
    CHECK(harness.results[0].second.status == ToolStatus::UnknownTool);
    CHECK(harness.results[0].second.display == "Herramienta desconocida: nope");
}

TEST_CASE("code session: límite de peticiones por turno", "[code_session][limites]") {
    Harness harness;
    Options options;
    options.limits.max_steps = 2;
    harness.open(options);
    harness.respond({
        calls_response({{"c1", "count", R"({"n":1})"}}),
        calls_response({{"c2", "count", R"({"n":2})"}}),
    });

    CHECK(harness.run_turn("sin fin").reason == TurnEnd::StepLimit);
    CHECK(harness.transport->inner.requests.size() == 2);
    CHECK(harness.probe->counted().size() == 2);
    CHECK(harness.notices == std::vector<std::string>{
                                 "Se detuvo el turno: llegó al límite de 2 peticiones al modelo "
                                 "(code.max_steps)."});
    CHECK(one_result_per_call(harness.session->history()));

    check_next_message_works(harness);
}

TEST_CASE("code session: la misma llamada tres veces seguidas detiene el turno",
          "[code_session][limites]") {
    Harness harness;
    harness.open();
    // FakeTransport repite la última respuesta: la misma llamada en cada paso (el núcleo cambia
    // los ids repetidos).
    harness.respond({calls_response({{"c1", "count", R"({"n":1})"}})});

    CHECK(harness.run_turn("repite").reason == TurnEnd::RepeatedCalls);
    CHECK(harness.transport->inner.requests.size() == 3);
    CHECK(harness.probe->counted().size() == 2); // La tercera no se ejecuta.
    const std::vector<std::string> contents = harness.tool_contents();
    REQUIRE(contents.size() == 3);
    CHECK(contents[2] ==
          "Not run: the same call was repeated 3 times in a row, so the turn was stopped.");
    CHECK(harness.notices ==
          std::vector<std::string>{
              "Se detuvo el turno: el modelo repitió la misma llamada 3 veces seguidas."});
    CHECK(one_result_per_call(harness.session->history()));

    check_next_message_works(harness);
}

TEST_CASE("code session: tres llamadas inválidas seguidas detienen el turno",
          "[code_session][limites]") {
    Harness harness;
    harness.open();
    // Argumentos rotos, una herramienta desconocida y otros argumentos rotos; la cuarta queda
    // pendiente y recibe su resultado sin ejecutarse.
    harness.respond({calls_response({{"c1", "count", "{"},
                                     {"c2", "nope", "{}"},
                                     {"c3", "count", "[1"},
                                     {"c4", "count", R"({"n":1})"}})});

    CHECK(harness.run_turn("rompe").reason == TurnEnd::InvalidCalls);
    CHECK(harness.transport->inner.requests.size() == 1);
    CHECK(harness.probe->counted().empty());
    const std::vector<std::string> contents = harness.tool_contents();
    REQUIRE(contents.size() == 4);
    CHECK(contents[3] == "Not run: 3 calls in a row were invalid, so the turn was stopped.");
    REQUIRE(harness.notices.size() == 1);
    CHECK(harness.notices[0].starts_with("Se detuvo el turno: el modelo mandó 3 llamadas seguidas"));
    CHECK(one_result_per_call(harness.session->history()));

    check_next_message_works(harness);
}

TEST_CASE("code session: 429 o error de red en el primer paso o a la mitad del turno",
          "[code_session]") {
    const int status = GENERATE(429, 0);
    const bool first_step = GENERATE(true, false);
    Harness harness;
    harness.open();
    HttpResponse failure{status, "", std::nullopt, false, status == 0 ? "sin red" : ""};
    if (first_step) {
        harness.respond({failure});
    } else {
        harness.respond({calls_response({{"c1", "count", "{}"}}), failure});
    }

    const TurnOutcome turn = harness.run_turn("cuenta");
    CHECK(turn.reason == TurnEnd::Error);
    REQUIRE(turn.error.has_value());
    CHECK(turn.error->kind == (status == 429 ? ErrorKind::RateLimited : ErrorKind::Network));
    if (first_step) {
        // Sin ningún paso completado, el mensaje regresa y el historial queda como antes.
        CHECK(turn.unsent_input == "cuenta");
        CHECK(harness.session->history().size() == 1);
    } else {
        // Lo completado (el paso con la herramienta) se queda.
        CHECK(turn.unsent_input.empty());
        REQUIRE(harness.session->history().size() == 4);
        CHECK(harness.session->history()[3].content == "count 1");
    }
    CHECK(one_result_per_call(harness.session->history()));

    check_next_message_works(harness);
}

TEST_CASE("code session: respuesta sin texto ni llamadas no se guarda", "[code_session]") {
    Harness harness;
    harness.open();
    harness.respond({ok(kDone)});

    const TurnOutcome turn = harness.run_turn("hola");
    CHECK(turn.reason == TurnEnd::Error);
    REQUIRE(turn.error.has_value());
    CHECK(turn.error->kind == ErrorKind::BadResponse);
    CHECK(turn.unsent_input == "hola");
    CHECK(harness.session->history().size() == 1);

    check_next_message_works(harness);
}

TEST_CASE("code session: preguntar, permitir y permitir siempre", "[code_session][permisos]") {
    Harness harness;
    Options options;
    options.rule = [](std::string_view name, std::string_view) {
        return name == "count" ? Permission::Ask : Permission::Allow;
    };
    harness.open(options);
    harness.respond({
        calls_response({{"c1", "count", R"({"n":1})"}}),
        calls_response({{"c2", "count", R"({"n":2})"}}),
        calls_response({{"c3", "count", R"({"n":3})"}}),
        answer_response("Listo."),
    });

    CHECK_FALSE(harness.session->respond_approval(ApprovalDecision::Allow)); // Nada pendiente.
    REQUIRE(harness.session->send("cuenta"));
    const auto awaiting = [&] { return harness.session->state() == LoopState::AwaitingApproval; };
    REQUIRE(harness.drain_until(awaiting));
    CHECK(harness.session->pending_approval()->call.id == "c1");
    CHECK(harness.probe->counted().empty());
    REQUIRE(harness.session->respond_approval(ApprovalDecision::Allow));

    REQUIRE(harness.drain_until(awaiting));
    CHECK(harness.session->pending_approval()->call.id == "c2");
    REQUIRE(harness.session->respond_approval(ApprovalDecision::AllowAlways));

    REQUIRE(harness.wait_turn(0)); // c3 ya no pregunta.
    CHECK(harness.turns.back().reason == TurnEnd::Answered);
    CHECK(harness.probe->counted().size() == 3);
    CHECK(std::count(harness.states.begin(), harness.states.end(),
                     LoopState::AwaitingApproval) == 2);
    CHECK(one_result_per_call(harness.session->history()));
}

TEST_CASE("code session: rechazar con motivo y el turno sigue", "[code_session][permisos]") {
    Harness harness;
    Options options;
    options.rule = [](std::string_view name, std::string_view) {
        return name == "count" ? Permission::Ask : Permission::Allow;
    };
    harness.open(options);
    harness.respond({calls_response({{"c1", "count", "{}"}}), answer_response("Entendido.")});

    REQUIRE(harness.session->send("cuenta"));
    REQUIRE(harness.drain_until(
        [&] { return harness.session->state() == LoopState::AwaitingApproval; }));
    REQUIRE(harness.session->respond_approval(ApprovalDecision::Reject, "no hace falta"));
    REQUIRE(harness.wait_turn(0));

    CHECK(harness.turns.back().reason == TurnEnd::Answered);
    CHECK(harness.tool_contents() ==
          std::vector<std::string>{"The user rejected this action. Reason: no hace falta"});
    CHECK(harness.transport->inner.requests.size() == 2);
    CHECK(harness.probe->counted().empty());
}

TEST_CASE("code session: Deny y el modo sin interfaz rechazan sin preguntar",
          "[code_session][permisos]") {
    Harness harness;
    Options options;
    std::string expected;
    SECTION("Deny") {
        options.rule = [](std::string_view name, std::string_view) {
            return name == "count" ? Permission::Deny : Permission::Allow;
        };
        expected = "Denied.";
    }
    SECTION("sin interfaz, Ask se rechaza") {
        options.rule = [](std::string_view, std::string_view) { return Permission::Ask; };
        options.interactive = false;
        expected = "Nobody can approve it.";
    }
    harness.open(options);
    harness.respond({calls_response({{"c1", "count", "{}"}}), answer_response("Entendido.")});

    CHECK(harness.run_turn("cuenta").reason == TurnEnd::Answered);
    CHECK(harness.tool_contents() == std::vector<std::string>{expected});
    CHECK(std::count(harness.states.begin(), harness.states.end(),
                     LoopState::AwaitingApproval) == 0);
    CHECK(harness.probe->counted().empty());
}

TEST_CASE("code session: el recorte usa el límite del modo código, no el del chat",
          "[code_session][limites]") {
    Harness harness;
    Options options;
    std::size_t expected_messages = 0;
    SECTION("sin límite por defecto: cabe lo que el chat (32 000) quitaría") {
        expected_messages = 4;
    }
    SECTION("un límite pequeño sí recorta") {
        options.limits.history_limit_bytes = 1000;
        expected_messages = 2;
    }
    harness.open(options);
    harness.respond({answer_response("uno"), answer_response("dos")});

    CHECK(harness.run_turn(std::string(20000, 'a')).reason == TurnEnd::Answered);
    CHECK(harness.run_turn(std::string(20000, 'b')).reason == TurnEnd::Answered);
    CHECK(harness.body(1)["messages"].size() == expected_messages);
}

TEST_CASE("code session: cuánto contexto va, estimado y según el servidor",
          "[code_session][contexto]") {
    Harness harness;
    harness.open();
    CHECK(harness.session->context().tokens == 0);
    harness.respond({measured("uno", 10000, 50), answer_response("dos")});

    CHECK(harness.run_turn("hola").reason == TurnEnd::Answered);
    CHECK(harness.body(0)["stream_options"] == json{{"include_usage", true}});
    const std::size_t first_bytes = harness.transport->inner.requests[0].body.size();
    REQUIRE(harness.contexts.size() == 2);
    CHECK(harness.contexts[0].estimated); // Antes de mandar: bytes entre 3.5.
    CHECK(harness.contexts[0].tokens == (first_bytes * 2 + 6) / 7);
    CHECK_FALSE(harness.contexts[1].estimated);
    CHECK(harness.contexts[1].tokens == 10050);
    CHECK(harness.contexts[1].window == 128000);
    CHECK(harness.contexts[1].percent() == 7);

    // Sin "usage": parte de lo que se midió y estima solo lo nuevo.
    CHECK(harness.run_turn("otra").reason == TurnEnd::Answered);
    const std::size_t grown = harness.transport->inner.requests[1].body.size() - first_bytes;
    const chatbot::code::ContextUsage& now = harness.session->context();
    CHECK(now.estimated);
    CHECK(now.tokens == 10000 + (grown * 2 + 6) / 7);
    CHECK(now.requests == 2);
    CHECK(now.peak == 10050);
    CHECK_FALSE(harness.off_thread);
}

TEST_CASE("code session: la ventana, de config.json, del proveedor o del error del servidor",
          "[code_session][contexto]") {
    using chatbot::code::WindowSource;
    Harness harness;
    Options options;
    std::atomic<int> asked{0};
    options.model = {"nvidia", "m", std::nullopt,
                     [&asked](const chatbot::CancelToken&) -> std::optional<std::size_t> {
                         ++asked;
                         return 64000;
                     }};
    SECTION("configurada: no se pregunta") {
        options.model.context_window = 32000;
        harness.open(options);
        CHECK(harness.session->context().window == 32000);
        CHECK(harness.session->context().source == WindowSource::Config);
        harness.session.reset();
        CHECK(asked == 0);
    }
    SECTION("la del proveedor llega sola; otro modelo vuelve a preguntar") {
        harness.open(options);
        CHECK(harness.session->context().source == WindowSource::Default);
        const auto wait = [&harness](WindowSource source) {
            REQUIRE(harness.drain_until(
                [&] { return harness.session->context().source == source; }));
        };
        wait(WindowSource::Provider);
        CHECK(harness.session->context().window == 64000);
        GatedTransport* other = nullptr;
        // Mismo modelo (solo cambió la key): no se vuelve a preguntar.
        REQUIRE(harness.session->set_client(make_client(other), {}, options.model));
        CHECK(harness.session->context().window == 64000);
        options.model.model = "otro";
        REQUIRE(harness.session->set_client(make_client(other), {}, options.model));
        CHECK(harness.session->context().source == WindowSource::Default);
        wait(WindowSource::Provider);
        CHECK(asked == 2);
    }
    SECTION("una consulta lenta no traba ni abrir ni cerrar") {
        options.model.find_window =
            [](const chatbot::CancelToken& cancel) -> std::optional<std::size_t> {
            (void)cancel.wait_for(2 * kThreadTimeout);
            return std::nullopt;
        };
        harness.open(options);
        const auto start = Clock::now();
        harness.session.reset();
        CHECK(Clock::now() - start < std::chrono::seconds{2});
    }
    SECTION("la que dice el servidor al rechazar gana a la del proveedor") {
        options.model.find_window = nullptr;
        harness.open(options);
        harness.respond({HttpResponse{
            400,
            R"({"error":{"message":"This model's maximum context length is 8192 tokens."}})",
            std::nullopt, false, ""}});
        const TurnOutcome outcome = harness.run_turn("hola");
        CHECK(outcome.reason == TurnEnd::Error);
        CHECK(outcome.unsent_input == "hola");
        CHECK(harness.session->context().window == 8192);
        CHECK(harness.session->context().source == WindowSource::Error);
        CHECK(harness.transport->inner.requests.size() == 1); // Sin recortar a la mitad.
    }
}

TEST_CASE("code session: lista de tareas", "[code_session]") {
    Harness harness;
    harness.open();
    harness.respond({
        calls_response({{"c1", "todo_write",
                         R"({"todos":[{"content":"Leer","status":"in_progress","active_form":"Leyendo"}]})"}}),
        answer_response("Listo."),
    });

    CHECK(harness.run_turn("planea").reason == TurnEnd::Answered);
    REQUIRE(harness.todo_lists.size() == 1);
    REQUIRE(harness.session->todos().size() == 1);
    CHECK(harness.session->todos()[0].content == "Leer");
    CHECK(harness.session->todos()[0].status == TodoStatus::InProgress);
}

TEST_CASE("code session: el destructor con una herramienta bloqueada termina en < 2 s",
          "[code_session][cancelar]") {
    Harness harness;
    harness.open();
    harness.respond({calls_response({{"c1", "block", "{}"}})});

    REQUIRE(harness.session->send("espera"));
    harness.wait_block_running();
    const auto start = Clock::now();
    harness.session.reset();
    chatbot_test::report_latency("destruir la sesión con una herramienta", Clock::now() - start);

    // Lo que quedó en la cola ya no hace nada.
    const std::size_t results = harness.results.size();
    harness.queue.run_until([] { return false; }, std::chrono::milliseconds{50});
    CHECK(harness.results.size() == results);
    CHECK(harness.turns.empty());
}

TEST_CASE("code session: destruir durante la petición termina en < 2 s y la cola no toca nada",
          "[code_session][cancelar]") {
    Harness harness;
    harness.open();
    harness.transport->block_at = 0;
    harness.transport->chunk_before_block = chunk({{"content", "a medias"}});

    REQUIRE(harness.session->send("hola"));
    REQUIRE(harness.transport->blocked.wait_for(kThreadTimeout));
    CHECK(harness.session->state() == LoopState::Requesting);
    const auto start = Clock::now();
    harness.session.reset();
    const auto elapsed = Clock::now() - start;
    chatbot_test::report_latency("destruir la sesión durante la petición", elapsed);
    CHECK(elapsed < std::chrono::seconds{2});

    // Lo que el hilo de trabajo dejó en la cola ya no hace nada.
    const std::size_t texts = harness.texts.size();
    harness.queue.run_until([] { return false; }, std::chrono::milliseconds{50});
    CHECK(harness.texts.size() == texts);
    CHECK(harness.turns.empty());
    CHECK_FALSE(harness.off_thread);
}

TEST_CASE("code session: destruir esperando aprobación termina en < 2 s y la cola no toca nada",
          "[code_session][cancelar]") {
    Harness harness;
    Options options;
    options.rule = [](std::string_view name, std::string_view) {
        return name == "count" ? Permission::Ask : Permission::Allow;
    };
    harness.open(options);
    harness.respond({calls_response({{"c1", "count", "{}"}})});

    REQUIRE(harness.session->send("corre"));
    REQUIRE(harness.drain_until(
        [&] { return harness.session->state() == LoopState::AwaitingApproval; }));
    const auto start = Clock::now();
    harness.session.reset();
    const auto elapsed = Clock::now() - start;
    chatbot_test::report_latency("destruir la sesión esperando aprobación", elapsed);
    CHECK(elapsed < std::chrono::seconds{2});

    const std::size_t results = harness.results.size();
    harness.queue.run_until([] { return false; }, std::chrono::milliseconds{50});
    CHECK(harness.results.size() == results);
    CHECK(harness.turns.empty());
    CHECK(harness.probe->counted().empty());
    CHECK_FALSE(harness.off_thread);
}

TEST_CASE("code session: set_client entre turnos usa el cliente nuevo con todo el historial",
          "[code_session][cliente]") {
    Harness harness;
    harness.open();
    harness.respond({calls_response({{"c1", "count", R"({"n":1})"}}), answer_response("Uno.")});
    CHECK(harness.run_turn("cuenta").reason == TurnEnd::Answered);
    REQUIRE(harness.transport->inner.requests.size() == 2);
    const std::string system = harness.session->history()[0].content;

    GatedTransport* second = nullptr;
    REQUIRE(harness.session->set_client(make_client(second), {}));
    harness.transport = second; // El primero se destruyó con su cliente.
    harness.respond({answer_response("Dos.")});
    const TurnOutcome turn = harness.run_turn("otra");
    CHECK(turn.reason == TurnEnd::Answered);
    CHECK(turn.answer == "Dos.");

    REQUIRE(second->inner.requests.size() == 1);
    const json messages = harness.body(0)["messages"];
    REQUIRE(messages.size() == 6);
    CHECK(messages[0]["content"] == system);
    CHECK(messages[1]["content"] == "cuenta");
    REQUIRE(messages[2]["tool_calls"].size() == 1);
    CHECK(messages[2]["tool_calls"][0]["id"] == "c1");
    CHECK(messages[3] == json{{"role", "tool"}, {"tool_call_id", "c1"}, {"content", "count 1"}});
    CHECK(messages[4]["content"] == "Uno.");
    CHECK(messages[5]["content"] == "otra");
    CHECK(harness.session->history().size() == 7);
    CHECK(harness.session->history()[0].content == system);
    CHECK(one_result_per_call(harness.session->history()));
}

TEST_CASE("code session: set_client con un turno en curso no cambia nada",
          "[code_session][cliente][cancelar]") {
    Harness harness;
    GatedTransport* unused = nullptr;
    SECTION("Requesting") {
        harness.open();
        harness.transport->block_at = 0;
        REQUIRE(harness.session->send("hola"));
        REQUIRE(harness.transport->blocked.wait_for(kThreadTimeout));
        CHECK(harness.session->state() == LoopState::Requesting);
        CHECK_FALSE(harness.session->set_client(make_client(unused), {"x"}));
    }
    SECTION("Running") {
        harness.open();
        harness.respond({calls_response({{"c1", "block", "{}"}})});
        REQUIRE(harness.session->send("espera"));
        harness.wait_block_running();
        CHECK_FALSE(harness.session->set_client(make_client(unused), {"x"}));
    }
    SECTION("AwaitingApproval") {
        Options options;
        options.rule = [](std::string_view, std::string_view) { return Permission::Ask; };
        harness.open(options);
        harness.respond({calls_response({{"c1", "count", "{}"}})});
        REQUIRE(harness.session->send("corre"));
        REQUIRE(harness.drain_until(
            [&] { return harness.session->state() == LoopState::AwaitingApproval; }));
        CHECK_FALSE(harness.session->set_client(make_client(unused), {"x"}));
    }
    CHECK(harness.session->busy());
    harness.session->cancel();
    REQUIRE(harness.wait_turn(0));
    CHECK(harness.turns.back().reason == TurnEnd::Cancelled);

    // El siguiente turno sigue yendo al transporte original.
    check_next_message_works(harness);
}

TEST_CASE("code session: set_client sin cliente devuelve false", "[code_session][cliente]") {
    Harness harness;
    harness.open();
    CHECK_FALSE(harness.session->set_client(nullptr, {"x"}));
    check_next_message_works(harness);
}

TEST_CASE("code session: set_client agrega los secretos nuevos a los que se ocultan",
          "[code_session][cliente]") {
    Harness harness;
    Options options;
    options.with_read = true;
    options.secrets = {"clave-vieja"};
    harness.open(options);
    project_root_test::write_file(harness.project.proy / "llaves.txt",
                                  "vieja=clave-vieja\nnueva=clave-nueva\n");
    const auto read_turn = [&harness] {
        harness.respond({calls_response({{"c1", "read", R"({"path":"llaves.txt"})"}}),
                         answer_response("Leído.")});
        CHECK(harness.run_turn("lee").reason == TurnEnd::Answered);
        REQUIRE(harness.transport->inner.requests.size() == 2);
        const json messages = harness.body(1)["messages"];
        REQUIRE(messages.back()["role"] == "tool");
        return messages.back()["content"].get<std::string>();
    };

    const std::string before = read_turn();
    CHECK(before.find("clave-vieja") == std::string::npos);
    CHECK(before.find("clave-nueva") != std::string::npos);

    GatedTransport* second = nullptr;
    REQUIRE(harness.session->set_client(make_client(second), {"clave-nueva"}));
    harness.transport = second;
    const std::string after = read_turn();
    CHECK(after.find("clave-nueva") == std::string::npos);
    CHECK(after.find("clave-vieja") == std::string::npos); // Sigue siendo una key.
}

// ---- Editar con aprobación (las herramientas de verdad) ---------------------------------------

namespace {

/// Una sesión con las herramientas de verdad sobre un proyecto con a.txt ("uno\ndos\n").
struct EditHarness : Harness {
    std::filesystem::path file = project.proy / "a.txt";

    explicit EditHarness(PermissionMode mode = PermissionMode::Ask, bool interactive = true,
                         PermissionEngine engine = PermissionEngine{}) {
        project_root_test::write_file(file, "uno\ndos\n");
        Options options;
        options.standard = std::move(engine);
        options.mode = mode;
        options.interactive = interactive;
        options.saved = true;
        open(options);
    }

    [[nodiscard]] std::string disk() const { return project_root_test::disk(file); }

    void ask(const std::string& text = "edita") {
        REQUIRE(session->send(text));
        wait_question();
    }
    void wait_question() {
        REQUIRE(drain_until([this] { return session->state() == LoopState::AwaitingApproval; }));
    }
    void finish_turn(TurnEnd reason = TurnEnd::Answered) {
        REQUIRE(wait_turn(turns_seen));
        ++turns_seen;
        CHECK(turns.back().reason == reason);
        CHECK(one_result_per_call(session->history()));
    }
    std::size_t turns_seen = 0;
};

std::string edit_args(const std::string& before, const std::string& after,
                      const std::string& path = "a.txt") {
    return json{{"path", path}, {"old_string", before}, {"new_string", after}}.dump();
}

std::string write_args(const std::string& path, const std::string& content) {
    return json{{"path", path}, {"content", content}}.dump();
}

const std::string kReadA = R"({"path":"a.txt"})";
const std::string kRejected = "The user rejected this action.";

std::vector<std::string> tool_names(const json& body) {
    std::vector<std::string> names;
    for (const json& tool : body["tools"]) {
        names.push_back(tool["function"]["name"].get<std::string>());
    }
    return names;
}

} // namespace

TEST_CASE("editar: la pregunta enseña lo que se aplica", "[code_session][editar]") {
    EditHarness h;
    h.respond({calls_response({{"c1", "read", kReadA}, {"c2", "edit", edit_args("dos", "tres")}}),
               calls_response({{"c3", "write", write_args("n/b.txt", "nuevo\n")}}),
               answer_response("Listo.")});
    h.ask();
    std::optional<PendingApproval> pending = h.session->pending_approval();
    REQUIRE(pending.has_value());
    CHECK(pending->kind == ApprovalKind::Edit);
    CHECK(pending->call.id == "c2");
    REQUIRE(pending->change != nullptr);
    CHECK(pending->change->shown == "a.txt");
    CHECK(*pending->change->diff.after == "uno\ntres\n");
    CHECK(h.disk() == "uno\ndos\n"); // Nada se escribe antes de la respuesta.
    CHECK_FALSE(h.session->set_mode(PermissionMode::AcceptEdits));
    REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));

    h.wait_question();
    CHECK(h.disk() == "uno\ntres\n");
    pending = h.session->pending_approval();
    CHECK(pending->kind == ApprovalKind::Create);
    CHECK_FALSE(std::filesystem::exists(h.project.proy / "n"));
    REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
    h.finish_turn();
    CHECK(project_root_test::disk(h.project.proy / "n" / "b.txt") == "nuevo\n");
    CHECK(h.tool_contents()[2] == "Created n/b.txt (1 lines). New folders: n/");
    CHECK(h.session->mode() == PermissionMode::Ask);
}

TEST_CASE("editar: rechazar, con y sin motivo, no escribe nada", "[code_session][editar]") {
    EditHarness h;
    std::string reason;
    std::string expected = kRejected;
    SECTION("sin motivo") {}
    SECTION("con motivo") {
        reason = "usa cuatro";
        expected += " Reason: usa cuatro";
    }
    h.respond({calls_response({{"c1", "read", kReadA}, {"c2", "edit", edit_args("dos", "tres")}}),
               answer_response("Bien.")});
    h.ask();
    REQUIRE(h.session->respond_approval(ApprovalDecision::Reject, reason));
    h.finish_turn();
    CHECK(h.tool_contents()[1] == expected);
    CHECK(h.disk() == "uno\ndos\n");
}

TEST_CASE("editar: tres ediciones y la segunda rechazada", "[code_session][editar]") {
    EditHarness h;
    h.respond({calls_response({{"c0", "read", kReadA},
                               {"c1", "edit", edit_args("uno", "1")},
                               {"c2", "edit", edit_args("dos", "2")},
                               {"c3", "edit", edit_args("1\n", "1\n1.5\n")}}),
               answer_response("Listo.")});
    h.ask();
    REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
    h.wait_question();
    REQUIRE(h.session->respond_approval(ApprovalDecision::Reject));
    h.wait_question(); // La tercera se preparó sobre lo que dejó la primera.
    REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
    h.finish_turn();
    CHECK(h.disk() == "1\n1.5\ndos\n");
    CHECK(h.tool_contents()[2] == kRejected);
}

TEST_CASE("editar: sí y no preguntar más cambia el modo de la sesión", "[code_session][editar]") {
    EditHarness h;
    h.respond({calls_response({{"c0", "read", kReadA}, {"c1", "edit", edit_args("uno", "1")}}),
               calls_response({{"c2", "edit", edit_args("dos", "2")}}), answer_response("Listo.")});
    h.ask();
    REQUIRE(h.session->respond_approval(ApprovalDecision::AllowAlways));
    h.finish_turn();
    CHECK(h.disk() == "1\n2\n");
    CHECK(h.session->mode() == PermissionMode::AcceptEdits);
    const std::string system = h.body(1)["messages"][0]["content"].get<std::string>();
    CHECK(system.ends_with("without asking.\n"));
    CHECK(h.session->permissions().settings().rules.empty());
}

TEST_CASE("editar: si preparar falla, el modelo lo recibe sin preguntar", "[code_session][editar]") {
    EditHarness h;
    h.respond({calls_response({{"c1", "edit", edit_args("dos", "tres")}}),
               answer_response("Listo.")});
    CHECK(h.run_turn("edita").reason == TurnEnd::Answered);
    CHECK(h.tool_contents() == std::vector<std::string>{"Read the file first: a.txt"});
    CHECK(std::count(h.states.begin(), h.states.end(), LoopState::AwaitingApproval) == 0);
}

TEST_CASE("editar: el archivo cambia durante la pregunta", "[code_session][editar]") {
    EditHarness h;
    h.respond({calls_response({{"c0", "read", kReadA}, {"c1", "edit", edit_args("uno", "1")}}),
               answer_response("Listo.")});
    h.ask();
    project_root_test::write_file(h.file, "uno\nmío\n");
    REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
    h.finish_turn();
    CHECK(h.disk() == "uno\nmío\n");
    REQUIRE(h.results.size() == 2);
    CHECK(h.results[1].second.is_error());
    CHECK(h.results[1].second.change == nullptr);
}

TEST_CASE("editar: Esc en la pregunta, al preparar y al escribir", "[code_session][editar]") {
    EditHarness h;
    h.respond({calls_response({{"c0", "read", kReadA},
                               {"c1", "edit", edit_args("uno", "1")},
                               {"c2", "edit", edit_args("dos", "2")}})});
    SECTION("en la pregunta") {
        h.ask();
        h.session->cancel();
        h.finish_turn(TurnEnd::Cancelled);
        CHECK(h.disk() == "uno\ndos\n");
        CHECK(h.tool_contents()[1] == kRejected);
        CHECK(h.tool_contents()[2] == kCancelled);
    }
    SECTION("al preparar") {
        REQUIRE(h.session->send("edita"));
        REQUIRE(h.drain_until([&] { return h.ready.size() == 2; })); // c1 se está preparando.
        h.session->cancel();
        h.finish_turn(TurnEnd::Cancelled);
        CHECK(h.disk() == "uno\ndos\n");
        CHECK(h.tool_contents()[1] == kCancelled);
    }
    SECTION("al escribir: se termina y se dice") {
        h.ask();
        REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
        h.session->cancel();
        h.finish_turn(TurnEnd::Cancelled);
        CHECK(h.disk() == "1\ndos\n");
        CHECK(h.tool_contents()[1].starts_with("Edited a.txt (+1 -1)."));
        CHECK(h.tool_contents()[2] == kCancelled);
        const std::optional<chatbot::code::UndoReport> undone = h.session->undo();
        REQUIRE(undone.has_value());
        CHECK(undone->restored == std::vector<std::string>{"a.txt"});
        CHECK(h.disk() == "uno\ndos\n");
    }
    check_next_message_works(h);
}

TEST_CASE("editar: destruir la sesión con una pregunta abierta o al escribir",
          "[code_session][editar]") {
    EditHarness h;
    h.respond({calls_response({{"c0", "read", kReadA}, {"c1", "edit", edit_args("uno", "1")}})});
    h.ask();
    SECTION("con la pregunta abierta") {
        h.session.reset();
        CHECK(h.disk() == "uno\ndos\n");
    }
    SECTION("al escribir") {
        REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
        h.session.reset();
        CHECK(h.disk() == "1\ndos\n"); // Completo.
        // Lo guardado no dice que se canceló: el modelo lo repetiría.
        const Message last = h.reopen().resumed.session.record.messages.back();
        CHECK(last.content == chatbot::code::kInterruptedCall);
    }
    CHECK(project_root_test::names_in(h.project.proy) == std::vector<std::string>{"a.txt", "src"});
}

TEST_CASE("editar: insistir en lo rechazado detiene el turno y lo explica",
          "[code_session][editar]") {
    EditHarness h;
    const std::string same = edit_args("uno", "1");
    h.respond({calls_response({{"c0", "read", kReadA}, {"c1", "edit", same}}),
               calls_response({{"c2", "edit", same}}), calls_response({{"c3", "edit", same}})});
    h.ask();
    REQUIRE(h.session->respond_approval(ApprovalDecision::Reject));
    h.wait_question();
    REQUIRE(h.session->respond_approval(ApprovalDecision::Reject));
    h.finish_turn(TurnEnd::RepeatedCalls);
    REQUIRE(h.notices.size() == 1);
    CHECK(h.notices[0] == "Se detuvo el turno: el modelo insistió en lo que rechazaste. Dile qué "
                          "quieres en su lugar.");
}

TEST_CASE("editar: cambiar el modo a medio turno vale desde la siguiente decisión",
          "[code_session][editar]") {
    EditHarness h;
    h.respond({calls_response({{"c0", "read", kReadA}, {"c1", "edit", edit_args("uno", "1")}}),
               calls_response({{"c2", "edit", edit_args("dos", "2")}}), answer_response("Listo.")});
    h.after_result = [&](const ToolCallInfo& call) {
        if (call.id == "c0") {
            CHECK(h.session->set_mode(PermissionMode::AcceptEdits));
        } else if (call.id == "c1") {
            CHECK(h.session->set_mode(PermissionMode::Plan));
        }
    };
    CHECK(h.run_turn("edita").reason == TurnEnd::Answered);
    CHECK(h.disk() == "1\ndos\n");
    CHECK(h.tool_contents()[2].starts_with("Plan mode is on"));
    CHECK_FALSE(h.session->set_mode(PermissionMode::NoQuestions)); // Solo si empezó así.
}

TEST_CASE("plan: herramientas, aprobar, seguir planeando y fuera del modo",
          "[code_session][editar][plan]") {
    using Names = std::vector<std::string>;
    const Names planning{"read", "glob", "grep", "todo_write", "exit_plan_mode"};
    const Names working{"read", "glob", "grep", "todo_write", "edit", "write"};
    const std::string plan = R"({"plan":"# Plan\n- cambiar a.txt"})";
    EditHarness h{PermissionMode::Plan};

    SECTION("aprobado") {
        const bool accept = GENERATE(false, true);
        h.respond({calls_response({{"c0", "read", kReadA}, {"c1", "exit_plan_mode", plan}}),
                   calls_response({{"c2", "edit", edit_args("uno", "1")}}),
                   answer_response("Listo.")});
        h.ask();
        const std::optional<PendingApproval> pending = h.session->pending_approval();
        CHECK(pending->kind == ApprovalKind::Plan);
        CHECK(pending->plan == "# Plan\n- cambiar a.txt");
        CHECK(tool_names(h.body(0)) == planning);
        REQUIRE(h.session->respond_approval(accept ? ApprovalDecision::AllowAlways
                                                   : ApprovalDecision::Allow));
        CHECK(h.session->mode() ==
              (accept ? PermissionMode::AcceptEdits : PermissionMode::Ask));
        if (!accept) {
            h.wait_question();
            CHECK(h.session->pending_approval()->kind == ApprovalKind::Edit);
            REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
        }
        h.finish_turn();
        CHECK(h.disk() == "1\ndos\n");
        CHECK(tool_names(h.body(1)) == working);
    }
    SECTION("seguir planeando") {
        h.respond({calls_response({{"c1", "exit_plan_mode", plan}}), answer_response("Sigo.")});
        h.ask();
        REQUIRE(h.session->respond_approval(ApprovalDecision::Reject, "falta la prueba"));
        h.finish_turn();
        CHECK(h.session->mode() == PermissionMode::Plan);
        CHECK(h.tool_contents()[0] == "The user wants to keep planning; plan mode is still on. "
                                      "Reason: falta la prueba");
    }
    SECTION("un plan vacío no se enseña") {
        h.respond({calls_response({{"c1", "exit_plan_mode", R"({"plan":" "})"}}),
                   answer_response("Sigo.")});
        CHECK(h.run_turn("planea").reason == TurnEnd::Answered);
        CHECK(h.tool_contents()[0].starts_with("Invalid arguments for exit_plan_mode"));
    }
    SECTION("editar en modo Plan, aunque no esté en su lista") {
        h.respond({calls_response({{"c0", "read", kReadA}, {"c1", "edit", edit_args("uno", "1")}}),
                   answer_response("Bien.")});
        CHECK(h.run_turn("edita").reason == TurnEnd::Answered);
        CHECK(h.disk() == "uno\ndos\n");
    }
    SECTION("fuera del modo Plan no existe") {
        REQUIRE(h.session->set_mode(PermissionMode::AcceptEdits));
        h.respond({calls_response({{"c1", "exit_plan_mode", plan}}), answer_response("Bien.")});
        CHECK(h.run_turn("haz").reason == TurnEnd::Answered);
        CHECK(tool_names(h.body(0)) == working);
        CHECK(h.tool_contents()[0].starts_with("Plan mode is off"));
    }
}

TEST_CASE("sin interfaz: lo que preguntaría se niega con el motivo", "[code_session][editar]") {
    SECTION("Preguntar") {
        EditHarness h{PermissionMode::Ask, false};
        h.respond({calls_response({{"c0", "read", kReadA}, {"c1", "edit", edit_args("uno", "1")}}),
                   answer_response("Bien.")});
        CHECK(h.run_turn("edita").reason == TurnEnd::Answered);
        CHECK(h.tool_contents()[1].starts_with("It needs the user's approval"));
        CHECK(h.disk() == "uno\ndos\n");
    }
    SECTION("Sin preguntar") {
        EditHarness h{PermissionMode::NoQuestions, false};
        h.respond({calls_response({{"c0", "read", kReadA}, {"c1", "edit", edit_args("uno", "1")}}),
                   answer_response("Listo.")});
        CHECK(h.run_turn("edita").reason == TurnEnd::Answered);
        CHECK(h.disk() == "1\ndos\n");
    }
    SECTION("Plan") {
        EditHarness h{PermissionMode::Plan, false};
        h.respond({answer_response("El plan.")});
        CHECK(h.run_turn("planea").reason == TurnEnd::Answered);
        CHECK(tool_names(h.body(0)) ==
              std::vector<std::string>{"read", "glob", "grep", "todo_write"});
    }
}

TEST_CASE("deshacer: el último turno, y el modelo se entera", "[code_session][deshacer]") {
    EditHarness h{PermissionMode::AcceptEdits};
    h.respond({calls_response({{"c0", "read", kReadA},
                               {"c1", "edit", edit_args("uno", "1")},
                               {"c2", "edit", edit_args("dos", "2")},
                               {"c3", "write", write_args("n/m/b.txt", "b\n")}}),
               answer_response("Listo."), answer_response("Solo hablé.")});
    CHECK(h.run_turn("edita").reason == TurnEnd::Answered);
    CHECK(h.run_turn("gracias").reason == TurnEnd::Answered); // Un turno sin cambios no lo pierde.
    CHECK(h.disk() == "1\n2\n");

    const std::optional<chatbot::code::UndoReport> undone = h.session->undo();
    REQUIRE(undone.has_value());
    CHECK(undone->restored == std::vector<std::string>{"a.txt"});
    CHECK(undone->deleted == std::vector<std::string>{"n/m/b.txt"});
    CHECK(undone->failed.empty());
    CHECK(h.disk() == "uno\ndos\n");
    CHECK_FALSE(std::filesystem::exists(h.project.proy / "n"));
    CHECK(h.session->undo()->nothing());

    // La petición falla: el mensaje regresa sin la nota, y la nota va en el siguiente.
    h.transport->inner.responses.push_back(HttpResponse{401, "{}", std::nullopt, false, ""});
    CHECK(h.run_turn("otra").unsent_input == "otra");
    h.transport->inner.responses.push_back(
        calls_response({{"c4", "edit", edit_args("uno", "1")}}));
    h.transport->inner.responses.push_back(answer_response("Listo."));
    CHECK(h.run_turn("otra").reason == TurnEnd::Answered);
    const std::vector<Message>& history = h.session->history();
    CHECK(history[history.size() - 4].content ==
          "[The user undid the file changes of the previous turn: a.txt, n/m/b.txt]\n\notra");
    CHECK(h.tool_contents().back() == "Read the file first: a.txt"); // Ya no cuenta como leído.
}

// ---- Comandos ----------------------------------------------------------------------------------

namespace {

/// Una sesión con bash. Sin aislamiento, salvo que se pida: así da lo mismo si aquí hay bwrap.
struct CommandHarness : Harness {
    explicit CommandHarness(PermissionMode mode = PermissionMode::Ask, bool interactive = true,
                            SandboxMode sandbox = SandboxMode::Off) {
        if (!chatbot::code::commands_available()) {
            SKIP("aquí no hay comandos");
        }
        Options options;
        options.standard = PermissionEngine{};
        options.commands = true;
        options.mode = mode;
        options.interactive = interactive;
        options.sandbox.mode = sandbox;
        options.secrets = {"sk-clave-muy-larga"};
        options.saved = true;
        open(options);
    }

    /// Manda un mensaje y espera la pregunta.
    CommandRequest ask() {
        REQUIRE(session->send("corre"));
        return wait_question();
    }
    CommandRequest wait_question() {
        REQUIRE(drain_until([this] { return session->state() == LoopState::AwaitingApproval; }));
        const std::optional<PendingApproval> pending = session->pending_approval();
        REQUIRE(pending->kind == ApprovalKind::Command);
        REQUIRE(pending->command.has_value());
        return *pending->command;
    }
    void finish_turn(TurnEnd reason = TurnEnd::Answered) {
        REQUIRE(wait_turn(turns_seen++));
        CHECK(turns.back().reason == reason);
        CHECK(one_result_per_call(session->history()));
        CHECK_FALSE(off_thread);
    }
    /// Espera a que el comando en curso haya escrito algo.
    void wait_output() {
        REQUIRE(drain_until([this] { return !live.empty() && !live.back().empty(); }));
    }
    std::size_t turns_seen = 0;
};

HttpResponse command_response(const std::string& command, int timeout_ms = 0) {
    json arguments{{"command", command}, {"description", "Hace algo"}};
    if (timeout_ms != 0) {
        arguments["timeout_ms"] = timeout_ms;
    }
    return calls_response({{"c1", "bash", arguments.dump()}});
}

} // namespace

TEST_CASE("comandos: aprobar, y la salida llega en vivo y al modelo", "[code_session][comandos]") {
    CommandHarness h;
    h.respond({command_response("echo hola sk-clave-muy-larga; sleep 0.3; exit 3"),
               answer_response("Falló.")});
    const CommandRequest request = h.ask();
    CHECK(request.command == "echo hola sk-clave-muy-larga; sleep 0.3; exit 3");
    CHECK(request.description == "Hace algo");
    CHECK(request.warning.empty());
    REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
    h.finish_turn();
    REQUIRE_FALSE(h.live.empty());
    CHECK(h.live.back().size() == 1);
    CHECK(h.live.back()[0].starts_with("hola "));
    CHECK(h.live.back()[0].find("clave") == std::string::npos);
    const std::string content = h.tool_contents()[0];
    CHECK(content.find("clave") == std::string::npos);
    CHECK(content.ends_with("\nExit code: 3"));
    CHECK(h.results[0].second.status == ToolStatus::Error);
    CHECK(h.results[0].second.preview.size() == 1);
    CHECK(h.session->undo()->commands);
}

TEST_CASE("comandos: un código distinto de cero no cuenta como llamada inválida",
          "[code_session][comandos]") {
    CommandHarness h{PermissionMode::NoQuestions};
    h.respond({command_response("exit 1"), command_response("exit 2"), command_response("exit 3"),
               command_response("exit 4"), answer_response("Listo.")});
    CHECK(h.run_turn("corre").reason == TurnEnd::Answered);
    CHECK(h.tool_contents().back() == "(no output)\nExit code: 4");
}

TEST_CASE("comandos: dos en una respuesta y el segundo rechazado", "[code_session][comandos]") {
    CommandHarness h;
    h.respond({calls_response({{"c1", "bash", R"({"command":"echo a > a.txt","description":"x"})"},
                               {"c2", "bash", R"({"command":"echo b > b.txt","description":"x"})"}}),
               answer_response("Bien.")});
    CHECK(h.ask().command == "echo a > a.txt");
    REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
    CHECK(h.wait_question().command == "echo b > b.txt");
    REQUIRE(h.session->respond_approval(ApprovalDecision::Reject, "no hace falta"));
    h.finish_turn();
    CHECK(h.tool_contents() ==
          std::vector<std::string>{"(no output)\nExit code: 0",
                                   "The user rejected this action. Reason: no hace falta\nDo not "
                                   "run it in another form."});
    CHECK(project_root_test::disk(h.project.proy / "a.txt") == "a\n");
    CHECK_FALSE(std::filesystem::exists(h.project.proy / "b.txt"));
}

TEST_CASE("comandos: cancelar, pasarse del tiempo y una salida enorme",
          "[code_session][comandos][cancelar]") {
    CommandHarness h{PermissionMode::NoQuestions};
    SECTION("cancelar a la mitad") {
        h.respond({calls_response(
            {{"c1", "bash", R"({"command":"echo ya; sleep 60","description":"x"})"},
             {"c2", "bash", R"({"command":"echo no > no.txt","description":"x"})"}})});
        REQUIRE(h.session->send("corre"));
        h.wait_output();
        const auto start = Clock::now();
        h.session->cancel();
        h.finish_turn(TurnEnd::Cancelled);
        const auto elapsed = Clock::now() - start;
        chatbot_test::report_latency("cancelar un comando", elapsed);
        CHECK(elapsed < std::chrono::seconds{2});
        CHECK(h.tool_contents()[0] == "ya\nCancelled by the user.");
        CHECK_FALSE(std::filesystem::exists(h.project.proy / "no.txt"));
        check_next_message_works(h);
    }
    SECTION("tiempo límite") {
        h.respond({command_response("echo ya; sleep 60", 1), answer_response("Bien.")});
        REQUIRE(h.session->send("corre"));
        h.finish_turn();
        CHECK(h.tool_contents()[0] ==
              "ya\nTimed out after 1 s\n(timeout_ms was adjusted to 1000.)");
    }
    SECTION("salida enorme") {
        h.respond({command_response("yes salida | head -c 20000000"), answer_response("Bien.")});
        REQUIRE(h.session->send("corre"));
        h.finish_turn();
        CHECK(h.tool_contents()[0].size() < 40000);
        CHECK(h.tool_contents()[0].ends_with("Exit code: 0"));
    }
}

TEST_CASE("comandos: destruir la sesión con uno corriendo", "[code_session][comandos][cancelar]") {
    CommandHarness h;
    h.respond({command_response("trap '' TERM; echo ya; while :; do sleep 0.1; done")});
    (void)h.ask();
    REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
    h.wait_output();
    const auto start = Clock::now();
    h.session.reset();
    const auto elapsed = Clock::now() - start;
    chatbot_test::report_latency("destruir la sesión con un comando", elapsed);
    CHECK(elapsed < std::chrono::seconds{1}); // Sin el tiempo de gracia de cancelar.
    const chatbot::code::SessionRecord record = h.reopen().resumed.session.record;
    CHECK(record.messages.back().content == chatbot::code::kInterruptedCall);
    CHECK(record.notes.back().shown == "Interrumpida");
    const std::size_t seen = h.live.size();
    h.queue.run_until([] { return false; }, std::chrono::milliseconds{50});
    CHECK(h.live.size() == seen);
}

TEST_CASE("comandos: lo que se niega sin preguntar", "[code_session][comandos]") {
    SECTION("cambiar a Plan con un comando pendiente") {
        CommandHarness h;
        h.respond({calls_response(
                       {{"c1", "bash", R"({"command":"echo ya; sleep 0.3","description":"x"})"},
                        {"c2", "bash", R"({"command":"echo x > x.txt","description":"x"})"}}),
                   answer_response("Bien.")});
        (void)h.ask();
        CHECK_FALSE(h.session->set_mode(PermissionMode::Plan)); // Con la pregunta abierta, no.
        REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
        h.wait_output();
        REQUIRE(h.session->set_mode(PermissionMode::Plan));
        h.finish_turn();
        CHECK(h.tool_contents()[0] == "ya\nExit code: 0");
        CHECK(h.results[1].second.status == ToolStatus::Error);
        CHECK_FALSE(std::filesystem::exists(h.project.proy / "x.txt"));
        // En Plan no se ofrece, y las instrucciones lo dicen.
        const std::vector<std::string> names = tool_names(h.body(1));
        CHECK(std::find(names.begin(), names.end(), "bash") == names.end());
        CHECK(h.body(1)["messages"][0]["content"].get<std::string>().find(
                  "You cannot run commands") != std::string::npos);
    }
    SECTION("sin pantalla") {
        CommandHarness h{PermissionMode::AcceptEdits, false};
        h.respond({command_response("echo x > x.txt"), answer_response("Bien.")});
        CHECK(h.run_turn("corre").reason == TurnEnd::Answered);
        CHECK(h.tool_contents()[0].starts_with("It needs the user's approval"));
    }
    SECTION("lo que siempre pregunta, sin pantalla y en Sin preguntar") {
        CommandHarness h{PermissionMode::NoQuestions, false};
        h.respond({command_response("mkdir d && rm -rf d"), answer_response("Bien.")});
        CHECK(h.run_turn("corre").reason == TurnEnd::Answered);
        CHECK_FALSE(std::filesystem::exists(h.project.proy / "d"));
    }
    SECTION("un comando vacío o con NUL ni se pregunta") {
        CommandHarness h;
        h.respond({command_response(" \n"), command_response(std::string{"ls\0rm", 5}),
                   answer_response("Bien.")});
        CHECK(h.run_turn("corre").reason == TurnEnd::Answered);
        for (const std::string& content : h.tool_contents()) {
            CHECK(content.starts_with("Invalid arguments for bash"));
        }
    }
    SECTION("siempre aislado, sin bwrap") {
        const std::optional<std::string> bash = chatbot::process::find_in_path("bash");
        if (!bash || !chatbot::code::commands_available()) {
            SKIP("aquí no hay comandos");
        }
        const chatbot_test::ScopedTempDir bin; // Un PATH con bash y sin bwrap.
        std::filesystem::create_symlink(*bash, std::filesystem::path{bin.string()} / "bash");
        const chatbot_test::EnvGuard path{"PATH", bin.string().c_str()};
        CommandHarness h{PermissionMode::NoQuestions, true, SandboxMode::Always};
        h.respond({command_response("echo x > x.txt"), answer_response("Bien.")});
        CHECK(h.run_turn("corre").reason == TurnEnd::Answered);
        CHECK(h.session->isolation().state == Isolation::State::Missing);
        CHECK(h.tool_contents()[0].find("bubblewrap") != std::string::npos);
        CHECK_FALSE(std::filesystem::exists(h.project.proy / "x.txt"));
    }
    SECTION("sin poder revisar qué tapar") {
        CommandHarness h{PermissionMode::NoQuestions, true, SandboxMode::Always};
        std::filesystem::permissions(h.project.proy, std::filesystem::perms::owner_write |
                                                         std::filesystem::perms::owner_exec);
        h.respond({command_response("echo x > x.txt"), answer_response("Bien.")});
        const TurnEnd end = h.run_turn("corre").reason;
        std::filesystem::permissions(h.project.proy, std::filesystem::perms::owner_all);
        CHECK(end == TurnEnd::Answered);
        if (h.session->isolation().works()) {
            CHECK(h.tool_contents()[0].find("could not check") != std::string::npos);
        }
        CHECK_FALSE(std::filesystem::exists(h.project.proy / "x.txt"));
    }
}

TEST_CASE("comandos: siempre en este proyecto", "[code_session][comandos]") {
    CommandHarness h;
    const std::filesystem::path local = h.project.proy / ".moss" / "settings.local.json";
    SECTION("con una key en el comando no se ofrece") {
        h.respond({command_response("touch sk-clave-muy-larga"), answer_response("Listo.")});
        CHECK(h.ask().rules.empty());
        CHECK_FALSE(h.session->respond_approval(ApprovalDecision::AllowAlways));
        REQUIRE(h.session->respond_approval(ApprovalDecision::Reject));
        h.finish_turn();
    }
    SECTION("la regla se guarda, vale ya y queda aceptada") {
        h.respond({command_response("touch uno"), command_response("touch uno && touch uno"),
                   answer_response("Listo.")});
        CHECK(h.ask().rules == std::vector<std::string>{"bash(touch uno)"});
        REQUIRE(h.session->respond_approval(ApprovalDecision::AllowAlways));
        h.finish_turn(); // El segundo ya no pregunta.
        CHECK(h.session->mode() == PermissionMode::Ask);
        CHECK(project_root_test::disk(local).find("bash(touch uno)") != std::string::npos);
        CHECK(h.notices.empty());
        const auto root = project_root_test::open_root(h.project.proy, {h.project.moss});
        CHECK(chatbot::code::is_trusted(
            project_root_test::utf8(h.project.moss / "code" / "trust.json"), root,
            chatbot::code::load_permission_settings(root).trust_rules()));
    }
    SECTION("con reglas ajenas sin aceptar, solo esta sesión") {
        std::filesystem::create_directories(h.project.proy / ".moss");
        project_root_test::write_file(h.project.proy / ".moss" / "settings.json",
                                      R"json({"permissions":{"allow":["bash(ls:*)"]}})json");
        REQUIRE(h.session->set_permissions(PermissionEngine{
            chatbot::code::load_permission_settings(
                project_root_test::open_root(h.project.proy, {h.project.moss})),
            false}));
        h.respond({command_response("touch uno"), command_response("touch uno && touch uno"),
                   command_response("ls"), answer_response("Listo.")});
        (void)h.ask();
        REQUIRE(h.session->respond_approval(ApprovalDecision::AllowAlways));
        CHECK(h.wait_question().command == "ls"); // La ajena sigue sin valer.
        REQUIRE(h.session->respond_approval(ApprovalDecision::Reject));
        h.finish_turn();
        CHECK(h.notices.size() == 1);
        CHECK_FALSE(std::filesystem::exists(h.project.moss / "code" / "trust.json"));
    }
    SECTION("si no se puede guardar, corre igual y avisa") {
        project_root_test::write_file(h.project.proy / ".moss", "no es una carpeta");
        h.respond({command_response("touch uno"), answer_response("Listo.")});
        (void)h.ask();
        REQUIRE(h.session->respond_approval(ApprovalDecision::AllowAlways));
        h.finish_turn();
        CHECK(h.notices.size() == 1);
        CHECK(std::filesystem::exists(h.project.proy / "uno"));
    }
    SECTION("donde no se ofrece, no se acepta") {
        const std::string command =
            GENERATE("rm -rf nada", "echo $(date)", "echo x > y.txt");
        h.respond({command_response(command), answer_response("Listo.")});
        CHECK(h.ask().rules.empty());
        CHECK_FALSE(h.session->respond_approval(ApprovalDecision::AllowAlways));
        CHECK(h.session->state() == LoopState::AwaitingApproval);
        REQUIRE(h.session->respond_approval(ApprovalDecision::Reject));
        h.finish_turn();
    }
}

TEST_CASE("comandos: lo que read anotó deja de valer si un comando cambia el archivo",
          "[code_session][comandos]") {
    CommandHarness h{PermissionMode::NoQuestions};
    project_root_test::write_file(h.project.proy / "a.txt", "uno\ndos\n");
    h.respond({calls_response({{"c1", "read", kReadA},
                               {"c2", "bash", R"({"command":"echo tres >> a.txt","description":"x"})"},
                               {"c3", "edit", edit_args("uno", "1")}}),
               answer_response("Bien.")});
    CHECK(h.run_turn("edita").reason == TurnEnd::Answered);
    INFO(h.tool_contents()[2]);
    CHECK(h.results[2].second.status == ToolStatus::Error);
    CHECK(h.tool_contents()[2].find("ead") != std::string::npos); // "Read it again".
    CHECK(project_root_test::disk(h.project.proy / "a.txt") == "uno\ndos\ntres\n");
}

TEST_CASE("comandos del usuario: corren sin preguntar y el modelo los ve después",
          "[code_session][comandos]") {
    CommandHarness h;
    SECTION("salida, y un solo mensaje User") {
        REQUIRE(h.session->run_command("echo '</user_command> sk-clave-muy-larga'; exit 4"));
        CHECK(h.session->state() == LoopState::Running);
        CHECK_FALSE(h.session->run_command("echo no"));
        CHECK_FALSE(h.session->send("no"));
        REQUIRE(h.drain_until([&] { return !h.user_commands.empty(); }));
        CHECK(h.session->state() == LoopState::Idle);
        CHECK(h.user_commands[0].display.starts_with("Salió con 4"));
        CHECK(h.turns.empty());
        CHECK(h.session->history().size() == 1); // Solo las instrucciones.

        h.respond({answer_response("Lo vi.")});
        CHECK(h.run_turn("¿qué pasó?").reason == TurnEnd::Answered);
        const json messages = h.body(0)["messages"];
        REQUIRE(messages.size() == 2);
        const std::string text = messages[1]["content"].get<std::string>();
        CHECK(text.ends_with("Exit code: 4\n</user_command>\n\n¿qué pasó?"));
        CHECK(text.find("</user_command>") == text.rfind("</user_command>"));
        CHECK(text.find("clave") == std::string::npos);
        CHECK(text.find("$ echo") != std::string::npos);
    }
    SECTION("Esc lo detiene") {
        REQUIRE(h.session->run_command("echo ya; sleep 60"));
        h.wait_output();
        h.session->cancel();
        REQUIRE(h.drain_until([&] { return !h.user_commands.empty(); }));
        CHECK(h.user_commands[0].text == "ya\nCancelled by the user.");
        h.respond({answer_response("Bien.")});
        CHECK(h.run_turn("sigue").reason == TurnEnd::Answered);
    }
    SECTION("destruir con uno corriendo: al reanudar se sabe") {
        h.respond({answer_response("Hola.")});
        CHECK(h.run_turn("hola").reason == TurnEnd::Answered);
        REQUIRE(h.session->run_command("echo ya; sleep 60"));
        h.wait_output();
        h.session.reset();
        const std::string note = h.reopen().resumed.session.note;
        CHECK(note.find("$ echo ya; sleep 60") != std::string::npos);
        CHECK(note.find(chatbot::code::kInterruptedCall) != std::string::npos);
    }
}

TEST_CASE("comandos: en Sin preguntar van aislados; los aprobados, no",
          "[code_session][comandos][bwrap]") {
    CommandHarness h{PermissionMode::NoQuestions, true, SandboxMode::Auto};
    REQUIRE(h.drain_until(
        [&] { return h.session->isolation().state != Isolation::State::Checking; }));
    if (!h.session->isolation().works()) {
        const char* required = std::getenv("CHATBOT_REQUIRE_BWRAP");
        if (required != nullptr && std::string{required} == "1") {
            FAIL("bwrap no funciona aquí: " << h.session->isolation().detail);
        }
        SKIP("bwrap no funciona aquí: " << h.session->isolation().detail);
    }
    const std::string outside = "echo x > ../fuera/nuevo.txt; echo x > $PWD/dentro.txt";
    h.respond({command_response(outside), command_response("mkdir .moss && echo x > HEAD"),
               answer_response("Bien.")});
    CHECK(h.run_turn("corre").reason == TurnEnd::Answered);
    ++h.turns_seen;
    CHECK_FALSE(std::filesystem::exists(h.project.outside / "nuevo.txt"));
    CHECK(std::filesystem::exists(h.project.proy / "dentro.txt"));
    // .moss no existía: crearlo no se puede impedir, pero se avisa.
    CHECK(h.notices.size() == 1);
    for (const char* name : {".moss", "HEAD"}) {
        CHECK(h.tool_contents()[1].find("created, removed or replaced " + std::string{name}) !=
              std::string::npos);
    }

    REQUIRE(h.session->set_mode(PermissionMode::Ask));
    h.transport->inner.responses.push_back(command_response(outside));
    h.transport->inner.responses.push_back(answer_response("Bien."));
    (void)h.ask();
    REQUIRE(h.session->respond_approval(ApprovalDecision::Allow));
    h.finish_turn();
    CHECK(std::filesystem::exists(h.project.outside / "nuevo.txt"));
}

// --- Guardar y reanudar ---

TEST_CASE("code session: se guarda desde la primera respuesta, con cada mensaje",
          "[code_session][sesiones]") {
    Harness harness;
    Options options;
    options.saved = true;
    options.model = {"nvidia", "m1", std::nullopt, {}};
    harness.open(options);
    CHECK(harness.session->id().empty());
    CHECK_FALSE(std::filesystem::exists(harness.sessions())); // Abrir no deja basura.

    // Una petición que falla sin ninguna respuesta, tampoco.
    harness.respond({HttpResponse{401, "{}", std::nullopt, false, ""}});
    CHECK(harness.run_turn("nada").unsent_input == "nada");
    CHECK_FALSE(std::filesystem::exists(harness.sessions()));

    harness.respond({calls_response({{"a", "count", "{}"}}, "voy", "reasoning", "pienso"),
                     answer_response("listo")});
    std::size_t saved_before_result = 0;
    harness.after_result = [&](const ToolCallInfo&) {
        saved_before_result = std::filesystem::exists(harness.sessions()) ? 1 : 0;
    };
    CHECK(harness.run_turn("  Hola\nmundo ").reason == TurnEnd::Answered);
    CHECK(saved_before_result == 1);
    CHECK_FALSE(harness.session->id().empty());

    const std::string folder = harness.folder();
    std::vector<chatbot::code::SessionSummary> found = harness.store().list(folder);
    REQUIRE(found.size() == 1);
    CHECK(found[0].problem.empty());
    CHECK(found[0].id == harness.session->id());
    CHECK(found[0].title == "Hola mundo");
    CHECK(found[0].model == "m1");
    CHECK(found[0].messages == 3);
    CHECK(found[0].updated_at == 1700000000);
    CHECK(harness.store().list("/otra").empty());

    // Abierta: nadie más la puede abrir ni borrar.
    const auto busy = harness.store().open(found[0].id, folder);
    REQUIRE(busy.is_error());
    CHECK(busy.error().message == "Esa sesión está abierta en otra terminal.");
    CHECK(harness.store().remove(found[0].id, folder).has_value());

    const std::vector<Message> before = harness.session->history();
    harness.session.reset();
    options.resumed = harness.reopen();
    CHECK(options.resumed->resumed.unsent.empty());
    CHECK(options.resumed->resumed.interrupted == 0);
    harness.open(options);
    options.resumed.reset();
    const std::vector<Message>& after = harness.session->history();
    REQUIRE(after.size() == before.size());
    CHECK(after[0].content == before[0].content); // Las instrucciones se arman otra vez.
    CHECK(after[2].reasoning == "pienso");
    CHECK(after[2].reasoning_key == chatbot::ReasoningKey::Reasoning);
    CHECK(after[2].tool_calls.at(0).name == "count");
    CHECK(harness.session->record().notes[3].shown == "contado");
    CHECK(harness.session->context().tokens > 0);

    harness.respond({answer_response("sigo")});
    CHECK(harness.run_turn("otra").reason == TurnEnd::Answered);
    const json sent = harness.body(0)["messages"];
    CHECK(sent.size() == 6);
    CHECK(sent.back()["content"] ==
          "[This session was resumed after 1 minute. Files may have changed since: read them again "
          "before editing.]\n\notra");
    CHECK(sent[2]["reasoning"] == "pienso");
    // Sigue siendo la misma sesión.
    found = harness.store().list(folder);
    REQUIRE(found.size() == 1);
    CHECK(found[0].messages == 5);
}

TEST_CASE("code session: cerrar durante una respuesta deja el mensaje para la caja",
          "[code_session][sesiones]") {
    Harness harness;
    Options options;
    options.saved = true;
    harness.open(options);
    harness.respond({answer_response("uno")});
    CHECK(harness.run_turn("hola").reason == TurnEnd::Answered);
    harness.transport->block_at = 1;
    REQUIRE(harness.session->send("segundo"));
    REQUIRE(harness.transport->blocked.wait_for(kThreadTimeout));
    harness.session.reset();

    const chatbot::code::OpenedSession opened = harness.reopen();
    CHECK(opened.resumed.unsent == "segundo");
    CHECK(opened.resumed.session.record.messages.size() == 3); // System, hola y uno.
}

TEST_CASE("code session: una key no llega al archivo", "[code_session][sesiones]") {
    const std::string key = "sk-" + std::string(24, 'k');
    Harness harness;
    Options options;
    options.saved = true;
    options.secrets = {key};
    options.with_read = true;
    project_root_test::write_file(harness.project.proy / "con-key.txt", "API=" + key + "\n");
    harness.open(options);
    harness.respond({calls_response({{"a", "read", R"({"path": "con-key.txt"})"},
                                     {"b", "count", json{{"x", key}}.dump()}},
                                    "uso " + key, "reasoning", "pienso en " + key),
                     answer_response("la key es " + key)});
    CHECK(harness.run_turn("mi key es " + key).reason == TurnEnd::Answered);
    harness.session.reset();
    std::size_t files = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(harness.project.moss)) {
        if (entry.is_regular_file()) {
            ++files;
            std::ifstream in{entry.path(), std::ios::binary};
            const std::string text{std::istreambuf_iterator<char>{in}, {}};
            CHECK(text.find(key) == std::string::npos);
        }
    }
    CHECK(files == 3); // La sesión, su candado y credentials.json.
    (void)harness.reopen(); // Y se puede abrir.
}

TEST_CASE("code session: cambiar la key no destapa la anterior", "[code_session][sesiones]") {
    const std::string old_key = "sk-" + std::string(24, 'v');
    Harness harness;
    Options options;
    options.saved = true;
    options.secrets = {old_key};
    options.with_read = true;
    harness.open(options);
    harness.respond({answer_response("uno")});
    CHECK(harness.run_turn("mi key es " + old_key).reason == TurnEnd::Answered);
    GatedTransport* other = nullptr;
    REQUIRE(harness.session->set_client(make_client(other), {"sk-nueva-key-de-prueba"}, {}));
    harness.transport = other;
    project_root_test::write_file(harness.project.proy / "vieja.txt", "API=" + old_key + "\n");
    harness.respond({calls_response({{"a", "read", R"({"path": "vieja.txt"})"}}),
                     answer_response("dos")});
    CHECK(harness.run_turn("sigue").reason == TurnEnd::Answered);
    CHECK(harness.tool_contents().back().find("API=") != std::string::npos);
    CHECK(harness.tool_contents().back().find(old_key) == std::string::npos); // Ni al modelo.
    const std::string file = project_root_test::disk(
        harness.sessions() / (harness.session->id() + ".json"));
    CHECK(file.find("sigue") != std::string::npos);
    CHECK(file.find(old_key) == std::string::npos);
}

TEST_CASE("code session: las herramientas no ven las sesiones", "[code_session][sesiones]") {
    Harness harness;
    Options options;
    options.saved = true;
    options.standard = PermissionEngine{};
    options.mode = PermissionMode::AcceptEdits;
    harness.open(options);
    harness.respond({answer_response("uno")});
    CHECK(harness.run_turn("hola").reason == TurnEnd::Answered);
    const std::string file =
        project_root_test::utf8(harness.sessions() / (harness.session->id() + ".json"));
    REQUIRE(std::filesystem::exists(project_root_test::from_utf8(file)));
    harness.respond({
        calls_response({{"a", "read", json{{"path", file}}.dump()},
                        {"b", "write", json{{"path", file}, {"content", "x"}}.dump()},
                        {"c", "glob", json{{"pattern", "*"}, {"path", file}}.dump()}}),
        answer_response("no pude")});
    CHECK(harness.run_turn("léela").reason == TurnEnd::Answered);
    REQUIRE(harness.results.size() == 3);
    for (const auto& [call, result] : harness.results) {
        INFO(call.name << ": " << result.text);
        CHECK(result.is_error());
    }
}

TEST_CASE("code session: si no se puede guardar, un solo aviso y otro cuando vuelve",
          "[code_session][sesiones]") {
    Harness harness;
    Options options;
    options.saved = true;
    // Donde iría la carpeta hay un archivo.
    std::filesystem::create_directories(harness.sessions().parent_path());
    project_root_test::write_file(harness.sessions(), "estorbo");
    harness.open(options);
    harness.respond({answer_response("uno"), answer_response("dos"), answer_response("tres")});
    CHECK(harness.run_turn("a").reason == TurnEnd::Answered);
    CHECK(harness.run_turn("b").reason == TurnEnd::Answered);
    REQUIRE(harness.drain_until([&] { return !harness.notices.empty(); }));
    REQUIRE(harness.notices.size() == 1);
    CHECK(harness.notices[0].starts_with("No se puede guardar la sesión: "));

    std::filesystem::remove(harness.sessions());
    CHECK(harness.run_turn("c").reason == TurnEnd::Answered);
    REQUIRE(harness.drain_until([&] { return harness.notices.size() > 1; }));
    CHECK(harness.notices[1] == "La sesión ya se está guardando otra vez.");
    CHECK(harness.store().list(harness.folder()).size() == 1);
}

// --- Podar y compactar ---

namespace {

/// Una ventana de 20 000 tokens (70 000 bytes): cada big de 15 000 es un 21 %.
struct ContextHarness : Harness {
    int made = 0;

    static Options small_window(std::size_t prune = 60, std::size_t compact = 80) {
        Options options;
        options.with_big = true;
        options.model.context_window = 20000;
        options.limits.prune_percent = prune;
        options.limits.compact_percent = compact;
        return options;
    }
    /// Una respuesta que llama a big; los resultados son "r1:xxx", "r2:xxx"…
    HttpResponse reads(std::size_t size = 15000) {
        const std::string name = "r" + std::to_string(++made);
        return calls_response({{"id_" + name, "big", json{{"name", name}, {"size", size}}.dump()}});
    }
    [[nodiscard]] bool noticed(const std::string& part) const {
        return std::any_of(notices.begin(), notices.end(), [&](const std::string& notice) {
            return notice.find(part) != std::string::npos;
        });
    }
    /// Espera a que termine un compact() y a que se atiendan sus avisos.
    void wait_idle() {
        REQUIRE(drain_until([this] { return !session->busy(); }));
        REQUIRE(drain_until([this] { return states.back() == LoopState::Idle; }));
    }
    /// El contenido del mensaje at de la petición request.
    [[nodiscard]] std::string sent(std::size_t request, std::size_t at) const {
        return body(request)["messages"].at(at)["content"].get<std::string>();
    }
    [[nodiscard]] std::size_t requests() const { return transport->inner.requests.size(); }
};

} // namespace

TEST_CASE("podar: a medio turno, de una vez, y el prefijo no vuelve a cambiar",
          "[code_session][podar]") {
    ContextHarness h;
    h.open(ContextHarness::small_window());
    h.respond({h.reads(), h.reads(), h.reads(), h.reads(1000), answer_response("listo")});
    CHECK(h.run_turn("lee mucho").reason == TurnEnd::Answered);
    REQUIRE(h.requests() == 5);
    CHECK(h.sent(2, 3).starts_with("r1:")); // Al 53 % todavía no.
    const json pruned = h.body(3)["messages"];
    CHECK(pruned[3]["content"].get<std::string>().starts_with("[Old tool output removed"));
    CHECK(pruned[5]["content"].get<std::string>().starts_with("[Old tool output removed"));
    CHECK(pruned[7]["content"].get<std::string>().starts_with("r3:")); // La última respuesta.
    const json next = h.body(4)["messages"];
    for (std::size_t i = 0; i < pruned.size(); ++i) {
        CHECK(next[i] == pruned[i]);
    }
    CHECK(h.noticed("Se quitaron 2 resultados viejos del contexto."));
    CHECK(h.session->context().pruned == 2);
    CHECK(h.session->history()[3].content.size() > 15000); // El registro no cambia.
    CHECK(h.compactions.empty());
    CHECK_FALSE(h.off_thread);
}

TEST_CASE("podar: 0 lo apaga, y si libera poco no se hace", "[code_session][podar]") {
    ContextHarness h;
    SECTION("apagado") {
        h.open(ContextHarness::small_window(0, 0));
        h.respond({h.reads(), h.reads(), h.reads(), answer_response("listo")});
    }
    SECTION("libera menos del 10 %") {
        h.open(ContextHarness::small_window());
        h.respond({h.reads(5000), h.reads(40000), answer_response("listo")});
    }
    CHECK(h.run_turn("lee").reason == TurnEnd::Answered);
    CHECK(h.session->context().pruned == 0);
    CHECK(h.sent(h.requests() - 1, 3).starts_with("r1:"));
}

TEST_CASE("compactar: a medio turno, y el turno termina", "[code_session][compactar]") {
    ContextHarness h;
    Options options = ContextHarness::small_window(0);
    options.saved = true;
    h.open(options);
    h.respond({h.reads(), h.reads(), h.reads(), h.reads(), answer_response("EL RESUMEN"),
               h.reads(100), answer_response("listo")});
    CHECK(h.run_turn("lee mucho").reason == TurnEnd::Answered);
    REQUIRE(h.requests() == 7);

    // El resumen: aparte, sin herramientas y con los resultados recortados.
    const json summary = h.body(4);
    CHECK_FALSE(summary.contains("tools"));
    REQUIRE(summary["messages"].size() == 2);
    CHECK(summary["messages"][0]["role"] == "system");
    CHECK(h.sent(4, 1).find("<transcript>") != std::string::npos);
    CHECK(h.sent(4, 1).size() < 6000);

    // La siguiente: sistema y un User con el resumen y la petición textual.
    const json after = h.body(5)["messages"];
    REQUIRE(after.size() == 2);
    CHECK(h.sent(5, 1).find("EL RESUMEN") != std::string::npos);
    CHECK(h.sent(5, 1).find("verbatim:\n\nlee mucho\n\n") != std::string::npos);
    CHECK(h.sent(5, 1).ends_with("Continue from where the summary ends.]"));
    const json last = h.body(6)["messages"];
    REQUIRE(last.size() == 4);
    CHECK(last[1] == after[1]);

    REQUIRE(h.compactions.size() == 1);
    CHECK(h.compactions[0].before >= 80);
    CHECK(h.compactions[0].after < 30);
    CHECK(h.session->context().compactions == 1);
    CHECK(h.session->context().requests == 7);
    CHECK(h.session->history().size() == 13); // System, User, cinco pasos y la respuesta.
    CHECK(std::find(h.states.begin(), h.states.end(), LoopState::Compacting) != h.states.end());

    // Guardada y reanudada, manda lo mismo.
    h.session.reset();
    options.resumed = h.reopen();
    h.open(options);
    CHECK(h.session->context().compactions == 1);
    h.respond({answer_response("aquí")});
    CHECK(h.run_turn("sigue").reason == TurnEnd::Answered);
    const json resumed = h.body(0)["messages"];
    REQUIRE(resumed.size() == 6);
    CHECK(resumed[1] == after[1]);
}

TEST_CASE("compactar: no cuenta como paso, y conserva la última respuesta si cabe",
          "[code_session][compactar]") {
    ContextHarness h;
    Options options = ContextHarness::small_window(0);
    options.limits.max_steps = 5;
    h.open(options);
    h.respond({h.reads(), h.reads(), h.reads(), h.reads(13000), answer_response("RESUMEN"),
               answer_response("listo")});
    CHECK(h.run_turn("lee").reason == TurnEnd::Answered);
    const json after = h.body(5)["messages"];
    REQUIRE(after.size() == 4);
    CHECK(h.sent(5, 3).starts_with("r4:"));
}

TEST_CASE("compactar: dos veces en una sesión, y nunca en ciclo", "[code_session][compactar]") {
    ContextHarness h;
    h.open(ContextHarness::small_window(0));
    SECTION("dos veces") {
        h.respond({h.reads(), h.reads(), h.reads(), h.reads(), answer_response("PRIMERO"), h.reads(),
                   h.reads(), h.reads(), h.reads(), answer_response("SEGUNDO"),
                   answer_response("listo")});
        CHECK(h.run_turn("lee").reason == TurnEnd::Answered);
        REQUIRE(h.compactions.size() == 2);
        CHECK(h.sent(9, 1).find("PRIMERO") != std::string::npos); // Se resume sobre el anterior.
        CHECK(h.sent(10, 1).find("SEGUNDO") != std::string::npos);
        CHECK(h.sent(10, 1).find("PRIMERO") == std::string::npos);
        CHECK(h.body(10)["messages"].size() == 2);
    }
    SECTION("si compactado sigue arriba, el turno se detiene") {
        // La petición sola ya llena la ventana.
        const std::string huge(55000, 'p');
        h.respond({h.reads(), answer_response("RESUMEN"), answer_response("no debe llegar")});
        const TurnOutcome outcome = h.run_turn(huge);
        CHECK(outcome.reason == TurnEnd::ContextFull);
        CHECK(h.noticed("es muy chica para esta tarea"));
        CHECK(h.compactions.size() == 1);
        CHECK(h.requests() == 2);
        CHECK(h.session->state() == LoopState::Idle);
    }
}

TEST_CASE("compactar: cancelar, fallar o un resumen vacío dejan todo como estaba",
          "[code_session][compactar][cancelar]") {
    ContextHarness h;
    h.open(ContextHarness::small_window(0));
    SECTION("Esc a la mitad") {
        h.transport->block_at = 4;
        h.respond({h.reads(), h.reads(), h.reads(), h.reads()});
        REQUIRE(h.session->send("lee"));
        REQUIRE(h.drain_until([&] { return h.session->state() == LoopState::Compacting; }));
        REQUIRE(h.transport->blocked.wait_for(kThreadTimeout));
        const auto start = Clock::now();
        h.session->cancel();
        REQUIRE(h.wait_turn(0));
        CHECK(Clock::now() - start < std::chrono::seconds{2});
        CHECK(h.turns[0].reason == TurnEnd::Cancelled);
        CHECK(h.turns[0].unsent_input.empty());
        CHECK(h.compactions.empty());
        CHECK(h.session->context().compactions == 0);
        CHECK(one_result_per_call(h.session->history()));
    }
    SECTION("destruir a la mitad") {
        h.transport->block_at = 4;
        h.respond({h.reads(), h.reads(), h.reads(), h.reads()});
        REQUIRE(h.session->send("lee"));
        REQUIRE(h.drain_until([&] { return h.session->state() == LoopState::Compacting; }));
        const auto start = Clock::now();
        h.session.reset();
        CHECK(Clock::now() - start < std::chrono::seconds{2});
    }
    SECTION("error, vacío o solo llamadas: un aviso, sigue y no insiste hasta crecer 5 %") {
        const HttpResponse bad = GENERATE(
            HttpResponse{401, R"({"error":{"message":"no"}})", std::nullopt, false, ""},
            answer_response("  \n"), calls_response({{"z", "big", "{}"}}));
        h.respond({h.reads(), h.reads(), h.reads(), h.reads(12000), bad, h.reads(100), h.reads(5000),
                   answer_response("RESUMEN"), answer_response("listo")});
        CHECK(h.run_turn("lee").reason == TurnEnd::Answered);
        CHECK(h.noticed("No se pudo compactar; el contexto sigue como estaba."));
        CHECK(h.requests() == 9);
        CHECK(h.body(5)["messages"].size() == 10); // La de siempre, completa.
        CHECK(h.body(6)["messages"].size() == 12); // Creció menos del 5 %: no se intenta.
        CHECK(h.compactions.size() == 1);
    }
}

TEST_CASE("compactar: /compact entre turnos, con en qué fijarse", "[code_session][compactar]") {
    ContextHarness h;
    h.open(ContextHarness::small_window());
    CHECK_FALSE(h.session->compact()); // Nada que resumir.
    h.respond({h.reads(), answer_response("uno"), answer_response("RESUMEN"), answer_response("dos")});
    CHECK(h.run_turn("primera").reason == TurnEnd::Answered);
    const auto compact = [&h] {
        REQUIRE(h.session->compact("las pruebas"));
        CHECK(h.session->busy());
        CHECK_FALSE(h.session->send("otra"));
        h.wait_idle();
    };
    SECTION("el resumen va al principio del siguiente mensaje") {
        compact();
        CHECK(h.turns.size() == 1); // No es un turno.
        CHECK(h.sent(2, 1).ends_with("special attention to: las pruebas"));
        REQUIRE(h.compactions.size() == 1);
        CHECK_FALSE(h.session->compact()); // Nada nuevo.
        CHECK(h.run_turn("segunda").reason == TurnEnd::Answered);
        REQUIRE(h.body(3)["messages"].size() == 2);
        CHECK(h.sent(3, 1).find("RESUMEN") != std::string::npos);
        CHECK(h.sent(3, 1).ends_with("\n\nsegunda"));
    }
    SECTION("un resumen cortado por Máx. tokens se usa, y lo dice") {
        h.respond({ok(chunk({{"content", "RESUMEN A MED"}}) +
                      "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"length\"}]}\n\n" +
                      kDone),
                   answer_response("dos")});
        compact();
        CHECK(h.noticed("quedó cortado por el límite de tokens"));
        CHECK(h.run_turn("segunda").reason == TurnEnd::Answered);
        CHECK(h.sent(3, 1).find("RESUMEN A MED\n[This summary was cut short") !=
              std::string::npos);
    }
    SECTION("si la petición siguiente falla, regresa mi mensaje y el resumen sigue") {
        h.respond({answer_response("RESUMEN"),
                   HttpResponse{401, R"({"error":{"message":"no"}})", std::nullopt, false, ""},
                   answer_response("dos")});
        compact();
        const TurnOutcome failed = h.run_turn("segunda");
        CHECK(failed.unsent_input == "segunda");
        CHECK(h.run_turn("segunda").reason == TurnEnd::Answered);
        CHECK(h.sent(4, 1).find("RESUMEN") != std::string::npos);
        CHECK(h.sent(4, 1).ends_with("\n\nsegunda"));
    }
    SECTION("Esc lo detiene") {
        h.transport->block_at = 2;
        REQUIRE(h.session->compact());
        REQUIRE(h.transport->blocked.wait_for(kThreadTimeout));
        h.session->cancel();
        h.wait_idle();
        CHECK(h.noticed("No se compactó"));
        CHECK(h.compactions.empty());
        CHECK(h.run_turn("segunda").reason == TurnEnd::Answered);
    }
}

TEST_CASE("compactar: history_limit_bytes no se lleva el resumen", "[code_session][compactar]") {
    ContextHarness h;
    Options options = ContextHarness::small_window(0, 0);
    options.limits.history_limit_bytes = 8000;
    h.open(options);
    h.respond({answer_response("uno"), answer_response("RESUMEN"), answer_response("dos"),
               answer_response("tres")});
    CHECK(h.run_turn("primera").reason == TurnEnd::Answered);
    REQUIRE(h.session->compact());
    h.wait_idle();
    CHECK(h.run_turn(std::string(9000, 'a')).reason == TurnEnd::Answered);
    CHECK(h.run_turn("tercera").reason == TurnEnd::Answered);
    REQUIRE(h.body(3)["messages"].size() == 2);
    CHECK(h.sent(3, 1).find("RESUMEN") != std::string::npos);
    CHECK(h.sent(3, 1).ends_with("\n\ntercera"));
    CHECK(h.noticed("code.history_limit_bytes"));
}

TEST_CASE("compactar: el servidor dice que no cupo", "[code_session][compactar]") {
    const HttpResponse full{
        400,
        // Mistral: el mensaje en la raíz.
        R"({"object":"error","message":"Prompt contains 9500 tokens, too large for model with 9000 maximum context length"})",
        std::nullopt, false, ""};
    ContextHarness h;
    Options options = ContextHarness::small_window();
    options.model.context_window.reset(); // 128 000: los umbrales no llegan.
    SECTION("se aprende la ventana, se compacta y se repite una vez") {
        options.limits.max_steps = 2;
        h.open(options);
        h.respond({h.reads(), full, answer_response("RESUMEN"), answer_response("listo")});
        CHECK(h.run_turn("lee").reason == TurnEnd::Answered);
        CHECK(h.session->context().window == 9000);
        CHECK(h.compactions.size() == 1);
        CHECK(h.requests() == 4);
    }
    SECTION("si vuelve a fallar, el turno termina y dice qué hacer") {
        h.open(options);
        h.respond({h.reads(), full, answer_response("RESUMEN"), full});
        const TurnOutcome outcome = h.run_turn("lee");
        CHECK(outcome.reason == TurnEnd::Error);
        REQUIRE(outcome.error.has_value());
        CHECK(outcome.error->message.find("/clear") != std::string::npos);
        CHECK(outcome.unsent_input.empty());
        CHECK(h.requests() == 4);
    }
    SECTION("en la primera petición del turno, el mensaje regresa si no se puede") {
        h.open(options);
        h.respond({h.reads(), answer_response("uno")});
        CHECK(h.run_turn("lee").reason == TurnEnd::Answered);
        h.respond({full, answer_response("")});
        const TurnOutcome outcome = h.run_turn("otra");
        CHECK(outcome.reason == TurnEnd::Error);
        CHECK(outcome.unsent_input == "otra");
        check_next_message_works(h);
    }
}

TEST_CASE("compactar: otro modelo con una ventana menor, y /deshacer después",
          "[code_session][compactar]") {
    ContextHarness h;
    Options options = ContextHarness::small_window();
    options.model.context_window = 128000;
    h.open(options);
    h.respond({h.reads(), h.reads(), h.reads(), answer_response("uno")});
    CHECK(h.run_turn("lee").reason == TurnEnd::Answered);
    GatedTransport* other = nullptr;
    options.model.model = "chico";
    options.model.context_window = 16000;
    REQUIRE(h.session->set_client(make_client(other), {}, options.model));
    h.transport = other;
    h.respond({answer_response("RESUMEN"), answer_response("dos")});
    CHECK(h.run_turn("sigue").reason == TurnEnd::Answered);
    // Primero poda (la última respuesta con llamadas se queda) y, si con eso cabe, no compacta.
    CHECK(h.session->context().pruned == 2);
    CHECK(h.session->context().percent() < 80);
}

TEST_CASE("contexto: avisa si las instrucciones ya ocupan la mitad de la ventana",
          "[code_session][contexto]") {
    Harness h;
    Options options;
    options.model.context_window = 1024;
    h.open(options);
    REQUIRE(h.drain_until([&] { return !h.notices.empty(); }));
    CHECK(h.notices[0].find("ya ocupan el ") != std::string::npos);
}
