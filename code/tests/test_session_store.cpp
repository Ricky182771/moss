// El archivo de una sesión: ida y vuelta, lo que estaba a medias, basura, candado y lista.

#include "chatbot/code/session_store.h"

#include "chatbot/tool_history.h"
#include "performance.hpp"
#include "temp_dir.hpp"

#include <nlohmann/json.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {

using chatbot::FileLock;
using chatbot::Message;
using chatbot::Role;
using chatbot::ToolCall;
using chatbot::code::Compaction;
using chatbot::code::MessageNote;
using chatbot::code::parse_session;
using chatbot::code::ResumedSession;
using chatbot::code::serialize_session;
using chatbot::code::SessionSaver;
using chatbot::code::SessionStore;
using chatbot::code::SessionSummary;
using chatbot::code::StoredSession;
using json = nlohmann::json;
namespace fs = std::filesystem;

const std::string kId = "20270101-120000-abcdef";

Message calls(const std::string& text, const std::vector<std::string>& ids) {
    Message message{Role::Assistant, text};
    for (const std::string& id : ids) {
        message.tool_calls.push_back(ToolCall{id, "read", R"({"path":"a"})"});
    }
    return message;
}

Message result(const std::string& id, const std::string& text) {
    Message message{Role::Tool, text};
    message.tool_call_id = id;
    return message;
}

/// hola → dos llamadas con su resultado → listo.
StoredSession sample(const std::string& id = kId, std::int64_t updated = 100) {
    StoredSession session;
    session.id = id;
    session.folder = "/proy";
    session.title = "hola";
    session.provider = "nvidia";
    session.model = "m";
    session.created_at = 50;
    session.updated_at = updated;
    session.record.add(Message{Role::User, "nota\n\nhola"}, {"hola", false});
    session.record.add(calls("voy", {"a", "b"}));
    session.record.add(result("a", "uno\ndos"), {"2 líneas", false});
    session.record.add(result("b", "falló"), {"No existe", true});
    session.record.add(Message{Role::Assistant, "listo ñ"});
    return session;
}

std::string slurp(const fs::path& path) {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, {}};
}

void write(const fs::path& path, const std::string& text) {
    std::ofstream{path, std::ios::binary} << text;
}

ResumedSession loaded(const std::string& text) {
    const auto parsed = parse_session(text);
    if (parsed.is_error()) {
        UNSCOPED_INFO(parsed.error().message);
    }
    REQUIRE(parsed.is_ok());
    return parsed.value();
}

/// Las pruebas esperan al disco sin el tope de 2 s: aquí importa qué queda, no cuándo.
constexpr std::chrono::seconds kPatience{60};

} // namespace

TEST_CASE("sesión: ida y vuelta de todo lo que se guarda", "[sesiones]") {
    StoredSession session = sample();
    session.todos = {{"probar", chatbot::code::TodoStatus::InProgress, "probando"}};
    session.compactions = {{4, {"resumen viejo", 1}, 82, 14}, {6, {"resumen", 5}, 81, 20}};
    session.pruned = {3};
    session.pruned_total = 7;
    session.note = "[nota]\n\n";
    const std::string text = serialize_session(session, {});
    REQUIRE(json::parse(text, nullptr, false).is_object());
    const ResumedSession back = loaded(text);
    CHECK(back.unsent.empty());
    CHECK(back.interrupted == 0);
    const StoredSession& read = back.session;
    CHECK(read.id == kId);
    CHECK(read.folder == "/proy");
    CHECK(read.title == "hola");
    CHECK(read.provider == "nvidia");
    CHECK(read.model == "m");
    CHECK(read.created_at == 50);
    CHECK(read.updated_at == 100);
    REQUIRE(read.record.messages.size() == 6);
    CHECK(read.record.messages[1].content == "nota\n\nhola");
    CHECK(read.record.notes[1].shown == "hola");
    CHECK(read.record.messages[2].tool_calls[1].id == "b");
    CHECK(read.record.notes[3].shown == "2 líneas");
    CHECK_FALSE(read.record.notes[3].error);
    CHECK(read.record.notes[4].error);
    CHECK(read.record.messages[5].content == "listo ñ");
    REQUIRE(read.todos.size() == 1);
    CHECK(read.todos[0].active_form == "probando");
    CHECK(read.todos[0].status == chatbot::code::TodoStatus::InProgress);
    REQUIRE(read.compactions.size() == 2);
    CHECK(read.compactions[1].summary.text == "resumen");
    CHECK(read.compactions[1].summary.from == 5);
    CHECK(read.compactions[1].before == 81);
    CHECK(read.pruned == std::set<std::size_t>{3});
    CHECK(read.pruned_total == 7);
    CHECK(read.note == "[nota]\n\n");
    CHECK(serialize_session(read, {}) == text);
}

