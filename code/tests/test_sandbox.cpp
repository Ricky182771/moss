// El aislamiento de los comandos: su configuración, los montajes y, con bwrap de verdad, lo que un
// comando aislado no puede hacer. Las de bwrap ([bwrap]) se saltan si no arranca aquí, salvo con
// CHATBOT_REQUIRE_BWRAP=1 (la CI), que lo vuelve un fallo.

#include "chatbot/code/sandbox.h"

#include "command_runner.h"
#include "sandbox_mounts.h"

#include "chatbot/child_process.h"
#include "env_guard.hpp"
#include "project_root_fixture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using Catch::Matchers::ContainsSubstring;
using chatbot::code::bwrap_arguments;
using chatbot::code::CommandRun;
using chatbot::code::find_mounts;
using chatbot::code::Isolation;
using chatbot::code::load_sandbox_settings;
using chatbot::code::LoadedSandbox;
using chatbot::code::ProjectRoot;
using chatbot::code::run_shell_command;
using chatbot::code::SandboxMode;
using chatbot::code::SandboxMounts;
using chatbot::code::SandboxProject;
using chatbot::code::SandboxSettings;
using chatbot::code::ToolResult;
using project_root_test::utf8;
using project_root_test::write_file;
namespace fs = std::filesystem;

namespace {

LoadedSandbox load_with(const chatbot_test::ScopedTempDir& temp, const std::string& sandbox) {
    const fs::path path = temp.path() / "moss" / "config.json";
    fs::create_directories(path.parent_path());
    write_file(path, "{\"code\": {\"sandbox\": " + sandbox + "}}");
    fs::create_directories(temp.path() / "home" / ".ssh");
    fs::create_directories(temp.path() / "home" / ".cache");
    return load_sandbox_settings(utf8(path), utf8(temp.path() / "home"));
}

/// Dónde está esta secuencia en args; npos si no está.
std::size_t position(const std::vector<std::string>& args, const std::vector<std::string>& wanted) {
    const auto found = std::search(args.begin(), args.end(), wanted.begin(), wanted.end());
    return found == args.end() ? std::string::npos
                               : static_cast<std::size_t>(found - args.begin());
}

} // namespace

TEST_CASE("sandbox: la configuración", "[sandbox]") {
    const chatbot_test::ScopedTempDir temp;
    const LoadedSandbox missing = load_sandbox_settings(utf8(temp.path() / "no.json"), "/home/x");
    CHECK(missing.settings.mode == SandboxMode::Auto);
    CHECK(missing.settings.network);
    CHECK(missing.settings.writable == std::vector<std::string>{"~/.cache/ccache"});
    CHECK(missing.warnings.empty());

    const LoadedSandbox good = load_with(
        temp, R"({"mode": "always", "network": false, "writable": ["~/.cache"], "hidden": ["~/x"]})");
    CHECK(good.settings.mode == SandboxMode::Always);
    CHECK_FALSE(good.settings.network);
    CHECK(good.settings.writable == std::vector<std::string>{"~/.cache"});
    CHECK(good.settings.hidden == std::vector<std::string>{"~/x"});
    CHECK(good.warnings.empty());
    CHECK(load_with(temp, R"({"mode": "off"})").settings.mode == SandboxMode::Off);

    // Lo que no se entiende nunca es "off", y avisa.
    for (const char* bad : {R"({"mode": "of"})", R"({"mode": "OFF"})", R"({"mode": false})",
                            R"({"mode": null})", "false", "\"off\"", "[]"}) {
        INFO(bad);
        const LoadedSandbox loaded = load_with(temp, bad);
        CHECK(loaded.settings.mode == SandboxMode::Auto);
        CHECK(loaded.warnings.size() == 1);
    }
    const LoadedSandbox network = load_with(temp, R"({"network": "no"})");
    CHECK_FALSE(network.settings.network);
    CHECK(network.warnings.size() == 1);
    CHECK(load_with(temp, R"({"hidden": "x"})").warnings.size() == 1);
    CHECK(load_with(temp, R"({"hidden": ["relativa", 3]})").settings.hidden.empty());
    CHECK(load_with(temp, R"({"otra": 1})").warnings.size() == 1);
}

