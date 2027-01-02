// Los comandos de Moss Code (run_command): cada uno en su propia sesión, y nada suyo queda vivo.
// Solo Linux (pidfd, /proc, closefrom de glibc); en lo demás, CMake compila command_none.cpp.

#include "chatbot/child_process.h"

#include "posix_spawn.h"

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

#include <dirent.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>

namespace chatbot::process {

namespace {

/// Gracia entre SIGTERM y SIGKILL de un comando: un compilador alcanza a borrar lo que dejó a
/// medias, y cancelar sigue tardando menos de 2 s.
constexpr std::chrono::milliseconds kCommandGrace{1500};
/// Lo que se espera a lo que siga vivo cuando el comando ya terminó.
constexpr std::chrono::milliseconds kBackgroundGrace{200};

/// La salida de un comando: cabeza y cola acotadas (CommandResult).
class OutputKeeper {
public:
    void add(std::string_view piece) {
        const std::size_t to_head = std::min(piece.size(), kCommandKeep - head_.size());
        head_ += piece.substr(0, to_head);
        piece.remove_prefix(to_head);
        rest_ += piece.size();
        tail_ += piece;
        if (tail_.size() > 2 * kCommandKeep) { // No en cada pedazo: recorrer cuesta.
            tail_.erase(0, tail_.size() - kCommandKeep);
        }
    }
    void store(CommandResult& result) {
        if (tail_.size() > kCommandKeep) {
            tail_.erase(0, tail_.size() - kCommandKeep);
        }
        result.head = std::move(head_);
        result.dropped = rest_ - tail_.size();
        result.tail = std::move(tail_);
    }

private:
    std::string head_;
    std::string tail_;
    std::uint64_t rest_ = 0; ///< Lo que no cupo en la cabeza.
};

/// true si queda algo vivo en la sesión leader, aparte de él; también en otro grupo ("set -m").
/// signal: se le manda a cada uno, por pidfd, para que nunca le llegue a otro proceso que reusó el
/// número.
bool session_alive(pid_t leader, std::optional<int> signal = std::nullopt) {
    const std::unique_ptr<DIR, int (*)(DIR*)> proc{::opendir("/proc"), ::closedir};
    bool alive = false;
    while (const dirent* entry = proc ? ::readdir(proc.get()) : nullptr) {
        const pid_t pid = static_cast<pid_t>(std::atol(entry->d_name)); // 0 si no es un número.
        if (pid <= 0 || pid == leader || ::getsid(pid) != leader) {
            continue;
        }
        const Fd member{
            static_cast<int>(::syscall(SYS_pidfd_open, static_cast<long>(pid), 0L))};
        // Ya con el descriptor: sigue siendo de la sesión y no ha terminado.
        pollfd ended{member.get(), POLLIN, 0};
        if (!member.open() || ::getsid(pid) != leader || ::poll(&ended, 1, 0) != 0) {
            continue;
        }
        alive = true;
        if (!signal) {
            break;
        }
        (void)::syscall(SYS_pidfd_send_signal, static_cast<long>(member.get()),
                        static_cast<long>(*signal), nullptr, 0L);
    }
    return alive;
}

/// SIGKILL a todo lo de la sesión del hijo pid, que todavía no se recoge: su grupo y los demás. Se
/// repite por si algo alcanzó a crear otro proceso; con tope, para no quedarse aquí.
void kill_session(pid_t pid) {
    ::kill(-pid, SIGKILL);
    for (int i = 0; i < 100 && session_alive(pid, SIGKILL); ++i) {
        ::poll(nullptr, 0, 1);
    }
}

/// El hijo de run_command: pase lo que pase se mata lo suyo y se recoge.
class CommandChild {
public:
    explicit CommandChild(pid_t pid) : pid_(pid) {}
    ~CommandChild() { (void)finish(); }
    CommandChild(const CommandChild&) = delete;
    CommandChild& operator=(const CommandChild&) = delete;

