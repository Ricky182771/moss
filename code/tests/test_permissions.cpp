// El orden de decisión, las reglas de .moss/ y la confianza.

#include "chatbot/code/permissions.h"

#include "tool_internal.h"

#include "tool_fixture.hpp"

#include <nlohmann/json.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::StartsWith;
using chatbot::code::add_local_rules;
using chatbot::code::decide_permission;
using chatbot::code::is_trusted;
using chatbot::code::load_permission_settings;
using chatbot::code::Permission;
using chatbot::code::PermissionDecision;
using chatbot::code::PermissionEngine;
using chatbot::code::PermissionFacts;
using chatbot::code::PermissionMode;
using chatbot::code::PermissionRule;
using chatbot::code::PermissionSettings;
using chatbot::code::remove_local_rule;
using chatbot::code::RuleSource;
using chatbot::code::save_trust;
using project_root_test::disk;
using tool_test::ToolFixture;
using tool_test::ToolStatus;
namespace fs = std::filesystem;

namespace {

constexpr Permission kAllow = Permission::Allow;
constexpr Permission kAsk = Permission::Ask;
constexpr Permission kDeny = Permission::Deny;

std::string path_args(const std::string& path) {
    return nlohmann::json{{"path", path}}.dump();
}

/// Escribe .moss/settings.json (o el local) con estas reglas.
void write_rules(ToolFixture& fixture, const nlohmann::json& allow, const nlohmann::json& deny,
                 const std::string& file = ".moss/settings.json") {
    fixture.file(file, nlohmann::json{{"permissions", {{"allow", allow}, {"deny", deny}}}}.dump());
}

PermissionEngine engine_for(const ToolFixture& fixture, bool trusted = true) {
    return PermissionEngine{load_permission_settings(fixture.root), trusted};
}

Permission decide(const PermissionEngine& engine, const ToolFixture& fixture, PermissionMode mode,
                  std::string_view tool, const std::string& path, bool interactive = true) {
    return engine.decide(fixture.root, mode, interactive, tool, path_args(path)).permission;
}

} // namespace

TEST_CASE("el orden de decisión completo", "[permisos]") {
    struct Row {
        std::string_view tool;
        Permission ask;
        Permission accept_edits;
        Permission plan;
        Permission no_questions;
        bool allow_rule_helps; ///< Con una regla allow, lo que pregunta se permite.
    };
    // Sin reglas y con alguien a quien preguntarle.
    const std::vector<Row> table{
        {"read", kAllow, kAllow, kAllow, kAllow, false},
        {"glob", kAllow, kAllow, kAllow, kAllow, false},
        {"grep", kAllow, kAllow, kAllow, kAllow, false},
        {"todo_write", kAllow, kAllow, kAllow, kAllow, false},
        {"edit", kAsk, kAllow, kDeny, kAllow, true},
        {"write", kAsk, kAllow, kDeny, kAllow, true},
        {"bash", kAsk, kAsk, kDeny, kAsk, true},
        {"inventada", kAsk, kAsk, kDeny, kAsk, true},
        {"exit_plan_mode", kAsk, kAsk, kAsk, kAsk, false},
    };
    for (const Row& row : table) {
        const bool edit = row.tool == "edit" || row.tool == "write";
        for (const auto& [mode, base] : {std::pair{PermissionMode::Ask, row.ask},
                                         std::pair{PermissionMode::AcceptEdits, row.accept_edits},
                                         std::pair{PermissionMode::Plan, row.plan},
                                         std::pair{PermissionMode::NoQuestions, row.no_questions}}) {
            for (int bits = 0; bits < 32; ++bits) {
                PermissionFacts facts{.tool = row.tool, .mode = mode};
                facts.path_refused = (bits & 1) != 0;
                facts.denied = (bits & 2) != 0;
                facts.allowed = (bits & 4) != 0;
                facts.rules_broken = (bits & 8) != 0;
                facts.interactive = (bits & 16) == 0;

                Permission expected = base;
                if (facts.rules_broken && edit && expected == kAllow) {
                    expected = kAsk;
                } else if (facts.allowed && !facts.rules_broken && row.allow_rule_helps &&
                           expected == kAsk) {
                    expected = kAllow;
                }
                if (expected == kAsk && !facts.interactive) {
                    expected = kDeny;
                }
                if (facts.path_refused || facts.denied) {
                    expected = kDeny;
                }
                INFO(row.tool << " modo " << static_cast<int>(mode) << " bits " << bits);
                REQUIRE(decide_permission(facts) == expected);
            }
        }
    }
}