TEST_CASE("sandbox: writable no puede abrir lo que se tapa", "[sandbox]") {
    const chatbot_test::ScopedTempDir temp;
    const std::string home = utf8(temp.path() / "home");
    for (const std::string& bad :
         {std::string{"~"}, std::string{"~/"}, std::string{"~/.ssh"}, std::string{"~/.ssh/x"},
          std::string{"~/.cache/.."}, utf8(temp.path().root_path()), utf8(temp.path()),
          utf8(temp.path() / "moss")}) {
        INFO(bad);
        const LoadedSandbox loaded =
            load_with(temp, nlohmann::json{{"writable", {bad, "~/.cache"}}}.dump());
        CHECK(loaded.settings.writable == std::vector<std::string>{"~/.cache"});
        CHECK(loaded.warnings.size() == 1);
    }
    CHECK(load_with(temp, R"({"hidden": ["~/.cache/x"], "writable": ["~/.cache"]})")
              .settings.writable.empty());
    project_root_test::symlink_or_skip(temp.path() / "home" / ".ssh", temp.path() / "home" / "enlace");
    CHECK(load_with(temp, R"({"writable": ["~/enlace"]})").settings.writable.empty());
#ifndef _WIN32
    // Ni donde se buscan los programas.
    const std::string folder = utf8(temp.path() / "home" / ".cargo" / "bin");
    const chatbot_test::EnvGuard path{"PATH", folder.c_str()};
    CHECK(load_with(temp, R"({"writable": ["~/.cargo"]})").settings.writable.empty());
    // Aunque todavía no exista y el PATH la nombre por un enlace.
    fs::create_directories(temp.path() / "home" / "real");
    fs::create_directory_symlink(temp.path() / "home" / "real", temp.path() / "home" / "otro");
    const std::string linked = utf8(temp.path() / "home" / "otro" / "bin");
    const chatbot_test::EnvGuard linked_path{"PATH", linked.c_str()};
    CHECK(load_with(temp, R"({"writable": ["~/real"]})").settings.writable.empty());
    fs::create_directories(temp.path() / "home" / "tools");
    fs::create_directory_symlink(temp.path() / "home" / "real", temp.path() / "home" / "tools" / "cur");
    const std::string inside = utf8(temp.path() / "home" / "tools" / "cur" / "bin");
    const chatbot_test::EnvGuard inside_path{"PATH", inside.c_str()};
    CHECK(load_with(temp, R"({"writable": ["~/tools"]})").settings.writable.empty());
#endif
}

TEST_CASE("sandbox: los argumentos de bwrap y su orden", "[sandbox]") {
    SandboxMounts mounts;
    mounts.root = "/casa/proy";
    mounts.hidden = {{"/casa/.ssh", true}, {"/casa/.netrc", false}, {"/casa/proy/.env", false},
                     {"/casa", true},      {"/tmp/x", true}};
    mounts.writable = {"/casa/.cache/ccache"};
    mounts.own = {"/casa/proy/.git"};
    mounts.empty = {"/casa/proy/.git/hooks"};
    mounts.read_only = {"/casa/proy/.git/config", "/casa/proy/.moss"};
    const std::vector<std::string> args = bwrap_arguments("/usr/bin/bwrap", mounts, {"bash", "-c", "x"});

    CHECK(args.front() == "/usr/bin/bwrap");
    CHECK(position(args, {"--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc"}) == 1);
    // Cada uno tapa a los anteriores.
    const std::vector<std::size_t> order{
        position(args, {"--tmpfs", "/tmp", "--tmpfs", "/var/tmp", "--tmpfs", "/run"}),
        position(args, {"--tmpfs", "/casa"}), // Contiene la raíz: antes que ella.
        position(args, {"--bind", "/casa/.cache/ccache", "/casa/.cache/ccache"}),
        position(args, {"--bind", "/casa/proy", "/casa/proy"}),
        position(args, {"--bind", "/casa/proy/.git", "/casa/proy/.git"}),
        position(args, {"--tmpfs", "/casa/proy/.git/hooks"}),
        position(args, {"--ro-bind", "/casa/proy/.git/config", "/casa/proy/.git/config"}),
        position(args, {"--ro-bind", "/casa/proy/.moss", "/casa/proy/.moss"}),
        position(args, {"--tmpfs", "/casa/.ssh"}),
        position(args, {"--ro-bind", "/dev/null", "/casa/.netrc"}),
        position(args, {"--ro-bind", "/dev/null", "/casa/proy/.env"}),
        position(args, {"--unshare-pid", "--unshare-ipc", "--die-with-parent", "--cap-drop", "ALL",
                        "--chdir", "/casa/proy", "--", "bash", "-c", "x"})};
    CHECK(std::is_sorted(order.begin(), order.end()));
    CHECK(order.back() + 11 == args.size());
    CHECK(position(args, {"/tmp/x"}) == std::string::npos); // Ya no existe: /tmp es otro.
    CHECK(position(args, {"--unshare-net"}) == std::string::npos);
    mounts.network = false;
    CHECK(position(bwrap_arguments("b", mounts, {"x"}), {"--unshare-net"}) != std::string::npos);
}

