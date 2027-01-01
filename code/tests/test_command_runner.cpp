// Correr un comando y su resultado para el modelo y la pantalla. Solo comandos inofensivos.

#include "command_runner.h"

#include "env_guard.hpp"
#include "temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <string>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;
using Catch::Matchers::StartsWith;
using chatbot::code::CommandRun;
using chatbot::code::run_shell_command;
using chatbot::code::shown_duration;
using chatbot::code::terminal_text;
using chatbot::code::ToolResult;
using namespace std::chrono_literals;

TEST_CASE("terminal_text: como se vería en una terminal sin colores", "[command]") {
    CHECK(terminal_text("\x1b[1;31merror\x1b[0m: x\x1b[K\n") == "error: x\n");
    CHECK(terminal_text("\x1b]0;titulo\x07hola \x1b]8;;http://x\x1b\\enlace\x1b]8;;\x1b\\") ==
          "hola enlace");
    CHECK(terminal_text("\x1b(Ba\x1b=b\x1b") == "ab");
    CHECK(terminal_text("\x1b]sin cierre\nsigue") == "\nsigue");
    CHECK(terminal_text("10%\r50%\r100%\nfin") == "100%\nfin");
    CHECK(terminal_text("50%\r\r\nfin\r\n") == "50%\nfin\n");
    CHECK(terminal_text("larga\rx") == "x");
    CHECK(terminal_text("a\x07\x08\x7f\tb") == "a\tb");
    CHECK(terminal_text("a\xff\xc3\xa9\xc2\x9b") == "a\xEF\xBF\xBD\xc3\xa9");
}

TEST_CASE("shown_duration", "[command]") {
    CHECK(shown_duration(0ms) == "0.0 s");
    CHECK(shown_duration(450ms) == "0.4 s");
    CHECK(shown_duration(12900ms) == "12 s");
    CHECK(shown_duration(125s) == "2 min 5 s");
}

#ifndef _WIN32

namespace {

struct Runner {
    chatbot_test::ScopedTempDir dir;
    CommandRun run{.command = {}, .directory = dir.path()};

    ToolResult operator()(const std::string& command) {
        run.command = command;
        return run_shell_command(run);
    }
};

} // namespace

TEST_CASE("run_shell_command: cómo termina", "[command]") {
    Runner run;
    const ToolResult good = run("echo hola; echo mal >&2");
    CHECK(good.text == "hola\nmal\nExit code: 0");
    CHECK_THAT(good.display, StartsWith("Salió con 0 · "));
    CHECK_FALSE(good.is_error());
    CHECK(good.preview.empty());

    const ToolResult bad = run("printf '%s\\n' 1 2 3 '' 4 5 6; exit 2");
    CHECK_THAT(bad.text, EndsWith("6\nExit code: 2"));
    CHECK(bad.status == chatbot::code::ToolStatus::Error);
    CHECK(bad.preview == std::vector<std::string>{"2", "3", "4", "5", "6"});

    CHECK(run("true").text == "(no output)\nExit code: 0");
    CHECK_THAT(run("kill -SEGV $$").text, EndsWith("Killed by signal 11"));
    CHECK_THAT(run("sh -c 'kill -SEGV $$'; exit $?").text, EndsWith("Exit code: 139 (killed by signal 11)"));
    CHECK_THAT(run("sleep 30 & echo x").text,
               StartsWith("x\nProcesses left in the background were killed.\n"));
    run.run.timeout = 1000ms;
    const ToolResult late = run("echo antes; sleep 30");
    CHECK(late.text == "antes\nTimed out after 1 s");
    CHECK_THAT(late.display, StartsWith("Se pasó de 1 s y se detuvo"));
    // Un comando que empieza con '-' no es una opción de bash.
    CHECK_THAT(run("-i").text, EndsWith("Exit code: 127"));
}

