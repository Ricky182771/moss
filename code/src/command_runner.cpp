#include "command_runner.h"

#include "chatbot/utf8.h"

#include "tool_internal.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <utility>

namespace chatbot::code {

namespace {

using Clock = std::chrono::steady_clock;

/// Dónde termina la secuencia de escape que empieza en at (un ESC).
std::size_t escape_end(std::string_view text, std::size_t at) {
    std::size_t i = at + 1;
    if (i >= text.size()) {
        return i;
    }
    const char kind = text[i++];
    if (kind == '[') { // CSI: hasta un byte final.
        while (i < text.size() && text[i] >= 0x20 && text[i] < 0x40) {
            ++i;
        }
        return i < text.size() && text[i] >= 0x40 && text[i] < 0x7F ? i + 1 : i;
    }
    if (kind == ']' || kind == 'P' || kind == 'X' || kind == '^' || kind == '_') {
        // OSC, DCS y demás: hasta BEL o ESC '\'. Sin cierre, hasta el fin de la línea.
        for (; i < text.size() && text[i] != '\n'; ++i) {
            if (text[i] == '\x07') {
                return i + 1;
            }
            if (text[i] == '\x1b') {
                return i + 1 < text.size() && text[i + 1] == '\\' ? i + 2 : i;
            }
        }
        return i;
    }
    while (kind >= 0x20 && kind < 0x30 && i < text.size() && text[i] >= 0x20 && text[i] < 0x30) {
        ++i;
    }
    return kind >= 0x20 && kind < 0x30 && i < text.size() && text[i] != '\n' ? i + 1 : i;
}

/// Las últimas líneas completas de la salida, para verlas mientras corre.
class LiveOutput {
public:
    LiveOutput(const CommandRun& run) : run_(run) {}

    void add(std::string_view piece) {
        pending_.append(piece);
        if (pending_.size() > 2 * kKeep) {
            // Corta en un salto de línea: de una key a medias ya no se reconoce nada.
            const std::size_t line = pending_.find('\n', pending_.size() - kKeep);
            pending_.erase(0, line == std::string::npos ? pending_.size() : line + 1);
            cut_line_ = line == std::string::npos;
        }
        const Clock::time_point now = Clock::now();
        if (now - last_ < kInterval) {
            return;
        }
        const std::size_t end = pending_.rfind('\n');
        if (end == std::string::npos) {
            if (now - last_ >= kTick) {
                send(now);
            }
            return;
        }
        std::string_view complete = std::string_view{pending_}.substr(0, end);
        if (std::exchange(cut_line_, false)) {
            complete.remove_prefix(std::min(complete.find('\n'), complete.size()));
        }
        append(hide_secrets(terminal_text(complete), run_.secrets));
        pending_.erase(0, end + 1);
        send(now);
    }

private:
    void send(Clock::time_point now) {
        last_ = now;
        run_.on_lines(lines_, shown_duration(std::chrono::duration_cast<std::chrono::milliseconds>(
                                  now - start_)));
    }

    static constexpr std::size_t kKeep = 64 * 1024;
    static constexpr std::chrono::milliseconds kInterval{100};
    static constexpr std::chrono::milliseconds kTick{1000};

    void append(const std::string& text);