TEST_CASE("sesión: nada de una key, en ningún campo", "[sesiones]") {
    const std::string key = "sk-" + std::string(30, 'z');
    StoredSession session = sample();
    session.title = key;
    session.record.messages[1].content = key;
    session.record.notes[1].shown = key;
    session.record.messages[2].tool_calls[0].arguments = json{{"path", key}}.dump();
    session.record.messages[2].reasoning = key;
    session.record.messages[3].content = std::string(1500, 'x') + key + std::string(9000, 'x');
    session.record.notes[3].shown = key;
    session.todos = {{key, chatbot::code::TodoStatus::Pending, key}};
    session.compactions = {{6, {"resumen " + key, 1}, 82, 14}};
    session.note = key;
    for (const std::size_t limit : {chatbot::code::kMaxSessionBytes, std::size_t{100}}) {
        const std::string text = serialize_session(session, {key});
        CHECK(text.find(key) == std::string::npos);
        CHECK(text.find(key.substr(0, 12)) == std::string::npos);
        (void)loaded(serialize_session(session, {key}, limit));
    }
}

TEST_CASE("sesión: lo que estaba a medias cuando se fue la luz", "[sesiones]") {
    StoredSession session = sample();
    session.record.drop_last();
    SECTION("sin el resultado de la segunda llamada") {
        session.record.drop_last();
        const ResumedSession back = loaded(serialize_session(session, {}));
        CHECK(back.interrupted == 1);
        REQUIRE(back.session.record.messages.size() == 5);
        CHECK(back.session.record.messages[3].content == "uno\ndos");
        CHECK(back.session.record.messages[4].tool_call_id == "b");
        CHECK(back.session.record.messages[4].content ==
              "Moss was closed before this finished. It may have run partly or completely: check "
              "the current state before repeating it.");
        CHECK(back.session.record.notes[4].shown == "Interrumpida");
        CHECK(back.session.record.notes[4].error);
    }
    SECTION("sin ninguno") {
        session.record.drop_last();
        session.record.drop_last();
        CHECK(loaded(serialize_session(session, {})).interrupted == 2);
    }
    SECTION("con todos: nada que reparar") {
        CHECK(loaded(serialize_session(session, {})).interrupted == 0);
    }
    SECTION("un mensaje sin respuesta regresa, sin lo que Moss le agregó") {
        session.record.add(Message{Role::Assistant, "listo"});
        session.record.add(Message{Role::User, "[nota]\n\nsigue"}, {"sigue", false});
        session.note = "[nota]\n\n";
        const ResumedSession back = loaded(serialize_session(session, {}));
        CHECK(back.unsent == "sigue");
        CHECK(back.session.record.messages.back().role == Role::Assistant);
        CHECK(back.session.note == "[nota]\n\n");
    }
}

TEST_CASE("sesión: cortar el registro en cualquier mensaje da un historial válido", "[sesiones]") {
    std::mt19937 random(20270102); // Semilla fija.
    for (int round = 0; round < 300; ++round) {
        StoredSession session = sample();
        int id = 0;
        for (int turn = 0; turn < 4; ++turn) {
            session.record.add(Message{Role::User, "u"}, {"u", false});
            for (auto step = random() % 3; step > 0; --step) {
                std::vector<std::string> ids;
                for (auto call = 1 + random() % 3; call > 0; --call) {
                    ids.push_back("c" + std::to_string(++id));
                }
                session.record.add(calls("", ids));
                for (const std::string& one : ids) {
                    session.record.add(result(one, "r"));
                }
            }
            session.record.add(Message{Role::Assistant, "a"});
        }
        const std::size_t keep = 3 + random() % (session.record.messages.size() - 3);
        while (session.record.messages.size() > keep) {
            session.record.drop_last();
        }
        const ResumedSession back = loaded(serialize_session(session, {}));
        const std::vector<Message>& messages = back.session.record.messages;
        CHECK_FALSE(chatbot::validate_tool_history(messages).has_value());
        CHECK(messages.back().role != Role::User);
        CHECK(back.unsent == (session.record.messages.back().role == Role::User ? "u" : ""));
    }
}

