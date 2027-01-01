// El aislamiento de los comandos con bubblewrap: qué se monta, qué se tapa y su configuración.

#include "chatbot/code/sandbox.h"

#include "chatbot/config.h"

#include "sandbox_mounts.h"
#include "tool_internal.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <sstream>
#include <system_error>
#include <utility>

namespace chatbot::code {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

/// Lo privado de la carpeta personal. Con '*' al final, todo lo que empiece así.
constexpr auto kPrivate = std::to_array<std::string_view>({
    ".ssh",
    ".gnupg",
    ".aws",
    ".azure",
    ".config/gcloud",
    ".config/gh",
    ".kube",
    ".docker",
    ".netrc",
    ".git-credentials",
    ".config/git/credentials",
    ".npmrc",
    ".pypirc",
    ".cargo/credentials*",
    ".password-store",
    ".local/share/keyrings",
    ".local/share/kwalletd",
    ".mozilla",
    ".config/mozilla",
    ".thunderbird",
    ".config/google-chrome*",
    ".config/chromium*",
    ".config/BraveSoftware",
    // Los datos de las aplicaciones de Snap y Flatpak: entre ellas, los navegadores.
    "snap",
    ".var/app",
    ".claude*",
    ".Xauthority",
});

fs::path path_of(std::string_view text) {
    return fs::path{std::u8string{text.begin(), text.end()}};
}

/// true si path es base o está dentro. Las dos canónicas.
bool is_inside(const fs::path& path, const fs::path& base) {
    const auto [end, rest] = std::mismatch(base.begin(), base.end(), path.begin(), path.end());
    (void)rest;
    return end == base.end();
}

/// "~/x" con home; nullopt si no queda absoluta.
std::optional<fs::path> expand(std::string_view text, const std::string& home) {
    if (text == "~" || text.starts_with("~/")) {
        if (home.empty()) {
            return std::nullopt;
        }
        const fs::path rest = path_of(text.substr(std::min<std::size_t>(2, text.size())));
        return rest.empty() ? path_of(home) : path_of(home) / rest;
    }
    const fs::path path = path_of(text);
    return path.is_absolute() ? std::optional{path} : std::nullopt;
}

/// La ruta real de lo que existe; nullopt si no existe.
std::optional<fs::path> real_path(const fs::path& path) {
    std::error_code error;
    fs::path real = fs::canonical(path, error);
    return error ? std::nullopt : std::optional{std::move(real)};
}

/// Las entradas de la carpeta de pattern que empiezan con su nombre (sin el '*'), o pattern.
std::vector<fs::path> expand_star(const fs::path& base, std::string_view pattern) {
    if (!pattern.ends_with('*')) {
        return {base / path_of(pattern)};
    }
    const fs::path prefix = base / path_of(pattern.substr(0, pattern.size() - 1));
    const std::string name = utf8_text(prefix.filename());
    std::vector<fs::path> found;
    std::error_code error;
    for (fs::directory_iterator entry{prefix.parent_path(), error};
         !error && entry != fs::directory_iterator{}; entry.increment(error)) {
        if (utf8_text(entry->path().filename()).starts_with(name)) {
            found.push_back(entry->path());
        }
    }
    std::sort(found.begin(), found.end());
    return found;
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(c < 0x80 ? std::tolower(c) : c);
    });
    return text;
}

/// Lo que nombra una deny de read sin comodines. Con '/', esa ruta; sin '/', ese nombre a cualquier
/// nivel, como en la regla. Las mayúsculas no cuentan.
std::vector<fs::path> denied_paths(const ProjectRoot& root, std::string pattern) {
    if (pattern.ends_with("/**")) {
        pattern.resize(pattern.size() - 3);
    }
    if (pattern.empty() || pattern.find_first_of("*?[{\\") != std::string::npos) {
        return {};
    }
    const bool any_level = pattern.find('/') == std::string::npos;
    std::vector<fs::path> found{root.path() / path_of(pattern)};
    const std::string wanted = lower(pattern);
    std::error_code error;
    for (fs::recursive_directory_iterator entry{
             root.path(), fs::directory_options::skip_permission_denied, error};
         !error && entry != fs::recursive_directory_iterator{}; entry.increment(error)) {
        const std::string name = lower(generic_text(
            any_level ? entry->path().filename() : entry->path().lexically_relative(root.path())));
        if (name == wanted) {
            found.push_back(entry->path());
        } else if (!any_level && !wanted.starts_with(name + "/") && entry->is_directory(error)) {
            entry.disable_recursion_pending(); // No lleva a wanted.
        }
    }
    return found;
}

