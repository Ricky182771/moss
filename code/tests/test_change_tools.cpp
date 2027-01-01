// edit y write, por el registro con JSON crudo: preparar sin escribir y aplicar lo preparado.

#include "tool_fixture.hpp"

#include <nlohmann/json.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <memory>
#include <string>
#include <variant>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::StartsWith;
using chatbot::code::apply_change;
using chatbot::code::PreparedChange;
using chatbot::code::PrepareResult;
using project_root_test::disk;
using project_root_test::names_in;
using tool_test::ToolFixture;
using tool_test::ToolResult;
using tool_test::ToolStatus;
namespace fs = std::filesystem;

namespace {

std::string edit_args(const std::string& path, const std::string& from, const std::string& to) {
    return nlohmann::json{{"path", path}, {"old_string", from}, {"new_string", to}}.dump();
}

std::string write_args(const std::string& path, const std::string& content) {
    return nlohmann::json{{"path", path}, {"content", content}}.dump();
}

void read_file(ToolFixture& fixture, const std::string& path) {
    REQUIRE(fixture.run("read", nlohmann::json{{"path", path}}.dump()).status == ToolStatus::Ok);
}

std::shared_ptr<const PreparedChange> prepared(ToolFixture& fixture, const char* name,
                                               const std::string& arguments) {
    PrepareResult result = fixture.registry.prepare(name, arguments, fixture.context);
    if (const auto* answer = std::get_if<ToolResult>(&result)) {
        UNSCOPED_INFO(answer->text);
    }
    REQUIRE(std::holds_alternative<std::shared_ptr<const PreparedChange>>(result));
    return std::get<std::shared_ptr<const PreparedChange>>(result);
}

} // namespace

TEST_CASE("edit cambia el archivo y cuenta qué quedó", "[edit]") {
    ToolFixture fixture;
    const fs::path file = fixture.file("m.txt", "1\n2\n3\n4\n5\n6\n7\n8\n");
    read_file(fixture, "m.txt");
    const ToolResult result = fixture.run("edit", edit_args("m.txt", "5\n", "cinco\ny medio\n"));
    CHECK(result.status == ToolStatus::Ok);
    CHECK(result.text == "Edited m.txt (+2 -1). The changed part now reads:\n"
                         "2\t2\n3\t3\n4\t4\n5\tcinco\n6\ty medio\n7\t6\n8\t7\n9\t8\n");
    CHECK(result.display == "+2 −1");
    REQUIRE(result.change != nullptr);
    CHECK(result.change->shown == "m.txt");
    CHECK_FALSE(result.change->creates);
    CHECK(disk(file) == "1\n2\n3\n4\ncinco\ny medio\n6\n7\n8\n");

    // Encadenar otra edición no pide volver a leer.
    CHECK(fixture.run("edit", edit_args("m.txt", "cinco", "5")).status == ToolStatus::Ok);
    CHECK(fixture.run("write", write_args("m.txt", "todo\n")).display == "+1 −9");
    CHECK(disk(file) == "todo\n");
    CHECK(fixture.registry.summarize("edit", edit_args("src/a.txt", "a", "b")) ==
          "Editar src/a.txt");
}

TEST_CASE("write crea archivos y carpetas, y no reescribe lo mismo", "[edit]") {
    ToolFixture fixture;
    const ToolResult created = fixture.run("write", write_args("nueva carpeta/ñ/a.txt", "a\nb\n"));
    CHECK(created.status == ToolStatus::Ok);
    CHECK(created.text == "Created nueva carpeta/ñ/a.txt (2 lines). New folders: nueva carpeta/ "
                          "nueva carpeta/ñ/");
    CHECK(created.display == "+2");
    REQUIRE(created.change != nullptr);
    CHECK(created.change->creates);

    const ToolResult same = fixture.run("write", write_args("nueva carpeta/ñ/a.txt", "a\nb\n"));
    CHECK(same.status == ToolStatus::Ok);
    CHECK_THAT(same.text, StartsWith("The file already has exactly that content"));
    CHECK(same.change == nullptr);

    CHECK(fixture.run("write", write_args("vacio.txt", "")).status == ToolStatus::Ok);
    CHECK(disk(fixture.project.proy / "vacio.txt").empty());
}

