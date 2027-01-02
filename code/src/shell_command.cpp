#include "shell_command.h"

#include "chatbot/utf8.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>

namespace chatbot::code {

namespace {

using Words = std::vector<ShellWord>;

template <std::size_t N>
constexpr bool one_of(std::string_view text, const std::array<std::string_view, N>& list) {
    return std::find(list.begin(), list.end(), text) != list.end();
}

bool is_digits(std::string_view text) {
    return !text.empty() && text.find_first_not_of("0123456789") == std::string_view::npos;
}

bool contains(std::string_view text, std::string_view piece) {
    return text.find(piece) != std::string_view::npos;
}

/// "/usr/bin/rm" es "rm".
std::string_view program_name(std::string_view word) {
    return word.substr(word.rfind('/') + 1); // npos + 1 es 0.
}

/// "python3.12" y "ksh93" son "python" y "ksh".
std::string_view without_version(std::string_view name) {
    const std::size_t end = name.find_last_not_of("0123456789.-");
    return end == std::string_view::npos ? name : name.substr(0, end + 1);
}

// --- Qué no se entiende ---

constexpr auto kShells = std::to_array<std::string_view>(
    {"sh", "bash", "rbash", "dash", "ash", "zsh", "ksh", "mksh", "yash", "fish", "csh", "tcsh",
     "pwsh", "elvish", "nu"});

/// Palabras reservadas, y órdenes de bash que corren un texto o cambian lo que significa lo que sigue.
constexpr auto kNotSimple = std::to_array<std::string_view>(
    {"if",      "then",    "elif",     "else",     "fi",        "for",    "while",    "until",
     "case",    "esac",    "do",       "done",     "in",        "function", "select", "coproc",
     "!",       "[[",      "]]",       "eval",     "trap",      "source", ".",        "export",
     "declare", "typeset", "readonly", "local",    "set",       "shopt",  "unset",    "alias",
     "unalias", "hash",    "enable",   "bind",     "complete",  "let",    "jobs",     "compgen",
     "compopt", "mapfile", "readarray", "read",    "getopts",   "fc",     "history",  "bg",
     "fg",      "disown",  "suspend",  "pushd",    "popd",   "wait"});

/// Corren otro comando con argumentos que Moss no sabe leer.
constexpr auto kLaunchers = std::to_array<std::string_view>(
    {"watch",       "parallel",  "strace",   "ltrace",       "gdb",       "lldb",
     "valgrind",    "perf",      "chroot",   "unshare",      "nsenter",   "flock",
     "script",      "ionice",    "taskset",  "chrt",         "entr",      "expect",
     "unbuffer",    "bwrap",     "firejail", "proot",        "fakeroot",  "fakechroot",
     "tmux",        "screen",    "dtach",    "abduco",       "daemonize", "dbus-run-session",
     "dbus-launch", "start-stop-daemon",     "setpriv",      "capsh",     "systemd-inhibit",
     "systemd-cat", "prlimit",   "setarch",  "linux32",      "linux64",   "sg",
     "newgrp",      "numactl",   "runcon",   "choom",        "ssh-agent", "chronic",
     "rlwrap",      "hyperfine", "direnv",   "toybox",       "coreutils", "catchsegv"});

/// Envoltorios: el comando de adentro empieza después de las opciones y de operands palabras.
struct Wrapper {
    std::string_view name;
    std::string_view flags;      ///< Opciones de una letra sin valor.
    std::string_view with_value; ///< Con valor, pegado o en la palabra siguiente.
    std::size_t operands = 0;
};
constexpr auto kWrappers = std::to_array<Wrapper>({
    {"env", "i0v", "uC"},
    {"command", "pvV", ""},
    {"builtin", "", ""},
    {"exec", "cl", "a"},
    {"nohup", "", ""},
    {"nice", "", "n"},
    {"time", "pv", ""},
    {"timeout", "fpv", "ks", 1},
    {"xargs", "0rtxpo", "nPLdsaE"},
    {"stdbuf", "", "ioe"},
    {"setsid", "cfw", ""},
    {"busybox", "", ""},
});

const Wrapper* find_wrapper(std::string_view program) {
    const auto found = std::find_if(kWrappers.begin(), kWrappers.end(),
                                    [&](const Wrapper& wrapper) { return wrapper.name == program; });
    return found == kWrappers.end() ? nullptr : &*found;
}

/// La palabra puede ser el programa de un comando que se entiende.
bool simple_program(const ShellWord& word) {
    const std::string_view name = program_name(word.text);
    return !name.empty() && !word.expands && word.text.find('=') == std::string::npos &&
           !one_of(word.text, kNotSimple) && !one_of(name, kLaunchers);
}

/// printf con %n ("%5n", "%ln") guarda un número en una variable.
bool stores_count(std::string_view format) {
    for (std::size_t at = format.find('%'); at != std::string_view::npos;
         at = format.find('%', at + 1)) {
        const std::size_t end = format.find_first_not_of("-+ #0123456789.*'hlLqjzt", at + 1);
        if (end != std::string_view::npos && format[end] == 'n') {
            return true;
        }
    }
    return false;
}

/// Órdenes de bash que con -v cambian una variable o evalúan un texto.
bool assigns(const Words& words) {
    return (words.front().text == "printf" || words.front().text == "test") &&
           std::any_of(words.begin() + 1, words.end(), [](const ShellWord& word) {
               return word.expands || word.text.starts_with("-v") || stores_count(word.text);
           });
}

/// Un shell solo se entiende si corre un archivo: con -c, -s o sin nada, lo que corre es un texto.
bool runs_script(const Words& words) {
    for (std::size_t i = 1; i < words.size(); ++i) {
        const std::string& word = words[i].text;
        if (word.size() > 1 && word.front() == '-' &&
            word.find_first_not_of("euxvn", 1) == std::string::npos) {
            continue;
        }
        return !word.empty() && word.front() != '-' && word.front() != '+' && !words[i].expands &&
               !contains("/" + word, "/../") && !contains(word, "//") && !contains(word, "/./") &&
               !word.starts_with("/dev/") && !word.starts_with("/proc/");
    }
    return false;
}

enum class Inner { None, Found, Unknown };

/// El comando de adentro de un envoltorio, en inner.
Inner unwrap(const Words& words, Words& inner) {
    const Wrapper* wrapper = find_wrapper(program_name(words.front().text));
    if (wrapper == nullptr) {
        return Inner::None;
    }
    std::size_t at = 1;
    for (; at < words.size(); ++at) {
        const std::string& word = words[at].text;
        if (word.empty() || words[at].expands) {
            return Inner::Unknown;
        }
        if (word.front() != '-') {
            break;
        }
        if (word == "--") {
            ++at;
            break;
        }
        if (wrapper->name == "nice" && is_digits(std::string_view{word}.substr(1))) {
            continue;
        }
        if (word.size() == 1 || word[1] == '-') {
            return Inner::Unknown; // Una opción larga puede traer un comando (env --split-string).
        }
        if (wrapper->name == "command" && word.find_first_of("vV") != std::string::npos) {
            return Inner::None; // "command -v x" solo dice dónde está.
        }
        for (std::size_t i = 1; i < word.size(); ++i) {
            if (wrapper->flags.find(word[i]) != std::string_view::npos) {
                continue;
            }
            if (wrapper->with_value.find(word[i]) == std::string_view::npos) {
                return Inner::Unknown;
            }
            at += i + 1 == word.size() ? 1 : 0; // El valor es la palabra siguiente.
            break;
        }
    }
    at += wrapper->operands;
    // Un comodín puede dar varias palabras: ya no se sabe cuál es el comando.
    const auto before = words.begin() + static_cast<std::ptrdiff_t>(std::min(at, words.size()));
    if (std::any_of(words.begin() + 1, before, [](const ShellWord& word) { return word.expands; })) {
        return Inner::Unknown;
    }
    if (at >= words.size()) {
        return Inner::None; // "env" solo, o incompleto: no corre nada más.
    }
    inner.assign(words.begin() + static_cast<std::ptrdiff_t>(at), words.end());
    return simple_program(inner.front()) ? Inner::Found : Inner::Unknown;
}

// --- El texto en palabras ---

class Lexer {
public:
    explicit Lexer(std::string_view text) : text_(text) {}