#ifndef _WIN32

TEST_CASE("sandbox: qué se monta en un proyecto", "[sandbox]") {
    const project_root_test::Project project;
    const fs::path home = project.temp.path() / "home";
    const std::vector<std::string> agents{".codex", ".gemini", ".local/share/opencode",
                                          ".config/opencode", ".config/rclone"};
    const std::vector<std::string> histories{".bash_history", ".zsh_history",
                                             ".local/share/fish/fish_history", ".python_history"};
    for (const char* dir : {".ssh", ".claude", ".config/gh", ".cargo", ".local/share/fish"}) {
        fs::create_directories(home / dir);
    }
    for (const std::string& dir : agents) {
        fs::create_directories(home / dir);
    }
    for (const std::string& file : histories) {
        write_file(home / file, "x");
    }
    for (const char* file : {".claude.json", ".cargo/credentials.toml", ".bashrc"}) {
        write_file(home / file, "x");
    }
    fs::create_directories(project.proy / ".git");
    fs::create_directories(project.proy / "sub");
    fs::create_directories(project.proy / "secretos");
    write_file(project.proy / ".git" / "config", "x");
    write_file(project.proy / ".env", "x");
    write_file(project.proy / "sub" / ".ENV", "x");
    const ProjectRoot root = project_root_test::open_root(project.proy, {project.moss});
    const fs::path base = root.path();
    const SandboxSettings settings;
    const std::string home_text = utf8(home);
    const std::vector<std::string> denied{".env", "secretos/**", "*.pem", "no/existe"};

    const SandboxMounts locked = find_mounts(SandboxProject{root, settings, home_text, denied});
    const auto hides = [&](const fs::path& path, bool directory) {
        return std::find(locked.hidden.begin(), locked.hidden.end(),
                         SandboxMounts::Hidden{fs::canonical(path), directory}) !=
               locked.hidden.end();
    };
    CHECK(hides(home / ".ssh", true));
    CHECK(hides(home / ".claude", true));
    CHECK(hides(home / ".claude.json", false));
    CHECK(hides(home / ".config/gh", true));
    CHECK(hides(home / ".cargo/credentials.toml", false));
    for (const std::string& dir : agents) {
        CAPTURE(dir);
        CHECK(hides(home / dir, true));
    }
    for (const std::string& file : histories) {
        CAPTURE(file);
        CHECK(hides(home / file, false));
    }
    CHECK(hides(project.moss, true));
    CHECK(hides(project.proy / ".env", false));
    CHECK(hides(project.proy / "sub" / ".ENV", false)); // Sin '/': a cualquier nivel.
    CHECK(hides(project.proy / "secretos", true));
    CHECK(locked.hidden.size() == 9 + agents.size() + histories.size());
    CHECK(locked.own == std::vector<fs::path>{base / "sub"}); // Si no, se movería con su .ENV.
    CHECK(locked.read_only == std::vector<fs::path>{base / ".git"}); // .moss no existe.

    const SandboxMounts open = find_mounts(SandboxProject{root, settings, home_text, {}, true});
    CHECK(open.own == std::vector<fs::path>{base / ".git"});
    CHECK(open.read_only == std::vector<fs::path>{base / ".git/config"});
    CHECK(open.empty == std::vector<fs::path>{base / ".git/hooks"});

    // Un worktree: .git es un archivo, siempre de solo lectura.
    fs::remove_all(project.proy / ".git");
    write_file(project.proy / ".git", "gitdir: /otra");
    fs::create_directories(project.proy / ".moss");
    const SandboxMounts worktree = find_mounts(SandboxProject{root, settings, home_text, {}, true});
    CHECK(worktree.own.empty());
    CHECK(worktree.read_only == std::vector<fs::path>{base / ".git", base / ".moss"});
    // Si lleva a una carpeta del proyecto, esa también.
    fs::create_directories(project.proy / "otra" / "real");
    write_file(project.proy / ".git", "gitdir: otra/real\r\n");
    const SandboxMounts linked = find_mounts(SandboxProject{root, settings, home_text, {}, true});
    CHECK(linked.read_only ==
          std::vector<fs::path>{base / ".git", base / "otra/real", base / ".moss"});
    CHECK(linked.own == std::vector<fs::path>{base / "otra"});
}

