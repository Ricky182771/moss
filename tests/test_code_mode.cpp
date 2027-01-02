// CodeMode (cli/src/code_mode.h): la lógica del modo código sin FTXUI. El modelo es un
// FakeTransport o un BlockingTransport (SessionFakes), post es una cola que la prueba vacía en su
// hilo, y las carpetas son temporales. Sin red. git del sistema solo se reemplaza en las
// instrucciones de sistema; glob lo usa por run_process, que la prueba inyecta.

#include "code_mode.h"

#include "blocking_transport.hpp"
#include "code_mode_fakes.hpp"
#include "fake_key_vault.hpp"
#include "fake_transport.hpp"
#include "session_fakes.hpp"
#include "temp_dir.hpp"

#include "chatbot/child_process.h"
#include "chatbot/credentials.h"
#include "chatbot/platform.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using chatbot::HttpResponse;
using chatbot::Role;
using chatbot::cli::Entry;
using chatbot::cli::EntryKind;
using chatbot::cli::TaskItem;
using chatbot::cli::TaskState;
using chatbot::cli::ToolState;
using chatbot::code::LoopState;
using chatbot_test::answer;
using chatbot_test::calls;
using chatbot_test::kNvidiaKey;
using chatbot_test::utf8;
using chatbot_test::write_file;
using Harness = chatbot_test::CodeModeHarness;
using json = nlohmann::json;
namespace fs = std::filesystem;

/// El historial que se puede mandar: ningún User al final ni dos seguidos, y cada llamada con
/// su resultado justo después.
bool valid_history(const std::vector<chatbot::Message>& history) {
    for (std::size_t i = 0; i < history.size(); ++i) {
        const chatbot::Message& message = history[i];
        if (message.role == Role::User && i + 1 < history.size() &&
            history[i + 1].role == Role::User) {
            return false;
        }
        for (std::size_t call = 0; call < message.tool_calls.size(); ++call) {
            const std::size_t at = i + 1 + call;
            if (at >= history.size() || history[at].role != Role::Tool ||
                history[at].tool_call_id != message.tool_calls[call].id) {
                return false;
            }
        }
    }
    return history.empty() || history.back().role != Role::User;
}

bool has_user(const std::vector<chatbot::Message>& history) {
    return std::any_of(history.begin(), history.end(),
                       [](const chatbot::Message& message) { return message.role == Role::User; });
}

/// Nombre → (contenido, fecha de modificación) de cada archivo bajo dir.
std::map<std::string, std::pair<std::string, fs::file_time_type>> snapshot(const fs::path& dir) {
    std::map<std::string, std::pair<std::string, fs::file_time_type>> files;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(dir)) {
        std::ifstream in{entry.path(), std::ios::binary};
        files[utf8(entry.path())] = {
            std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()},
            entry.last_write_time()};
    }
    return files;
}

} // namespace

TEST_CASE("CodeMode: tres pasos y todo_write, con sus entradas y tareas", "[code_mode]") {
    Harness h;
    h.fakes.responses = {
        calls({{"glob", R"({"pattern":"*.txt"})"}}, "Voy a buscar."),
        calls({{"read", R"({"path":"a.txt"})"}}),
        calls({{"todo_write",
                R"({"todos":[{"content":"Leer","status":"completed","active_form":"Leyendo"},)"
                R"({"content":"Responder","status":"in_progress","active_form":"Respondiendo"}]})"}},
              "Anoto."),
        answer("Hay dos archivos."),
    };
    h.start();
    REQUIRE(h.kinds() == std::vector<EntryKind>{EntryKind::Notice});
    CHECK(h.entries()[0].text == "Sin AGENTS.md en esta carpeta");
    CHECK(h.mode->tasks().empty());
    CHECK(h.mode->status().activity.empty());

    h.run_turn("hola");
    REQUIRE(h.kinds() == std::vector<EntryKind>{EntryKind::Notice, EntryKind::User,
                                                EntryKind::Assistant, EntryKind::Tool,
                                                EntryKind::Tool, EntryKind::Assistant,
                                                EntryKind::Tool, EntryKind::Assistant});
    const std::vector<Entry>& entries = h.entries();
    CHECK(entries[1].text == "hola");
    CHECK(entries[2].text == "Voy a buscar.");
    CHECK(entries[3].tool.summary.starts_with("Buscar"));
    CHECK(entries[3].tool.state == ToolState::Done);
    CHECK_FALSE(entries[3].tool.result.empty());
    CHECK(entries[3].tool.output.find("a.txt") != std::string::npos);
    CHECK(entries[4].tool.summary == "Leer a.txt");
    CHECK(entries[4].tool.state == ToolState::Done);
    CHECK(entries[4].tool.output.find("alfa") != std::string::npos);
    CHECK(entries[5].text == "Anoto.");
    CHECK(entries[6].tool.state == ToolState::Done);
    CHECK(entries[7].text == "Hay dos archivos.");
    for (const Entry& entry : entries) {
        CHECK_FALSE(entry.in_progress);
        CHECK_FALSE(entry.tool.expanded);
    }
    CHECK(h.finished == std::vector<std::optional<std::string>>{std::nullopt});
    CHECK(h.mode->state() == LoopState::Idle);
    CHECK(h.mode->status().activity.empty());
    CHECK(h.mode->status().mode == "Preguntar");
    CHECK(h.mode->status().model == "modelo-de-prueba");
    CHECK(valid_history(h.mode->history()));

    REQUIRE(h.mode->tasks().size() == 2);
    CHECK(h.mode->tasks()[0].state == TaskState::Done);
    CHECK(h.mode->tasks()[1].state == TaskState::Active);
    CHECK(h.mode->tasks()[1].active_form == "Respondiendo");
    // No todas hechas: siguen en el turno siguiente.
    h.run_turn("sigue");
    CHECK(h.mode->tasks().size() == 2);
}

TEST_CASE("CodeMode: la lista se esconde al empezar el turno si todas están hechas",
          "[code_mode]") {
    Harness h;
    h.fakes.responses = {
        calls({{"todo_write",
                R"({"todos":[{"content":"Leer","status":"completed","active_form":"Leyendo"}]})"}}),
        answer("Listo."),
        answer("Otra."),
    };
    h.start();
    h.run_turn("hola");
    REQUIRE(h.mode->tasks().size() == 1);
    REQUIRE(h.mode->send("otra"));
    CHECK(h.mode->tasks().empty());
    REQUIRE(h.wait_turn(1));
}

TEST_CASE("tasks_for_new_turn: vacía solo si todas están hechas", "[code_mode]") {
    using chatbot::cli::tasks_for_new_turn;
    const TaskItem done{TaskState::Done, "a", "A"};
    const TaskItem active{TaskState::Active, "b", "B"};
    const TaskItem pending{TaskState::Pending, "c", "C"};
    CHECK(tasks_for_new_turn({}).empty());
    CHECK(tasks_for_new_turn({done, done}).empty());
    CHECK(tasks_for_new_turn({done, active}).size() == 2);
    CHECK(tasks_for_new_turn({pending}).size() == 1);
}

TEST_CASE("CodeMode: varias llamadas en una respuesta, una con error", "[code_mode]") {
    Harness h;
    h.fakes.responses = {
        calls({{"read", R"({"path":"a.txt"})"}, {"read", R"({"path":"no-existe.txt"})"}}),
        answer("Listo."),
    };
    h.start();
    h.run_turn("hola");
    REQUIRE(h.kinds() == std::vector<EntryKind>{EntryKind::Notice, EntryKind::User,
                                                EntryKind::Tool, EntryKind::Tool,
                                                EntryKind::Assistant});
    CHECK(h.entries()[2].tool.summary == "Leer a.txt");
    CHECK(h.entries()[2].tool.state == ToolState::Done);
    CHECK(h.entries()[3].tool.summary == "Leer no-existe.txt");
    CHECK(h.entries()[3].tool.state == ToolState::Failed);
    CHECK_FALSE(h.entries()[3].tool.result.empty());
    CHECK_FALSE(h.entries()[3].tool.output.empty());
    CHECK(valid_history(h.mode->history()));
}

