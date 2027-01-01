// UndoLog: qué restaura, qué borra y qué deja como está.

#include "chatbot/code/undo.h"

#include "tool_fixture.hpp"

#include <nlohmann/json.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using chatbot::code::ToolResult;
using chatbot::code::UndoLog;
using chatbot::code::UndoReport;
using project_root_test::disk;
namespace fs = std::filesystem;

namespace {

struct UndoFixture : tool_test::ToolFixture {
    UndoLog log;

    /// Escribe name con la herramienta write y lo anota.
    void write(const std::string& name, const std::string& content) {
        if (fs::exists(project.proy / name)) {
            run("read", nlohmann::json{{"path", name}}.dump());
        }
        ToolResult result =
            run("write", nlohmann::json{{"path", name}, {"content", content}}.dump());
        INFO(result.text);
        REQUIRE(result.change != nullptr);
        log.add(result.change, std::move(result.created_folders));
    }
};

using Paths = std::vector<std::string>;

} // namespace

TEST_CASE("deshacer no toca lo que cambió después", "[deshacer]") {
    UndoFixture fixture;
    const fs::path a = fixture.file("a.txt", "a0");
    const fs::path b = fixture.file("b.txt", "b0");
    fixture.log.start_turn();
    fixture.write("a.txt", "a1");
    fixture.write("b.txt", "b1");
    fixture.write("b.txt", "b2");
    fixture.write("c.txt", "c1");
    project_root_test::write_file(b, "mío");
    project_root_test::write_file(fixture.project.proy / "c.txt", "mío");

    const UndoReport report = fixture.log.undo(fixture.root, fixture.state);
    CHECK(report.restored == Paths{"a.txt"});
    CHECK(report.deleted.empty());
    REQUIRE(report.failed.size() == 2);
    CHECK(report.failed[0] == std::pair<std::string, std::string>{"c.txt", "cambió después de la edición"});
    CHECK(report.failed[1].first == "b.txt");
    CHECK(disk(a) == "a0");
    CHECK(disk(b) == "mío");
    CHECK(disk(fixture.project.proy / "c.txt") == "mío");
    CHECK_FALSE(fixture.was_read("a.txt"));
    CHECK(fixture.log.undo(fixture.root, fixture.state).nothing());
}

TEST_CASE("deshacer borra las carpetas creadas solo si quedaron vacías", "[deshacer]") {
    UndoFixture fixture;
    fixture.log.start_turn();
    fixture.write("x/y/uno.txt", "1");
    fixture.file("x/otro.txt", "del usuario");
    const UndoReport report = fixture.log.undo(fixture.root, fixture.state);
    CHECK(report.deleted == Paths{"x/y/uno.txt"});
    CHECK_FALSE(fs::exists(fixture.project.proy / "x" / "y"));
    CHECK(disk(fixture.project.proy / "x" / "otro.txt") == "del usuario");
}

TEST_CASE("deshacer: un archivo creado y luego borrado a mano", "[deshacer]") {
    UndoFixture fixture;
    fixture.log.start_turn();
    fixture.write("uno.txt", "1");
    fs::remove(fixture.project.proy / "uno.txt");
    const UndoReport report = fixture.log.undo(fixture.root, fixture.state);
    CHECK(report.failed.size() == 1);
}

TEST_CASE("deshacer: solo el último turno que cambió algo", "[deshacer]") {
    UndoFixture fixture;
    const fs::path a = fixture.file("a.txt", "a0");
    fixture.log.start_turn();
    fixture.write("a.txt", "a1");
    fixture.log.start_turn();
    fixture.write("a.txt", "a2");
    fixture.log.start_turn(); // Un turno que no escribió nada.
    CHECK(fixture.log.undo(fixture.root, fixture.state).restored == Paths{"a.txt"});
    CHECK(disk(a) == "a1");
    CHECK(fixture.log.undo(fixture.root, fixture.state).nothing());
}

TEST_CASE("deshacer: lo que pasa del tope se dice y no se toca", "[deshacer]") {
    UndoFixture fixture;
    fixture.log = UndoLog{10};
    const fs::path a = fixture.file("a.txt", "a0");
    fixture.log.start_turn();
    fixture.write("a.txt", "a1");
    fixture.write("b.txt", "1234567");
    fixture.write("a.txt", "a2");
    const UndoReport report = fixture.log.undo(fixture.root, fixture.state);
    CHECK(report.restored == Paths{"a.txt"}); // 4 + 4 bytes.
    REQUIRE(report.failed.size() == 1);
    CHECK(report.failed[0].second == "era demasiado grande para guardarlo");
    CHECK(disk(a) == "a0");
    CHECK(disk(fixture.project.proy / "b.txt") == "1234567");
}