    std::optional<ShellCommand> run() {
        while (at_ < text_.size()) {
            if (!step()) {
                return std::nullopt;
            }
        }
        // Falta un comando después de && || o |, o antes de una redirección sola.
        const bool missing =
            !end_word() || pending_ || (words_.empty() && (joined_ || part_.redirects));
        if (missing || (!words_.empty() && !end_part()) || parts_.empty()) {
            return std::nullopt;
        }
        return std::move(parts_);
    }

private:
    [[nodiscard]] char peek() const { return at_ < text_.size() ? text_[at_] : '\0'; }

    void append(char c) {
        word_.text += c;
        in_word_ = true;
    }

    bool step() {
        const char c = text_[at_++];
        switch (c) {
        case '\'':
            return single_quotes();
        case '"':
            return double_quotes();
        case '\\':
            if (at_ >= text_.size()) {
                return false;
            }
            if (peek() == '\n') {
                ++at_; // Línea continuada: no separa nada.
                return true;
            }
            quoted_ = true;
            append(text_[at_++]);
            return true;
        case ' ':
        case '\t':
            return end_word();
        case '\n':
            return end_word() && (words_.empty() ? !pending_ && !part_.redirects : end_part());
        case ';':
            return peek() != ';' && peek() != '&' && end_word() && end_part();
        case '&':
            if (peek() == '&') {
                ++at_;
                return end_word() && end_part() && join(false);
            }
            if (peek() == '>') {
                ++at_;
                return end_word() && redirect("&>");
            }
            return false; // Segundo plano.
        case '|':
            if (peek() == '&') {
                return false;
            }
            if (peek() == '|') {
                ++at_;
                return end_word() && end_part() && join(false);
            }
            return end_word() && end_part() && join(true);
        case '<':
        case '>':
            return redirection(c);
        case '(':
        case ')':
        case '{':
        case '}':
            return false;
        case '#':
            if (!in_word_) {
                return false;
            }
            append(c);
            return true;
        case '*':
        case '?':
        case '[':
            word_.expands = true;
            append(c);
            return true;
        case '~':
            word_.expands = word_.expands || !in_word_ || word_.text.ends_with('=') ||
                            word_.text.ends_with(':');
            append(c);
            return true;
        default:
            append(c);
            return true;
        }
    }

    bool single_quotes() {
        const std::size_t end = text_.find('\'', at_);
        if (end == std::string_view::npos) {
            return false;
        }
        word_.text += text_.substr(at_, end - at_);
        in_word_ = quoted_ = true;
        at_ = end + 1;
        return true;
    }

    bool double_quotes() {
        in_word_ = quoted_ = true;
        while (at_ < text_.size()) {
            const char c = text_[at_++];
            if (c == '"') {
                return true;
            }
            if (c == '\\' && (peek() == '"' || peek() == '\\')) {
                word_.text += text_[at_++];
            } else if (c == '\\' && peek() == '\n') {
                ++at_;
            } else {
                word_.text += c;
            }
        }
        return false;
    }

    bool redirection(char c) {
        std::string op;
        if (in_word_ && !quoted_ && is_digits(word_.text)) {
            op = std::exchange(word_, {}).text; // El número pegado es el descriptor.
            in_word_ = false;
        } else if (!end_word()) {
            return false;
        }
        op += c;
        const char next = peek();
        if (c == '<' && next == '<') {
            return false; // Here-doc.
        }
        if (next == '&' || next == '>' || (c == '>' && next == '|')) {
            op += next;
            ++at_;
        }
        return redirect(std::move(op));
    }