namespace {

/// Un HOME y un proyecto con repo de git, y comandos aislados de verdad. Con el HOME dentro de /tmp
/// no se vería nada suyo de todos modos: outside_tmp lo pone en la carpeta de compilación.
struct Box {
    explicit Box(bool root_in_tmp) {
        if (!root_in_tmp) {
            project = make_outside();
        } else {
            project = std::make_unique<project_root_test::Project>();
        }
        fs::create_directories(home / ".ssh");
        write_file(home / ".ssh" / "id", "llave-privada");
        write_file(home / "publico", "visible");
        write_file(project->moss / "credentials.json", "llave-de-moss");
        fs::create_directories(project->moss / "code" / "sessions");
        write_file(project->moss / "code" / "sessions" / "20270101-000000-abcdef.json", "llave leida");
        write_file(project->proy / ".env", "llave-del-proyecto");
        fs::create_directories(project->proy / ".moss");
        write_file(project->proy / ".moss" / "settings.json", "{}");
        root.emplace(project_root_test::open_root(project->proy, {project->moss}));
        setup("git init -q . && git config user.name x && git config user.email x@example.com && "
              "echo uno > a.txt && git add a.txt && git commit -qm uno");
    }

    [[nodiscard]] static std::unique_ptr<project_root_test::Project> make_outside() {
        const std::string here = fs::current_path().string();
        const chatbot_test::EnvGuard tmp{"TMPDIR", here.c_str()};
        return std::make_unique<project_root_test::Project>();
    }

    void setup(const std::string& command) {
        CommandRun run{.command = command, .directory = root->path()};
        const ToolResult result = run_shell_command(run);
        INFO(result.text);
        REQUIRE_FALSE(result.is_error());
    }

    [[nodiscard]] SandboxProject sandbox(bool git_writable = false) const {
        return SandboxProject{*root, settings, home_text, denied, git_writable};
    }

    ToolResult run(const std::string& command, bool git_writable = false) const {
        CommandRun run{.command = command, .directory = root->path()};
        run.mounts = find_mounts(sandbox(git_writable));
        return run_shell_command(run);
    }

    /// true si salió con 0.
    [[nodiscard]] bool works(const std::string& command, bool git_writable = false) const {
        const ToolResult result = run(command, git_writable);
        UNSCOPED_INFO(command << "\n" << result.text);
        return !result.is_error();
    }

    chatbot_test::EnvGuard no_global{"GIT_CONFIG_GLOBAL", "/dev/null"};
    chatbot_test::EnvGuard no_system{"GIT_CONFIG_NOSYSTEM", "1"};
    std::unique_ptr<project_root_test::Project> project;
    std::unique_ptr<project_root_test::Project> home_project = make_outside();
    fs::path home = home_project->temp.path() / "home";
    std::string home_text = utf8(home);
    std::optional<ProjectRoot> root;
    SandboxSettings settings;
    std::vector<std::string> denied{".env"};
};

void require_bwrap(const Box& box) {
    const chatbot::CancelToken cancel;
    const Isolation isolation =
        check_isolation(box.sandbox(), chatbot::process::run_process, cancel);
    if (isolation.works()) {
        return;
    }
    const char* required = std::getenv("CHATBOT_REQUIRE_BWRAP");
    if (required != nullptr && std::string_view{required} == "1") {
        FAIL("bwrap no funciona aquí: " << isolation.detail);
    }
    SKIP("bwrap no funciona aquí: " << isolation.detail);
}

std::string path_in(const fs::path& path) {
    return "'" + utf8(path) + "'";
}

} // namespace