TEST_CASE("edit y write piden leer antes, y volver a leer si cambió", "[edit]") {
    ToolFixture fixture;
    const fs::path file = fixture.file("a.txt", "uno\n");
    CHECK(fixture.run("edit", edit_args("a.txt", "uno", "dos")).text ==
          "Read the file first: a.txt");
    CHECK(fixture.run("write", write_args("a.txt", "dos\n")).text == "Read the file first: a.txt");
    read_file(fixture, "a.txt");
    fixture.file("a.txt", "del usuario\n");
    for (const ToolResult& result : {fixture.run("edit", edit_args("a.txt", "usuario", "modelo")),
                                     fixture.run("write", write_args("a.txt", "modelo\n"))}) {
        CHECK(result.status == ToolStatus::Error);
        CHECK(result.text == "The file changed since you read it; read it again: a.txt");
    }
    CHECK(disk(file) == "del usuario\n");
    read_file(fixture, "a.txt");
    CHECK(fixture.run("edit", edit_args("a.txt", "usuario", "modelo")).status == ToolStatus::Ok);
    CHECK_THAT(fixture.run("edit", edit_args("no-existe.txt", "a", "b")).text,
               StartsWith("File not found: no-existe.txt"));
}

TEST_CASE("preparar no escribe, y se aplica exactamente lo preparado", "[edit]") {
    ToolFixture fixture;
    const fs::path file = fixture.file("a.txt", "uno\ndos\n");
    read_file(fixture, "a.txt");
    const auto change = prepared(fixture, "edit", edit_args("a.txt", "dos", "tres"));
    CHECK(disk(file) == "uno\ndos\n");
    CHECK(change->diff.added == 1);
    CHECK(change->diff.removed == 1);

    SECTION("sin cambios de por medio") {
        CHECK(apply_change(change, fixture.context).status == ToolStatus::Ok);
        CHECK(disk(file) == *change->diff.after);
        // Aplicarlo otra vez ya no corresponde a lo que hay.
        CHECK(apply_change(change, fixture.context).is_error());
    }
    SECTION("el archivo cambió mientras se decidía") {
        fixture.file("a.txt", "uno\ndo2\n");
        const ToolResult result = apply_change(change, fixture.context);
        CHECK(result.status == ToolStatus::Error);
        CHECK(result.text == "The file changed since you read it; read it again: a.txt");
        CHECK(result.change == nullptr);
        CHECK(disk(file) == "uno\ndo2\n");
    }
    SECTION("el archivo ya no está") {
        fs::remove(file);
        CHECK(apply_change(change, fixture.context).is_error());
        CHECK_FALSE(fs::exists(file));
    }
    SECTION("un archivo nuevo que apareció") {
        const auto creation = prepared(fixture, "write", write_args("nuevo.txt", "modelo"));
        CHECK_FALSE(fs::exists(fixture.project.proy / "nuevo.txt"));
        fixture.file("nuevo.txt", "usuario");
        CHECK(apply_change(creation, fixture.context).is_error());
        CHECK(disk(fixture.project.proy / "nuevo.txt") == "usuario");
    }
}

TEST_CASE("la carpeta se vuelve un enlace entre preparar y aplicar", "[edit]") {
    ToolFixture fixture;
    fixture.file("src/a.txt", "a");
    read_file(fixture, "src/a.txt");
    const auto edit = prepared(fixture, "edit", edit_args("src/a.txt", "a", "b"));
    const auto creation = prepared(fixture, "write", write_args("src/nuevo.txt", "x"));
    tool_test::fs::rename(fixture.project.proy / "src", fixture.project.proy / "vieja");
    project_root_test::write_file(fixture.project.outside / "a.txt", "a");
    project_root_test::symlink_or_skip(fixture.project.outside, fixture.project.proy / "src");
    CHECK(apply_change(edit, fixture.context).is_error());
    CHECK(apply_change(creation, fixture.context).is_error());
    CHECK(names_in(fixture.project.outside) == std::vector<std::string>{"a.txt", "secreto.txt"});
    CHECK(disk(fixture.project.outside / "a.txt") == "a");
}

