// Programas externos (child_process.h): salida capturada, stdin, tope de tiempo y
// búsqueda en PATH. Lanzan /bin/sh y programas de coreutils; solo POSIX
// (en Windows run_process no lanza nada).

#include "chatbot/child_process.h"

#include "chatbot/platform.h"

#include "env_guard.hpp"
#include "performance.hpp"
#include "temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

using chatbot::process::CommandOptions;
using chatbot::process::CommandResult;
using chatbot::process::find_in_path;
using chatbot::process::ProcessOptions;
using chatbot::process::ProcessResult;
using chatbot::process::run_command;
using chatbot::process::run_process;
using namespace std::chrono_literals;

TEST_CASE("run_process: en Windows no lanza nada", "[process]") {
    if (chatbot::current_os() != chatbot::Os::Windows) {
        SKIP("solo Windows");
    }
    CHECK(run_process({"cmd", "/c", "echo"}).status == ProcessResult::Status::Failed);
    CHECK(run_command({"cmd", "/c", "echo"}, {}).status == CommandResult::Status::Failed);
    CHECK_FALSE(chatbot::process::commands_supported());
    CHECK_FALSE(find_in_path("cmd").has_value());
}

#ifndef _WIN32

TEST_CASE("run_process: stdout, stderr y código de salida", "[process]") {
    const ProcessResult result =
        run_process({"/bin/sh", "-c", "printf 'hola\\nadios'; printf 'mal' >&2; exit 3"});
    CHECK(result.status == ProcessResult::Status::Exited);
    CHECK(result.exit_code == 3);
    CHECK_FALSE(result.ok());
    CHECK(result.out == "hola\nadios");
    CHECK(result.err == "mal");

    const ProcessResult fine = run_process({"true"});
    CHECK(fine.ok());
    CHECK(fine.out.empty());
}

TEST_CASE("run_process: los argumentos van tal cual, sin shell", "[process]") {
    const ProcessResult result = run_process({"printf", "%s|", "a b", "$HOME", "*", "'q'"});
    REQUIRE(result.ok());
    CHECK(result.out == "a b|$HOME|*|'q'|");
}

TEST_CASE("run_process: no hereda descriptores, como el de D-Bus", "[process]") {
    const int leaked = ::fcntl(STDERR_FILENO, F_DUPFD, 50); // Sin O_CLOEXEC.
    REQUIRE(leaked >= 50);
    const ProcessResult result = run_process({"ls", "/proc/self/fd"});
    ::close(leaked);
    CHECK(result.out == "0\n1\n2\n3\n"); // El 3 es la carpeta que lista ls.
}

TEST_CASE("run_process: el texto llega por stdin", "[process]") {
    ProcessOptions options;
    const std::string big(300 * 1024, 'x'); // Más que el búfer de un pipe.
    options.input = big;
    const ProcessResult result = run_process({"wc", "-c"}, options);
    REQUIRE(result.ok());
    CHECK(result.input_written);
    CHECK(std::stoul(result.out) == big.size());

    // Un hijo que no lee stdin: no tumba a la app (SIGPIPE) y lo dice.
    const ProcessResult ignored = run_process({"true"}, options);
    CHECK(ignored.status == ProcessResult::Status::Exited);
    CHECK_FALSE(ignored.input_written);
}

TEST_CASE("run_process: sin capturar, la salida va a /dev/null", "[process]") {
    ProcessOptions options;
    options.capture_output = false;
    const ProcessResult result = run_process({"/bin/sh", "-c", "echo hola; echo mal >&2"}, options);
    CHECK(result.ok());
    CHECK(result.out.empty());
    CHECK(result.err.empty());
}

TEST_CASE("run_process: un programa que no termina se mata al pasar el tope", "[process]") {
    ProcessOptions options;
    options.timeout = 300ms;
    const auto started = std::chrono::steady_clock::now();
    const ProcessResult result = run_process({"sleep", "30"}, options);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(result.status == ProcessResult::Status::TimedOut);
    CHECK(elapsed >= 300ms);
    CHECK(elapsed < 5s);
}