TEST_CASE("sesión: basura, tipos cambiados y registros que no valen", "[sesiones]") {
    const json good = json::parse(serialize_session(sample(), {}));
    const auto problem = [](const json& document) {
        const auto parsed = parse_session(document.dump());
        return parsed.is_error() ? parsed.error().message : std::string{};
    };
    const auto with = [&good](const char* path, const json& value) {
        json document = good;
        document[json::json_pointer{path}] = value;
        return document;
    };
    REQUIRE(problem(good).empty());
    for (const char* text : {"", "basura", "[]", "null", "3", "{", "{}", "\xFF\xFE", "\"a\""}) {
        INFO(text);
        CHECK(parse_session(text).is_error());
    }
    CHECK(parse_session(std::string(200000, '[')).is_error());
    CHECK(problem(with("/version", 2)) == "es de una versión más nueva de Moss");
    CHECK_FALSE(problem(with("/version", "1")).empty());
    // Cada campo con cada tipo: nunca lanza, y lo que se acepta es un historial válido.
    const std::vector<json> values{nullptr, true, -1, 1.5, 18446744073709551615U, "x", "",
                                   json::array(), json::array({1}), json::array({json::object()}),
                                   json::object(), std::string(100000, 'a')};
    const json flat = good.flatten();
    for (const auto& [path, unused] : flat.items()) {
        for (const json& value : values) {
            const auto parsed = parse_session(with(path.c_str(), value).dump());
            if (parsed.is_ok()) {
                CHECK_FALSE(chatbot::validate_tool_history(parsed.value().session.record.messages)
                                .has_value());
            }
        }
    }
    CHECK_FALSE(problem(with("/messages/0/role", "assistant")).empty());
    CHECK_FALSE(problem(with("/messages/0/role", "system")).empty());
    CHECK_FALSE(problem(with("/messages/1/role", "user")).empty());
    CHECK_FALSE(problem(with("/messages/2/tool_call_id", "z")).empty());
    CHECK_FALSE(problem(with("/messages/1/tool_calls/0/id", "b")).empty());
    CHECK_FALSE(problem(with("/messages/4/content", "")).empty());
    CHECK_FALSE(problem(with("/messages", json::array())).empty());
    // Un resumen que no corresponde.
    for (const json& compaction :
         {json{{"at", 6}, {"from", 0}, {"text", "r"}}, json{{"at", 6}, {"from", 3}, {"text", "r"}},
          json{{"at", 99}, {"from", 1}, {"text", "r"}}, json{{"at", 6}, {"from", 1}, {"text", ""}},
          json{{"at", 2}, {"from", 5}, {"text", "r"}}}) {
        INFO(compaction.dump());
        CHECK_FALSE(problem(with("/compactions/0", compaction)).empty());
    }
    // Lo podado que no es un resultado se ignora.
    CHECK(loaded(with("/pruned", json{1, 3, 99, "x", -4}).dump()).session.pruned ==
          std::set<std::size_t>{3});
    // Argumentos que no son un objeto: {}.
    CHECK(loaded(with("/messages/1/tool_calls/0/arguments", "[1]").dump())
              .session.record.messages[2]
              .tool_calls[0]
              .arguments == "{}");
}

TEST_CASE("sesión: al pasar el tope se recortan las salidas más viejas, nunca los mensajes",
          "[sesiones]") {
    StoredSession session;
    session.id = kId;
    session.folder = "/proy";
    const std::string mine(50000, 'u');
    const std::string answer(50000, 'a');
    session.record.add(Message{Role::User, mine}, {"u", false});
    for (int i = 0; i < 10; ++i) {
        const std::string id = "c" + std::to_string(i);
        session.record.add(calls("", {id}));
        session.record.add(result(id, std::string(20000, 'r')));
    }
    session.record.add(Message{Role::Assistant, answer});
    const std::string text = serialize_session(session, {}, 220000);
    CHECK(text.size() < 221000);
    const std::vector<Message> messages = loaded(text).session.record.messages;
    CHECK(messages[1].content == mine);
    CHECK(messages.back().content == answer);
    CHECK(messages[3].content.ends_with("[The rest of this output was not kept when the session "
                                        "was saved.]"));
    CHECK(messages[21].content.size() == 20000); // La más reciente, completa.
    // Ni con todo recortado cabe: se guarda igual, con los mensajes completos.
    const std::vector<Message> tight = loaded(serialize_session(session, {}, 10)).session.record.messages;
    CHECK(tight[1].content == mine);
    CHECK(tight.back().content == answer);
}