    /// Su estado de waitpid, la primera vez; nullopt si no se pudo saber.
    std::optional<int> finish() {
        if (pid_ <= 0) {
            return std::nullopt;
        }
        const pid_t pid = std::exchange(pid_, -1);
        kill_session(pid);
        int status = 0;
        pid_t reaped = -1;
        while ((reaped = ::waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
        }
        return reaped == pid ? std::optional{status} : std::nullopt;
    }

private:
    pid_t pid_;
};

/// true si el hijo ya terminó. No lo recoge: mientras siga ahí, su PID (y el del grupo) es suyo.
bool has_exited(pid_t pid) {
    siginfo_t info{};
    if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        return errno != EINTR; // ECHILD (SIGCHLD ignorada): nunca se sabrá; no esperar al tope.
    }
    return info.si_pid == pid;
}

bool is_cancelled(const CancelToken* token) {
    return token != nullptr && token->is_cancelled();
}

/// posix_spawn de run_command: sesión nueva, /dev/null, output en stdout y stderr, y nada más.
bool prepare_command(SpawnSetup& setup, int output, const std::string& directory) {
    if (!setup.have_actions || !setup.have_attributes) {
        return false;
    }
    posix_spawn_file_actions_t* actions = &setup.actions;
    sigset_t none;
    sigemptyset(&none);
    sigset_t defaults;
    sigemptyset(&defaults);
    for (const int signal : {SIGPIPE, SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP, SIGTTIN, SIGTTOU,
                             SIGCHLD}) {
        sigaddset(&defaults, signal);
    }
    return posix_spawn_file_actions_addopen(actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0 &&
           posix_spawn_file_actions_adddup2(actions, output, STDOUT_FILENO) == 0 &&
           posix_spawn_file_actions_adddup2(actions, output, STDERR_FILENO) == 0 &&
           posix_spawn_file_actions_addclosefrom_np(actions, STDERR_FILENO + 1) == 0 &&
           (directory.empty() ||
            posix_spawn_file_actions_addchdir_np(actions, directory.c_str()) == 0) &&
           posix_spawnattr_setsigmask(&setup.attributes, &none) == 0 &&
           posix_spawnattr_setsigdefault(&setup.attributes, &defaults) == 0 &&
           posix_spawnattr_setflags(&setup.attributes,
                                    static_cast<short>(POSIX_SPAWN_SETSIGMASK |
                                                       POSIX_SPAWN_SETSIGDEF |
                                                       POSIX_SPAWN_SETSID)) == 0;
}

/// Landlock para este hilo y lo que lance: ningún socket abstracto de afuera. Los números y la forma
/// van aquí porque los encabezados de Ubuntu 22.04 no los traen; un kernel que no lo conoce responde
/// con un error.
bool scope_abstract_sockets() {
    constexpr long kCreateRuleset = 444;
    constexpr long kRestrictSelf = 446;
    struct {
        std::uint64_t handled_access_fs = 0;
        std::uint64_t handled_access_net = 0;
        std::uint64_t scoped = 1; // LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET
    } ruleset;
    Fd fd{static_cast<int>(::syscall(kCreateRuleset, &ruleset, sizeof ruleset, 0))};
    return fd.open() && ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           ::syscall(kRestrictSelf, fd.get(), 0) == 0;
}

} // namespace

void without_abstract_sockets(const std::function<void(bool scoped)>& work) {
    // El límite es del hilo y no se puede quitar. El hilo vive hasta el final: bwrap muere con él.
    std::async(std::launch::async, [&work] { work(scope_abstract_sockets()); }).get();
}

bool abstract_sockets_listening() {
    std::ifstream sockets{"/proc/self/net/unix"};
    std::string line;
    if (!std::getline(sockets, line)) {
        return true;
    }
    while (std::getline(sockets, line)) {
        // Num RefCount Protocol Flags Type St Inode Path; 00010000 es __SO_ACCEPTCON.
        std::istringstream fields{line};
        std::string field;
        std::string flags;
        for (int i = 0; i < 7; ++i) {
            fields >> field;
            if (i == 3) {
                flags = field;
            }
        }
        if (fields >> field && field.starts_with('@') && flags == "00010000") {
            return true;
        }
    }
    return false;
}

CommandResult run_command(const std::vector<std::string>& argv, const CommandOptions& options) {
    CommandResult result;
    Fd out_read;
    Fd out_write;
    SpawnSetup setup;
    if (argv.empty() || argv.front().empty() || !make_pipe(out_read, out_write) ||
        !set_nonblocking(out_read.get()) ||
        !prepare_command(setup, out_write.get(), options.directory)) {
        return result;
    }
    std::vector<std::string> args = argv;
    const std::vector<char*> c_args = c_pointers(args);
    std::vector<std::string> env_storage;
    const std::vector<char*> c_env =
        child_environment(options.env_remove_prefixes, options.env_set, env_storage,
                          options.env_remove_containing);
    pid_t pid = -1;
    const int spawned = posix_spawnp(&pid, c_args.front(), &setup.actions, &setup.attributes,
                                     c_args.data(), c_env.data());
    if (spawned != 0) {
        // ENOENT también es que no existe la carpeta.
        const bool has_directory =
            options.directory.empty() || ::access(options.directory.c_str(), X_OK) == 0;
        result.status = spawned == ENOENT && has_directory ? CommandResult::Status::NotFound
                                                           : CommandResult::Status::Failed;
        return result;
    }
    CommandChild child{pid};
    out_write.reset();

    OutputKeeper output;
    // Lo que haya, con un tope por vuelta: un programa que no para de escribir no impide ver la
    // cancelación ni el tiempo.
    const auto read_some = [&] {
        char buffer[16 * 1024];
        for (int i = 0; i < 16 && out_read.open(); ++i) {
            const ssize_t got = ::read(out_read.get(), buffer, sizeof buffer);
            if (got > 0) {
                const std::string_view piece{buffer, static_cast<std::size_t>(got)};
                output.add(piece);
                if (options.on_output) {
                    options.on_output(piece);
                }
            } else if (got == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                out_read.reset();
            } else if (errno != EINTR) {
                return;
            }
        }
    };
    const auto wait_output = [&](Clock::time_point until) {
        pollfd waiting{out_read.get(), POLLIN, 0}; // Cerrado (-1), poll solo espera.
        if (::poll(&waiting, 1, std::min(remaining_ms(until), 20)) == 0 && options.on_output) {
            options.on_output({});
        }
        read_some();
    };

    const Clock::time_point deadline = Clock::now() + options.timeout;
    bool stopped = false; // Lo paramos nosotros: cancelado o pasado de tiempo.
    while (!has_exited(pid)) {
        const bool cancelled = is_cancelled(options.cancel) || is_cancelled(options.kill);
        if (cancelled || Clock::now() >= deadline) {
            result.status = cancelled ? CommandResult::Status::Cancelled
                                      : CommandResult::Status::TimedOut;
            stopped = true;
            break;
        }
        wait_output(deadline);
    }
    // El hijo no se recoge hasta el final: hasta entonces el grupo -pid no puede ser de nadie más.
    if (stopped && !is_cancelled(options.kill)) {
        ::kill(-pid, SIGTERM);
    }
    const Clock::time_point give_up = Clock::now() + (stopped ? kCommandGrace : kBackgroundGrace);
    while (Clock::now() < give_up && !is_cancelled(options.kill) &&
           (out_read.open() || !has_exited(pid) || session_alive(pid))) {
        wait_output(give_up);
    }
    result.background_left = !stopped && (out_read.open() || session_alive(pid));
    const std::optional<int> status = child.finish();
    read_some();
    output.store(result);
    if (!stopped && status) {
        if (WIFEXITED(*status)) {
            result.status = CommandResult::Status::Exited;
            result.exit_code = WEXITSTATUS(*status);
        } else if (WIFSIGNALED(*status)) {
            result.status = CommandResult::Status::Signaled;
            result.signal = WTERMSIG(*status);
        }
    }
    return result;
}

bool commands_supported() {
    return true;
}

} // namespace chatbot::process