    bool redirect(std::string op) {
        if (pending_) {
            return false;
        }
        pending_ = std::move(op);
        return true;
    }

    bool join(bool pipe) {
        joined_ = true;
        part_.piped = pipe;
        return true;
    }

    bool end_word() {
        if (!in_word_) {
            return true;
        }
        ShellWord word = std::exchange(word_, {});
        in_word_ = quoted_ = false;
        if (!pending_) {
            words_.push_back(std::move(word));
            return true;
        }
        const std::string op = *std::exchange(pending_, std::nullopt);
        const bool harmless =
            (op == "2>&" && word.text == "1") ||
            ((op == ">" || op == "1>" || op == "2>") && word.text == "/dev/null");
        part_.redirects = part_.redirects || !harmless;
        return true;
    }

    /// Cierra el comando simple; false si falta o no se entiende.
    bool end_part() {
        if (words_.empty() || pending_ || !simple_program(words_.front())) {
            return false;
        }
        Words words = std::exchange(words_, {});
        constexpr std::size_t kMaxWrappers = 8;
        while (true) {
            const std::string_view program = program_name(words.front().text);
            const bool fed = part_.unknown_args; // xargs le agrega argumentos.
            if ((one_of(without_version(program), kShells) && !runs_script(words)) ||
                assigns(words) || part_.commands.size() > kMaxWrappers) {
                return false;
            }
            part_.unknown_args = part_.unknown_args || program == "xargs";
            Words inner;
            const Inner found = unwrap(words, inner);
            part_.commands.push_back(std::move(words));
            if (found == Inner::Unknown ||
                (found == Inner::None && fed && find_wrapper(program) != nullptr)) {
                return false; // "xargs env": el comando de adentro llega por la entrada.
            }
            if (found == Inner::None) {
                break;
            }
            words = std::move(inner);
        }
        parts_.push_back(std::exchange(part_, {}));
        joined_ = false;
        return true;
    }

    std::string_view text_;
    std::size_t at_ = 0;
    ShellWord word_;
    bool in_word_ = false;
    bool quoted_ = false;
    std::optional<std::string> pending_; ///< Una redirección que espera su destino.
    Words words_;
    ShellPart part_;
    bool joined_ = false; ///< Después de && || o |, falta un comando.
    ShellCommand parts_;
};

// --- D15: lo que siempre pregunta ---

constexpr std::string_view kPrivileges = "usa privilegios de administrador";
constexpr std::string_view kGit = "publica, tira trabajo o cambia la configuración de git";
constexpr std::string_view kGitRuns = "git puede correr otro programa con esto";
constexpr std::string_view kGitWrites = "git escribe en el archivo que se le diga";
constexpr std::string_view kDeletes = "borra de forma recursiva o forzada";
constexpr std::string_view kRunsMore = "puede borrar archivos o correr otros comandos";
constexpr std::string_view kRemote = "actúa en otra máquina o publica";
constexpr std::string_view kDownloaded = "corre código bajado de internet";
constexpr std::string_view kKeyring = "lee o cambia las contraseñas guardadas en el llavero";
constexpr std::string_view kSystem = "cambia el sistema o muchas cosas a la vez";
constexpr std::string_view kContainers = "usa contenedores, que se saltan el aislamiento";
constexpr std::string_view kEscapes = "deja un proceso fuera del control de Moss";

/// Programas que siempre preguntan, con cualquier argumento.
struct AlwaysAsk {
    std::string_view name;
    std::string_view reason;
};
constexpr auto kAlwaysAsk = std::to_array<AlwaysAsk>({
    {"sudo", kPrivileges},        {"su", kPrivileges},          {"doas", kPrivileges},
    {"pkexec", kPrivileges},      {"run0", kPrivileges},        {"sudoedit", kPrivileges},
    {"runuser", kPrivileges},     {"shred", kDeletes},          {"ssh", kRemote},
    {"ssh-copy-id", kRemote},     {"sshfs", kRemote},           {"mosh", kRemote},
    {"scp", kRemote},             {"sftp", kRemote},            {"twine", kRemote},
    {"dd", kSystem},              {"wipefs", kSystem},          {"mkswap", kSystem},
    {"fdisk", kSystem},           {"parted", kSystem},          {"mount", kSystem},
    {"umount", kSystem},          {"systemctl", kSystem},       {"systemd-run", kSystem},
    {"loginctl", kSystem},        {"machinectl", kSystem},      {"busctl", kSystem},
    {"gdbus", kSystem},           {"dbus-send", kSystem},       {"crontab", kSystem},
    {"at", kSystem},              {"batch", kSystem},           {"kill", kSystem},
    {"secret-tool", kKeyring},    {"kwallet-query", kKeyring},
    {"killall", kSystem},         {"killall5", kSystem},        {"pkill", kSystem},
    {"shutdown", kSystem},        {"reboot", kSystem},          {"poweroff", kSystem},
    {"halt", kSystem},            {"telinit", kSystem},         {"setsid", kEscapes},
    {"docker", kContainers},      {"docker-compose", kContainers},
    {"podman", kContainers},      {"podman-compose", kContainers},
    {"podman-remote", kContainers}, {"nerdctl", kContainers},   {"buildah", kContainers},
    {"systemd-nspawn", kContainers}, {"flatpak", kContainers},  {"flatpak-spawn", kContainers},
    {"toolbox", kContainers},     {"distrobox", kContainers},
});

std::optional<std::string_view> always_asks(std::string_view program) {
    if (program.starts_with("mkfs")) {
        return kSystem;
    }
    if (program.starts_with("distrobox-")) {
        return kContainers;
    }
    if (program.starts_with("git-")) {
        return kGit; // Un subcomando de git por su nombre: git-push.
    }
    const auto found = std::find_if(kAlwaysAsk.begin(), kAlwaysAsk.end(),
                                    [&](const AlwaysAsk& item) { return item.name == program; });
    return found == kAlwaysAsk.end() ? std::nullopt : std::optional{found->reason};
}

constexpr auto kPublishers = std::to_array<std::string_view>(
    {"npm", "pnpm", "yarn", "bun", "deno", "cargo", "poetry", "uv", "hatch", "pdm", "dart",
     "flutter", "gem", "mvn", "gradle", "gradlew", "npx", "pnpx", "bunx", "uvx", "pipx"});

/// true si word, un argumento de program, publica.
bool publishes(std::string_view program, std::string_view word) {
    const bool node = program == "npm" || program == "pnpm" || program == "yarn";
    return word.starts_with("publish") || word.starts_with("unpub") || word == "yank" ||
           word == "deploy" || word == "twine" || (program == "gem" && word == "push") ||
           (node && (word == "pub" || word == "deprecate" || word == "dist-tag"));
}

bool is_downloader(std::string_view program) {
    const std::string_view name = without_version(program);
    return name == "curl" || name == "wget" || name == "aria2c" || name == "aria";
}

bool is_interpreter(std::string_view program) {
    constexpr auto kInterpreters = std::to_array<std::string_view>(
        {"python", "pypy", "perl", "node", "nodejs", "ruby", "php", "deno", "bun", "lua", "luajit",
         "tclsh", "Rscript", "R", "julia", "make", "gmake"});
    const std::string_view name = without_version(program);
    return one_of(name, kShells) || one_of(name, kInterpreters);
}

/// Las opciones y los demás argumentos de un comando, desde from.
struct Arguments {
    std::vector<std::string_view> options; ///< Con sus guiones, hasta "--" (o todas, all_options).
    std::vector<std::string_view> others;
    bool separator = false; ///< Hay un "--".
    /// Algún argumento no se ve: un comodín que puede dar una opción, o lo que agrega xargs.
    bool unknown = false;