TEST_CASE("FileLock: uno a la vez, y se suelta al destruirlo", "[sesiones][candado]") {
    const chatbot_test::ScopedTempDir temp;
    const std::string path = (temp.path() / "x.lock").string();
    std::string error;
    std::unique_ptr<FileLock> first = FileLock::try_lock(path, error);
    REQUIRE(first != nullptr);
    CHECK(FileLock::try_lock(path, error) == nullptr);
    CHECK(error.empty()); // Ocupado no es un problema.
    first.reset();
    CHECK(FileLock::try_lock(path, error) != nullptr);
    CHECK(FileLock::try_lock((temp.path() / "no" / "x.lock").string(), error) == nullptr);
    CHECK_FALSE(error.empty());
}

TEST_CASE("SessionStore: lista, abre y borra", "[sesiones]") {
    const chatbot_test::ScopedTempDir temp;
    const fs::path dir = temp.path() / "sessions";
    const SessionStore store{dir.string()};
    CHECK(store.list("/proy").empty()); // Sin carpeta.
    CHECK_FALSE(fs::exists(dir));
    fs::create_directories(dir);
    const auto put = [&dir](const StoredSession& session) {
        write(dir / (session.id + ".json"), serialize_session(session, {}));
    };
    put(sample("20270101-000000-000001", 100));
    put(sample("20270101-000000-000002", 300));
    put(sample("20270101-000000-000003", 200));
    StoredSession other = sample("20270101-000000-000004", 400);
    other.folder = "/otra";
    put(other);
    write(dir / "20270101-000000-000005.json", "basura");
    write(dir / "20270101-000000-000002.json.tmp", "a medias");
    write(dir / "nota.txt", "x");

    const std::vector<SessionSummary> found = store.list("/proy");
    REQUIRE(found.size() == 4);
    CHECK(found[0].id == "20270101-000000-000002");
    CHECK(found[1].id == "20270101-000000-000003");
    CHECK(found[2].id == "20270101-000000-000001");
    CHECK(found[0].messages == 3);
    CHECK(found[3].title == "20270101-000000-000005.json");
    CHECK_FALSE(found[3].problem.empty());
    CHECK(store.list("/proy", 2).size() == 2);

    SECTION("una de una versión más nueva va en su lugar, y solo en su carpeta") {
        write(dir / "20270101-000000-000006.json",
              R"({"version":2,"folder":"/proy","updated_at":500})");
        write(dir / "20270101-000000-000007.json",
              R"({"version":2,"folder":"/otra","updated_at":600})");
        // Sin carpeta no se sabe si es de aquí; una copia no le gana a la original.
        write(dir / "20270101-000000-000008.json", R"({"version":2,"updated_at":900})");
        write(dir / "20270101-000000-000002 (copia).json",
              slurp(dir / "20270101-000000-000002.json"));
        CHECK(store.list("/proy")[1].id == "20270101-000000-000002");
        const std::vector<SessionSummary> newest = store.list("/proy", 1);
        REQUIRE(newest.size() == 1);
        CHECK(newest[0].id == "20270101-000000-000006");
        CHECK(newest[0].problem == "es de una versión más nueva de Moss");
        CHECK(newest[0].updated_at == 500);
    }

    SECTION("abrir quita el .tmp; no se abre dos veces") {
        const auto opened = store.open("20270101-000000-000002", "/proy");
        REQUIRE(opened.is_ok());
        CHECK_FALSE(fs::exists(dir / "20270101-000000-000002.json.tmp"));
        CHECK(store.open("20270101-000000-000002", "/proy").is_error());
        CHECK(store.open("20270101-000000-000003", "/proy").is_ok());
    }
    SECTION("de otra carpeta, con ../ o rota: no") {
        CHECK(store.open("20270101-000000-000004", "/proy").is_error());
        CHECK(store.open("../sessions/20270101-000000-000002", "/proy").is_error());
        CHECK(store.open("20270101-000000-00000f", "/proy").is_error());
        const auto broken = store.open("20270101-000000-000005", "/proy");
        REQUIRE(broken.is_error());
        CHECK(broken.error().message.find("000005.json") != std::string::npos);
        CHECK(store.remove("20270101-000000-000005", "/proy").has_value());
        CHECK(slurp(dir / "20270101-000000-000005.json") == "basura"); // Ni se cambia ni se borra.
    }
    SECTION("copiada con otro nombre, o con un id que sale de la carpeta") {
        write(dir / "20270101-000000-0000aa.json", slurp(dir / "20270101-000000-000002.json"));
        StoredSession outside = sample("../../x", 900);
        write(dir / "20270101-000000-0000bb.json", serialize_session(outside, {}));
        std::size_t unreadable = 0;
        for (const SessionSummary& session : store.list("/proy")) {
            unreadable += session.problem.empty() ? 0 : 1;
        }
        CHECK(unreadable == 3);
        CHECK(store.open("20270101-000000-0000aa", "/proy").is_error());
        CHECK(store.open("20270101-000000-0000bb", "/proy").is_error());
    }
    SECTION("rota por dentro, con la primera línea buena") {
        std::string text = slurp(dir / "20270101-000000-000002.json");
        write(dir / "20270101-000000-000002.json", text.substr(0, text.size() / 2));
        const std::vector<SessionSummary> again = store.list("/proy");
        REQUIRE(again.size() == 4);
        CHECK(again[0].id == "20270101-000000-000002"); // En su lugar: es la última.
        CHECK(again[0].problem == "no es JSON válido");
        CHECK(again[1].id == "20270101-000000-000003");
    }
    SECTION("borrar") {
        CHECK_FALSE(store.remove("20270101-000000-000003", "/proy").has_value());
        CHECK_FALSE(fs::exists(dir / "20270101-000000-000003.json"));
        CHECK(store.list("/proy").size() == 3);
    }
#ifndef _WIN32
    SECTION("un enlace no se abre") {
        fs::create_symlink(dir / "20270101-000000-000002.json", dir / "20270101-000000-0000cc.json");
        CHECK(store.open("20270101-000000-0000cc", "/proy").is_error());
    }
#endif
}