TEST_CASE("lo protegido y lo de fuera se niega en todos los modos, también con allow",
          "[permisos]") {
    ToolFixture fixture;
    fixture.file(".git/config", "[core]\n");
    write_rules(fixture, {"edit", "read"}, nlohmann::json::array());
    const PermissionEngine engine = engine_for(fixture);
    for (const PermissionMode mode : {PermissionMode::Ask, PermissionMode::AcceptEdits,
                                      PermissionMode::Plan, PermissionMode::NoQuestions}) {
        for (const char* path : {".git/config", "src/../.git/config", ".GIT/hooks/x", ".moss/x",
                                 "src/.moss/settings.json", "../fuera/x", "datos-moss/config.json",
                                 ""}) {
            INFO(path);
            CHECK(decide(engine, fixture, mode, "edit", path) == kDeny);
            CHECK(decide(engine, fixture, mode, "write", path) == kDeny);
        }
        CHECK(decide(engine, fixture, mode, "read", ".git/config") == kAllow);
        CHECK(decide(engine, fixture, mode, "read", "../fuera/secreto.txt") == kDeny);
    }
    const PermissionDecision outside = engine.decide(fixture.root, PermissionMode::NoQuestions, true,
                                                     "write", path_args("../fuera.txt"));
    CHECK_THAT(outside.message, StartsWith("Path is outside the project"));
    CHECK(outside.display == "Fuera del proyecto");
}

TEST_CASE("un enlace hacia .git es .git", "[permisos]") {
    ToolFixture fixture;
    fixture.file(".git/config", "[core]\n");
    project_root_test::symlink_or_skip(fixture.project.proy / ".git",
                                       fixture.project.proy / "normal");
    CHECK(decide(PermissionEngine{}, fixture, PermissionMode::NoQuestions, "edit",
                 "normal/config") == kDeny);
}

TEST_CASE("las reglas se aplican a la ruta resuelta", "[permisos]") {
    ToolFixture fixture;
    write_rules(fixture, {"edit(tests/**)", "edit(*.md)", "bash(git status)"},
                {"read(.env)", "edit(tests/fijo/**)", "read(secretos/)", "read(claves)"});
    const PermissionEngine engine = engine_for(fixture);
    REQUIRE(engine.settings().warnings.empty());
    const auto asking = [&](std::string_view tool, const std::string& path) {
        return decide(engine, fixture, PermissionMode::Ask, tool, path);
    };
    CHECK(asking("edit", "tests/a.cpp") == kAllow);
    CHECK(asking("write", "tests/sub/b.cpp") == kAllow); // edit(…) cubre write.
    CHECK(asking("edit", "src/../tests/a.cpp") == kAllow);
    CHECK(asking("edit", "tests/../src/a.cpp") == kAsk);
    CHECK(asking("edit", "docs/guia.md") == kAllow);
    CHECK(asking("edit", "src/a.cpp") == kAsk);
    CHECK(asking("edit", "tests/fijo/x") == kDeny); // deny gana.
    CHECK(asking("bash", "") == kAsk); // Sin comando, ninguna regla lo cubre.

    CHECK(asking("read", ".env") == kDeny);
    CHECK(asking("read", "sub/.env") == kDeny); // Sin '/': en cualquier nivel.
    CHECK(asking("read", ".ENV") == kDeny);
    CHECK(asking("read", "secretos/a/b.txt") == kDeny);
    CHECK(asking("read", "claves/a/b.txt") == kDeny); // La carpeta entera.
    CHECK(asking("grep", ".env") == kDeny);
    CHECK(asking("grep", "src") == kAllow);
    CHECK(asking("glob", "secretos") == kAllow); // Solo nombres.
    for (const PermissionMode mode :
         {PermissionMode::AcceptEdits, PermissionMode::NoQuestions}) {
        CHECK(decide(engine, fixture, mode, "edit", "tests/fijo/x") == kDeny);
    }

    const PermissionDecision denied = engine.decide(fixture.root, PermissionMode::Ask, true, "read",
                                                    path_args(".env"));
    CHECK_THAT(denied.message, ContainsSubstring("read(.env) (.moss/settings.json)"));
    CHECK(denied.display == "La regla read(.env) no lo permite");

    // Sin confianza, las allow no cuentan y las deny sí.
    const PermissionEngine untrusted = engine_for(fixture, false);
    CHECK(decide(untrusted, fixture, PermissionMode::Ask, "edit", "tests/a.cpp") == kAsk);
    CHECK(decide(untrusted, fixture, PermissionMode::Ask, "edit", "tests/a.cpp", false) == kDeny);
    CHECK(decide(untrusted, fixture, PermissionMode::Ask, "read", ".env") == kDeny);
}