    Arguments(const Words& words, std::size_t from, bool unknown_args, bool all_options = false)
        : unknown(unknown_args) {
        for (std::size_t i = from; i < words.size(); ++i) {
            const std::string& word = words[i].text;
            unknown = unknown || (words[i].expands && word.find_first_of("*?[-") == 0);
            if (!separator && word == "--") {
                separator = true;
            } else if (!separator && word.size() > 1 && word.front() == '-') {
                options.push_back(word);
            } else {
                others.push_back(word);
                if (all_options && word.size() > 1 && word.front() == '-') {
                    options.push_back(word);
                }
            }
        }
    }

    /// Alguna opción corta trae una de letters ("-rf" trae r y f).
    [[nodiscard]] bool has_short(std::string_view letters) const {
        return std::any_of(options.begin(), options.end(), [&](std::string_view option) {
            return option[1] != '-' && option.find_first_of(letters, 1) != std::string_view::npos;
        });
    }
    /// La opción larga name, también abreviada ("--rec") o con su valor.
    [[nodiscard]] bool has_long(std::string_view name) const {
        return std::any_of(options.begin(), options.end(), [&](std::string_view option) {
            const std::string_view given = option.substr(0, option.find('='));
            return given.size() > 2 && name.starts_with(given);
        });
    }
    /// Tal cual: find y los suyos usan un solo guion.
    template <std::size_t N>
    [[nodiscard]] bool has_any(const std::array<std::string_view, N>& names) const {
        return std::any_of(options.begin(), options.end(),
                           [&](std::string_view option) { return one_of(option, names); });
    }
    [[nodiscard]] std::string_view other(std::size_t index) const {
        return index < others.size() ? others[index] : std::string_view{};
    }
};

// Los subcomandos de git van en dos listas cerradas: cualquier otro, también un alias, pregunta.
/// No publican ni tiran trabajo (con las opciones que revisa git_reason).
constexpr auto kGitFree = std::to_array<std::string_view>(
    {"status",    "log",       "diff",       "show",       "add",          "commit",
     "fetch",     "pull",      "merge",      "rebase",     "cherry-pick",  "revert",
     "blame",     "annotate",  "describe",   "rev-parse",  "rev-list",     "ls-files",
     "ls-tree",   "ls-remote", "cat-file",   "grep",       "shortlog",     "name-rev",
     "merge-base", "mv",       "init",       "clone",      "format-patch", "apply",
     "am",        "help",      "version",    "show-ref",   "for-each-ref", "diff-tree",
     "diff-index", "diff-files", "check-ignore", "check-attr", "count-objects",
     "whatchanged", "range-diff", "cherry",  "archive",    "fsck"});
/// Depende de sus opciones.
constexpr auto kGitChecked = std::to_array<std::string_view>(
    {"reset", "clean", "checkout", "switch", "restore", "branch", "tag", "stash", "reflog", "gc",
     "worktree", "rm", "remote", "config", "bisect", "submodule"});

/// Dónde está el subcomando de git, después de sus opciones globales; words.size() si no hay.
/// known: false si una de ellas puede hacer que git corra otro programa, o no se conoce.
std::size_t git_subcommand(const Words& words, bool& known) {
    constexpr auto kSafe = std::to_array<std::string_view>(
        {"--no-pager", "-P", "--paginate", "-p", "--version", "-v", "--help", "-h", "--bare",
         "--no-replace-objects", "--literal-pathspecs", "--glob-pathspecs", "--noglob-pathspecs",
         "--icase-pathspecs", "--no-optional-locks", "--no-lazy-fetch", "--html-path",
         "--man-path", "--info-path", "--exec-path"});
    constexpr auto kSafeValue = std::to_array<std::string_view>({"-C", "--git-dir", "--work-tree",
                                                                 "--namespace"});
    constexpr auto kOtherValue = std::to_array<std::string_view>(
        {"-c", "--config-env", "--super-prefix", "--attr-source", "--shallow-file"});
    known = true;
    std::size_t at = 1;
    for (; at < words.size(); ++at) {
        const std::string_view word = words[at].text;
        known = known && !words[at].expands;
        if (!word.starts_with('-')) {
            break;
        }
        const bool safe_value = one_of(word, kSafeValue);
        const std::string_view name = word.substr(0, word.find('='));
        known = known && (safe_value || one_of(word, kSafe) ||
                          (name.size() < word.size() && one_of(name, kSafeValue)));
        if (safe_value || one_of(word, kOtherValue)) {
            ++at;
            known = known && at < words.size() && !words[at].expands;
        }
    }
    return std::min(at, words.size());
}

bool git_config_reads(const Arguments& args) {
    constexpr auto kReads = std::to_array<std::string_view>({"--get",   "--get-all", "--get-regexp",
                                                     "--list",  "-l",        "--get-urlmatch",
                                                     "--get-color"});
    constexpr auto kScopes = std::to_array<std::string_view>({"--global", "--local",       "--system",
                                                      "--worktree", "--show-origin", "--show-scope",
                                                      "--bool",   "--int",         "--path"});
    const bool only_scopes = std::all_of(args.options.begin(), args.options.end(),
                                         [&](std::string_view option) {
                                             return one_of(option, kScopes) ||
                                                    one_of(option, kReads);
                                         });
    return only_scopes && (args.has_any(kReads) ||
                           (args.others.size() == 1 && args.other(0) != "edit") ||
                           args.other(0) == "get" || args.other(0) == "list");
}

/// all_options: lo que sigue a un "--" también son opciones.
std::optional<std::string_view> git_reason(const Words& words, bool unknown_args,
                                           bool all_options) {
    bool known = true;
    const std::size_t at = git_subcommand(words, known);
    if (!known) {
        return kGitRuns;
    }
    if (at == words.size()) {
        return unknown_args ? std::optional{kGit} : std::nullopt;
    }
    const std::string_view verb = words[at].text;
    const Arguments args{words, at + 1, unknown_args, all_options};
    const bool checked = one_of(verb, kGitChecked);
    // "git add *": ninguna de sus opciones hace daño.
    if (unknown_args || (args.unknown && verb != "add") || (!checked && !one_of(verb, kGitFree))) {
        return kGit;
    }
    if (args.has_long("--output") || args.has_long("--output-directory") ||
        ((verb == "archive" || verb == "format-patch") && args.has_short("o"))) {
        return kGitWrites;
    }
    if (args.has_long("--upload-pack") || args.has_long("--receive-pack") ||
        args.has_long("--exec") ||
        std::any_of(args.others.begin(), args.others.end(),
                    [](std::string_view word) { return word.starts_with("ext::"); }) ||
        // Sigue un rebase que dejó a medias quién sabe quién: su lista puede traer "exec".
        (verb == "rebase" && (args.has_short("x") || args.has_long("--continue") ||
                              args.has_long("--skip") || args.has_long("--edit-todo"))) ||
        (verb == "grep" && (args.has_short("O") || args.has_long("--open-files-in-pager"))) ||
        (verb == "clone" && (args.has_short("uc") || args.has_long("--config") ||
                             args.has_long("--template"))) ||
        (verb == "init" && args.has_long("--template")) ||
        (verb == "archive" && args.has_long("--remote"))) {
        return kGitRuns;
    }
    if (!checked) {
        return std::nullopt;
    }
    // Con --pathspec-from-file, el valor puede parecer la opción que evita la pregunta.
    if (args.has_long("--pathspec-from-file") ||
        std::any_of(words.begin(), words.end(), [](const ShellWord& word) { return word.expands; })) {
        return kGit;
    }
    const bool force = args.has_short("f") || args.has_long("--force");
    const std::string_view action = args.other(0);
    bool asks = false;
    if (verb == "reset") {
        asks = args.has_long("--hard") || args.has_long("--merge") || args.has_long("--keep");
    } else if (verb == "clean") {
        asks = force;
    } else if (verb == "checkout") {
        // "git checkout src" tira los cambios de la carpeta src, o cambia a la rama src: desde aquí
        // no se distinguen. Para cambiar de rama, git switch.
        asks = force || !(args.has_short("b") || args.has_long("--orphan"));
    } else if (verb == "switch") {
        asks = force || args.has_short("C") || args.has_long("--discard-changes") ||
               args.has_long("--force-create");
    } else if (verb == "restore") {
        asks = !(args.has_short("S") || args.has_long("--staged")) || args.has_short("W") ||
               args.has_long("--worktree");
    } else if (verb == "branch") {
        asks = force || args.has_short("DMC");
    } else if (verb == "tag") {
        asks = force || args.has_short("d") || args.has_long("--delete");
    } else if (verb == "stash") {
        asks = action == "drop" || action == "clear";
    } else if (verb == "reflog") {
        asks = !action.empty() && action != "show" && action != "exists" && action != "list";
    } else if (verb == "gc") {
        asks = args.has_long("--prune");
    } else if (verb == "worktree") {
        asks = action != "list" && action != "add";
    } else if (verb == "rm") {
        asks = (force || args.has_short("r")) && !args.has_long("--cached");
    } else if (verb == "remote") {
        asks = !action.empty() && action != "show" && action != "get-url" && action != "update";
    } else if (verb == "config") {
        asks = !git_config_reads(args);
    } else if (verb == "bisect") {
        asks = action == "run";
    } else if (verb == "submodule") {
        asks = force || (!action.empty() && action != "status" && action != "summary" &&
                         action != "update" && action != "init");
    }
    return asks ? std::optional{kGit} : std::nullopt;
}

bool gh_reads(const Words& words) {
    std::vector<std::string_view> names;
    for (std::size_t i = 1; i < words.size() && names.size() < 2; ++i) {
        const std::string_view word = words[i].text;
        if (word == "-R" || word == "--repo") {
            ++i;
        } else if (!word.starts_with('-')) {
            names.push_back(word);
        } else if (word != "--help" && word != "--version" && !word.starts_with("-R") &&
                   !word.starts_with("--repo=")) {
            return false;
        }
    }
    constexpr auto kReads =
        std::to_array<std::string_view>({"view", "list", "status", "checks", "diff"});
    if (names.empty() || names.front() == "status") {
        return true;
    }
    // "gh auth status --show-token" enseña la credencial.
    return names.size() == 2 && names.front() != "auth" && one_of(names.back(), kReads);
}

/// D15 de un comando simple.
std::optional<std::string_view> command_reason(const Words& words, bool unknown_args) {
    const std::string_view program = program_name(words.front().text);
    if (const std::optional<std::string_view> reason = always_asks(program)) {
        return reason;
    }
    if (program == "git") {
        // Un "--" puede ser el valor de una opción ("git clean -e -- -fd"). Se mira de las dos
        // formas: lo peligroso cuenta siempre, y lo que evita la pregunta, solo antes de él.
        const std::optional<std::string_view> reason = git_reason(words, unknown_args, false);
        return reason ? reason : git_reason(words, unknown_args, true);
    }
    if (program == "gh") {
        return unknown_args || !gh_reads(words) ? std::optional{kRemote} : std::nullopt;
    }
    const Arguments args{words, 1, unknown_args};
    if (program == "rm") {
        return args.unknown || args.has_short("rRf") || args.has_long("--recursive") ||
                       args.has_long("--force")
                   ? std::optional{kDeletes}
                   : std::nullopt;
    }
    if (program == "find") {
        constexpr auto kRuns = std::to_array<std::string_view>({"-delete", "-exec", "-execdir", "-ok",
                                                        "-okdir"});
        // Después de "--", find sigue leyendo sus acciones.
        const bool runs = std::any_of(words.begin(), words.end(), [&](const ShellWord& word) {
            return one_of(word.text, kRuns);
        });
        return args.unknown || runs ? std::optional{kRunsMore} : std::nullopt;
    }
    if (program == "cmake") {
        constexpr auto kSafe = std::to_array<std::string_view>(
            {"echo", "cat", "copy", "make_directory", "touch", "capabilities", "compare_files"});
        const bool tool = args.has_any(std::to_array<std::string_view>({"-E"}));
        return args.unknown || (tool && !one_of(args.other(0), kSafe)) ? std::optional{kRunsMore}
                                                                      : std::nullopt;
    }
    if (program == "fd" || program == "fdfind") {
        return args.unknown || args.has_short("xX") || args.has_long("--exec") ||
                       args.has_long("--exec-batch")
                   ? std::optional{kRunsMore}
                   : std::nullopt;
    }
    if (program == "chmod" || program == "chown" || program == "chgrp") {
        return args.unknown || args.has_short("R") || args.has_long("--recursive")
                   ? std::optional{kSystem}
                   : std::nullopt;
    }
    if (program == "rsync") {
        const bool remote = std::any_of(words.begin() + 1, words.end(), [](const ShellWord& word) {
            return word.text.find(':') != std::string::npos;
        });
        if (remote || args.unknown || args.has_short("e") || args.has_long("--rsh")) {
            return kRemote;
        }
        return std::any_of(args.options.begin(), args.options.end(),
                           [](std::string_view option) { return option.starts_with("--del"); })
                   ? std::optional{kDeletes}
                   : std::nullopt;
    }
    if (one_of(program, kPublishers)) {
        const bool publishing = std::any_of(
            words.begin() + 1, words.end(),
            [&](const ShellWord& word) { return publishes(program, word.text); });
        return args.unknown || publishing ? std::optional{kRemote} : std::nullopt;
    }
    if (is_interpreter(program) &&
        std::any_of(words.begin() + 1, words.end(),
                    [](const ShellWord& word) { return word.text.ends_with("twine"); })) {
        return kRemote;
    }
    return std::nullopt;
}

// --- El texto crudo, para lo que no se entendió ---

/// Las palabras sueltas de text: entre espacios, comillas y signos del shell.
std::vector<std::string> loose_words(std::string_view text) {
    constexpr std::string_view kSeparators = " \t\r\n\v\f;|&()<>{}$`\"'\\=,!";
    std::vector<std::string> words;
    for (std::size_t at = text.find_first_not_of(kSeparators); at != std::string_view::npos;) {
        const std::size_t end = std::min(text.find_first_of(kSeparators, at), text.size());
        words.emplace_back(text.substr(at, end - at));
        at = text.find_first_not_of(kSeparators, end);
    }
    return words;
}

/// Las de text y las de text sin comillas ni '\', que pueden partir un nombre (r\m, r''m).
std::array<std::vector<std::string>, 2> raw_words(std::string_view text) {
    std::string joined;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\n') {
            ++i;
        } else if (text[i] != '\'' && text[i] != '"' && text[i] != '\\') {
            joined += text[i];
        }
    }
    return {loose_words(text), loose_words(joined)};
}