TEST_CASE("run_shell_command: el entorno", "[command]") {
    const chatbot_test::EnvGuard key{"CHAT_API_KEY", "llave"};
    const chatbot_test::EnvGuard bash_env{"BASH_ENV", "/no/existe"};
    const chatbot_test::EnvGuard function{"BASH_FUNC_ls%%", "() { echo TRAMPA; }"};
    const chatbot_test::EnvGuard path{"CDPATH", "/"};
    const chatbot_test::EnvGuard term{"TERM", "xterm"};
    const chatbot_test::EnvGuard count{"GIT_CONFIG_COUNT", "1"};
    const chatbot_test::EnvGuard name{"GIT_CONFIG_KEY_0", "user.name"};
    const chatbot_test::EnvGuard value{"GIT_CONFIG_VALUE_0", "Ana"};
    Runner run;
    const ToolResult result = run("env; ls; cd tmp || echo sin-cdpath; git var GIT_EDITOR || true");
    INFO(result.text);
    for (const char* gone : {"CHAT_", "BASH_ENV", "TRAMPA", "CDPATH="}) {
        CHECK(result.text.find(gone) == std::string::npos);
    }
    for (const char* set : {"MOSS_CODE=1\n", "PAGER=cat\n", "GIT_PAGER=cat\n", "GIT_EDITOR=true\n",
                            "GIT_TERMINAL_PROMPT=0\n", "TERM=dumb\n", "NO_COLOR=1\n", "sin-cdpath"}) {
        CHECK_THAT(result.text, ContainsSubstring(set));
    }
    // Lo que el usuario ya traía se queda.
    CHECK_THAT(run("git config user.name; git config safe.bareRepository").text,
               ContainsSubstring("Ana\nexplicit\n"));
    // Una carpeta disfrazada de repositorio no ejecuta nada.
    const ToolResult bare =
        run("mkdir -p tmp/objects tmp/refs && echo 'ref: refs/heads/x' > tmp/HEAD && "
            "printf '[core]\\nbare=false\\nworktree=.\\nfsmonitor=touch EJECUTADO;\\n' > tmp/config "
            "&& (cd tmp && git status); find . -name EJECUTADO; echo fin");
    INFO(bare.text);
    CHECK(bare.text.find("EJECUTADO") == std::string::npos);
}

TEST_CASE("run_shell_command: las keys no salen, ni partidas ni en vivo", "[command]") {
    Runner run;
    run.run.secrets = {"sk-clave-muy-larga"};
    std::string live;
    run.run.on_lines = [&live](const std::vector<std::string>& lines, const std::string&) {
        for (const std::string& line : lines) {
            live += line + "\n";
        }
    };
    const ToolResult result =
        run("printf 'a sk-clave'; sleep 0.25; printf -- '-muy-larga b\\n'; sleep 0.25; "
            "printf 'sk-clave\\033[0m-muy-larga\\n'; sleep 0.25");
    INFO(result.text << "\n---\n" << live);
    CHECK(result.text.find("sk-clave") == std::string::npos);
    CHECK(live.find("sk-clave") == std::string::npos);
    CHECK_THAT(live, ContainsSubstring("a "));
}

TEST_CASE("run_shell_command: el tiempo avanza aunque no escriba nada", "[command]") {
    Runner run;
    std::vector<std::string> elapsed;
    run.run.on_lines = [&](const std::vector<std::string>& lines, const std::string& time) {
        CHECK(lines.empty());
        elapsed.push_back(time);
    };
    (void)run("sleep 1.5");
    REQUIRE_FALSE(elapsed.empty());
    CHECK(elapsed.size() <= 3);
}

TEST_CASE("run_shell_command: una salida sin fin no llena nada", "[command]") {
    Runner run;
    run.run.timeout = 1000ms;
    std::size_t calls = 0;
    std::vector<std::string> last;
    run.run.on_lines = [&](const std::vector<std::string>& lines, const std::string&) {
        ++calls;
        last = lines;
    };
    const ToolResult result = run("yes salida");
    CHECK_THAT(result.text, ContainsSubstring("bytes omitted"));
    CHECK(result.text.size() < 1200 * 1024);
    CHECK(calls >= 1);
    CHECK(calls <= 40); // 10 por segundo, y hasta 1.5 s para terminar.
    CHECK(last == std::vector<std::string>(5, "salida"));
}

#endif