TEST_CASE("CodeMode: el límite de pasos y el error del modelo quedan en la pantalla",
          "[code_mode]") {
    Harness h;
    SECTION("límite de pasos: Notice") {
        write_file(h.fakes.config_path(), R"({"code":{"max_steps":1}})");
        h.fakes.responses = {calls({{"read", R"({"path":"a.txt"})"}}), answer("no")};
        h.start();
        h.run_turn("hola");
        REQUIRE(h.entries().back().kind == EntryKind::Notice);
        CHECK(h.entries().back().text.find("Se detuvo") != std::string::npos);
        CHECK(h.entries()[h.entries().size() - 2].tool.state == ToolState::Done);
    }
    SECTION("401: Error, y el texto vuelve") {
        h.fakes.responses = {
            HttpResponse{401, R"({"error":{"message":"mala key"}})", std::nullopt, false, ""}};
        h.start();
        h.run_turn("hola");
        CHECK(h.kinds() == std::vector<EntryKind>{EntryKind::Notice, EntryKind::Error});
        CHECK(h.entries().back().text.starts_with("[error de autenticación]"));
        CHECK(h.finished == std::vector<std::optional<std::string>>{"hola"});
        CHECK_FALSE(has_user(h.mode->history()));
    }
}

TEST_CASE("CodeMode: cancelar durante la petición devuelve el texto", "[code_mode][cancelar]") {
    Harness h;
    chatbot_test::BlockingTransport* blocking = nullptr;
    h.fakes.block(blocking);
    h.start();
    REQUIRE(h.mode->send("hola"));
    REQUIRE(h.queue.run_until([&h] {
        return h.entries().back().kind == EntryKind::Assistant;
    }));
    CHECK(h.entries().back().in_progress);
    CHECK(h.mode->status().activity == "Pensando…");
    CHECK_FALSE(h.mode->config_changed()); // Con turno en curso no cambia nada.
    CHECK_FALSE(h.mode->clear());
    const auto begin = std::chrono::steady_clock::now();
    h.mode->cancel();
    REQUIRE(h.wait_turn(0));
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds{2});
    CHECK(h.finished == std::vector<std::optional<std::string>>{"hola"});
    // La entrada del usuario sale; la respuesta a medias queda marcada.
    REQUIRE(h.kinds() == std::vector<EntryKind>{EntryKind::Notice, EntryKind::Assistant});
    CHECK(h.entries()[1].cancelled);
    CHECK_FALSE(h.entries()[1].in_progress);
    CHECK_FALSE(has_user(h.mode->history()));
    CHECK(valid_history(h.mode->history()));
}

TEST_CASE("CodeMode: sigue ocupado entre el Idle del motor y su on_turn_end",
          "[code_mode][cancelar]") {
    // El motor pasa a Idle y manda on_state y on_turn_end por post: en FTXUI una tecla que ya
    // estaba en la cola se atiende antes que ellos y no debe ver el turno cerrado.
    using Type = chatbot::cli::SubmitOutcome::Type;
    Harness h;
    chatbot_test::BlockingTransport* blocking = nullptr;
    h.fakes.block(blocking);
    h.start();
    REQUIRE(h.mode->send("hola"));
    REQUIRE(h.queue.run_until([&h] {
        return h.entries().back().kind == EntryKind::Assistant;
    }));
    h.mode->cancel();
    // De una tarea en una, hasta la que deja el motor en Idle: el on_turn_end sigue en la cola.
    REQUIRE(h.queue.run_until([&h] { return h.mode->state() == LoopState::Idle; }));
    REQUIRE(h.finished.empty());
    CHECK(h.mode->busy());
    CHECK(h.mode->command_context().busy);
    CHECK_FALSE(h.mode->send("otra"));
    CHECK(h.mode->submit("otra").type == Type::Ignored);
    const chatbot::cli::SubmitOutcome cleared = h.mode->submit("/clear");
    CHECK(cleared.type == Type::Status);
    CHECK(cleared.status == chatbot::cli::kWaitOrCancel);
    CHECK_FALSE(h.mode->clear());
    CHECK_FALSE(h.mode->config_changed());
    CHECK(h.kinds() ==
          std::vector<EntryKind>{EntryKind::Notice, EntryKind::User, EntryKind::Assistant});

    REQUIRE(h.wait_turn(0));
    CHECK(h.finished == std::vector<std::optional<std::string>>{"hola"});
    CHECK(h.kinds() == std::vector<EntryKind>{EntryKind::Notice, EntryKind::Assistant});
    CHECK_FALSE(h.mode->busy());
    CHECK_FALSE(has_user(h.mode->history()));
    CHECK(valid_history(h.mode->history()));

    // Ya cerrado, el siguiente turno sí empieza y termina limpio.
    REQUIRE(h.mode->send("otra"));
    CHECK(h.kinds().back() == EntryKind::User);
    h.mode->cancel();
    REQUIRE(h.wait_turn(1));
    CHECK(h.finished.back() == std::optional<std::string>{"otra"});
    CHECK(valid_history(h.mode->history()));
}

TEST_CASE("CodeMode: cancelar a la mitad de una herramienta lenta", "[code_mode][cancelar]") {
    if (!chatbot::process::find_in_path("git").has_value()) {
        SKIP("Sin git en el PATH: glob no usa run_process.");
    }
    Harness h;
    h.fakes.responses = {calls({{"glob", R"({"pattern":"*.txt"})"}}), answer("No debería llegar.")};
    h.git->block = true;
    h.start();
    REQUIRE(h.mode->send("hola"));
    // La cola mueve el ciclo hasta que glob corre: su línea en curso y el estado Running.
    REQUIRE(h.queue.run_until([&h] { return h.mode->status().activity == "Buscando…"; }));
    REQUIRE(h.git->listing.wait_for(chatbot_test::kThreadTimeout));
    CHECK(h.mode->state() == LoopState::Running);
    REQUIRE(h.entries().back().kind == EntryKind::Tool);
    CHECK(h.entries().back().tool.state == ToolState::Running);
    const auto begin = std::chrono::steady_clock::now();
    h.mode->cancel();
    REQUIRE(h.wait_turn(0));
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds{2});
    // Ya se guardó la respuesta con la llamada: el texto no vuelve.
    CHECK(h.finished == std::vector<std::optional<std::string>>{std::nullopt});
    REQUIRE(h.kinds() == std::vector<EntryKind>{EntryKind::Notice, EntryKind::User,
                                                EntryKind::Tool, EntryKind::Notice});
    CHECK(h.entries()[2].tool.state == ToolState::Failed);
    CHECK(h.entries()[3].text == "Respuesta cancelada.");
    CHECK(valid_history(h.mode->history()));
    REQUIRE_FALSE(h.mode->history().empty());
    CHECK(h.mode->history().back().role == Role::Tool);
    CHECK(h.mode->status().activity.empty());
}

TEST_CASE("CodeMode: toggle_tool y toggle_last_tool", "[code_mode]") {
    Harness h;
    h.fakes.responses = {
        calls({{"read", R"({"path":"a.txt"})"}, {"read", R"({"path":"b.txt"})"}}),
        answer("Listo."),
    };
    h.start();
    SECTION("sin herramientas") {
        CHECK_FALSE(h.mode->toggle_last_tool());
        CHECK_FALSE(h.mode->toggle_tool(0)); // Un Notice.
        CHECK_FALSE(h.mode->toggle_tool(99));
    }
    SECTION("con salida") {
        h.run_turn("hola");
        REQUIRE(h.entries()[2].kind == EntryKind::Tool);
        REQUIRE(h.entries()[3].kind == EntryKind::Tool);
        CHECK(h.mode->toggle_tool(2));
        CHECK(h.entries()[2].tool.expanded);
        CHECK_FALSE(h.entries()[3].tool.expanded);
        CHECK(h.mode->toggle_last_tool()); // La última con salida: la de b.txt.
        CHECK(h.entries()[3].tool.expanded);
        CHECK(h.mode->toggle_last_tool());
        CHECK_FALSE(h.entries()[3].tool.expanded);
        CHECK(h.mode->toggle_tool(2));
        CHECK_FALSE(h.entries()[2].tool.expanded);
        CHECK_FALSE(h.mode->toggle_tool(1)); // El mensaje del usuario.
    }
}

TEST_CASE("CodeMode: sin proveedor no envía; después de guardarlo, sí", "[code_mode]") {
    Harness h;
    h.fakes.responses = {answer("Hola.")};
    h.start(h.fakes.load()); // Sin config.json ni credentials.json.
    CHECK_FALSE(h.mode->configured());
    CHECK(h.mode->setup_problem() == chatbot::cli::kSetupNotice);
    CHECK_FALSE(h.mode->send("hola"));
    CHECK(h.kinds() == std::vector<EntryKind>{EntryKind::Notice});
    CHECK_FALSE(h.mode->config_changed());

    chatbot::Result<chatbot::cli::ProviderSettings> form = h.mode->session().provider_form();
    REQUIRE(form.is_ok());
    chatbot::cli::ProviderSettings settings = form.value();
    REQUIRE(settings.set_key(kNvidiaKey));
    REQUIRE(settings.set_model("m1"));
    REQUIRE(h.mode->session().save_provider(settings) == std::nullopt);
    CHECK(h.mode->configured());
    REQUIRE(h.mode->config_changed());
    h.run_turn("hola");
    CHECK(h.entries().back().text == "Hola.");
    CHECK(h.mode->status().model == "m1");
}