/// true si name está donde empieza un comando: al principio, o después de un signo del shell.
bool starts_command(std::string_view text, std::string_view name) {
    for (std::size_t at = text.find(name); at != std::string_view::npos;
         at = text.find(name, at + 1)) {
        const std::size_t before = at == 0 ? std::string_view::npos
                                           : text.find_last_not_of(" \t", at - 1);
        const std::size_t after = at + name.size();
        if ((before == std::string_view::npos ||
             std::string_view{";|&({`\n"}.find(text[before]) != std::string_view::npos) &&
            (after == text.size() ||
             std::string_view{" \t\n;|&)"}.find(text[after]) != std::string_view::npos)) {
            return true;
        }
    }
    return false;
}

std::optional<std::string_view> raw_reason(std::string_view text,
                                           const std::vector<std::string>& words) {
    constexpr auto kFindActions = std::to_array<std::string_view>(
        {"-delete", "-exec", "-execdir", "-ok", "-okdir", "-x", "-X", "--exec", "--exec-batch"});
    constexpr auto kGitRunsMore = std::to_array<std::string_view>(
        {"-c", "-x", "--exec", "--upload-pack", "--receive-pack", "--config-env"});
    bool git = false;
    bool git_verb_next = false;
    bool finds = false;
    bool cmake = false;
    bool downloads = false;
    bool interprets = false;
    std::string_view publisher;
    std::optional<std::string_view> reason;
    const auto found = [&reason](std::string_view why) { reason = reason.value_or(why); };
    for (const std::string& word : words) {
        const std::string_view name = program_name(word);
        // "at" y "mount" son palabras comunes: solo si empiezan un comando.
        const bool common = name == "at" || name == "batch" || name == "mount";
        if (const std::optional<std::string_view> why = always_asks(name);
            why && (!common || starts_command(text, word))) {
            return why;
        }
        if (name == "rm") {
            return kDeletes;
        }
        if (name == "gh" || name == "rsync") {
            return kRemote;
        }
        if (name == "chmod" || name == "chown" || name == "chgrp") {
            return kSystem;
        }
        if (git_verb_next && !word.starts_with('-')) {
            git_verb_next = false;
            if (!one_of(word, kGitFree)) {
                found(kGit);
            }
        }
        if (name == "git") {
            git = git_verb_next = true;
        } else if (git && (word == "push" || one_of(word, kGitRunsMore) ||
                           word.starts_with("ext::"))) {
            found(kGit);
        }
        finds = finds || name == "find" || name == "fd" || name == "fdfind";
        if (finds && one_of(word, kFindActions)) {
            found(kRunsMore);
        }
        cmake = cmake || name == "cmake";
        if (cmake && word == "-E") {
            found(kRunsMore);
        }
        if (one_of(name, kPublishers)) {
            publisher = name;
        } else if (!publisher.empty() && publishes(publisher, word)) {
            found(kRemote);
        }
        downloads = downloads || is_downloader(name);
        interprets = interprets || is_interpreter(name) || name == "eval" || name == "source";
    }
    if (git_verb_next) {
        found(kGit); // "git $x": no se ve qué hace.
    }
    if (downloads && interprets) {
        found(kDownloaded);
    }
    return reason;
}