TEST_CASE("edit y write se niegan fuera de la raíz, en Moss, .git y .moss", "[edit]") {
    ToolFixture fixture;
    fixture.file(".git/config", "[core]\n");
    read_file(fixture, ".git/config"); // Leerlo sí se puede.
    const std::vector<std::pair<std::string, std::string>> cases{
        {"../fuera.txt", "Path is outside the project"},
        {project_root_test::utf8(fixture.project.outside / "x.txt"), "Path is outside the project"},
        {"datos-moss/config.json", "Path is not allowed"},
        {".git/config", "Path is protected"},
        {"src/../.git/hooks/pre-commit", "Path is protected"},
        {".moss/settings.json", "Path is protected"},
        {"", "Invalid path"}};
    for (const auto& [path, expected] : cases) {
        INFO(path);
        CHECK_THAT(fixture.run("write", write_args(path, "x")).text, StartsWith(expected));
        CHECK_THAT(fixture.run("edit", edit_args(path, "core", "x")).text, StartsWith(expected));
    }
    CHECK(disk(fixture.project.proy / ".git" / "config") == "[core]\n");
    CHECK_FALSE(fs::exists(fixture.project.proy / ".moss"));
    CHECK_FALSE(fs::exists(fixture.project.temp.path() / "fuera.txt"));
    CHECK_THAT(fixture.run("write", write_args("src", "x")).text, StartsWith("Is a directory"));
    CHECK_THAT(fixture.run("write", write_args("src/a.txt/b.txt", "x")).text,
               StartsWith("A parent of this path is a file"));
}

TEST_CASE("escribir de regreso una key oculta se niega", "[edit]") {
    ToolFixture fixture;
    fixture.context.secrets = {"nvapi-de-verdad"};
    const fs::path file = fixture.file(".env", "A=1\nKEY=nvapi-de-verdad\n");
    const ToolResult read = fixture.run("read", R"({"path": ".env"})");
    REQUIRE_THAT(read.text, ContainsSubstring("KEY=[key oculta]"));

    // Lo que haría un modelo: reescribir lo que leyó con un cambio.
    const ToolResult rewritten =
        fixture.run("write", write_args(".env", "A=2\nKEY=[key oculta]\n"));
    CHECK(rewritten.status == ToolStatus::Error);
    CHECK_THAT(rewritten.text, ContainsSubstring("in place of a secret"));
    CHECK(fixture.run("edit", edit_args(".env", "A=1", "B=[key oculta]")).is_error());
    CHECK_THAT(fixture.run("edit", edit_args(".env", "A=1\nKEY=[key oculta]", "A=2")).text,
               ContainsSubstring("leave it out of old_string"));
    CHECK(disk(file) == "A=1\nKEY=nvapi-de-verdad\n");

    // Las demás líneas sí, y el resultado tampoco trae la key.
    const ToolResult edited = fixture.run("edit", edit_args(".env", "A=1", "A=2"));
    CHECK(edited.status == ToolStatus::Ok);
    CHECK(edited.text.find("nvapi") == std::string::npos);
    CHECK(disk(file) == "A=2\nKEY=nvapi-de-verdad\n");

    // Un archivo que ya tenía ese texto (este proyecto) se puede editar.
    fixture.file("doc.md", "dice [key oculta] aquí\n");
    read_file(fixture, "doc.md");
    CHECK(fixture.run("edit", edit_args("doc.md", "aquí", "ahí")).status == ToolStatus::Ok);
}

TEST_CASE("write tiene tope y solo escribe texto", "[edit]") {
    ToolFixture fixture;
    CHECK_THAT(fixture.run("write", write_args("g.txt", std::string(1024 * 1024 + 1, 'x'))).text,
               StartsWith("content is too large"));
    CHECK_THAT(fixture.run("write", R"({"path": "b.bin", "content": "a\u0000b"})").text,
               StartsWith("content has a NUL byte"));
    CHECK(fixture.run("write", R"({"path": "b.bin"})").status == ToolStatus::InvalidArguments);
    CHECK_FALSE(fs::exists(fixture.project.proy / "b.bin"));
    CHECK_FALSE(fs::exists(fixture.project.proy / "g.txt"));
}

TEST_CASE("read y grep tapan una key aunque el recorte de la línea la parta", "[edit]") {
    ToolFixture fixture;
    const std::string key = "sk-clave-secreta-de-prueba-1234";
    fixture.context.secrets = {key};
    fixture.file("a.txt", std::string(1990, 'x') + key + "\n");
    CHECK_THAT(fixture.run("read", R"({"path": "a.txt"})").text,
               !Catch::Matchers::ContainsSubstring("sk-clave"));
    fixture.file("a.txt", std::string(490, 'x') + key + "\n");
    CHECK_THAT(fixture.run("grep", R"({"pattern": "xxx", "output_mode": "content"})").text,
               !Catch::Matchers::ContainsSubstring("sk-clave"));
}