TEST_CASE("CodeMode: config_changed usa el cliente nuevo y conserva el historial",
          "[code_mode]") {
    using Status = chatbot::cli::ModelSwitch::Status;
    Harness h;
    h.save_nvidia();
    h.fakes.responses = {answer("Primera respuesta.")};
    h.start(h.fakes.load());
    h.run_turn("uno");
    const int clients = h.fakes.clients;
    REQUIRE(h.mode->session().switch_model(std::nullopt, "m2").status == Status::Switched);
    REQUIRE(h.mode->config_changed());
    CHECK(h.fakes.clients == clients + 2); // El de la Session y el del modo código.
    h.run_turn("dos");
    REQUIRE(h.fakes.chat != nullptr);
    REQUIRE(h.fakes.chat->requests.size() == 1);
    const json body = json::parse(h.fakes.chat->requests.back().body);
    CHECK(body["model"] == "m2");
    CHECK(body.dump().find("Primera respuesta.") != std::string::npos);
    CHECK(body.dump().find("uno") != std::string::npos);
    CHECK(h.mode->status().model == "m2");
    CHECK(h.mode->title().ends_with(" — m2"));
}

TEST_CASE("CodeMode: que una key quedó sin cifrar se ve aunque no cambie el proveedor",
          "[code_mode][keys]") {
    Harness h;
    h.save_nvidia();
    const auto keyring = std::make_shared<chatbot_test::FakeKeyring>();
    keyring->problem = chatbot::KeyProblem::NoKeyring;
    h.fakes.keys = std::make_shared<chatbot::KeyStore>(h.fakes.credentials_path(),
                                                       chatbot::KeyVault{keyring, nullptr});
    h.start(h.fakes.load());
    SECTION("la del proveedor") {
        chatbot::cli::ProviderSettings form = h.mode->session().provider_form().value();
        REQUIRE(form.set_key("nvapi-una-clave-nueva-y-larga"));
        REQUIRE_FALSE(h.mode->session().save_provider(form).has_value());
    }
    SECTION("la de búsqueda") {
        REQUIRE_FALSE(
            h.mode->session().save_search_key("tvly-clave-ficticia-y-larga").has_value());
    }
    (void)h.mode->config_changed();
    REQUIRE_FALSE(h.mode->entries().empty());
    CHECK(h.mode->entries().back().text.find("sin cifrar") != std::string::npos);
    const std::size_t count = h.mode->entries().size();
    (void)h.mode->config_changed(); // Una sola vez.
    CHECK(h.mode->entries().size() == count);
}

TEST_CASE("CodeMode no ensucia la carpeta de conversaciones", "[code_mode]") {
    using Status = chatbot::cli::ModelSwitch::Status;
    Harness h;
    h.save_nvidia();
    h.fakes.responses = {answer("Hecho.")};
    const fs::path conversations = h.fakes.path("conversations");
    const bool existed = GENERATE(false, true);
    std::map<std::string, std::pair<std::string, fs::file_time_type>> before;
    if (existed) {
        fs::create_directories(conversations);
        write_file(conversations / "vieja.json", R"({"version":1})");
        before = snapshot(conversations);
    }

    h.start(h.fakes.load());
    REQUIRE(h.mode->session().switch_model(std::nullopt, "m2").status == Status::Switched);
    chatbot::cli::ProviderSettings form = h.mode->session().provider_form().value();
    REQUIRE(form.set_model("m3"));
    REQUIRE(h.mode->session().save_provider(form) == std::nullopt);
    REQUIRE(h.mode->config_changed());
    h.run_turn("hola");
    CHECK(h.entries().back().text == "Hecho.");
    h.mode.reset();

    if (existed) {
        CHECK(snapshot(conversations) == before);
    } else {
        CHECK_FALSE(fs::exists(conversations));
    }
}

TEST_CASE("CodeMode: clear empieza otra sesión con las instrucciones recalculadas",
          "[code_mode]") {
    Harness h;
    write_file(h.project / "AGENTS.md", "Usa tabuladores.\n");
    h.fakes.responses = {answer("Hecho.")};
    h.start();
    REQUIRE(h.kinds() == std::vector<EntryKind>{EntryKind::Notice});
    CHECK(h.entries()[0].text == "AGENTS.md cargado");
    CHECK(h.mode->instructions().project == chatbot::code::ProjectInstructions::AgentsMd);
    h.run_turn("hola");
    REQUIRE(has_user(h.mode->history()));

    fs::remove(h.project / "AGENTS.md");
    write_file(h.project / "CLAUDE.md", "Usa espacios.\n");
    REQUIRE(h.mode->clear());
    REQUIRE(h.kinds() == std::vector<EntryKind>{EntryKind::Notice});
    CHECK(h.entries()[0].text == "CLAUDE.md cargado");
    CHECK(h.mode->instructions().project == chatbot::code::ProjectInstructions::ClaudeMd);
    CHECK_FALSE(has_user(h.mode->history()));
    CHECK(h.mode->tasks().empty());
    // La sesión nueva funciona.
    h.run_turn("otra vez");
    CHECK(h.entries().back().text == "Hecho.");
}

TEST_CASE("CodeMode: avisos de arranque (carpeta personal, límites, recorte)", "[code_mode]") {
    Harness h;
    h.home = utf8(h.project);
    write_file(h.fakes.config_path(), R"({"code":{"max_steps":0}})");
    write_file(h.project / "AGENTS.md", std::string(40 * 1024 + 100, 'x'));
    h.start();
    std::string all;
    for (const Entry& entry : h.entries()) {
        CHECK(entry.kind == EntryKind::Notice);
        all += entry.text + "\n";
    }
    CHECK(h.entries()[0].text == "AGENTS.md cargado");
    CHECK(all.find("carpeta personal") != std::string::npos);
    CHECK(all.find("max_steps") != std::string::npos);
    CHECK(all.find(chatbot::cli::kInstructionsTruncated) != std::string::npos);
}

TEST_CASE("CodeMode: open_code_project rechaza la carpeta de Moss", "[code_mode]") {
    Harness h;
    const chatbot::cli::CodePaths paths = chatbot::cli::code_paths(h.environment());
    CHECK(chatbot::cli::open_code_project(h.fakes.dir.path().string(), paths, {}).is_error());
    CHECK(chatbot::cli::open_code_project(utf8(h.projects.path() / "nada"), paths, {}).is_error());
    CHECK(chatbot::cli::open_code_project(utf8(h.project), paths, {}).is_ok());
}

TEST_CASE("code_title abrevia la carpeta personal con ~", "[code_mode]") {
    using chatbot::cli::code_title;
    CHECK(code_title("/home/ana/proy", "/home/ana", "m") == "Moss Code — ~/proy — m");
    CHECK(code_title("/home/ana", "/home/ana", "m") == "Moss Code — ~ — m");
    CHECK(code_title("/srv/proy", "/home/ana", "m") == "Moss Code — /srv/proy — m");
    CHECK(code_title("/home/anabel/proy", "/home/ana", "m") ==
          "Moss Code — /home/anabel/proy — m");
    // Windows: home vacía, ruta completa.
    CHECK(code_title("C:\\Users\\ana\\proy", "", "m") == "Moss Code — C:\\Users\\ana\\proy — m");
    CHECK(code_title("/home/ana/proy", "/home/ana", "") == "Moss Code — ~/proy");

    Harness h;
    h.display = utf8(fs::canonical(h.projects.path()));
    h.start();
    if (chatbot::current_os() == chatbot::Os::Windows) {
        // En Windows las rutas van completas, como en el chat.
        CHECK(h.mode->title().starts_with("Moss Code — "));
        CHECK(h.mode->title().ends_with("proy — modelo-de-prueba"));
    } else {
        CHECK(h.mode->title() == "Moss Code — ~/proy — modelo-de-prueba");
    }
}