TEST_CASE("run_process: al cancelar se mata el programa", "[process]") {
    // El segundo ignora SIGTERM: le llega SIGKILL tras la gracia.
    for (const std::vector<std::string>& argv :
         {std::vector<std::string>{"sleep", "60"},
          std::vector<std::string>{"/bin/sh", "-c", "trap '' TERM; while :; do :; done"}}) {
        INFO(argv.back());
        chatbot::CancelToken cancel;
        ProcessOptions options;
        options.timeout = 30s;
        options.cancel = &cancel;
        std::thread canceller{[&cancel] {
            std::this_thread::sleep_for(100ms);
            cancel.cancel();
        }};
        const auto started = std::chrono::steady_clock::now();
        const ProcessResult result = run_process(argv, options);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        canceller.join();
        const double ms = std::chrono::duration<double, std::milli>(elapsed).count();
        WARN("cancelar run_process: " << ms << " ms");
        CHECK(result.status == ProcessResult::Status::Cancelled);
        CHECK_FALSE(result.ok());
        CHECK(elapsed < 1s);
    }
}

TEST_CASE("run_process: regresa cuando el hijo sale aunque un nieto tenga la salida",
          "[process]") {
    ProcessOptions options;
    options.timeout = 10s;
    const auto started = std::chrono::steady_clock::now();
    const ProcessResult result = run_process({"/bin/sh", "-c", "sleep 3 & echo listo"}, options);
    CHECK(result.ok());
    CHECK(result.out == "listo\n");
    CHECK(std::chrono::steady_clock::now() - started < 2s);
}

TEST_CASE("run_process: no existe el programa", "[process]") {
    CHECK(run_process({"programa-que-no-existe-moss"}).status ==
          ProcessResult::Status::NotFound);
    CHECK(run_process({"/no/existe/x"}).status == ProcessResult::Status::NotFound);
    CHECK(run_process({}).status == ProcessResult::Status::Failed);
}

TEST_CASE("run_process: guarda hasta kMaxProcessOutput", "[process]") {
    const ProcessResult result =
        run_process({"head", "-c", std::to_string(chatbot::process::kMaxProcessOutput + 5000),
                     "/dev/zero"});
    CHECK(result.ok());
    CHECK(result.out.size() == chatbot::process::kMaxProcessOutput);
}

TEST_CASE("run_process: el entorno del hijo se puede ajustar", "[process]") {
    const chatbot_test::EnvGuard key{"MOSS_PRUEBA_KEY", "secreto"};
    const chatbot_test::EnvGuard other{"MOSS_PRUEBA_OTRA", "otra"};
    const chatbot_test::EnvGuard kept{"PRUEBA_MOSS_QUEDA", "queda"};
    const chatbot_test::EnvGuard replaced{"MOSS_PRUEBA_LC", "es_MX"};
    const std::vector<std::string> show{
        "/bin/sh", "-c",
        "printf '%s|%s|%s|%s|%s' \"${MOSS_PRUEBA_KEY-x}\" \"${MOSS_PRUEBA_OTRA-x}\" "
        "\"${PRUEBA_MOSS_QUEDA-x}\" \"${MOSS_PRUEBA_LC-x}\" \"${MOSS_PRUEBA_NUEVA-x}\""};

    // Sin opciones, hereda todo como antes.
    const ProcessResult inherited = run_process(show);
    REQUIRE(inherited.ok());
    CHECK(inherited.out == "secreto|otra|queda|es_MX|x");

    ProcessOptions options;
    options.env_remove_prefixes = {"MOSS_PRUEBA_"};
    options.env_set = {{"MOSS_PRUEBA_LC", "C"}, {"MOSS_PRUEBA_NUEVA", "nueva"}};
    const ProcessResult adjusted = run_process(show, options);
    REQUIRE(adjusted.ok());
    // Quitadas por prefijo (salvo las que se ponen), la de otro prefijo queda y las puestas se ven.
    CHECK(adjusted.out == "x|x|queda|C|nueva");

    // Solo poner: lo demás se hereda.
    ProcessOptions only_set;
    only_set.env_set = {{"MOSS_PRUEBA_NUEVA", "nueva"}};
    const ProcessResult added = run_process(show, only_set);
    REQUIRE(added.ok());
    CHECK(added.out == "secreto|otra|queda|es_MX|nueva");

    // PATH sigue sirviendo para buscar el programa.
    CHECK(run_process({"true"}, options).ok());
}