    const CommandRun& run_;
    std::string pending_;
    bool cut_line_ = false; ///< pending_ empieza a media línea.
    std::vector<std::string> lines_;
    Clock::time_point start_ = Clock::now();
    Clock::time_point last_ = start_ - kInterval;
};

/// Las últimas líneas de text que no están vacías.
std::vector<std::string> last_lines(std::string_view text) {
    constexpr std::size_t kMaxLineBytes = 400;
    std::vector<std::string> lines;
    while (!text.empty() && lines.size() < kPreviewLines) {
        const std::size_t start = text.rfind('\n') + 1; // npos + 1 es 0.
        const std::string_view line = text.substr(start);
        if (line.find_first_not_of(" \t") != std::string_view::npos) {
            lines.push_back(shorten(line, kMaxLineBytes));
        }
        text = text.substr(0, start == 0 ? 0 : start - 1);
    }
    std::reverse(lines.begin(), lines.end());
    return lines;
}

void LiveOutput::append(const std::string& text) {
    std::vector<std::string> lines = last_lines(text);
    lines_.insert(lines_.end(), std::make_move_iterator(lines.begin()),
                  std::make_move_iterator(lines.end()));
    if (lines_.size() > kPreviewLines) {
        lines_.erase(lines_.begin(),
                     lines_.end() - static_cast<std::ptrdiff_t>(kPreviewLines));
    }
}

/// La salida completa o sus dos puntas, limpia y sin keys.
std::string clean_output(const process::CommandResult& result,
                         const std::vector<std::string>& secrets) {
    if (result.dropped == 0) {
        return hide_secrets(terminal_text(result.head + result.tail), secrets);
    }
    // En el corte pudo quedar media key, que ya no se reconoce: se tira lo que mide la más larga.
    std::size_t margin = 0;
    for (const std::string& secret : secrets) {
        margin = std::max(margin, secret.size());
    }
    std::string_view head{result.head};
    head.remove_suffix(std::min(margin, head.size()));
    std::string_view tail{result.tail};
    tail.remove_prefix(std::min(margin, tail.size()));
    return hide_secrets(terminal_text(head), secrets) + "\n[… " + std::to_string(result.dropped) +
           " bytes omitted …]\n" + hide_secrets(terminal_text(tail), secrets);
}

} // namespace

std::string terminal_text(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    std::size_t line = 0; // Dónde empieza la línea en out.
    bool returned = false; // Llegó un '\r': lo que siga reemplaza la línea.
    const auto put = [&](std::string_view text) {
        if (std::exchange(returned, false)) {
            out.resize(line);
        }
        out += text;
    };
    for (std::size_t i = 0; i < raw.size();) {
        const char c = raw[i];
        if (c == '\x1b') {
            i = escape_end(raw, i);
        } else if (c == '\n') {
            returned = false;
            out += c;
            line = out.size();
            ++i;
        } else if (c == '\r') {
            returned = true;
            ++i;
        } else {
            const std::size_t start = i;
            const std::optional<std::uint32_t> code = utf8::next_code_point(raw, i);
            if (!code) {
                put(utf8::kReplacement);
                i = start + 1;
            } else if (*code == '\t' || (*code >= 0x20 && *code < 0x7F) || *code >= 0xA0) {
                put(raw.substr(start, i - start));
            }
        }
    }
    return out;
}

std::string shown_duration(std::chrono::milliseconds elapsed) {
    const auto ms = std::max<std::chrono::milliseconds::rep>(elapsed.count(), 0);
    if (ms < 1000) {
        return "0." + std::to_string(ms / 100) + " s";
    }
    const auto seconds = ms / 1000;
    return seconds < 60 ? std::to_string(seconds) + " s"
                        : std::to_string(seconds / 60) + " min " + std::to_string(seconds % 60) +
                              " s";
}

ToolResult run_shell_command(const CommandRun& run) {
    using Status = process::CommandResult::Status;
    const auto cannot_run = [](std::string text, std::string display) {
        return ToolResult{std::move(text), std::move(display), ToolStatus::Error};
    };
    const std::optional<std::string> bash = find_program("bash", run.directory);
    if (!bash) {
        return cannot_run("bash is not installed: commands cannot run.", "No se encontró bash");
    }
    // Sin archivos de arranque; "--" por si el comando empieza con '-'.
    std::vector<std::string> argv{*bash, "--norc", "--noprofile", "-c", "--", run.command};

    process::CommandOptions options;
    options.directory = utf8_text(run.directory);
    options.timeout = run.timeout;
    options.cancel = run.cancel;
    options.kill = run.kill;
    options.env_remove_prefixes = {"CHAT_",       "LD_PRELOAD=", "LD_AUDIT=", "BASH_ENV=",
                                   "ENV=",        "BASH_FUNC_",  "SHELLOPTS=", "BASHOPTS=",
                                   "CDPATH="};
    options.env_set = {{"MOSS_CODE", "1"}, {"PAGER", "cat"},     {"GIT_PAGER", "cat"},
                       {"GIT_EDITOR", "true"}, {"GIT_TERMINAL_PROMPT", "0"},
                       {"TERM", "dumb"},   {"NO_COLOR", "1"}};
    // Una carpeta con HEAD, objects y refs no es un repositorio si no se llama .git: su config
    // podría correr cualquier cosa con un "git status". Se agrega a lo que ya traiga el usuario.
    const char* given = std::getenv("GIT_CONFIG_COUNT");
    const int count = given == nullptr ? 0 : std::max(std::atoi(given), 0);
    options.env_set["GIT_CONFIG_COUNT"] = std::to_string(count + 1);
    options.env_set["GIT_CONFIG_KEY_" + std::to_string(count)] = "safe.bareRepository";
    options.env_set["GIT_CONFIG_VALUE_" + std::to_string(count)] = "explicit";
    std::string bwrap_path;
    if (run.mounts) {
        const std::optional<std::string> bwrap = find_program("bwrap", run.directory);
        if (!bwrap) {
            return cannot_run("The command was not run: isolation (bubblewrap) is gone.",
                              "No se encontró bwrap: no se ejecutó");
        }
        bwrap_path = *bwrap;
        options.env_remove_containing = sandbox_secret_names();
        for (std::string& name : sandbox_removed_variables()) {
            options.env_remove_prefixes.push_back(std::move(name));
        }
    }
    LiveOutput live{run};
    if (run.on_lines) {
        options.on_output = [&live](std::string_view piece) { live.add(piece); };
    }

    const Clock::time_point started = Clock::now();
    process::CommandResult result;
    bool cut = false;
    if (run.mounts) {
        process::without_abstract_sockets([&](bool scoped) {
            SandboxMounts mounts = *run.mounts;
            cut = mounts.network && !scoped && process::abstract_sockets_listening();
            mounts.network = mounts.network && !cut;
            result = process::run_command(bwrap_arguments(bwrap_path, mounts, argv), options);
        });
    } else {
        result = process::run_command(argv, options);
    }
    const std::string elapsed = shown_duration(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started));