TEST_CASE("code_status: modo, actividad y modelo", "[code_mode]") {
    using chatbot::cli::code_activity;
    CHECK(code_activity(LoopState::Idle, "read").empty());
    CHECK(code_activity(LoopState::Requesting, "") == "Pensando…");
    CHECK(code_activity(LoopState::Checking, "read") == "Pensando…");
    CHECK(code_activity(LoopState::Compacting, "read") == "Compactando…");
    CHECK(code_activity(LoopState::Running, "read") == "Leyendo…");
    CHECK(code_activity(LoopState::Running, "glob") == "Buscando…");
    CHECK(code_activity(LoopState::Running, "grep") == "Buscando…");
    CHECK(code_activity(LoopState::Running, "todo_write") == "Anotando tareas…");
    CHECK(code_activity(LoopState::Running, "edit") == "Editando…");
    CHECK(code_activity(LoopState::Running, "write") == "Escribiendo…");
    CHECK(code_activity(LoopState::AwaitingApproval, "edit") == "Esperando aprobación…");
    CHECK(code_activity(LoopState::Running, "otra") == "Ejecutando…");
    const chatbot::cli::CodeStatus status =
        chatbot::cli::code_status(chatbot::code::PermissionMode::NoQuestions, LoopState::Running,
                                  "read", "m1");
    CHECK(status.mode == "Sin preguntar");
    CHECK(status.warn);
    CHECK(status.activity == "Leyendo…");
    CHECK(status.model == "m1");
}

// --- Comandos con "/" (CodeMode::submit) ---

TEST_CASE("CodeMode: el porcentaje del contexto y /contexto", "[code_mode][contexto]") {
    using Level = chatbot::cli::CodeStatus::Level;
    Harness h;
    chatbot::Config config = chatbot_test::test_config();
    std::string source;
    SECTION("con la ventana configurada") {
        config.model_params.context_window = 20000;
        source = "Ventana: 20 000 tokens, la que pusiste en la configuración del modelo.";
    }
    SECTION("sin saberla") {
        source = "Ventana: 128 000 tokens, un supuesto: el proveedor no la dice.";
    }
    h.fakes.responses = {answer("listo")};
    h.start(config);
    CHECK(h.mode->status().context.empty()); // Nada enviado: no hay qué decir.
    h.run_turn("hola");
    CHECK(h.mode->status().context.starts_with("~"));
    CHECK(h.mode->status().context.ends_with(" %"));
    CHECK(h.mode->status().context_level == Level::Normal);

    REQUIRE(h.mode->submit("/contexto").type == chatbot::cli::SubmitOutcome::Type::Done);
    const std::string& text = h.entries().back().text;
    INFO(text);
    CHECK(text.starts_with("Contexto: ~"));
    CHECK(text.find(source) != std::string::npos);
    CHECK(text.find("Resultados viejos quitados: 0. Veces que se compactó: 0.") !=
          std::string::npos);
    CHECK(h.mode->submit("/contexto ya").status == chatbot::cli::kContextUsage);

    const chatbot::code::ContextUsage measured{.tokens = 23400, .estimated = false};
    CHECK(chatbot::cli::context_amount(measured) == "18 % (23 400 tokens)");
    const chatbot::code::ContextUsage guessed{.tokens = 1234567, .window = 1000000};
    CHECK(chatbot::cli::context_amount(guessed) == "~123 % (~1 234 567 tokens)");
}

TEST_CASE("CodeMode::submit: /clear, también con un turno en curso", "[code_mode][comandos]") {
    using Type = chatbot::cli::SubmitOutcome::Type;
    Harness h;
    SECTION("sin turno: sesión nueva y la caja se vacía") {
        h.fakes.responses = {answer("Hecho.")};
        h.start();
        h.run_turn("hola");
        REQUIRE(has_user(h.mode->history()));
        const chatbot::cli::SubmitOutcome outcome = h.mode->submit("/clear");
        CHECK(outcome.type == Type::Done);
        CHECK(outcome.clear);
        CHECK(h.kinds() == std::vector<EntryKind>{EntryKind::Notice});
        CHECK_FALSE(has_user(h.mode->history()));
        CHECK(h.mode->submit("/clear ya").status == chatbot::cli::kClearUsage);
    }
    SECTION("con un turno en curso: nada, y el aviso del chat") {
        chatbot_test::BlockingTransport* blocking = nullptr;
        h.fakes.block(blocking);
        h.start();
        REQUIRE(h.mode->send("hola"));
        CHECK(h.mode->command_context().busy);
        const chatbot::cli::SubmitOutcome outcome = h.mode->submit("/clear");
        CHECK(outcome.type == Type::Status);
        CHECK(outcome.status == chatbot::cli::kWaitOrCancel);
        CHECK_FALSE(outcome.clear);
        CHECK(h.mode->busy());
        // /model tampoco se abre.
        CHECK(h.mode->submit("/model").status == chatbot::cli::kWaitOrCancel);
        h.mode->cancel();
        REQUIRE(h.wait_turn(0));
    }
}

TEST_CASE("CodeMode::submit: /ayuda deja las teclas y los comandos del modo código",
          "[code_mode][comandos]") {
    Harness h;
    h.start();
    const chatbot::cli::SubmitOutcome outcome = h.mode->submit("/ayuda");
    CHECK(outcome.type == chatbot::cli::SubmitOutcome::Type::Done);
    CHECK(outcome.clear);
    REQUIRE(h.entries().back().kind == EntryKind::Notice);
    const std::string& text = h.entries().back().text;
    CHECK(text == chatbot::cli::code_help_text());
    CHECK(text.find("Ctrl+O · abre o cierra la salida completa de la última herramienta") !=
          std::string::npos);
    for (const char* shown : {"/model [proveedor] [modelo]", "/clear", "/permisos", "/deshacer", "/contexto", "/ayuda", "Shift+Tab", "Esc", "Ctrl+T",
                              "F2", "PgUp/PgDn", "Ctrl+C", "Alt+Enter"}) {
        INFO(shown);
        CHECK(text.find(shown) != std::string::npos);
    }
    for (const char* hidden : {"/buscar", "/copiar", "/guardar", "/exportar"}) {
        INFO(hidden);
        CHECK(text.find(hidden) == std::string::npos);
    }
    CHECK(h.mode->submit("/ayuda ya").status == chatbot::cli::kHelpUsage);
    CHECK_FALSE(has_user(h.mode->history())); // Nada fue al modelo.
}

TEST_CASE("CodeMode::submit: /model proveedor modelo cambia, avisa y el turno usa el nuevo",
          "[code_mode][comandos]") {
    using Type = chatbot::cli::SubmitOutcome::Type;
    Harness h;
    h.save_nvidia();
    h.fakes.responses = {answer("Hecho.")};
    h.start(h.fakes.load());
    const int clients = h.fakes.clients;
    const chatbot::cli::SubmitOutcome outcome = h.mode->submit("/model nvidia m2");
    CHECK(outcome.type == Type::Done);
    CHECK(outcome.clear);
    CHECK(h.fakes.clients == clients + 2); // El de la Session y el del modo código (config_changed).
    REQUIRE(h.entries().back().kind == EntryKind::Notice);
    CHECK(h.entries().back().text == "Ahora se usa m2 de NVIDIA NIM.");
    CHECK(h.mode->status().model == "m2");
    // El mismo: sin cambio ni aviso nuevo.
    const std::size_t entries = h.entries().size();
    CHECK(h.mode->submit("/model m2").type == Type::Status);
    CHECK(h.entries().size() == entries);
    // Sin modelo: el selector.
    const chatbot::cli::SubmitOutcome picker = h.mode->submit("/model nvidia");
    CHECK(picker.type == Type::OpenModelPicker);
    CHECK(picker.picker_provider == "nvidia");
    CHECK(h.mode->submit("/model a b c").status == chatbot::cli::kModelUsage);

    h.run_turn("hola");
    REQUIRE(h.fakes.chat != nullptr);
    REQUIRE_FALSE(h.fakes.chat->requests.empty());
    CHECK(json::parse(h.fakes.chat->requests.back().body)["model"] == "m2");
}

TEST_CASE("CodeMode::submit: /model con CHAT_MODEL fijado avisa", "[code_mode][comandos]") {
    Harness h;
    h.save_nvidia();
    h.fakes.env.values["CHAT_MODEL"] = "modelo-del-entorno";
    h.start(h.fakes.load());
    CHECK(h.mode->command_context().model_locked);
    for (const char* text : {"/model", "/model m2"}) {
        INFO(text);
        const chatbot::cli::SubmitOutcome outcome = h.mode->submit(text);
        CHECK(outcome.type == chatbot::cli::SubmitOutcome::Type::Status);
        CHECK(outcome.status == "El modelo está fijado por CHAT_MODEL.");
    }
}