TEST_CASE("find_in_path: la ruta completa del programa", "[process]") {
    const auto sh = find_in_path("sh");
    REQUIRE(sh.has_value());
    CHECK(std::filesystem::path{*sh}.is_absolute());
    CHECK(std::filesystem::path{*sh}.filename() == "sh");
    CHECK_FALSE(find_in_path("programa-que-no-existe-moss").has_value());
    CHECK_FALSE(find_in_path("bin/sh").has_value()); // Con '/' no se busca.
    CHECK_FALSE(find_in_path("").has_value());
}

namespace {

/// Cambia la carpeta actual mientras vive y la restaura aunque falle la prueba.
class ScopedCurrentPath {
public:
    explicit ScopedCurrentPath(const std::filesystem::path& path)
        : previous_{std::filesystem::current_path()} {
        std::filesystem::current_path(path);
    }
    ~ScopedCurrentPath() {
        std::error_code ignored;
        std::filesystem::current_path(previous_, ignored);
    }
    ScopedCurrentPath(const ScopedCurrentPath&) = delete;
    ScopedCurrentPath& operator=(const ScopedCurrentPath&) = delete;

private:
    std::filesystem::path previous_;
};

void write_fake_program(const std::filesystem::path& path) {
    std::ofstream{path} << "#!/bin/sh\nexit 0\n";
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
}

} // namespace

TEST_CASE("find_in_path: salta las entradas vacías y relativas del PATH", "[process]") {
    // Un rg plantado en la carpeta actual (el proyecto en moss code) nunca se encuentra.
    const chatbot_test::ScopedTempDir dir;
    std::filesystem::create_directory(dir.path() / "bin");
    write_fake_program(dir.path() / "rg");
    write_fake_program(dir.path() / "bin" / "rg");
    const ScopedCurrentPath cwd{dir.path()};

    for (const char* path : {".:/usr/bin", ":/usr/bin", "/usr/bin:", "bin:/usr/bin"}) {
        INFO(path);
        const chatbot_test::EnvGuard guard{"PATH", path};
        const auto found = find_in_path("rg");
        CHECK((!found || found->starts_with("/usr/bin/")));
    }
}

// --- run_command: los comandos de Moss Code ---

namespace {

CommandResult bash(const std::string& script, const CommandOptions& options = {}) {
    return run_command({"/bin/bash", "-c", script}, options);
}

/// Espera a que file tenga una línea completa (los PID que escribe un script). Hasta 10 s, por si
/// la máquina está cargada.
std::string wait_for_line(const std::filesystem::path& file) {
    for (int i = 0; i < 1000; ++i) {
        std::ifstream in{file};
        std::string line;
        if (std::getline(in, line) && !in.eof()) {
            return line;
        }
        std::this_thread::sleep_for(10ms);
    }
    return {};
}

/// true si los procesos de pids ("12 34") ya no existen o son zombis; espera hasta 5 s.
bool all_dead(const std::string& pids) {
    std::istringstream list{pids};
    std::string pid;
    while (list >> pid) {
        bool alive = true;
        for (int i = 0; i < 500 && alive; ++i) {
            std::ifstream stat{"/proc/" + pid + "/stat"};
            std::string text;
            std::getline(stat, text);
            const std::size_t name_end = text.rfind(')');
            alive = name_end != std::string::npos && text.substr(name_end + 2, 1) != "Z";
            if (alive) {
                std::this_thread::sleep_for(10ms);
            }
        }
        if (alive) {
            return false;
        }
    }
    return !pids.empty();
}

} // namespace