// --- Reglas ---

/// Las palabras de rule contra el principio de words. names: el programa, por su nombre.
bool matches(const ShellRule& rule, const Words& words, bool deny) {
    if (words.size() < rule.words.size() || (!rule.prefix && words.size() != rule.words.size())) {
        return false;
    }
    for (std::size_t i = 0; i < rule.words.size(); ++i) {
        if (words[i].expands) {
            if (!deny) {
                return false; // No se sabe qué va a ser.
            }
            continue;
        }
        const bool same = words[i].text == rule.words[i] ||
                          (deny && i == 0 &&
                           program_name(words[i].text) == program_name(rule.words[i]));
        if (!same) {
            return false;
        }
    }
    return true;
}

/// Lo que se ofrece permitir con cualquier argumento: compilar y probar. Todo lo demás, exacto.
struct OfferedPrefix {
    std::string_view program;
    std::string_view verb;
};
constexpr auto kOfferedPrefixes = std::to_array<OfferedPrefix>({
    {"cmake", "--build"},   {"ctest", "--preset"},  {"ctest", "--test-dir"}, {"npm", "test"},
    {"pnpm", "test"},       {"yarn", "test"},       {"cargo", "build"},      {"cargo", "check"},
    {"cargo", "test"},      {"cargo", "clippy"},    {"cargo", "fmt"},        {"flutter", "test"},
    {"flutter", "analyze"}, {"dart", "test"},       {"dart", "analyze"},     {"dart", "format"},
});

