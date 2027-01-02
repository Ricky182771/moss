// La línea de comandos de moss: argumentos y búsqueda del addon (las
// funciones puras; el exec real lo prueba addon_launcher.cmake).

#include "addon_launcher.h"

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using chatbot::cli::CommandLine;
using chatbot::cli::find_addon_executable;
using chatbot::cli::parse_command_line;

const chatbot::addon_settings::AddonInfo& telegram() {
    return *chatbot::addon_settings::find_addon("telegram");
}

} // namespace

TEST_CASE("línea de comandos: interfaz, ayuda, versión, addon y error de uso", "[addons][lanzador]") {
    CHECK(parse_command_line({}).kind == CommandLine::Kind::Interface);
    CHECK(parse_command_line({"--help"}).kind == CommandLine::Kind::Help);
    CHECK(parse_command_line({"-h"}).kind == CommandLine::Kind::Help);
    CHECK(parse_command_line({"--help", "telegram"}).kind == CommandLine::Kind::Usage);

    const CommandLine addon = parse_command_line({"telegram", "--help", "a b", ""});
    REQUIRE(addon.kind == CommandLine::Kind::Addon);
    CHECK(addon.addon == &telegram());
    CHECK(addon.arguments == std::vector<std::string>{"--help", "a b", ""});

    const CommandLine unknown = parse_command_line({"Telegram"});
    CHECK(unknown.kind == CommandLine::Kind::Usage);
    CHECK(unknown.problem == "argumento desconocido: Telegram");
    CHECK(parse_command_line({"--version"}).kind == CommandLine::Kind::Version);
    CHECK(parse_command_line({"--version", "telegram"}).kind == CommandLine::Kind::Usage);
}

TEST_CASE("línea de comandos: moss code [carpeta] -p texto", "[lanzador][code]") {
    using Kind = CommandLine::Kind;
    const CommandLine bare = parse_command_line({"code"});
    CHECK(bare.kind == Kind::Code);
    CHECK(bare.folder.empty());
    CHECK_FALSE(bare.prompt.has_value());

    const CommandLine prompt = parse_command_line({"code", "-p", "qué hay aquí"});
    CHECK(prompt.kind == Kind::Code);
    CHECK(prompt.folder.empty());
    CHECK(prompt.prompt == "qué hay aquí");

    // La carpeta va antes o después de -p con su texto.
    for (const std::vector<std::string>& args : {std::vector<std::string>{"code", "/tmp/p", "-p", "x"},
                                                  std::vector<std::string>{"code", "-p", "x", "/tmp/p"}}) {
        const CommandLine line = parse_command_line(args);
        CHECK(line.kind == Kind::Code);
        CHECK(line.folder == "/tmp/p");
        CHECK(line.prompt == "x");
    }
    CHECK(parse_command_line({"code", "/tmp/p"}).folder == "/tmp/p");
    // El texto de -p puede empezar con guion.
    CHECK(parse_command_line({"code", "-p", "--version"}).prompt == "--version");

    const auto problem = [](const std::vector<std::string>& args) {
        const CommandLine line = parse_command_line(args);
        REQUIRE(line.kind == Kind::Usage);
        return line.problem;
    };
    CHECK(problem({"code", "-p"}) == "-p necesita un texto.");
    CHECK(problem({"code", "/tmp/p", "-p"}) == "-p necesita un texto.");
    CHECK(problem({"code", "-p", ""}) == "el texto de -p está vacío.");
    CHECK(problem({"code", "-p", "  \n"}) == "el texto de -p está vacío.");
    CHECK(problem({"code", "-p", "a", "-p", "b"}) == "-p solo puede ir una vez.");
    CHECK(problem({"code", "a", "b"}) == "code lleva una sola carpeta.");
    CHECK(problem({"code", "--seguir"}) == "opción desconocida para code: --seguir");
    CHECK(problem({"code", ""}) == "la carpeta de code está vacía.");

    // Lo demás no cambia.
    CHECK(parse_command_line({"telegram", "code"}).kind == Kind::Addon);
    CHECK(parse_command_line({"--help"}).kind == Kind::Help);
    CHECK(parse_command_line({"--version"}).kind == Kind::Version);
    CHECK(parse_command_line({"Code"}).kind == Kind::Usage);
}