/// Lo que se tapa fuera del proyecto: lo privado, lo de Moss y settings.hidden.
std::vector<fs::path> private_paths(const SandboxSettings& settings, const std::string& home) {
    std::vector<fs::path> paths;
    if (!home.empty()) {
        for (const std::string_view pattern : kPrivate) {
            for (fs::path& path : expand_star(path_of(home), pattern)) {
                paths.push_back(std::move(path));
            }
        }
    }
    std::error_code error;
    if (const char* agent = std::getenv("SSH_AUTH_SOCK");
        agent != nullptr && fs::is_socket(path_of(agent), error)) {
        paths.push_back(path_of(agent)); // Puede estar en la carpeta personal (1Password).
    }
    for (const std::string& text : settings.hidden) {
        if (std::optional<fs::path> path = expand(text, home)) {
            paths.push_back(*std::move(path));
        }
    }
    return paths;
}

/// true si dejar escribir en real daría de más: contiene home o algo que se tapa, o está dentro de
/// algo que se tapa.
bool opens_too_much(const fs::path& real, const std::string& home,
                    const std::vector<fs::path>& hidden) {
    if (real == real.root_path() ||
        (!home.empty() && is_inside(real_path(path_of(home)).value_or(path_of(home)), real))) {
        return true;
    }
    return std::any_of(hidden.begin(), hidden.end(), [&](const fs::path& path) {
        const fs::path other = real_path(path).value_or(path);
        return is_inside(other, real) || is_inside(real, other);
    });
}

/// true si real contiene una carpeta del PATH, o está en una: un comando dejaría ahí un "git" que
/// después corre sin aislar.
bool holds_programs(const fs::path& real) {
    const char* path = std::getenv("PATH");
    std::istringstream entries{path == nullptr ? "" : path};
    for (std::string entry; std::getline(entries, entry, ':');) {
        const fs::path folder = path_of(entry);
        if (folder.is_absolute()) {
            const fs::path other = real_path(folder).value_or(folder);
            if (is_inside(other, real) || is_inside(real, other)) {
                return true;
            }
        }
    }
    return false;
}

std::string quoted(const std::string& text) {
    return "\"" + shorten(text, 200) + "\"";
}

/// Una lista de rutas de settings; las que no sirven se quitan con aviso.
std::vector<std::string> path_list(const json& value, const std::string& key,
                                   const std::string& home, std::vector<std::string>& warnings) {
    std::vector<std::string> paths;
    for (const json& item : value) {
        if (item.is_string() && expand(item.get_ref<const std::string&>(), home)) {
            paths.push_back(item.get<std::string>());
        } else {
            warnings.push_back("\"code.sandbox." + key + "\" en config.json: " +
                               quoted(item.is_string() ? item.get<std::string>() : item.dump()) +
                               " se ignora; tiene que ser una ruta absoluta o que empiece con ~/.");
        }
    }
    return paths;
}

void read_sandbox(const json& sandbox, const std::string& home, LoadedSandbox& loaded) {
    const auto warn = [&loaded](const std::string& text) {
        loaded.warnings.push_back("\"code.sandbox" + text);
    };
    if (!sandbox.is_object()) {
        warn("\" en config.json no es un objeto: los comandos usan el aislamiento \"auto\".");
        return;
    }
    SandboxSettings& settings = loaded.settings;
    for (const auto& [key, value] : sandbox.items()) {
        if (key == "mode") {
            if (value == "always") {
                settings.mode = SandboxMode::Always;
            } else if (value == "off") {
                settings.mode = SandboxMode::Off;
            } else if (value != "auto") {
                warn(".mode\" en config.json tiene que ser \"auto\", \"always\" u \"off\"; se usa "
                     "\"auto\".");
            }
        } else if (key == "network") {
            if (value.is_boolean()) {
                settings.network = value.get<bool>();
            } else {
                // Alguien quiso cambiarla: lo seguro es quitarla.
                settings.network = false;
                warn(".network\" en config.json tiene que ser true o false; se usa false.");
            }
        } else if (key == "writable" || key == "hidden") {
            if (!value.is_array()) {
                warn("." + key + "\" en config.json tiene que ser una lista de rutas; se ignora.");
                continue;
            }
            (key == "writable" ? settings.writable : settings.hidden) =
                path_list(value, key, home, loaded.warnings);
        } else {
            warn("\" en config.json: la llave " + quoted(key) + " no se conoce y se ignora.");
        }
    }
}

} // namespace