TEST_CASE("una deny con el nombre de un enlace niega el enlace y su destino", "[permisos]") {
    ToolFixture fixture;
    fixture.file("config/dev.env", "CLAVE=1\n");
    fixture.file("datos/privado/x.txt", "x\n");
    fixture.file("otra/dev.env", "x\n");
    project_root_test::symlink_or_skip("config/dev.env", fixture.project.proy / ".env");
    project_root_test::symlink_or_skip("datos/privado", fixture.project.proy / "secretos");
    write_rules(fixture, nlohmann::json::array(), {"read(.env)", "edit(secretos/)"});
    const PermissionEngine engine = engine_for(fixture);
    const auto mode = PermissionMode::AcceptEdits;
    CHECK(decide(engine, fixture, mode, "read", ".env") == kDeny);
    CHECK(decide(engine, fixture, mode, "read", "config/../.env") == kDeny);
    CHECK(decide(engine, fixture, mode, "read", "config/dev.env") == kDeny);
    CHECK(engine.read_denied(fixture.root, fixture.root.path() / "config" / "dev.env"));
    CHECK(decide(engine, fixture, mode, "read", "otra/dev.env") == kAllow);
    CHECK(decide(engine, fixture, mode, "edit", "secretos/x.txt") == kDeny);
    CHECK(decide(engine, fixture, mode, "edit", "datos/privado/x.txt") == kDeny);
    CHECK(decide(engine, fixture, mode, "edit", "datos/otro.txt") == kAllow);
}

TEST_CASE("la carpeta a la que lleva un enlace .moss o .git tampoco se escribe", "[permisos]") {
    ToolFixture fixture;
    fixture.file("docs/settings.json", "{}");
    fixture.file("sub/repo/config", "[core]");
    project_root_test::symlink_or_skip("docs", fixture.project.proy / ".moss");
    project_root_test::symlink_or_skip("repo", fixture.project.proy / "sub" / ".git");
    fixture.file("datos/git/hooks/x", "");
    project_root_test::symlink_or_skip("datos/git", fixture.project.proy / ".git");
    for (const char* path : {"docs/settings.json", "docs/nuevo.json", "sub/repo/config",
                             "datos/git/hooks/post-commit"}) {
        INFO(path);
        CHECK(decide(PermissionEngine{}, fixture, PermissionMode::NoQuestions, "write", path) ==
              kDeny);
    }
    CHECK(decide(PermissionEngine{}, fixture, PermissionMode::NoQuestions, "write", "sub/a.txt") ==
          kAllow);
}

TEST_CASE("un enlace .git roto, o hacia su propia carpeta, protege lo que cuelga de ella",
          "[permisos]") {
    ToolFixture fixture;
    fixture.file("a/x.txt", "");
    fixture.file("b/x.txt", "");
    fixture.file("c/x.txt", "");
    project_root_test::symlink_or_skip("falta", fixture.project.proy / "a" / ".git");
    project_root_test::symlink_or_skip(".", fixture.project.proy / "b" / ".git");
    for (const char* path : {"a/falta", "b/config", "b/hooks/pre-commit"}) {
        INFO(path);
        CHECK(decide(PermissionEngine{}, fixture, PermissionMode::NoQuestions, "write", path) ==
              kDeny);
    }
    CHECK(decide(PermissionEngine{}, fixture, PermissionMode::NoQuestions, "write", "c/y.txt") ==
          kAllow);
}

TEST_CASE("grep no enseña líneas de un archivo que read tiene prohibido", "[permisos]") {
    ToolFixture fixture;
    fixture.file(".env", "CLAVE=uno\n");
    fixture.file("src/b.txt", "CLAVE=dos\n");
    write_rules(fixture, nlohmann::json::array(), {"read(.env)"});
    const PermissionEngine engine = engine_for(fixture);
    fixture.context.read_denied = [&](const fs::path& path) {
        return engine.read_denied(fixture.root, path);
    };
    for (const char* mode : {"content", "files", "count"}) {
        const std::string arguments =
            nlohmann::json{{"pattern", "CLAVE"}, {"output_mode", mode}}.dump();
        INFO(mode);
        CHECK_THAT(fixture.run("grep", arguments).text, ContainsSubstring("src/b.txt"));
        CHECK(fixture.run("grep", arguments).text.find(".env") == std::string::npos);
        // También la búsqueda propia, sin rg.
        const chatbot::code::ToolResult own = chatbot::code::run_grep(
            nlohmann::json::parse(arguments), fixture.context, std::nullopt, std::nullopt);
        CHECK_THAT(own.text, ContainsSubstring("src/b.txt"));
        CHECK(own.text.find(".env") == std::string::npos);
    }
    CHECK_THAT(fixture.run("glob", R"({"pattern": "**/.env"})").text, ContainsSubstring(".env"));
}