TEST_CASE("línea de comandos: el addon junto a moss, luego PATH; portable sin PATH",
          "[addons][lanzador]") {
    std::set<std::string> executables;
    std::vector<std::string> searched;
    const auto is_executable = [&](const std::string& path) { return executables.count(path) > 0; };
    const auto search = [&](std::string_view program) -> std::optional<std::string> {
        searched.emplace_back(program);
        return "/usr/bin/" + std::string{program};
    };

    executables.insert("/opt/app/moss-telegram");
    CHECK(find_addon_executable(telegram(), "/opt/app", false, is_executable, search) ==
          "/opt/app/moss-telegram");
    CHECK(searched.empty());

    executables.clear();
    CHECK(find_addon_executable(telegram(), "/opt/app", false, is_executable, search) ==
          "/usr/bin/moss-telegram");
    CHECK(searched == std::vector<std::string>{"moss-telegram"});

    searched.clear();
    CHECK(find_addon_executable(telegram(), "/opt/app", true, is_executable, search) ==
          std::nullopt);
    CHECK(searched.empty());
}

TEST_CASE("línea de comandos: mensajes y ayuda", "[addons][lanzador]") {
    CHECK(chatbot::cli::addon_not_found_message(telegram(), false) ==
          "No encontré moss-telegram junto a moss ni en el PATH.");
    CHECK(chatbot::cli::addon_not_found_message(telegram(), true) ==
          "No encontré moss-telegram junto a moss.");

    const auto found = [](const chatbot::addon_settings::AddonInfo&) {
        return std::optional<std::string>{"/opt/app/moss-telegram"};
    };
    const auto missing = [](const chatbot::addon_settings::AddonInfo&) {
        return std::optional<std::string>{};
    };
    const std::string installed = chatbot::cli::usage_text(chatbot::Os::Posix, false, found);
    CHECK(installed.find("telegram  Telegram: instalado en /opt/app/moss-telegram\n") !=
          std::string::npos);
    CHECK(chatbot::cli::usage_text(chatbot::Os::Posix, false, missing)
              .find("no instalado (copia moss-telegram junto a moss o en el PATH)") !=
          std::string::npos);
    CHECK(chatbot::cli::usage_text(chatbot::Os::Posix, true, missing)
              .find("no instalado (copia moss-telegram junto a moss)") != std::string::npos);

    CHECK(installed.find("moss code [carpeta] -p <texto>") != std::string::npos);
    CHECK(installed.find("moss code [carpeta]        Moss Code:") != std::string::npos);

    bool searched = false;
    const std::string windows = chatbot::cli::usage_text(
        chatbot::Os::Windows, false, [&](const chatbot::addon_settings::AddonInfo&) {
            searched = true;
            return std::optional<std::string>{};
        });
    CHECK_FALSE(searched);
    CHECK(windows.find("Los addons todavía no están disponibles en Windows.") !=
          std::string::npos);
    CHECK(windows.find("moss code [carpeta] -p <texto>") != std::string::npos);
}

TEST_CASE("línea de comandos: --modo y --sin-preguntar", "[lanzador][code]") {
    using Kind = CommandLine::Kind;
    CHECK(parse_command_line({"code"}).mode.empty());
    CHECK(parse_command_line({"code", "--modo", "plan", "-p", "x"}).mode == "plan");
    CHECK(parse_command_line({"code", "--sin-preguntar", "/tmp/p"}).no_questions);
    CHECK(parse_command_line({"code", "/tmp/p", "--continuar"}).resume);
    CHECK_FALSE(parse_command_line({"code"}).resume);
    for (const std::vector<std::string>& args :
         {std::vector<std::string>{"code", "--modo"}, {"code", "--modo", "todo"},
          {"code", "--modo", "sin-preguntar"}, {"code", "--modo", "plan", "--modo", "plan"},
          {"code", "--modo", "plan", "--sin-preguntar"},
          {"code", "--sin-preguntar", "--modo", "preguntar"}}) {
        CHECK(parse_command_line(args).kind == Kind::Usage);
    }
}