TEST_CASE("bwrap: un comando sin aprobar no escribe fuera ni lee lo que se tapa", "[bwrap]") {
    const bool root_in_tmp = GENERATE(true, false);
    CAPTURE(root_in_tmp);
    const Box box{root_in_tmp};
    require_bwrap(box);
    const fs::path& proy = box.project->proy;

    CHECK(box.works("echo dos > b.txt && mkdir -p build/x && cat a.txt b.txt"));
    CHECK(project_root_test::disk(proy / "b.txt") == "dos\n");
    CHECK(box.works("cat " + path_in(box.home / "publico")));

    // Fuera del proyecto.
    const fs::path outside = box.home / "nuevo";
    CHECK_FALSE(box.works("echo x > " + path_in(outside)));
    CHECK_FALSE(box.works("rm " + path_in(box.home / "publico")));
    CHECK_FALSE(fs::exists(outside));
    CHECK(fs::exists(box.home / "publico"));
    CHECK(box.works("echo x > /tmp/solo-adentro && cat /tmp/solo-adentro"));
    CHECK_FALSE(fs::exists("/tmp/solo-adentro"));

    // Lo privado.
    const fs::path session =
        box.project->moss / "code" / "sessions" / "20270101-000000-abcdef.json";
    CHECK_FALSE(box.works("echo x >> " + path_in(session)));
    CHECK(project_root_test::disk(session) == "llave leida");
    for (const fs::path& path : {box.home / ".ssh" / "id", box.project->moss / "credentials.json",
                                 session, proy / ".env"}) {
        const ToolResult read = box.run("cat " + path_in(path) + "; cp " + path_in(path) + " copia");
        INFO(read.text);
        CHECK(read.text.find("llave") == std::string::npos);
        CHECK_FALSE(fs::exists(proy / "copia"));
    }
    CHECK_FALSE(box.works("mv .env otra"));
    CHECK_FALSE(box.works("mount -t tmpfs x /mnt"));
}

TEST_CASE("bwrap: lo tapado sigue tapado en el siguiente comando", "[bwrap]") {
    Box box{GENERATE(true, false)};
    require_bwrap(box);
    const fs::path& proy = box.project->proy;
    fs::create_directories(proy / "config" / "mas");
    write_file(proy / "config" / "mas" / "secreto.txt", "llave-del-proyecto");
    write_file(proy / "config" / ".env", "llave-del-proyecto");
    box.denied = {"config/mas/secreto.txt", ".env"};
    const auto leaks = [&box](const std::string& command) {
        const ToolResult result = box.run(command);
        INFO(command << "\n" << result.text);
        CHECK(result.text.find("llave") == std::string::npos);
    };
    CHECK(box.works("echo x > config/nuevo && mkdir config/mas/otra")); // Se sigue escribiendo ahí.
    for (const char* command : {"mv config c2", "mv config/mas config/m2"}) {
        CHECK_FALSE(box.works(command));
    }
    leaks("cat c2/mas/secreto.txt config/m2/secreto.txt c2/.env");

    // Sin permisos no se ve qué hay: se tapa completa.
    for (const char* mode : {"000", "111", "444"}) {
        (void)box.run("chmod " + std::string{mode} + " config/mas config");
        leaks("chmod 755 config; chmod 755 config/mas; cat config/mas/secreto.txt config/.env");
        for (const fs::path& path : {proy / "config", proy / "config" / "mas"}) {
            fs::permissions(path, fs::perms::owner_all);
        }
    }
    // Ni la raíz: entonces no corre nada, y la siguiente sesión sigue aislando.
    fs::permissions(proy, fs::perms::owner_exec);
    CHECK_THROWS(find_mounts(box.sandbox()));
    const chatbot::CancelToken cancel;
    CHECK(check_isolation(box.sandbox(), chatbot::process::run_process, cancel).works());
    fs::permissions(proy, fs::perms::owner_all);
}