    std::string output = clean_output(result, run.secrets);
    while (output.ends_with('\n')) {
        output.pop_back();
    }
    std::string ending;
    std::string display;
    bool ok = false;
    switch (result.status) {
    case Status::Exited:
        ok = result.exit_code == 0;
        ending = "Exit code: " + std::to_string(result.exit_code);
        display = "Salió con " + std::to_string(result.exit_code);
        if (result.exit_code > 128 && result.exit_code <= 128 + 64) {
            // bash (y bwrap) cuentan así la señal que mató al programa.
            ending += " (killed by signal " + std::to_string(result.exit_code - 128) + ")";
        }
        break;
    case Status::Signaled:
        ending = "Killed by signal " + std::to_string(result.signal);
        display = "Lo mató la señal " + std::to_string(result.signal);
        break;
    case Status::TimedOut: {
        const std::string seconds = std::to_string(run.timeout.count() / 1000);
        ending = "Timed out after " + seconds + " s";
        display = "Se pasó de " + seconds + " s y se detuvo";
        break;
    }
    case Status::Cancelled:
        ending = "Cancelled by the user.";
        display = "Cancelado";
        break;
    case Status::NotFound:
    case Status::Failed:
        return cannot_run("The command could not be started.", "No se pudo ejecutar");
    }
    if (result.background_left) {
        ending = "Processes left in the background were killed.\n" + ending;
        display += " · se cerró lo que dejó en segundo plano";
    }
    if (run.mounts && !ok && result.status == Status::Exited) {
        ending = std::string{"(It ran isolated: files outside the project, .git and .moss may be "
                             "read-only or hidden"} +
                 (cut || !run.mounts->network ? "; there is no network" : "") + ".)\n" + ending;
    }
    ToolResult answer{(output.empty() ? std::string{"(no output)"} : output) + "\n" + ending,
                      display + " · " + elapsed, ok ? ToolStatus::Ok : ToolStatus::Error};
    if (!ok) {
        answer.preview = last_lines(output);
    }
    return answer;
}

} // namespace chatbot::code