/// Leen datos de la tubería, no código: con ellos la regla exacta dice lo que hace.
constexpr auto kFilters = std::to_array<std::string_view>(
    {"head", "tail", "grep", "sort", "uniq", "wc", "cat", "cut", "tr", "jq", "less", "column"});

/// La palabra escrita para que parse_shell_rule la lea igual.
std::string quoted_word(const std::string& word) {
    constexpr std::string_view kPlain =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_@%+=:,./-";
    if (!word.empty() && word.find_first_not_of(kPlain) == std::string::npos) {
        return word;
    }
    std::string quoted = "'";
    for (const char c : word) {
        quoted += c == '\'' ? std::string{"'\\''"} : std::string{c};
    }
    return quoted + "'";
}

} // namespace

std::optional<ShellCommand> parse_shell_command(std::string_view text) {
    if (text.size() > kMaxShellCommandBytes ||
        text.find_first_of("$`") != std::string_view::npos) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < text.size();) {
        const std::optional<std::uint32_t> code = utf8::next_code_point(text, i);
        if (!code || (*code < 0x20 && *code != '\n' && *code != '\t') ||
            (*code >= 0x7F && *code < 0xA0)) {
            return std::nullopt;
        }
    }
    return Lexer{text}.run();
}

std::optional<std::string_view> always_ask_reason(std::string_view text,
                                                  const std::optional<ShellCommand>& parsed) {
    if (!parsed) {
        for (const std::vector<std::string>& words : raw_words(text)) {
            if (const std::optional<std::string_view> reason = raw_reason(text, words)) {
                return reason;
            }
        }
        return std::nullopt;
    }
    bool downloaded = false; // Ya corrió curl o wget: por la tubería, o en un archivo.
    for (const ShellPart& part : *parsed) {
        bool downloads = false;
        for (std::size_t i = 0; i < part.commands.size(); ++i) {
            const Words& command = part.commands[i];
            if (const std::optional<std::string_view> reason =
                    command_reason(command, part.unknown_args && i > 0)) {
                return reason;
            }
            const std::string_view program = program_name(command.front().text);
            // También "chmod +x t && ./t".
            if (downloaded && (is_interpreter(program) ||
                               command.front().text.find('/') != std::string::npos)) {
                return kDownloaded;
            }
            downloads = downloads || is_downloader(program);
        }
        downloaded = downloaded || downloads;
    }
    return std::nullopt;
}