LoadedSandbox load_sandbox_settings(const std::string& config_path, const std::string& home) {
    LoadedSandbox loaded;
    try {
        const Result<std::optional<std::string>> section = load_config_section(config_path, "code");
        if (section.is_error() || !section.value().has_value()) {
            return loaded; // Del error ya avisa load_code_limits.
        }
        const json code = json::parse(*section.value(), nullptr, false);
        if (code.is_object() && code.contains("sandbox")) {
            read_sandbox(code.at("sandbox"), home, loaded);
        }
        std::vector<fs::path> hidden = private_paths(loaded.settings, home);
        hidden.push_back(path_of(config_path).parent_path());
        std::erase_if(loaded.settings.writable, [&](const std::string& text) {
            const fs::path path = expand(text, home).value_or(fs::path{});
            const fs::path real = real_path(path).value_or(path);
            if (path.empty() || (!opens_too_much(real, home, hidden) && !holds_programs(real))) {
                return false;
            }
            loaded.warnings.push_back("\"code.sandbox.writable\" en config.json: " + quoted(text) +
                                      " se ignora porque dejaría escribir en tu carpeta personal, "
                                      "en algo que se tapa o en una carpeta del PATH.");
            return true;
        });
    } catch (...) {
        loaded = LoadedSandbox{};
        loaded.warnings.push_back("No se pudo leer \"code.sandbox\" de config.json: los comandos "
                                  "usan el aislamiento \"auto\".");
    }
    return loaded;
}

SandboxMounts find_mounts(const SandboxProject& project) {
    SandboxMounts mounts;
    mounts.root = project.root.path();
    mounts.network = project.settings.network;

    std::vector<fs::path> hidden = private_paths(project.settings, project.home);
    for (const fs::path& path : project.root.blocked()) {
        hidden.push_back(path);
    }
    for (const std::string& text : project.settings.writable) {
        // Otra vez, ahora: lo que era una carpeta puede ser un enlace.
        const std::optional<fs::path> path = expand(text, project.home);
        const std::optional<fs::path> real = path ? real_path(*path) : std::nullopt;
        std::error_code error;
        if (real && fs::is_directory(*real, error) &&
            !opens_too_much(*real, project.home, hidden) && !holds_programs(*real) &&
            !is_inside(*real, mounts.root) &&
            !is_inside(mounts.root, *real)) {
            mounts.writable.push_back(*real);
        }
    }
    for (const std::string& pattern : project.denied) {
        for (fs::path& path : denied_paths(project.root, pattern)) {
            hidden.push_back(std::move(path));
        }
    }
    for (const fs::path& path : hidden) {
        const std::optional<fs::path> real = real_path(path);
        if (!real || *real == mounts.root) {
            continue;
        }
        std::error_code error;
        const SandboxMounts::Hidden item{*real, fs::is_directory(*real, error)};
        if (std::find(mounts.hidden.begin(), mounts.hidden.end(), item) == mounts.hidden.end()) {
            mounts.hidden.push_back(item);
        }
    }

    for (const std::string_view name : {".git", ".moss"}) {
        const std::optional<fs::path> real = real_path(mounts.root / path_of(name));
        if (!real || !is_inside(*real, mounts.root)) {
            continue; // No existe, o es un enlace hacia fuera, que ya es de solo lectura.
        }
        std::error_code error;
        // Si .git es un archivo (un worktree o un submódulo), lo de verdad está en otra parte.
        const bool writable = name == ".git" && project.git_writable &&
                              fs::is_directory(fs::symlink_status(mounts.root / ".git", error)) &&
                              fs::is_regular_file(fs::symlink_status(*real / "config", error));
        if (!writable) {
            mounts.read_only.push_back(*real);
            continue;
        }
        mounts.own.push_back(*real);
        mounts.read_only.push_back(*real / "config");
        const fs::file_status hooks = fs::symlink_status(*real / "hooks", error);
        if (hooks.type() == fs::file_type::not_found) {
            mounts.empty.push_back(*real / "hooks");
        }
        // hooks y config de los submódulos viven en modules; lo demás puede mandar a otra
        // configuración.
        for (const char* other : {"hooks", "modules", "config.worktree", "commondir", "info"}) {
            if (const std::optional<fs::path> path = real_path(*real / other);
                path && is_inside(*path, *real)) {
                mounts.read_only.push_back(*path);
            }
        }
    }
    return mounts;
}