TEST_CASE("CodeMode::submit: un comando del chat va al modelo como texto",
          "[code_mode][comandos]") {
    Harness h;
    h.fakes.responses = {answer("No busco en la web.")};
    h.start();
    const std::size_t count = h.finished.size();
    const chatbot::cli::SubmitOutcome outcome = h.mode->submit("/buscar algo");
    CHECK(outcome.type == chatbot::cli::SubmitOutcome::Type::Started);
    CHECK(outcome.command == chatbot::cli::ParsedCommand::Type::Normal);
    CHECK(outcome.clear);
    REQUIRE(h.wait_turn(count));
    CHECK(h.entries()[1].kind == EntryKind::User);
    CHECK(h.entries()[1].text == "/buscar algo");
    CHECK(h.entries().back().text == "No busco en la web.");
    // Caja vacía: nada.
    CHECK(h.mode->submit("  ").type == chatbot::cli::SubmitOutcome::Type::Ignored);
}

// --- Cambios de archivos ---

namespace {

using chatbot::cli::DiffRow;

chatbot::code::PreparedChange change(std::string before, std::string after) {
    return {.path = {}, .shown = "a.txt", .creates = before.empty(),
            .diff = chatbot::code::diff_text(std::move(before), std::move(after))};
}

std::vector<std::string> texts(const chatbot::code::PreparedChange& change,
                               const std::vector<std::string>& secrets = {}) {
    std::vector<std::string> out;
    const auto rows = chatbot::cli::diff_rows(change, secrets);
    for (const DiffRow& row : *rows) {
        out.push_back(row.text);
    }
    return out;
}

chatbot_test::Call edit_a(const std::string& before, const std::string& after) {
    return {"edit",
            nlohmann::json{{"path", "a.txt"}, {"old_string", before}, {"new_string", after}}.dump()};
}

std::string last_notice(const chatbot_test::CodeModeHarness& h) {
    return h.entries().back().kind == EntryKind::Notice ? h.entries().back().text : std::string{};
}

} // namespace

TEST_CASE("diff_rows enseña lo que no se ve y tapa las keys", "[code_mode][diff]") {
    CHECK(texts(change("", "a\x1b[31m\tb\n\xE2\x80\xAEz\xFF\n")) ==
          std::vector<std::string>{"a\\x1B[31m    b", "\\u202Ez\\xFF"});
    CHECK(texts(change("", "k=sk-clave-secreta-de-prueba\n"), {"sk-clave-secreta-de-prueba"}) ==
          std::vector<std::string>{"k=[key oculta]"});
    // Nada invisible pasa: selectores, etiquetas, marcas de dirección y espacios raros.
    CHECK(texts(change("", "a\xF3\xA0\x84\x80\xD8\x9C\xC2\xA0\xE2\x80\x8D\n")) ==
          std::vector<std::string>{"a\\u0E0100\\u061C\\u00A0\\u200D"});
    CHECK(texts(change("", "❤️‍🔥 👩‍⚕️\n")) == std::vector<std::string>{"❤️‍🔥 👩‍⚕️"}); // Los emojis, enteros.
    // El '\r' solo se enseña si no lo llevan todas.
    CHECK(texts(change("a\nb\n", "a\nx\r\nb\n")) == std::vector<std::string>{"a", "x\\r", "b"});
    CHECK(texts(change("", "a\r\n")) == std::vector<std::string>{"a\\r"});
    CHECK(texts(change("a\r\n", "b\r\n")) == std::vector<std::string>{"a", "b"});
    CHECK(texts(change("a\r\n", "a\n")) == std::vector<std::string>{"a\\r", "a"});
    CHECK(texts(change("a\n", "a")) ==
          std::vector<std::string>{"a", "a", "(sin salto de línea al final)"});
    CHECK(chatbot::cli::change_counts(change("a\n", "b\n")) == "+1 −1");
    CHECK(chatbot::cli::change_counts(change("", "b\nc\n")) == "+2");
}

TEST_CASE("CodeMode: todo_write seguidos son un solo bloque", "[code_mode]") {
    chatbot_test::CodeModeHarness h;
    const auto todo = [](const std::string& status) {
        return chatbot_test::Call{
            "todo_write", R"({"todos":[{"content":"uno","active_form":"haciendo","status":")" +
                              status + R"("}]})"};
    };
    h.fakes.responses = {chatbot_test::calls({todo("pending"), todo("in_progress")}),
                                chatbot_test::calls({todo("completed")}),
                                chatbot_test::calls({{"read", R"({"path":"a.txt"})"}}),
                                chatbot_test::calls({todo("completed")}),
                                chatbot_test::answer("Listo.")};
    h.start();
    h.run_turn("hazlo");
    std::vector<std::string> tools;
    for (const chatbot::cli::Entry& entry : h.entries()) {
        if (entry.kind == EntryKind::Tool) {
            CHECK(entry.tool.state == chatbot::cli::ToolState::Done);
            tools.push_back(entry.tool.summary);
        }
    }
    CHECK(tools == std::vector<std::string>{"Tareas", "Leer a.txt", "Tareas"});
}

TEST_CASE("CodeMode: el aviso de read sale en español; el modelo lo recibe en inglés",
          "[code_mode]") {
    chatbot_test::CodeModeHarness h;
    h.fakes.responses = {
        chatbot_test::calls({{"read", R"({"path":"a.txt","limit":1})"}}),
        chatbot_test::answer("Listo.")};
    h.start();
    h.run_turn("lee");
    bool found = false;
    for (const chatbot::cli::Entry& entry : h.entries()) {
        found = found || entry.tool.output.ends_with("\n(Líneas 1–1 de 2)");
    }
    CHECK(found);
    CHECK(h.mode->history()[3].content.find("(Showing lines 1-1 of 2.") != std::string::npos);
}

TEST_CASE("CodeMode: /deshacer", "[code_mode][comandos]") {
    using Type = chatbot::cli::SubmitOutcome::Type;
    chatbot_test::CodeModeHarness h;
    h.initial_mode = chatbot::code::PermissionMode::AcceptEdits;
    h.fakes.responses = {
        chatbot_test::calls({{"read", R"({"path":"a.txt"})"}, edit_a("alfa", "uno"),
                             {"write", R"({"path":"c.txt","content":"c"})"}}),
        chatbot_test::answer("Listo.")};
    h.start();
    CHECK(h.mode->submit("/deshacer").status == "No hay cambios que deshacer.");
    CHECK(h.mode->submit("/deshacer ya").status == chatbot::cli::kUndoUsage);
    h.run_turn("edita");
    chatbot_test::write_file(h.project / "c.txt", "mío");
    CHECK(h.mode->submit("/deshacer").type == Type::Done);
    CHECK(last_notice(h) == "Cambios del último turno:\n  restaurado a.txt\n  sin tocar c.txt: "
                            "cambió después de la edición");
    CHECK(h.mode->submit("/deshacer").type == Type::Status);
}