TEST_CASE("una regla deny rota apaga lo que permite sin preguntar", "[permisos]") {
    ToolFixture fixture;
    std::string warning;
    SECTION("no es JSON") {
        fixture.file(".moss/settings.json", "{\"permissions\": ");
        warning = ".moss/settings.json: no es JSON válido o repite una llave.";
    }
    SECTION("deny no es una lista") {
        fixture.file(".moss/settings.json",
                     R"json({"permissions": {"allow": ["edit"], "deny": "read(.env)"}})json");
        warning = "\"deny\" no es una lista";
    }
    SECTION("una regla deny con un error") {
        write_rules(fixture, {"edit"}, {"edit(src/**"});
        warning = "la regla deny \"edit(src/**\" no se entiende";
    }
    SECTION("otra herramienta en deny") {
        write_rules(fixture, {"edit"}, {"write(src/**)"});
        warning = "la regla deny \"write(src/**)\" no se entiende";
    }
    SECTION("un patrón que nunca coincidiría") {
        write_rules(fixture, {"edit"}, {"edit(/etc/**)"});
        warning = "no se entiende";
    }
    SECTION("el archivo local también") {
        write_rules(fixture, {"edit"}, nlohmann::json::array());
        fixture.file(".moss/settings.local.json", "[]");
        warning = ".moss/settings.local.json: no es JSON válido o repite una llave.";
    }
    SECTION("una llave repetida: la primera deny se perdería") {
        fixture.file(
            ".moss/settings.json",
            R"json({"permissions": {"allow": ["edit"], "deny": ["edit(src/**)"], "deny": []}})json");
        warning = ".moss/settings.json: no es JSON válido o repite una llave.";
    }
    SECTION("una llave mal escrita") {
        fixture.file(".moss/settings.json",
                     R"json({"permissions": {"allow": ["edit"], "Deny": ["edit(src/**)"]}})json");
        warning = "la llave \"Deny\" no se conoce";
    }
    SECTION("permissions mal escrita") {
        fixture.file(".moss/settings.json",
                     R"json({"permissions": {"allow": ["edit"]}, "deny": ["edit(src/**)"]})json");
        warning = "la llave \"deny\" no se conoce";
    }
    SECTION("por un enlace: sería un archivo que el modelo sí puede editar") {
        fixture.file("docs/reglas.json", R"json({"permissions": {"allow": ["edit"]}})json");
        fs::create_directories(fixture.project.proy / ".moss");
        project_root_test::symlink_or_skip("../docs/reglas.json",
                                           fixture.project.proy / ".moss" / "settings.json");
        warning = ".moss/settings.json: no se pudo leer";
    }
    SECTION("una deny sobre un enlace roto") {
        write_rules(fixture, {"edit"}, {"edit(.env)"});
        project_root_test::symlink_or_skip("falta.env", fixture.project.proy / ".env");
        warning = "nombra un enlace que no se puede seguir";
    }
    SECTION("es una carpeta") {
        fs::create_directories(fixture.project.proy / ".moss" / "settings.json");
        warning = ".moss/settings.json: no se pudo leer";
    }
    SECTION("demasiado grande") {
        fixture.file(".moss/settings.json", "{\"x\": \"" + std::string(256 * 1024, 'x') + "\"}");
        warning = ".moss/settings.json: no se pudo leer";
    }
    const PermissionEngine engine = engine_for(fixture);
    CHECK(engine.settings().broken);
    REQUIRE(engine.settings().warnings.size() == 2); // Y lo que pasa mientras.
    CHECK_THAT(engine.settings().warnings[0], ContainsSubstring(warning));
    for (const PermissionMode mode :
         {PermissionMode::Ask, PermissionMode::AcceptEdits, PermissionMode::NoQuestions}) {
        CHECK(decide(engine, fixture, mode, "edit", "src/a.txt") == kAsk);
        CHECK(decide(engine, fixture, mode, "edit", "src/a.txt", false) == kDeny);
    }
    CHECK(decide(engine, fixture, PermissionMode::Ask, "read", "src/a.txt") == kAllow);
}

TEST_CASE("una regla allow que no se entiende solo se ignora", "[permisos]") {
    ToolFixture fixture;
    write_rules(fixture, {"edit(src/**)", "leer(x)", "edit()", 7}, {"read(.env)"});
    const PermissionEngine engine = engine_for(fixture);
    CHECK_FALSE(engine.settings().broken);
    CHECK(engine.settings().warnings.size() == 3);
    CHECK(engine.settings().rules.size() == 2);
    CHECK(decide(engine, fixture, PermissionMode::Ask, "edit", "src/a.txt") == kAllow);
}

TEST_CASE("sin .moss no hay reglas ni avisos", "[permisos]") {
    const ToolFixture fixture;
    const PermissionSettings settings = load_permission_settings(fixture.root);
    CHECK(settings.rules.empty());
    CHECK(settings.warnings.empty());
    CHECK_FALSE(settings.broken);
}

TEST_CASE("un enlace de .moss hacia fuera no se lee", "[permisos]") {
    ToolFixture fixture;
    project_root_test::write_file(fixture.project.outside / "settings.json",
                                  R"({"permissions": {"allow": ["edit"]}})");
    project_root_test::symlink_or_skip(fixture.project.outside, fixture.project.proy / ".moss");
    const PermissionSettings settings = load_permission_settings(fixture.root);
    CHECK(settings.rules.empty());
    CHECK(settings.broken);
}

TEST_CASE("quitar una regla local conserva lo demás del archivo", "[permisos]") {
    ToolFixture fixture;
    const fs::path file = fixture.file(
        ".moss/settings.local.json",
        R"json({"otra": [1, 2], "permissions": {"allow": ["edit", "bash(ls)"], "deny": ["edit"], "x": null}})json");
    const PermissionRule rule{"edit", false, RuleSource::Local};
    CHECK_FALSE(remove_local_rule(fixture.root, rule).has_value());
    CHECK(nlohmann::ordered_json::parse(disk(file)) ==
          nlohmann::ordered_json::parse(
              R"json({"otra": [1, 2], "permissions": {"allow": ["bash(ls)"], "deny": ["edit"], "x": null}})json"));
    CHECK(load_permission_settings(fixture.root).rules ==
          std::vector<PermissionRule>{{"bash(ls)", false, RuleSource::Local},
                                      {"edit", true, RuleSource::Local}});
    CHECK_THAT(remove_local_rule(fixture.root, rule).value_or(""),
               ContainsSubstring("la regla ya no está"));
    fixture.file(".moss/settings.local.json", "roto");
    CHECK(remove_local_rule(fixture.root, rule).has_value());
    CHECK(disk(file) == "roto");
}

TEST_CASE("la confianza es de una carpeta y de justo esas reglas", "[permisos]") {
    const ToolFixture fixture;
    const fs::path file = fixture.project.temp.path() / "datos" / "code" / "trust.json";
    const std::string trust = project_root_test::utf8(file);
    CHECK_FALSE(is_trusted(trust, fixture.root, {"edit"}));
    fs::create_directories(file.parent_path().parent_path());
    REQUIRE_FALSE(save_trust(trust, fixture.root, {"edit", "read"}).has_value());
    CHECK(is_trusted(trust, fixture.root, {"edit", "read"}));
    CHECK_FALSE(is_trusted(trust, fixture.root, {"edit"}));
    CHECK_FALSE(is_trusted(trust, fixture.root, {"edit", "read", "bash(rm)"}));
    const chatbot::code::ProjectRoot other =
        project_root_test::open_root(fixture.project.outside);
    CHECK_FALSE(is_trusted(trust, other, {"edit", "read"}));
    REQUIRE_FALSE(save_trust(trust, other, {"edit"}).has_value());
    CHECK(is_trusted(trust, fixture.root, {"edit", "read"})); // La otra no se pierde.
#ifndef _WIN32
    struct stat info {};
    REQUIRE(::stat(file.c_str(), &info) == 0);
    CHECK((info.st_mode & 0777U) == 0600U);
#endif

    project_root_test::write_file(file, "{\"version\": 2}");
    CHECK_FALSE(is_trusted(trust, fixture.root, {"edit", "read"}));
    CHECK(save_trust(trust, fixture.root, {"edit"}).has_value());
    CHECK(disk(file) == "{\"version\": 2}"); // No se reescribe lo que no se entiende.
}

TEST_CASE("PermissionSettings::trust_rules: de los dos archivos, sin repetir", "[permisos]") {
    ToolFixture fixture;
    write_rules(fixture, {"read", "edit"}, {"bash"});
    write_rules(fixture, {"edit", "bash(ls)"}, nlohmann::json::array(),
                ".moss/settings.local.json");
    CHECK(load_permission_settings(fixture.root).trust_rules() ==
          std::vector<std::string>{"bash(ls)", "edit", "read", "deny bash"}); // Quitarla también es un cambio.
    write_rules(fixture, nlohmann::json::array(), {"bash"});
    write_rules(fixture, nlohmann::json::array(), nlohmann::json::array(),
                ".moss/settings.local.json");
    CHECK(load_permission_settings(fixture.root).trust_rules().empty());
}

namespace {

PermissionDecision decide_bash(const PermissionEngine& engine, const ToolFixture& fixture,
                               PermissionMode mode, const std::string& command,
                               bool isolated = false, bool interactive = true) {
    return engine.decide(fixture.root, mode, interactive, "bash",
                         nlohmann::json{{"command", command}}.dump(), nullptr, isolated);
}

} // namespace

TEST_CASE("bash: el orden de decisión", "[permisos]") {
    using Mode = PermissionMode;
    const auto decide_with = [](Mode mode, auto change) {
        PermissionFacts facts{.tool = "bash", .mode = mode};
        change(facts);
        return decide_permission(facts);
    };
    struct Row {
        Permission ask;
        Permission accept_edits;
        Permission plan;
        Permission no_questions;
    };
    const auto check = [&](const Row& row, auto change) {
        CHECK(decide_with(Mode::Ask, change) == row.ask);
        CHECK(decide_with(Mode::AcceptEdits, change) == row.accept_edits);
        CHECK(decide_with(Mode::Plan, change) == row.plan);
        CHECK(decide_with(Mode::NoQuestions, change) == row.no_questions);
    };
    check({kAsk, kAsk, kDeny, kAsk}, [](PermissionFacts&) {});
    check({kAsk, kAsk, kDeny, kAllow}, [](PermissionFacts& f) { f.isolated = true; });
    check({kAsk, kAsk, kDeny, kAllow}, [](PermissionFacts& f) { f.understood = true; });
    check({kAllow, kAllow, kDeny, kAllow}, [](PermissionFacts& f) { f.allowed = true; });
    check({kDeny, kDeny, kDeny, kDeny},
          [](PermissionFacts& f) { f.allowed = f.denied = f.isolated = true; });
    // La lista D15 gana a las reglas allow y a Sin preguntar.
    check({kAsk, kAsk, kDeny, kAsk}, [](PermissionFacts& f) {
        f.always_asks = f.allowed = f.isolated = f.understood = true;
    });
    // Con las reglas rotas nada se permite solo.
    check({kAsk, kAsk, kDeny, kAsk}, [](PermissionFacts& f) {
        f.rules_broken = f.allowed = f.isolated = f.understood = true;
    });
    // Sin pantalla, lo que pregunta se niega.
    check({kDeny, kDeny, kDeny, kDeny}, [](PermissionFacts& f) {
        f.always_asks = f.isolated = true;
        f.interactive = false;
    });
}

TEST_CASE("las reglas bash(…) en un comando completo", "[permisos]") {
    ToolFixture fixture;
    fs::create_directories(fixture.project.proy / "sub");
    write_rules(fixture, {"bash(cmake --build:*)", "bash(ctest:*)", "bash(ls)", "bash(./x.sh)",
                          "bash(bash build.sh)", "bash(make)", "bash(git status:*)", "bash(git:*)",
                          "bash(cd evil)", "bash(pushd sub)", "bash(printf:*)",
                          "bash(/usr/bin/git:*)", "bash(timeout 60 git:*)"},
                {"bash(npm:*)", "bash(eval:*)"});
    const PermissionEngine engine = engine_for(fixture);
    REQUIRE(engine.settings().warnings.empty());
    const auto asking = [&](const std::string& command) {
        return decide_bash(engine, fixture, PermissionMode::Ask, command).permission;
    };
    for (const char* command :
         {"cmake --build --preset dev", "cmake --build x && ctest --preset dev 2>&1 | ctest", "ls",
          "./x.sh", "cd sub && ctest", "cd . ; ctest", "cd sub"}) {
        INFO(command);
        CHECK(asking(command) == kAllow);
        CHECK(decide_bash(engine, fixture, PermissionMode::Ask, command).by_rule);
    }
    for (const char* command :
         {"cmake -S .", "ls -la", "ctest && make x", "ctest > x", "ctest | tee x", "echo $(ctest)",
          "cd .. && ls", "cd / && ls", "cd - && ls", "cd ~ && ls", "cd && ls", "cd sub && cd .. && ls",
          "ls && cd sub", "cd sub && ./x.sh",
          // En otra carpeta, una regla exacta nombra otra cosa.
          "cd sub && ls", "cd sub && bash build.sh", "cd sub && make", "cd sub && git status", "ls && cd evil && make",
          "ctest && cd evil ; make", "git -C sub status", "git --git-dir=x --work-tree=. status",
          "pushd sub && make", "printf '%n' PATH", "printf '%12s%ln' x PATH",
          "cd sub && /usr/bin/git status", "/usr/bin/git -C sub status",
          "cd sub && timeout 60 git status", "timeout 60 git -C sub status", "cd sub > x && ls", "cd .moss/../.. && ls",
          "/tmp/ctest", "env ctest"}) {
        INFO(command);
        CHECK(asking(command) == kAsk);
    }
    for (const char* command : {"npm test", "ls && npm x", "env npm x", "echo $(npm x)", "eval ls"}) {
        INFO(command);
        CHECK(asking(command) == kDeny);
        CHECK(decide_bash(engine, fixture, PermissionMode::NoQuestions, command, true).permission ==
              kDeny);
    }
    // Sin confianza, las allow no cuentan y las deny sí.
    const PermissionEngine untrusted = engine_for(fixture, false);
    CHECK(decide_bash(untrusted, fixture, PermissionMode::Ask, "ls").permission == kAsk);
    CHECK(decide_bash(untrusted, fixture, PermissionMode::Ask, "npm x").permission == kDeny);

    // La lista D15 gana a una allow, también a bash sola.
    write_rules(fixture, {"bash", "bash(rm:*)"}, nlohmann::json::array());
    const PermissionEngine all = engine_for(fixture);
    for (const PermissionMode mode :
         {PermissionMode::Ask, PermissionMode::AcceptEdits, PermissionMode::NoQuestions}) {
        CHECK(decide_bash(all, fixture, mode, "rm -rf x", true).permission == kAsk);
        CHECK(decide_bash(all, fixture, mode, "git push", true).permission == kAsk);
        CHECK(decide_bash(all, fixture, mode, "rm x", true).permission == kAllow);
    }
    CHECK(decide_bash(all, fixture, PermissionMode::Ask, "echo $HOME").permission == kAsk);
    CHECK(decide_bash(all, fixture, PermissionMode::Ask, "ls > x").permission == kAsk);
}

TEST_CASE("bash en Sin preguntar: aislado, o entendido completo", "[permisos]") {
    const ToolFixture fixture;
    const PermissionEngine engine;
    const auto free = [&](const std::string& command, bool isolated, bool interactive) {
        return decide_bash(engine, fixture, PermissionMode::NoQuestions, command, isolated,
                           interactive);
    };
    CHECK(free("make", false, false).permission == kAllow);
    CHECK_FALSE(free("make", false, false).by_rule);
    CHECK(free("echo $x", true, false).permission == kAllow);
    CHECK(free("echo $x", false, true).permission == kAsk);
    const PermissionDecision denied = free("echo $x", false, false);
    CHECK(denied.permission == kDeny);
    CHECK_THAT(denied.message, ContainsSubstring("could not analyze"));
    const PermissionDecision always = free("git push", true, false);
    CHECK(always.permission == kDeny);
    CHECK_THAT(always.message, ContainsSubstring("always needs the user's approval"));
    CHECK_THAT(always.display, StartsWith("Siempre pregunta: "));
}

TEST_CASE("bash: la pregunta y lo que ofrece la tecla t", "[permisos]") {
    ToolFixture fixture;
    write_rules(fixture, {"bash(ls)"}, nlohmann::json::array());
    const PermissionEngine engine = engine_for(fixture);
    const auto offers = [&](const std::string& command) {
        const PermissionDecision decision =
            decide_bash(engine, fixture, PermissionMode::Ask, command);
        REQUIRE(decision.permission == kAsk);
        return decision.offers;
    };
    using Rules = std::vector<std::string>;
    CHECK(offers("cmake --build --preset dev && ctest --preset dev") ==
          Rules{"bash(cmake --build:*)", "bash(ctest --preset:*)"});
    CHECK(offers("ls && ctest --preset a; ctest --preset b") == Rules{"bash(ctest --preset:*)"});
    CHECK(offers("python3 x.py") == Rules{"bash(python3 x.py)"});
    CHECK(offers("cd . && ctest --preset a") == Rules{"bash(ctest --preset:*)"});
    CHECK(offers("cd . && python3 x.py").empty());
    CHECK(offers("ls && cd sub && make").empty());
    CHECK(offers("cd .. && ctest --preset a").empty());
    CHECK(offers("git -C sub status").empty());
    for (const char* command :
         {"a b && c d && e f && g h", "rm -rf x", "echo $(ls)", "make > x", "cat *.c", "git push"}) {
        INFO(command);
        CHECK(offers(command).empty());
    }
    CHECK(offers("echo " + std::string(200, 'x')).empty()); // No cabría en la pregunta.

    const auto warning = [&](const std::string& command) {
        return decide_bash(engine, fixture, PermissionMode::Ask, command).warning;
    };
    CHECK(warning("make").empty());
    CHECK(warning("rm -rf x") == "Siempre pregunta: borra de forma recursiva o forzada.");
    CHECK(warning("echo $x") == "Moss no puede analizar este comando; léelo completo.");

    // Aceptada en la sesión vale, sin que valgan las ajenas que no lo están.
    const PermissionEngine accepted =
        engine_for(fixture, false).with_rules({"bash(make -j4)"}, RuleSource::Session);
    CHECK(decide_bash(accepted, fixture, PermissionMode::Ask, "make -j4").permission == kAllow);
    CHECK(decide_bash(accepted, fixture, PermissionMode::Ask, "ls").permission == kAsk);
    CHECK_FALSE(accepted.trusted());
    CHECK(accepted.settings().rules.back() ==
          PermissionRule{"bash(make -j4)", false, RuleSource::Session});

    write_rules(fixture, {"bash(ls)"}, {"bash(echo $x)"}); // Una deny que no se entiende.
    const PermissionEngine broken = engine_for(fixture);
    CHECK(broken.settings().broken);
    CHECK(decide_bash(broken, fixture, PermissionMode::NoQuestions, "ls", true).permission == kAsk);
    CHECK(decide_bash(broken, fixture, PermissionMode::Ask, "make -j4").offers.empty());
}

TEST_CASE("agregar reglas locales crea el archivo y lo saca de git", "[permisos]") {
    ToolFixture fixture;
    const fs::path file = fixture.project.proy / ".moss" / "settings.local.json";
    const fs::path exclude = fixture.project.proy / ".git" / "info" / "exclude";
    fixture.file(".git/info/exclude", "# nota");

    REQUIRE_FALSE(add_local_rules(fixture.root, {"bash(ls)", "bash(npm test:*)"}).has_value());
    CHECK(load_permission_settings(fixture.root).rules ==
          std::vector<PermissionRule>{{"bash(ls)", false, RuleSource::Local},
                                      {"bash(npm test:*)", false, RuleSource::Local}});
    CHECK(disk(exclude) == "# nota\n.moss/settings.local.json\n");

    // La segunda vez conserva lo que haya y no toca git.
    fixture.file(".moss/settings.local.json",
                 R"json({"otra": 1, "permissions": {"deny": ["edit"]}})json");
    fixture.file(".git/info/exclude", "");
    REQUIRE_FALSE(add_local_rules(fixture.root, {"bash(ls)"}).has_value());
    CHECK(nlohmann::ordered_json::parse(disk(file)) ==
          nlohmann::ordered_json::parse(
              R"json({"otra": 1, "permissions": {"deny": ["edit"], "allow": ["bash(ls)"]}})json"));
    CHECK(disk(exclude).empty());

    for (const char* bad : {"roto", "[]", R"json({"permissions": 1})json",
                            R"json({"permissions": {"allow": "x"}})json"}) {
        INFO(bad);
        fixture.file(".moss/settings.local.json", bad);
        CHECK(add_local_rules(fixture.root, {"bash(ls)"}).has_value());
        CHECK(disk(file) == bad);
    }

    // Sin .git, o si .git es un archivo (un worktree), solo se crea el de Moss.
    fs::remove_all(fixture.project.proy / ".git");
    fs::remove_all(fixture.project.proy / ".moss");
    REQUIRE_FALSE(add_local_rules(fixture.root, {"bash(ls)"}).has_value());
    CHECK(fs::exists(file));
    CHECK_FALSE(fs::exists(fixture.project.proy / ".git"));

    // Por un enlace, nada.
    fs::remove_all(fixture.project.proy / ".moss");
    project_root_test::symlink_or_skip(fixture.project.outside, fixture.project.proy / ".moss");
    CHECK(add_local_rules(fixture.root, {"bash(ls)"}).has_value());
    CHECK_FALSE(fs::exists(fixture.project.outside / "settings.local.json"));
}