TEST_CASE("run_command: salida junta en orden, código y carpeta", "[command]") {
    const chatbot_test::ScopedTempDir dir;
    CommandOptions options;
    options.directory = std::filesystem::canonical(dir.path()).string();
    std::string pieces;
    options.on_output = [&pieces](std::string_view piece) { pieces += piece; };
    const CommandResult result =
        bash("echo uno; echo dos >&2; echo tres; printf '\\xff\\x00z'; pwd; exit 7", options);
    CHECK(result.status == CommandResult::Status::Exited);
    CHECK(result.exit_code == 7);
    const std::string expected =
        "uno\ndos\ntres\n" + std::string{"\xff\0z", 3} + options.directory + "\n";
    CHECK(result.head == expected); // También bytes que no son UTF-8.
    CHECK(result.tail.empty());
    CHECK(result.dropped == 0);
    CHECK_FALSE(result.background_left);
    CHECK(pieces == expected);
    CHECK(run_command({"/no/existe/x"}, {}).status == CommandResult::Status::NotFound);
    options.directory = "/no/existe";
    CHECK(bash("echo x", options).status == CommandResult::Status::Failed);
}

TEST_CASE("run_command: muerto por una señal", "[command]") {
    const CommandResult result = bash("kill -SEGV $$");
    CHECK(result.status == CommandResult::Status::Signaled);
    CHECK(result.signal == SIGSEGV);
}

TEST_CASE("run_command: sin terminal, stdin vacío y sin descriptores heredados", "[command]") {
    // En su propia sesión y sin terminal de control (campos 6 y 7 de stat).
    const CommandResult session = bash("read -r _ _ _ _ _ sid tty _ < /proc/$$/stat; "
                                       "[ $sid = $$ ] && echo \"propia $tty\"");
    CHECK(session.head == "propia 0\n");
    const CommandResult tty = bash("exec 3</dev/tty");
    CHECK(tty.status == CommandResult::Status::Exited);
    CHECK(tty.exit_code != 0);
    CHECK(bash("cat; echo fin").head == "fin\n");

    // Uno sin O_CLOEXEC, como el que podría dejar cualquier biblioteca.
    const int leaked = ::fcntl(STDERR_FILENO, F_DUPFD, 50);
    REQUIRE(leaked >= 50);
    const CommandResult fds = bash("exec ls /proc/self/fd");
    ::close(leaked);
    CHECK(fds.head == "0\n1\n2\n3\n"); // El 3 es la carpeta que lista ls.
}

TEST_CASE("run_command: el tiempo y la cancelación matan al hijo y al nieto", "[command]") {
    const chatbot_test::ScopedTempDir dir;
    CommandOptions options;
    options.directory = dir.string();
    const std::string script = "(sleep 300 & echo $! > nieto; wait) & "
                               "while [ ! -s nieto ]; do sleep 0.01; done; "
                               "echo antes; echo $$ $! $(cat nieto) > pids; wait";
    SECTION("tiempo") {
        options.timeout = 2500ms;
        const CommandResult result = bash(script, options);
        CHECK(result.status == CommandResult::Status::TimedOut);
        CHECK(all_dead(wait_for_line(dir.path() / "pids")));
    }
    SECTION("cancelar") {
        chatbot::CancelToken cancel;
        options.cancel = &cancel;
        std::string pids;
        std::chrono::steady_clock::time_point cancelled;
        std::thread canceller{[&] {
            pids = wait_for_line(dir.path() / "pids");
            cancelled = std::chrono::steady_clock::now();
            cancel.cancel();
        }};
        const CommandResult result = bash(script, options);
        canceller.join();
        chatbot_test::report_latency("cancelar un comando",
                                     std::chrono::steady_clock::now() - cancelled);
        CHECK(result.status == CommandResult::Status::Cancelled);
        CHECK(result.head == "antes\n");
        CHECK(all_dead(pids));
    }
}

TEST_CASE("run_command: un script que ignora SIGTERM", "[command]") {
    const chatbot_test::ScopedTempDir dir;
    chatbot::CancelToken cancel;
    CommandOptions options;
    options.directory = dir.string();
    const bool kill = GENERATE(false, true);
    (kill ? options.kill : options.cancel) = &cancel;
    std::string pids;
    std::chrono::steady_clock::time_point cancelled;
    std::thread canceller{[&] {
        pids = wait_for_line(dir.path() / "pids");
        cancelled = std::chrono::steady_clock::now();
        cancel.cancel();
    }};
    const CommandResult result =
        bash("trap '' TERM; echo $$ > pids; while :; do sleep 0.05; done", options);
    canceller.join();
    const auto elapsed = std::chrono::steady_clock::now() - cancelled;
    CHECK(result.status == CommandResult::Status::Cancelled);
    CHECK(all_dead(pids));
    chatbot_test::report_latency(kill ? "matar un comando al cerrar" : "cancelar uno terco",
                                 elapsed);
    if (!kill) {
        CHECK(elapsed >= 1400ms); // Tuvo su tiempo para salir.
    }
}