TEST_CASE("bwrap: con la carpeta personal como proyecto", "[bwrap]") {
    Box box{false};
    require_bwrap(box);
    const fs::path& proy = box.project->proy;
    box.home_text = utf8(proy);
    box.denied.clear();
    fs::create_directories(proy / ".claude");
    write_file(proy / ".claude" / "credenciales", "llave");
    CHECK_FALSE(box.works("cat .claude/credenciales"));
    (void)box.run("chmod 311 .");
    CHECK_THROWS(find_mounts(box.sandbox())); // Sin ver la carpeta no se sabe qué .claude* hay.
    fs::permissions(proy, fs::perms::owner_all);

    // El socket del agente, en una carpeta que el comando anterior cerró.
    fs::create_directories(proy / "agente");
    write_file(proy / "agente" / "socket", "llave");
    const std::string agent = utf8(proy / "agente" / "socket");
    const chatbot_test::EnvGuard guard{"SSH_AUTH_SOCK", agent.c_str()};
    (void)box.run("chmod 000 agente");
    const ToolResult read = box.run("chmod 755 agente; cat agente/socket");
    INFO(read.text);
    CHECK(read.text.find("llave") == std::string::npos);
    fs::permissions(proy / "agente", fs::perms::owner_all);
}

TEST_CASE("bwrap: una carpeta detrás de una ruta larguísima", "[bwrap]") {
    Box box{true};
    require_bwrap(box);
    box.denied = {"config/secreto.txt"};
    // La ruta real pasa de PATH_MAX, pero por los enlaces sí se llega.
    REQUIRE(box.works("d=$(printf 'a%.0s' {1..200}); p=$d; for i in {1..14}; do p=$p/$d; done; "
                      "mkdir -p $p && ln -s $p m && cd m && mkdir -p $p/real && ln -s $p n && "
                      "cd .. && ln -s m/n/real config && ls config/"));
    write_file(box.project->proy / "config" / "secreto.txt", "llave");
    box.setup("grep -q llave config/secreto.txt");
    std::string seen;
    try {
        seen = box.run("cat config/secreto.txt").text;
    } catch (const std::exception&) { // No se pudo revisar: no corre.
    }
    CHECK(seen.find("llave") == std::string::npos);
    box.setup("rm -rf config m a*a"); // remove_all no puede con rutas así en todos lados.
}

TEST_CASE("bwrap: una tubería llamada .git o .moss no cuelga a Moss", "[bwrap]") {
    const Box box{true};
    require_bwrap(box);
    for (const char* name : {".git", ".moss"}) {
        fs::remove_all(box.project->proy / name);
        REQUIRE(box.works("mkfifo " + std::string{name}));
        CHECK(box.works("true"));
    }
}

TEST_CASE("bwrap: lo que se tapa detrás de un enlace sin permisos", "[bwrap]") {
    Box box{false};
    require_bwrap(box);
    const fs::path priv = box.project->proy / "priv";
    fs::create_directories(priv / "datos" / "llaves");
    fs::create_directory_symlink(priv / "datos", box.home / "datos");
    box.settings.hidden = {"~/datos/llaves"};
    CHECK(box.works("true"));
    fs::permissions(priv, fs::perms::none);
    CHECK_THROWS(find_mounts(box.sandbox()));
    fs::permissions(priv, fs::perms::owner_all);
}

TEST_CASE("bwrap: .git y .moss no se tocan, ni moviéndolos", "[bwrap]") {
    const Box box{GENERATE(true, false)};
    require_bwrap(box);
    const fs::path& proy = box.project->proy;
    for (const char* command :
         {"mv .git .g2", "mv .moss .m2", "rm -rf .moss", "rm -rf .git", "git config a.b c",
          "echo x > .git/hooks/pre-commit", "echo x > .moss/settings.local.json",
          "echo tres >> a.txt && git commit -qam tres", "git branch otra"}) {
        CHECK_FALSE(box.works(command));
    }
    CHECK(project_root_test::disk(proy / ".moss" / "settings.json") == "{}");
    CHECK(box.works("git status --short && git diff && git log --oneline"));

    // Aprobado: git sí escribe, pero no lo que git ejecuta o lee como configuración.
    CHECK(box.works("git add a.txt && git commit -qm dos && git branch otra", true));
    for (const char* command : {"mv .git .g2", "git config a.b c", "echo x > .git/config",
                                "mv .git/hooks .git/h2", "echo x > .moss/settings.json"}) {
        CHECK_FALSE(box.works(command, true));
    }
    (void)box.run("echo x > .git/hooks/pre-commit; chmod +x .git/hooks/pre-commit", true);
    CHECK_FALSE(fs::exists(proy / ".git" / "hooks" / "pre-commit"));
}