std::vector<std::string> bwrap_arguments(const std::string& bwrap, const SandboxMounts& mounts,
                                         const std::vector<std::string>& command) {
    std::vector<std::string> args{
        bwrap,     "--ro-bind", "/",        "/",       "--dev",    "/dev",
        "--proc",  "/proc",     "--tmpfs",  "/tmp",    "--tmpfs",  "/var/tmp",
        "--tmpfs", "/run",      "--ro-bind-try",
        // El DNS de systemd-resolved vive en /run.
        "/run/systemd/resolve/stub-resolv.conf", "/run/systemd/resolve/stub-resolv.conf"};
    const auto bind = [&args](const char* kind, const fs::path& path) {
        args.insert(args.end(), {kind, utf8_text(path), utf8_text(path)});
    };
    const auto hide = [&args](const SandboxMounts::Hidden& item) {
        if (item.directory) {
            args.insert(args.end(), {"--tmpfs", utf8_text(item.path)});
        } else {
            args.insert(args.end(), {"--ro-bind", "/dev/null", utf8_text(item.path)});
        }
    };
    // El orden importa: un montaje tapa a los anteriores. Lo que /tmp, /var/tmp o /run ya taparon no
    // existe aquí, y montar encima crearía la ruta.
    const auto gone = [&mounts](const fs::path& path) {
        return !is_inside(path, mounts.root) &&
               (is_inside(path, "/tmp") || is_inside(path, "/var/tmp") || is_inside(path, "/run"));
    };
    for (const SandboxMounts::Hidden& item : mounts.hidden) {
        if (is_inside(mounts.root, item.path) && !gone(item.path)) {
            hide(item); // El proyecto vive dentro de algo que se tapa.
        }
    }
    for (const fs::path& path : mounts.writable) {
        bind("--bind", path);
    }
    bind("--bind", mounts.root);
    for (const fs::path& path : mounts.own) {
        bind("--bind", path);
    }
    for (const fs::path& path : mounts.empty) {
        args.insert(args.end(), {"--tmpfs", utf8_text(path)});
    }
    for (const fs::path& path : mounts.read_only) {
        bind("--ro-bind", path);
    }
    for (const SandboxMounts::Hidden& item : mounts.hidden) {
        if (!is_inside(mounts.root, item.path) && !gone(item.path)) {
            hide(item);
        }
    }
    if (!mounts.network) {
        args.emplace_back("--unshare-net");
    }
    args.insert(args.end(), {"--unshare-pid", "--unshare-ipc", "--die-with-parent", "--cap-drop",
                             "ALL", "--chdir", utf8_text(mounts.root), "--"});
    args.insert(args.end(), command.begin(), command.end());
    return args;
}

std::vector<std::string> sandbox_removed_variables() {
    return {"DBUS_", "SSH_AUTH_SOCK=", "SSH_AGENT_PID=", "GPG_",
            "WAYLAND_DISPLAY=", "DISPLAY=", "XAUTHORITY=", "XDG_RUNTIME_DIR="};
}

std::vector<std::string> sandbox_secret_names() {
    return {"TOKEN", "SECRET", "PASSWORD", "PASSWD", "API_KEY", "APIKEY", "ACCESS_KEY",
            "PRIVATE_KEY", "CREDENTIAL"};
}

Isolation check_isolation(const SandboxProject& project, const ProcessLauncher& launch,
                          const CancelToken& cancel) {
    if (project.settings.mode == SandboxMode::Off) {
        return Isolation{Isolation::State::Disabled};
    }
    try {
        const std::optional<std::string> bwrap = find_program("bwrap", project.root.path());
        const std::optional<std::string> check = find_program("true", project.root.path());
        if (!bwrap) {
            return Isolation{Isolation::State::Missing};
        }
        const SandboxMounts mounts = find_mounts(project);
        process::ProcessResult result;
        bool cut = false;
        process::without_abstract_sockets([&](bool scoped) { // Como va a correr de verdad.
            cut = mounts.network && !scoped && process::abstract_sockets_listening();
            result = launch(bwrap_arguments(*bwrap, mounts, {check.value_or("/bin/true")}),
                            helper_options(std::chrono::seconds{5}, cancel));
        });
        if (result.ok()) {
            return Isolation{Isolation::State::Works, {}, cut};
        }
        return Isolation{Isolation::State::Broken,
                         result.err.empty() ? "bwrap no respondió"
                                            : shorten(result.err.substr(0, result.err.find('\n')),
                                                      200)};
    } catch (...) {
        return Isolation{Isolation::State::Broken, "error interno"};
    }
}

} // namespace chatbot::code