TEST_CASE("run_command: lo que queda en segundo plano se mata", "[command]") {
    const chatbot_test::ScopedTempDir dir;
    CommandOptions options;
    options.directory = dir.string();
    // Con la salida abierta, con la salida a otra parte y en otro grupo de la misma sesión.
    const std::string script =
        GENERATE(as<std::string>{}, "sleep 300 & echo $! > pids; echo listo",
                 "sleep 300 > /dev/null 2>&1 & echo $! > pids; echo listo",
                 "set -m; sleep 300 & echo $! > pids; echo listo",
                 // Uno en otro grupo que crea procesos sin parar.
                 "set -m; (while :; do sleep 300 & done) & echo $! > pids; echo listo");
    INFO(script);
    const auto started = std::chrono::steady_clock::now();
    const CommandResult result = bash(script, options);
    chatbot_test::report_latency("comando con segundo plano",
                                 std::chrono::steady_clock::now() - started);
    CHECK(result.status == CommandResult::Status::Exited);
    CHECK(result.exit_code == 0);
    CHECK(result.head == "listo\n");
    CHECK(result.background_left);
    CHECK(all_dead(wait_for_line(dir.path() / "pids")));
}

TEST_CASE("run_command: un nieto con setsid se escapa, pero no lo cuelga", "[command]") {
    const chatbot_test::ScopedTempDir dir;
    CommandOptions options;
    options.directory = dir.string();
    const auto started = std::chrono::steady_clock::now();
    const CommandResult result =
        bash("setsid sh -c 'echo $$ > pids; exec sleep 20' & "
             "while [ ! -s pids ]; do sleep 0.01; done; echo listo",
             options);
    chatbot_test::report_latency("comando con un nieto que se escapa",
                                 std::chrono::steady_clock::now() - started);
    CHECK(result.status == CommandResult::Status::Exited);
    CHECK(result.head == "listo\n");
    CHECK(result.background_left);
    const std::string pid = wait_for_line(dir.path() / "pids");
    REQUIRE_FALSE(pid.empty());
    CHECK(::kill(std::stoi(pid), SIGKILL) == 0); // La guía lo dice: sin bwrap no se persigue.
}

TEST_CASE("run_command: la salida enorme se acota y guarda el principio y el final", "[command]") {
    using chatbot::process::kCommandKeep;
    const std::size_t lines = 400000;
    const CommandResult result = bash("echo inicio; yes 1234567 | head -n " +
                                      std::to_string(lines) + "; echo fin");
    REQUIRE(result.status == CommandResult::Status::Exited);
    CHECK(result.head.size() == kCommandKeep);
    CHECK(result.head.starts_with("inicio\n1234567\n"));
    CHECK(result.tail.size() == kCommandKeep);
    CHECK(result.tail.ends_with("1234567\nfin\n"));
    CHECK(result.dropped == 7 + lines * 8 + 4 - 2 * kCommandKeep);

    // Uno que no para de escribir no tapa el tiempo límite.
    CommandOptions options;
    options.timeout = 300ms;
    const auto started = std::chrono::steady_clock::now();
    const CommandResult endless = bash("yes", options);
    chatbot_test::report_latency("yes con tiempo límite",
                                 std::chrono::steady_clock::now() - started);
    CHECK(endless.status == CommandResult::Status::TimedOut);
    CHECK(endless.head.size() + endless.tail.size() <= 2 * kCommandKeep);
}

TEST_CASE("run_command: el entorno, con nombres exactos", "[command]") {
    const chatbot_test::EnvGuard env{"ENV", "uno"};
    const chatbot_test::EnvGuard other{"ENVIO", "dos"};
    CommandOptions options;
    options.env_remove_prefixes = {"ENV="};
    options.env_set = {{"MOSS_CODE", "1"}};
    CHECK(bash("echo ${ENV-x} ${ENVIO-x} $MOSS_CODE", options).head == "x dos 1\n");
}

#endif
