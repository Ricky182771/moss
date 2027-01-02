// La línea de comandos de moss (las funciones puras; el ejecutable real lo
// prueba command_line.cmake).

#include "command_line.h"

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <vector>

namespace {

using chatbot::cli::CommandLine;
using chatbot::cli::parse_command_line;

} // namespace

TEST_CASE("línea de comandos: interfaz, ayuda, versión y error de uso", "[lanzador]") {
    CHECK(parse_command_line({}).kind == CommandLine::Kind::Interface);
    CHECK(parse_command_line({"--help"}).kind == CommandLine::Kind::Help);
    CHECK(parse_command_line({"-h"}).kind == CommandLine::Kind::Help);
    CHECK(parse_command_line({"--help", "code"}).kind == CommandLine::Kind::Usage);

    const CommandLine unknown = parse_command_line({"otro"});
    CHECK(unknown.kind == CommandLine::Kind::Usage);
    CHECK(unknown.problem == "argumento desconocido: otro");
    CHECK(parse_command_line({"--version"}).kind == CommandLine::Kind::Version);
    CHECK(parse_command_line({"--version", "code"}).kind == CommandLine::Kind::Usage);

    const std::string usage = chatbot::cli::usage_text();
    CHECK(usage.find("moss code [carpeta] -p <texto>") != std::string::npos);
    CHECK(usage.find("moss code [carpeta]        Moss Code:") != std::string::npos);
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
    CHECK(parse_command_line({"otro", "code"}).kind == Kind::Usage);
    CHECK(parse_command_line({"--help"}).kind == Kind::Help);
    CHECK(parse_command_line({"--version"}).kind == Kind::Version);
    CHECK(parse_command_line({"Code"}).kind == Kind::Usage);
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