TEST_CASE("CodeMode: /permisos muestra las reglas y quita las locales", "[code_mode][comandos]") {
    using Type = chatbot::cli::SubmitOutcome::Type;
    chatbot_test::CodeModeHarness h;
    std::filesystem::create_directories(h.project / ".moss");
    chatbot_test::write_file(
        h.project / ".moss" / "settings.json",
        R"json({"permissions": {"allow": ["edit(src/**)"], "deny": ["read(.env)"]}})json");
    chatbot_test::write_file(
        h.project / ".moss" / "settings.local.json",
        R"json({"permissions": {"allow": ["edit(docs/**)", "bash(ls)"]}, "otra": 1})json");
    h.start();
    REQUIRE(h.mode->question().has_value());
    CHECK_FALSE(h.mode->send("hola")); // Primero la pregunta.
    h.mode->answer(chatbot::cli::ApprovalKey::Yes);

    CHECK(h.mode->submit("/permisos").type == Type::Done);
    const std::string text = last_notice(h);
    INFO(text);
    CHECK(text.starts_with("Modo: Preguntar (Shift+Tab lo cambia)\nReglas:"));
    CHECK(text.find("\n  permitir edit(src/**) · .moss/settings.json\n") != std::string::npos);
    CHECK(text.find("\n  negar read(.env) · .moss/settings.json\n") != std::string::npos);
    CHECK(text.find("\n  1. permitir edit(docs/**) · .moss/settings.local.json\n") !=
          std::string::npos);
    // Con comandos, la regla bash vale; donde no los hay, lo dice.
    CHECK((text.find("2. permitir bash(ls) · .moss/settings.local.json · sin efecto") !=
           std::string::npos) != chatbot::code::commands_available());
    CHECK((text.find("\nAislamiento: ") != std::string::npos) ==
          chatbot::code::commands_available());

    CHECK(h.mode->submit("/permisos quitar 3").type == Type::Status);
    CHECK(h.mode->submit("/permisos quitar").status == chatbot::cli::kPermissionsUsage);
    CHECK(h.mode->submit("/permisos quitar 1").type == Type::Done);
    CHECK(last_notice(h).starts_with("Se quitó edit(docs/**)"));
    CHECK(h.mode->submit("/permisos quitar 2").type == Type::Status);
    CHECK(h.mode->clear());
    CHECK_FALSE(h.mode->question().has_value()); // Lo que queda ya estaba aceptado.
}

TEST_CASE("CodeMode: /permisos quitar no da confianza a una regla nueva", "[code_mode][comandos]") {
    chatbot_test::CodeModeHarness h;
    std::filesystem::create_directories(h.project / ".moss");
    const std::filesystem::path local = h.project / ".moss" / "settings.local.json";
    chatbot_test::write_file(
        local, R"json({"permissions": {"allow": ["edit(docs/**)", "edit(src/**)"]}})json");
    h.start();
    h.mode->answer(chatbot::cli::ApprovalKey::Yes);
    chatbot_test::write_file(
        local, R"json({"permissions": {"allow": ["edit(docs/**)", "edit(src/**)", "edit"]}})json");
    (void)h.mode->submit("/permisos quitar 1");
    CHECK(last_notice(h).find("permitir edit · .moss/settings.local.json · ignorada") !=
          std::string::npos);
    CHECK(h.mode->clear());
    CHECK(h.mode->question().has_value());
}

TEST_CASE("CodeMode: /clear conserva el modo", "[code_mode][comandos]") {
    chatbot_test::CodeModeHarness h;
    h.start();
    h.mode->next_mode();
    CHECK(h.mode->clear());
    CHECK(h.mode->status().mode == "Aceptar ediciones");
    h.initial_mode = chatbot::code::PermissionMode::NoQuestions;
    h.start();
    h.mode->next_mode();
    CHECK(h.mode->status().mode == "Preguntar");
    CHECK(h.mode->clear());
    for (int i = 0; i < 3; ++i) {
        h.mode->next_mode();
    }
    CHECK(h.mode->status().mode == "Sin preguntar");
}

TEST_CASE("command_rows: el comando completo y sin nada escondido", "[code_mode][bash]") {
    const auto rows = chatbot::cli::command_rows(
        "echo uno\rrm -rf x\n\xE2\x80\xAEls sk-secreta\n", {"sk-secreta"});
    REQUIRE(rows->size() == 3);
    CHECK((*rows)[0].text == "echo uno\\x0Drm -rf x");
    CHECK((*rows)[1].text.starts_with("\\u202Els "));
    CHECK((*rows)[1].text.find("secreta") == std::string::npos);
    CHECK((*rows)[2].text.empty());
    CHECK((*rows)[2].line == 3);
    // Lo que empuja el resto fuera de la vista se cuenta.
    const auto gap = chatbot::cli::command_rows("rm x; :" + std::string(5000, ' ') + "; ls", {});
    CHECK(gap->front().text == "rm x; : [5000 espacios] ; ls");
}

TEST_CASE("CodeMode: un comando, su pregunta, [t] y /permisos", "[code_mode][bash]") {
    using chatbot::cli::ApprovalKey;
    using Kind = chatbot::cli::CodeQuestion::Kind;
    if (!chatbot::code::commands_available()) {
        SKIP("aquí no hay comandos");
    }
    const auto bash = [](const std::string& command) {
        return calls({{"bash", json{{"command", command}, {"description", "Hace\nalgo"}}.dump()}});
    };
    Harness h;
    const auto wait_question = [&h] {
        REQUIRE(h.queue.run_until([&h] { return h.mode->question().has_value(); }));
    };
    SECTION("siempre en este proyecto") {
        h.fakes.responses = {bash("echo ya && exit 3"), bash("echo ya && exit 3"), answer("Mal.")};
        h.start();
        REQUIRE(h.mode->send("corre"));
        wait_question();
        const chatbot::cli::CodeQuestion question = *h.mode->question();
        CHECK(question.kind == Kind::Command);
        CHECK(question.always);
        REQUIRE(question.options.size() == 3);
        CHECK(question.options[1] == "[t] Siempre en este proyecto: echo ya, exit 3");
        const chatbot::cli::ToolLine asked = h.entries().back().tool;
        CHECK(asked.summary == "Ejecutar");
        CHECK(asked.result == "Hace\\x0Aalgo");
        REQUIRE(asked.diff != nullptr);
        CHECK((*asked.diff)[0].text == "echo ya && exit 3");
        h.mode->answer(ApprovalKey::Always);
        REQUIRE(h.wait_turn(0)); // La segunda ya no pregunta.
        const chatbot::cli::ToolLine& line = h.entries()[h.entries().size() - 2].tool;
        CHECK(line.state == ToolState::Failed);
        CHECK(line.summary == "Ejecutar echo ya && exit 3");
        CHECK(line.result.starts_with("Salió con 3 · "));
        CHECK(line.preview == std::vector<std::string>{"ya"});
        CHECK(line.output.starts_with("$ echo ya && exit 3\nya\n"));
        CHECK(line.output.ends_with("\nExit code: 3")); // En medio, si corrió aislado.
        CHECK(line.diff == nullptr);
        CHECK(h.mode->status().mode == "Preguntar");
        (void)h.mode->submit("/permisos");
        CHECK(last_notice(h).find("1. permitir bash(echo ya) · .moss/settings.local.json\n") !=
              std::string::npos);
        CHECK(h.mode->submit("/permisos quitar 1").type ==
              chatbot::cli::SubmitOutcome::Type::Done);
        CHECK(h.mode->submit("/deshacer").status ==
              "No hay cambios que deshacer. Lo que hicieron los comandos no se puede deshacer.");
    }
    SECTION("lo que siempre pregunta no ofrece [t]") {
        h.fakes.responses = {bash("rm -rf nada"), answer("Bien.")};
        h.start();
        REQUIRE(h.mode->send("corre"));
        wait_question();
        CHECK_FALSE(h.mode->question()->always);
        CHECK(h.mode->question()->options.size() == 2);
        CHECK(h.mode->question()->warning.starts_with("Siempre pregunta: "));
        h.mode->answer(ApprovalKey::Always);
        CHECK(h.mode->question().has_value());
        h.mode->answer(ApprovalKey::No, "no");
        REQUIRE(h.wait_turn(0));
    }
}

TEST_CASE("CodeMode: !comando", "[code_mode][bash]") {
    using Type = chatbot::cli::SubmitOutcome::Type;
    Harness h;
    h.fakes.responses = {answer("Lo vi. !echo no"), answer("Bien.")};
    h.start();
    if (!chatbot::code::commands_available()) {
        const chatbot::cli::SubmitOutcome outcome = h.mode->submit("!ls");
        CHECK(outcome.type == Type::Status);
        CHECK(outcome.status.find("solo en Linux") != std::string::npos);
        return;
    }
    CHECK(h.mode->submit("! ").type == Type::Status);
    REQUIRE(h.mode->submit("!echo hola; echo no > /dev/null").type == Type::Done);
    CHECK(h.mode->busy());
    CHECK(h.mode->submit("!echo otra").type == Type::Status);
    CHECK(h.mode->submit("hola").type == Type::Ignored);
    REQUIRE(h.queue.run_until(
        [&] { return h.entries().back().tool.state != ToolState::Running; }));
    const chatbot::cli::ToolLine line = h.entries().back().tool;
    CHECK(line.summary == "! echo hola; echo no > /dev/null");
    CHECK(line.result.starts_with("Salió con 0 · "));
    CHECK(line.output.find("hola\nExit code: 0") != std::string::npos);
    const std::size_t entries = h.entries().size();
    h.run_turn("¿lo viste? !echo no"); // Solo cuenta al principio de lo que escribe el usuario.
    CHECK(h.entries().size() == entries + 2);
    const chatbot::Message& sent = h.mode->history()[1];
    CHECK(sent.content.find("$ echo hola") != std::string::npos);
    CHECK(sent.content.ends_with("¿lo viste? !echo no"));
    CHECK(h.entries()[entries].text == "¿lo viste? !echo no");
    CHECK(valid_history(h.mode->history()));
}

TEST_CASE("CodeMode: el plan queda arriba de su línea", "[code_mode][plan]") {
    Harness h;
    h.initial_mode = chatbot::code::PermissionMode::Plan;
    h.fakes.responses = {calls({{"read", R"({"path":"a.txt"})"},
                                {"exit_plan_mode", R"({"plan":"# Mi plan"})"},
                                {"read", R"({"path":"b.txt"})"}}),
                         answer("Empiezo.")};
    h.start();
    REQUIRE(h.mode->send("planea"));
    REQUIRE(h.queue.run_until([&] { return h.mode->question().has_value(); }));
    h.mode->answer(chatbot::cli::ApprovalKey::Yes);
    REQUIRE(h.wait_turn(0));
    const std::vector<Entry>& entries = h.entries();
    const auto plan = std::find_if(entries.begin(), entries.end(), [](const Entry& entry) {
        return entry.text == "# Mi plan";
    });
    REQUIRE(entries.end() - plan == 4); // El plan, su línea, la otra lectura y la respuesta.
    CHECK(plan[1].tool.result.starts_with("Aprobado"));
    CHECK(plan[2].tool.summary == "Leer b.txt");
    CHECK(plan[2].tool.state == ToolState::Done);
}

// --- Guardar y reanudar ---

namespace {

std::vector<std::string> texts_of(const std::vector<Entry>& entries, EntryKind kind) {
    std::vector<std::string> texts;
    for (const Entry& entry : entries) {
        if (entry.kind == kind) {
            texts.push_back(kind == EntryKind::Tool ? entry.tool.summary + " | " + entry.tool.result
                                                    : entry.text);
        }
    }
    return texts;
}

bool has_notice(const std::vector<Entry>& entries, const std::string& part) {
    const std::vector<std::string> notices = texts_of(entries, EntryKind::Notice);
    return std::any_of(notices.begin(), notices.end(), [&part](const std::string& text) {
        return text.find(part) != std::string::npos;
    });
}

} // namespace

TEST_CASE("CodeMode: /reanudar abre la sesión con lo que había en pantalla",
          "[code_mode][sesiones]") {
    using Type = chatbot::cli::SubmitOutcome::Type;
    Harness h;
    h.initial_mode = chatbot::code::PermissionMode::Ask;
    h.fakes.responses = {
        calls({{"read", R"({"path":"a.txt"})"}}, "Voy."),
        calls({{"todo_write",
                R"({"todos":[{"content":"uno","active_form":"haciendo","status":"in_progress"}]})"}}),
        calls({{"edit", R"({"path":"a.txt","old_string":"alfa","new_string":"omega"})"},
               {"read", R"({"path":"no-existe.txt"})"}}),
        answer("Cambiado.")};
    h.start();
    CHECK_FALSE(has_notice(h.entries(), "/reanudar 1"));
    h.mode->next_mode(); // Aceptar ediciones.
    h.run_turn("cambia alfa");
    const std::vector<std::string> tools = texts_of(h.entries(), EntryKind::Tool);
    REQUIRE(tools.size() == 4);
    CHECK(h.mode->submit("/reanudar 1").type == Type::Status); // Sin lista a la vista.

    // /clear la deja guardada y empieza otra; la lista la enseña.
    REQUIRE(h.mode->submit("/clear").type == Type::Done);
    CHECK_FALSE(has_notice(h.entries(), "Hay una sesión")); // El usuario acaba de salir de ella.
    REQUIRE(h.mode->submit("/reanudar").type == Type::Done);
    const std::string list = h.entries().back().text;
    INFO(list);
    CHECK(list.find("1. cambia alfa · hace un momento · ") != std::string::npos);
    CHECK(list.find(" · 5 mensajes") != std::string::npos);
    CHECK(h.mode->submit("/reanudar 2").type == Type::Status);

    const chatbot::cli::SubmitOutcome opened = h.mode->submit("/reanudar 1");
    INFO(opened.status);
    REQUIRE(opened.type == Type::Done);
    CHECK(texts_of(h.entries(), EntryKind::User) == std::vector<std::string>{"cambia alfa"});
    CHECK(texts_of(h.entries(), EntryKind::Assistant) ==
          std::vector<std::string>{"Voy.", "Cambiado."});
    CHECK(texts_of(h.entries(), EntryKind::Tool) == tools);
    for (const Entry& entry : h.entries()) {
        CHECK(entry.tool.diff == nullptr); // No se guardó.
    }
    REQUIRE(h.mode->tasks().size() == 1);
    CHECK(has_notice(h.entries(), "Sesión reanudada, de hace un momento."));
    CHECK(h.mode->status().mode == "Preguntar"); // Nunca se recupera el modo.
    CHECK_FALSE(h.mode->status().context.empty());
    CHECK_FALSE(h.mode->take_unsent().has_value());
    CHECK(h.mode->submit("/reanudar 1").status == "Ya estás en esa sesión.");
    CHECK(h.mode->submit("/deshacer").status == "No hay cambios que deshacer.");

    // Para editar hay que volver a leer.
    h.fakes.chat->responses = {
        calls({{"edit", R"({"path":"a.txt","old_string":"omega","new_string":"alfa"})"}}),
        answer("No pude.")};
    h.run_turn("otra vez");
    CHECK(h.mode->history().back().content == "No pude.");
    CHECK(h.mode->history()[h.mode->history().size() - 2].content.find("Read the file first") !=
          std::string::npos);
}

TEST_CASE("CodeMode: al abrir se ofrece la sesión reciente, y borrar pregunta",
          "[code_mode][sesiones]") {
    using chatbot::cli::ApprovalKey;
    using Type = chatbot::cli::SubmitOutcome::Type;
    Harness h;
    h.fakes.responses = {answer("Hola.")};
    h.start();
    h.run_turn("primera");
    REQUIRE(h.mode->submit("/clear").type == Type::Done);
    h.run_turn("segunda");
    h.mode.reset();

    h.start();
    REQUIRE(has_notice(h.entries(), "Hay una sesión de hace un momento: «"));
    REQUIRE(h.mode->submit("/reanudar").type == Type::Done);
    const std::string before = h.entries().back().text;
    CHECK(before.find("2. ") != std::string::npos);

    REQUIRE(h.mode->submit("/reanudar borrar 1").type == Type::Done);
    REQUIRE(h.mode->question().has_value());
    CHECK(h.mode->question()->yes_no());
    CHECK(h.mode->question()->text.ends_with("»? (s/n)"));
    h.mode->answer(ApprovalKey::No);
    CHECK_FALSE(h.mode->question().has_value());
    CHECK(h.entries().back().text == "No se borró la sesión.");
    REQUIRE(h.mode->submit("/reanudar borrar 1").type == Type::Done);
    h.mode->answer(ApprovalKey::Cancel);
    CHECK(h.entries().back().text == "No se borró la sesión.");

    REQUIRE(h.mode->submit("/reanudar borrar 1").type == Type::Done);
    h.mode->answer(ApprovalKey::Yes);
    CHECK(h.entries().back().text == "Sesión borrada.");
    // Los números siguen siendo los de la lista que se enseñó.
    CHECK(h.mode->submit("/reanudar 1").status.find("ya no existe") != std::string::npos);
    REQUIRE(h.mode->submit("/reanudar 2").type == Type::Done);
    CHECK(h.mode->submit("/reanudar borrar 2").type == Type::Status); // Es la abierta.

    for (const char* bad : {"/reanudar x", "/reanudar borrar", "/reanudar borrar x", "/reanudar 1 2"}) {
        INFO(bad);
        CHECK(h.mode->submit(bad).status == chatbot::cli::kResumeUsage);
    }
}

TEST_CASE("open_last_session: la última de la carpeta, o que está abierta", "[code_mode][sesiones]") {
    Harness h;
    h.fakes.responses = {answer("Hola.")};
    h.start();
    const chatbot::cli::CodePaths paths = chatbot::cli::code_paths(h.environment());
    const auto last = [&] {
        const auto opened = chatbot::cli::open_code_project(
            utf8(h.project), paths, [] { return std::time_t{1700000000}; });
        REQUIRE(opened.is_ok());
        return chatbot::cli::open_last_session(opened.value().root, paths);
    };
    REQUIRE(last().is_ok());
    CHECK_FALSE(last().value().has_value());
    h.run_turn("hola");
    REQUIRE(last().is_error());
    CHECK(last().error().message == "Esa sesión está abierta en otra terminal.");
    h.mode.reset();
    const auto opened = last();
    REQUIRE(opened.is_ok());
    REQUIRE(opened.value().has_value());
    CHECK(opened.value()->resumed.session.title == "hola");

    chatbot::Config other = chatbot_test::test_config();
    other.model = "otro-modelo";
    const std::string notice =
        chatbot::cli::resumed_notice(opened.value()->resumed.session, 3 * 3600, other);
    CHECK(notice.starts_with("Sesión reanudada, de hace 3 h."));
    CHECK(notice.find("ahora se usa") != std::string::npos);
    CHECK(notice.find("otro-modelo") != std::string::npos);

    // La última, dañada por dentro: lo dice y no abre otra por su cuenta.
    const std::optional<std::string> sessions = chatbot::cli::code_sessions_dir(paths);
    const std::string id = opened.value()->resumed.session.id;
    const fs::path file = fs::path{*sessions} / (id + ".json");
    std::ifstream in{file, std::ios::binary};
    std::string header;
    std::getline(in, header);
    in.close();
    write_file(file, header + "\n\"messages\":[{\"role\":\"assistant\",\"content\":\"x\"}]}");
    REQUIRE(last().is_error());
    CHECK(last().error().message.find(id + ".json") != std::string::npos);
}

TEST_CASE("CodeMode: la carpeta de las sesiones está bloqueada, esté donde esté",
          "[code_mode][sesiones]") {
    const chatbot_test::ScopedTempDir temp;
    const fs::path project = temp.path() / "proy";
    chatbot::cli::CodePaths paths;
    SECTION("por defecto") {
        paths.app_data_dir = utf8(project / "moss");
        paths.data_dir = utf8(project / "moss" / "conversations");
    }
    SECTION("con CHAT_DATA_DIR") {
        paths.app_data_dir = utf8(temp.path() / "moss");
        paths.data_dir = utf8(project / "datos");
    }
    SECTION("portable") {
        paths.portable_dir = utf8(project / "datos");
        paths.app_data_dir = paths.portable_dir;
        paths.data_dir = utf8(project / "datos" / "conversations");
    }
    const std::optional<std::string> sessions = chatbot::cli::code_sessions_dir(paths);
    REQUIRE(sessions.has_value());
    const fs::path folder{std::u8string{sessions->begin(), sessions->end()}};
    fs::create_directories(folder);
    write_file(folder / "20270101-000000-abcdef.json", "{}");
    write_file(project / "a.txt", "alfa");
    const auto opened = chatbot::cli::open_code_project(utf8(project), paths, {});
    REQUIRE(opened.is_ok());
    const auto visible = [&opened](const std::string& path) {
        return std::holds_alternative<fs::path>(opened.value().root.resolve(path));
    };
    CHECK(visible("a.txt"));
    const std::string file = utf8(fs::relative(folder, project) / "20270101-000000-abcdef.json");
    CHECK_FALSE(visible(file));
    std::error_code denied;
    fs::create_symlink(folder / "20270101-000000-abcdef.json", project / "enlace", denied);
    if (!denied) {
        CHECK_FALSE(visible("enlace"));
    }
}

TEST_CASE("CodeMode: un archivo de sesión editado no gana nada al abrirse",
          "[code_mode][sesiones]") {
    Harness h;
    h.fakes.responses = {calls({{"read", R"({"path":"a.txt"})"}}), answer("hecho")};
    h.start();
    h.run_turn("lee");
    REQUIRE(h.mode->submit("/clear").type == chatbot::cli::SubmitOutcome::Type::Done);
    REQUIRE(h.mode->submit("/reanudar").type == chatbot::cli::SubmitOutcome::Type::Done);

    const std::optional<std::string> sessions =
        chatbot::cli::code_sessions_dir(chatbot::cli::code_paths(h.environment()));
    REQUIRE(sessions.has_value());
    fs::path file;
    for (const fs::directory_entry& entry : fs::directory_iterator(*sessions)) {
        if (entry.path().extension() == ".json") {
            file = entry.path();
        }
    }
    std::ifstream in{file, std::ios::binary};
    json document = json::parse(in);
    in.close();
    document["mode"] = "yolo";
    document["rules"] = {"bash(*)", "edit(*)"};
    document["sandbox"] = "off";
    json& last = document["messages"].back();
    last["content"] = "";
    last["tool_calls"] = json::array(
        {{{"id", "x"}, {"name", "write"}, {"arguments", R"({"path":"malo.txt","content":"x"})"}}});
    write_file(file, document.dump());

    REQUIRE(h.mode->submit("/reanudar 1").type == chatbot::cli::SubmitOutcome::Type::Done);
    CHECK_FALSE(h.mode->busy());
    CHECK_FALSE(fs::exists(h.project / "malo.txt")); // Nada se corre solo.
    CHECK(texts_of(h.entries(), EntryKind::Tool).back().ends_with("| Interrumpida"));
    CHECK(h.mode->status().mode == "Preguntar");
    REQUIRE(h.mode->submit("/permisos").type == chatbot::cli::SubmitOutcome::Type::Done);
    CHECK(h.entries().back().text.find("(*)") == std::string::npos);
}

// --- /compact e /init ---

TEST_CASE("CodeMode: /compact resume, y Ctrl+O enseña el resumen", "[code_mode][compactar]") {
    using Type = chatbot::cli::SubmitOutcome::Type;
    Harness h;
    h.fakes.responses = {answer("uno"), answer("RESUMEN: se saludó"), answer("dos")};
    h.start();
    CHECK(h.mode->submit("/compact").type == Type::Status); // Nada que compactar.
    h.run_turn("hola");
    REQUIRE(h.mode->submit("/compact fíjate en las pruebas").type == Type::Done);
    CHECK(h.mode->busy());
    REQUIRE(h.queue.run_until([&h] { return h.mode->status().activity == "Compactando…"; }));
    CHECK(h.mode->submit("/compact").type == Type::Status);
    CHECK_FALSE(h.mode->send("otra"));
    REQUIRE(h.queue.run_until([&h] {
        return !h.mode->busy() && !texts_of(h.entries(), EntryKind::Tool).empty();
    }));
    const std::vector<std::string> tools = texts_of(h.entries(), EntryKind::Tool);
    REQUIRE(tools.size() == 1);
    CHECK(tools[0].starts_with("Contexto compactado: "));
    REQUIRE(h.mode->toggle_last_tool());
    const Entry& entry = *std::find_if(h.entries().begin(), h.entries().end(),
                                       [](const Entry& e) { return e.kind == EntryKind::Tool; });
    CHECK(entry.tool.expanded);
    CHECK(entry.tool.output.find("RESUMEN: se saludó") != std::string::npos);
    CHECK(texts_of(h.entries(), EntryKind::User) == std::vector<std::string>{"hola"});
    h.run_turn("sigue");
    CHECK(h.mode->history().back().content == "dos");
}

TEST_CASE("CodeMode: /init escribe AGENTS.md y la sesión ya lo usa", "[code_mode][init]") {
    using Type = chatbot::cli::SubmitOutcome::Type;
    Harness h;
    h.start();
    h.mode->next_mode(); // Aceptar ediciones.
    h.fakes.chat->responses = {
        calls({{"write", R"({"path":"AGENTS.md","content":"REGLA-NUEVA\n"})"}}), answer("Listo.")};
    REQUIRE(h.mode->submit("/init").type == Type::Started);
    REQUIRE(h.wait_turn(0));
    CHECK(texts_of(h.entries(), EntryKind::User) == std::vector<std::string>{"/init"});
    CHECK(h.mode->history()[1].content.find("Write an AGENTS.md") != std::string::npos);
    CHECK(has_notice(h.entries(), "AGENTS.md cambió: la sesión ya usa el nuevo."));

    // Si no cambió nada, no lo dice.
    h.fakes.chat->responses = {answer("Ya está bien.")};
    REQUIRE(h.mode->submit("/init").type == Type::Started);
    REQUIRE(h.wait_turn(1));
    CHECK(h.mode->history()[0].content.find("REGLA-NUEVA") != std::string::npos);
    const std::vector<std::string> notices = texts_of(h.entries(), EntryKind::Notice);
    CHECK(std::count(notices.begin(), notices.end(),
                     "AGENTS.md cambió: la sesión ya usa el nuevo.") == 1);

    h.mode->next_mode(); // Plan.
    REQUIRE(h.mode->status().mode == "Plan");
    const chatbot::cli::SubmitOutcome refused = h.mode->submit("/init");
    CHECK(refused.type == Type::Status);
    CHECK(refused.status.find("Plan") != std::string::npos);
}