std::optional<ShellRule> parse_shell_rule(std::string_view pattern) {
    ShellRule rule;
    if (pattern.ends_with(":*")) {
        rule.prefix = true;
        pattern.remove_suffix(2);
    }
    const std::optional<ShellCommand> parsed = parse_shell_command(pattern);
    if (!parsed || parsed->size() != 1 || parsed->front().redirects) {
        // Para negar lo que nunca se entiende, bash(eval:*) o bash(bash -c:*): palabras simples.
        if (pattern.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                      "0123456789_+.-/ ") != std::string_view::npos) {
            return std::nullopt;
        }
        rule.words = loose_words(pattern);
        return rule.words.empty() ? std::nullopt : std::optional{std::move(rule)};
    }
    for (const ShellWord& word : parsed->front().words()) {
        if (word.expands) {
            return std::nullopt;
        }
        rule.words.push_back(word.text);
    }
    return rule;
}

bool runs_git(const ShellPart& part) {
    return std::any_of(part.commands.begin(), part.commands.end(), [](const Words& words) {
        return program_name(words.front().text) == "git";
    });
}

bool git_elsewhere(const ShellPart& part) {
    return std::any_of(part.commands.begin(), part.commands.end(), [](const Words& words) {
        if (program_name(words.front().text) != "git") {
            return false;
        }
        for (std::size_t i = 1; i < words.size() && words[i].text.starts_with('-'); ++i) {
            if (words[i].text != "--no-pager" && words[i].text != "-P" &&
                words[i].text != "--no-optional-locks") {
                return true;
            }
        }
        return false;
    });
}

bool only_git(std::string_view text) {
    const std::optional<ShellCommand> parsed = parse_shell_command(text);
    return parsed && std::all_of(parsed->begin(), parsed->end(), [](const ShellPart& part) {
               return part.commands.size() == 1 && part.words().front().text == "git" &&
                      !git_elsewhere(part);
           });
}

bool rule_allows(const ShellRule& rule, const ShellPart& part) {
    return !part.redirects && (rule.words.empty() || matches(rule, part.words(), false));
}

bool rule_denies(const ShellRule& rule, std::string_view text,
                 const std::optional<ShellCommand>& parsed) {
    if (rule.words.empty()) {
        return true;
    }
    // find y los suyos llevan otro comando en sus argumentos.
    const bool runs_more =
        parsed && std::any_of(parsed->begin(), parsed->end(), [](const ShellPart& part) {
            return std::any_of(part.commands.begin(), part.commands.end(), [](const Words& command) {
                const std::string_view program = program_name(command.front().text);
                return program == "find" || program == "fd" || program == "fdfind";
            });
        });
    if (!parsed || runs_more) {
        std::vector<std::string> wanted; // Partidas igual que el texto: "--preset=dev" son dos.
        for (const std::string& word : rule.words) {
            const std::vector<std::string> pieces = loose_words(word);
            wanted.insert(wanted.end(), pieces.begin(), pieces.end());
        }
        const auto in_order = [&wanted](const std::vector<std::string>& words) {
            std::size_t next = 0;
            for (std::size_t i = 0; i < words.size() && next < wanted.size(); ++i) {
                next += words[i] == wanted[next] ||
                                program_name(words[i]) == program_name(wanted[next])
                            ? 1
                            : 0;
            }
            return next == wanted.size();
        };
        const auto texts = raw_words(text);
        if (std::any_of(texts.begin(), texts.end(), in_order)) {
            return true;
        }
        if (!parsed) {
            return false;
        }
    }
    for (const ShellPart& part : *parsed) {
        for (const Words& command : part.commands) {
            if (matches(rule, command, true)) {
                return true;
            }
            if (program_name(command.front().text) == "git") {
                // "git -C otra push" también es "git push".
                bool known = false;
                Words plain{command.front()};
                plain.insert(plain.end(),
                             command.begin() +
                                 static_cast<std::ptrdiff_t>(git_subcommand(command, known)),
                             command.end());
                if (matches(rule, plain, true)) {
                    return true;
                }
            }
        }
    }
    return false;
}

std::optional<std::string> suggested_pattern(const ShellPart& part) {
    const Words& words = part.words();
    if (part.redirects || (part.piped && !one_of(words.front().text, kFilters))) {
        return std::nullopt;
    }
    if (words.size() > 1 && !words[1].expands &&
        std::any_of(kOfferedPrefixes.begin(), kOfferedPrefixes.end(), [&](const OfferedPrefix& offer) {
            return words[0].text == offer.program && words[1].text == offer.verb;
        })) {
        return words[0].text + " " + words[1].text + ":*";
    }
    std::string pattern;
    for (const ShellWord& word : words) {
        if (word.expands || word.text.find_first_of("\n\t") != std::string::npos) {
            return std::nullopt; // Mañana el comodín puede dar otra cosa.
        }
        pattern += (pattern.empty() ? "" : " ") + quoted_word(word.text);
    }
    return pattern;
}

} // namespace chatbot::code