TEST_CASE("SessionSaver: guarda lo último, con sus permisos, y avisa si no puede", "[sesiones]") {
    const chatbot_test::ScopedTempDir temp;
    const fs::path dir = temp.path() / "code" / "sessions";
    std::vector<std::string> reports; // Solo el hilo que guarda, antes de cada flush.
    {
        SessionSaver saver{dir.string(), nullptr, [&reports](std::optional<std::string> problem) {
                               reports.push_back(problem.value_or("bien"));
                           }};
        CHECK(saver.flush()); // Nada que guardar.
        CHECK_FALSE(fs::exists(dir));
        for (std::int64_t i = 1; i <= 50; ++i) {
            saver.save(sample(kId, i), {});
        }
        REQUIRE(saver.flush(kPatience));
        CHECK(loaded(slurp(dir / (kId + ".json"))).session.updated_at == 50);
        CHECK_FALSE(fs::exists(dir / (kId + ".json.tmp")));
        CHECK(SessionStore{dir.string()}.open(kId, "/proy").is_error()); // La tiene abierta.
#ifndef _WIN32
        CHECK((fs::status(dir).permissions() & fs::perms::mask) == fs::perms::owner_all);
        CHECK((fs::status(dir / (kId + ".json")).permissions() & fs::perms::mask) ==
              (fs::perms::owner_read | fs::perms::owner_write));
#endif
        // Algo estorba donde va el archivo temporal: un aviso, no uno por intento.
        const fs::path blocker = dir / (kId + ".json.tmp");
        fs::create_directory(blocker);
        for (std::int64_t i = 0; i < 3; ++i) {
            saver.save(sample(kId, 60 + i), {});
            REQUIRE(saver.flush(kPatience));
        }
        CHECK(reports.size() == 1);
        CHECK(loaded(slurp(dir / (kId + ".json"))).session.updated_at == 50); // Lo de antes sigue.
        fs::remove(blocker);
        saver.save(sample(kId, 70), {});
        REQUIRE(saver.flush(kPatience));
        REQUIRE(reports.size() == 2);
        CHECK(reports[1] == "bien");
    }
    CHECK(SessionStore{dir.string()}.open(kId, "/proy").is_ok());
}

TEST_CASE("sesión: guardar y abrir 500 llamadas", "[sesiones][rendimiento]") {
    StoredSession session;
    session.id = kId;
    session.folder = "/proy";
    session.record.add(Message{Role::User, "u"}, {"u", false});
    for (int i = 0; i < 500; ++i) {
        const std::string id = "c" + std::to_string(i);
        session.record.add(calls("paso", {id}));
        session.record.add(result(id, std::string(20000, 'r')), {"1 línea", false});
    }
    session.record.add(Message{Role::Assistant, "fin"});
    const auto start = std::chrono::steady_clock::now();
    const std::string text = serialize_session(session, {"una-key-de-mentira-1", "otra-key-2"});
    const auto written = std::chrono::steady_clock::now();
    CHECK(loaded(text).session.record.messages.size() == 1003);
    const auto read = std::chrono::steady_clock::now();
    const auto ms = [](auto duration) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
    };
    WARN("sesión de " << text.size() / 1024 << " KiB: armar " << ms(written - start) << " ms, abrir "
                      << ms(read - written) << " ms");
    if (chatbot_test::strict_performance()) {
        CHECK(ms(read - written) < 1000);
    }
}