TEST_CASE("bwrap: ni procesos ni sockets ni variables de afuera", "[bwrap]") {
    const chatbot_test::EnvGuard key{"CHAT_API_KEY", "llave-del-entorno"};
    const chatbot_test::EnvGuard bus{"DBUS_SESSION_BUS_ADDRESS", "unix:path=/x"};
    const chatbot_test::EnvGuard token{"GITHUB_TOKEN", "llave-de-github"};
    const chatbot_test::EnvGuard agent{"SSH_AUTH_SOCK", "/x"};
    Box box{true};
    require_bwrap(box);

    const ToolResult environment =
        box.run("env; cat /proc/*/environ | tr '\\0' '\\n'; echo fin");
    INFO(environment.text);
    CHECK_THAT(environment.text, ContainsSubstring("MOSS_CODE=1"));
    for (const char* hidden : {"CHAT_", "llave", "DBUS_", "SSH_AUTH_SOCK"}) {
        CHECK(environment.text.find(hidden) == std::string::npos);
    }

    // El PID de esta prueba existe afuera; adentro solo hay unos cuantos.
    const ToolResult processes = box.run("ls -d /proc/[0-9]* | wc -l; kill -0 " +
                                         std::to_string(::getpid()) + " && echo LO-VE");
    INFO(processes.text);
    CHECK(processes.text.find("LO-VE") == std::string::npos);

    // Un socket en /tmp (como los de X11) no se ve; uno en el proyecto, sí: prueba la prueba.
    if (chatbot::code::run_shell_command(
            CommandRun{.command = "command -v python3", .directory = box.root->path()})
            .is_error()) {
        WARN("sin python3: no se prueba el socket");
    } else {
        // Con '@' al principio, abstracto: no es un archivo.
        const auto listens = [](const std::string& path) {
            const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            REQUIRE(path.size() < sizeof address.sun_path);
            std::copy(path.begin(), path.end(), address.sun_path);
            socklen_t size = sizeof address;
            if (path.starts_with('@')) {
                address.sun_path[0] = '\0';
                size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size());
            }
            REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&address), size) == 0);
            REQUIRE(::listen(fd, 1) == 0);
            return fd;
        };
        const auto connects = [&box](const std::string& path) {
            return box.works("python3 -c 'import socket; socket.socket(socket.AF_UNIX)"
                             ".connect(\"" +
                             (path.starts_with('@') ? "\\0" + path.substr(1) : path) + "\")'");
        };
        const chatbot_test::ScopedTempDir tmp;
        const std::string outside = (tmp.path() / "s").string();
        const std::string inside = (box.root->path() / "s").string();
        const int first = listens(outside);
        const int second = listens(inside);
        CHECK_FALSE(connects(outside));
        CHECK(connects(inside));
        ::close(first);
        ::close(second);
        // Un socket abstracto (X11, IBus) no es un archivo que se pueda tapar.
        const std::string name = "@moss-prueba-" + std::to_string(::getpid());
        const int abstract = listens(name);
        CHECK(chatbot::process::abstract_sockets_listening());
        CHECK_FALSE(connects(name));
        ::close(abstract);
    }
}

TEST_CASE("bwrap: la red, el código de salida y lo que queda en segundo plano", "[bwrap]") {
    Box box{true};
    require_bwrap(box);
    CHECK_THAT(box.run("exit 7").text, ContainsSubstring("Exit code: 7"));
    CHECK_THAT(box.run("kill -SEGV $$").text, ContainsSubstring("killed by signal 11"));
    CHECK_THAT(box.run("echo uno; echo dos >&2").text, ContainsSubstring("uno\ndos\nExit code: 0"));

    const std::string interfaces = "grep -c : /proc/net/dev";
    box.settings.network = false;
    CHECK_THAT(box.run(interfaces).text, ContainsSubstring("1\nExit code: 0")); // Solo lo.
    box.settings.network = true;

    // Un nieto con setsid muere con el espacio de procesos: deja de tocar el archivo.
    CHECK(box.works("setsid bash -c 'while :; do date +%N > latido; sleep 0.02; done' "
                    ">/dev/null 2>&1 & while [ ! -s latido ]; do sleep 0.01; done"));
    const fs::path beat = box.project->proy / "latido";
    const std::string last = project_root_test::disk(beat);
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    CHECK(project_root_test::disk(beat) == last);
}

#endif
