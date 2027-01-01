// Programas externos en POSIX: posix_spawnp (sin shell) con pipes para
// stdin, stdout y stderr, los comandos de Moss Code en su propia sesión
// (run_command) y la búsqueda en PATH. CMake lo compila en lugar
// de child_process_windows.cpp fuera de Windows.

#include "chatbot/child_process.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <utility>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ; // NOLINT: lo exige posix_spawnp.

namespace chatbot::process {

namespace {

using Clock = std::chrono::steady_clock;

/// Descriptor que se cierra solo.
class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() { reset(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    [[nodiscard]] int get() const { return fd_; }
    [[nodiscard]] bool open() const { return fd_ >= 0; }
    void reset(int fd = -1) {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = fd;
    }

private:
    int fd_;
};

/// Un pipe con O_CLOEXEC en las dos puntas: el hijo solo hereda la que se
/// le pasa con dup2.
bool make_pipe(Fd& read_end, Fd& write_end) {
    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        return false;
    }
    read_end.reset(fds[0]);
    write_end.reset(fds[1]);
    return true;
}

bool set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

/// Milisegundos que faltan para deadline (0 si ya pasó), como int para poll.
int remaining_ms(Clock::time_point deadline) {
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (left <= 0) {
        return 0;
    }
    return left > 60000 ? 60000 : static_cast<int>(left);
}

/// Lee lo que haya en fd sin bloquear; con EOF o error, lo cierra.
void read_available(Fd& fd, std::string& out) {
    char buffer[4096];
    while (fd.open()) {
        const ssize_t got = ::read(fd.get(), buffer, sizeof buffer);
        if (got > 0) {
            const std::size_t room = kMaxProcessOutput - std::min(out.size(), kMaxProcessOutput);
            out.append(buffer, std::min(room, static_cast<std::size_t>(got)));
            continue;
        }
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        fd.reset(); // EOF o error.
    }
}

/// SIGPIPE bloqueada en este hilo mientras vive: si el hijo sale sin leer
/// stdin, write da EPIPE en vez de matar a la app. Al salir descarta la
/// señal pendiente y restaura la máscara.
class BlockSigpipe {
public:
    BlockSigpipe() {
        sigemptyset(&pipe_set_);
        sigaddset(&pipe_set_, SIGPIPE);
        active_ = pthread_sigmask(SIG_BLOCK, &pipe_set_, &old_set_) == 0;
    }
    ~BlockSigpipe() {
        if (!active_) {
            return;
        }
        sigset_t pending;
        if (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1 &&
            sigismember(&old_set_, SIGPIPE) == 0) {
            const timespec zero{};
            (void)sigtimedwait(&pipe_set_, nullptr, &zero);
        }
        (void)pthread_sigmask(SIG_SETMASK, &old_set_, nullptr);
    }
    BlockSigpipe(const BlockSigpipe&) = delete;
    BlockSigpipe& operator=(const BlockSigpipe&) = delete;

    [[nodiscard]] bool active() const { return active_; }

private:
    sigset_t pipe_set_{};
    sigset_t old_set_{};
    bool active_ = false;
};

/// Acciones de posix_spawn y atributos, destruidos al salir.
struct SpawnSetup {
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};
    bool have_actions = false;
    bool have_attributes = false;
    SpawnSetup() {
        have_actions = posix_spawn_file_actions_init(&actions) == 0;
        have_attributes = posix_spawnattr_init(&attributes) == 0;
    }
    ~SpawnSetup() {
        if (have_actions) {
            posix_spawn_file_actions_destroy(&actions);
        }
        if (have_attributes) {
            posix_spawnattr_destroy(&attributes);
        }
    }
    SpawnSetup(const SpawnSetup&) = delete;
    SpawnSetup& operator=(const SpawnSetup&) = delete;
};

/// Punteros a las cadenas de storage, con nullptr al final (argv y envp).
std::vector<char*> c_pointers(std::vector<std::string>& storage) {
    std::vector<char*> pointers;
    pointers.reserve(storage.size() + 1);
    for (std::string& text : storage) {
        pointers.push_back(text.data());
    }
    pointers.push_back(nullptr);
    return pointers;
}

/// El entorno del hijo (ProcessOptions::env_*): punteros a las cadenas de storage.
std::vector<char*> child_environment(const std::vector<std::string>& remove_prefixes,
                                     const std::map<std::string, std::string>& set,
                                     std::vector<std::string>& storage) {
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const std::string_view text{*entry};
        const std::string name{text.substr(0, text.find('='))};
        const bool removed =
            set.contains(name) ||
            std::any_of(remove_prefixes.begin(), remove_prefixes.end(),
                        [text](const std::string& prefix) { return text.starts_with(prefix); });
        if (!removed) {
            storage.emplace_back(text);
        }
    }
    for (const auto& [name, value] : set) {
        storage.push_back(name + "=" + value);
    }
    return c_pointers(storage);
}

/// Gracia entre SIGTERM y SIGKILL al cancelar.
constexpr std::chrono::milliseconds kTerminateGrace{200};

/// SIGTERM, hasta kTerminateGrace para que salga y si no, SIGKILL.
void terminate(pid_t pid, int& status) {
    ::kill(pid, SIGTERM);
    const Clock::time_point give_up = Clock::now() + kTerminateGrace;
    while (Clock::now() < give_up) {
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid || (done < 0 && errno != EINTR)) {
            return;
        }
        ::poll(nullptr, 0, 10);
    }
    ::kill(pid, SIGKILL);
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
}

/// Gracia entre SIGTERM y SIGKILL de un comando: un compilador alcanza a borrar lo que dejó a
/// medias.
constexpr std::chrono::milliseconds kCommandGrace{2000};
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

/// Los procesos vivos de la sesión leader, aparte de él, como pidfd: la señal nunca le llega a otro
/// proceso que reusó el número. También los de otro grupo ("set -m").
std::vector<std::unique_ptr<Fd>> session_members(pid_t leader) {
    std::vector<std::unique_ptr<Fd>> members;
    const std::unique_ptr<DIR, int (*)(DIR*)> proc{::opendir("/proc"), ::closedir};
    while (const dirent* entry = proc ? ::readdir(proc.get()) : nullptr) {
        const pid_t pid = static_cast<pid_t>(std::atol(entry->d_name)); // 0 si no es un número.
        if (pid <= 0 || pid == leader || ::getsid(pid) != leader) {
            continue;
        }
        auto member = std::make_unique<Fd>(
            static_cast<int>(::syscall(SYS_pidfd_open, static_cast<long>(pid), 0L)));
        // Ya con el descriptor: sigue siendo de la sesión y no ha terminado.
        pollfd ended{member->get(), POLLIN, 0};
        if (member->open() && ::getsid(pid) == leader && ::poll(&ended, 1, 0) == 0) {
            members.push_back(std::move(member));
        }
    }
    return members;
}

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

} // namespace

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
        child_environment(options.env_remove_prefixes, options.env_set, env_storage);
    pid_t pid = -1;
    const int spawned = posix_spawnp(&pid, c_args.front(), &setup.actions, &setup.attributes,
                                     c_args.data(), c_env.data());
    if (spawned != 0) {
        result.status = spawned == ENOENT ? CommandResult::Status::NotFound
                                          : CommandResult::Status::Failed;
        return result;
    }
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
        (void)::poll(&waiting, 1, std::min(remaining_ms(until), 20));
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
    std::vector<std::unique_ptr<Fd>> left = session_members(pid);
    while (Clock::now() < give_up && !is_cancelled(options.kill) &&
           (out_read.open() || !left.empty() || !has_exited(pid))) {
        wait_output(give_up);
        left = session_members(pid);
    }
    result.background_killed = !stopped && (out_read.open() || !left.empty());
    ::kill(-pid, SIGKILL);
    for (const std::unique_ptr<Fd>& member : left) {
        (void)::syscall(SYS_pidfd_send_signal, static_cast<long>(member->get()),
                        static_cast<long>(SIGKILL), nullptr, 0L);
    }
    int status = 0;
    pid_t reaped = -1;
    while ((reaped = ::waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
    }
    read_some();
    output.store(result);
    if (!stopped && reaped == pid) {
        if (WIFEXITED(status)) {
            result.status = CommandResult::Status::Exited;
            result.exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            result.status = CommandResult::Status::Signaled;
            result.signal = WTERMSIG(status);
        }
    }
    return result;
}

ProcessResult run_process(const std::vector<std::string>& argv, const ProcessOptions& options) {
    ProcessResult result;
    if (argv.empty() || argv.front().empty()) {
        return result;
    }
    const Clock::time_point deadline = Clock::now() + options.timeout;
    const BlockSigpipe no_sigpipe;
    if (!no_sigpipe.active()) {
        return result;
    }

    Fd in_read;
    Fd in_write;
    Fd out_read;
    Fd out_write;
    Fd err_read;
    Fd err_write;
    const bool has_input = !options.input.empty();
    if ((has_input && !make_pipe(in_read, in_write)) ||
        (options.capture_output &&
         (!make_pipe(out_read, out_write) || !make_pipe(err_read, err_write)))) {
        return result;
    }

    SpawnSetup setup;
    bool ready = setup.have_actions && setup.have_attributes;
    if (ready) {
        posix_spawn_file_actions_t* actions = &setup.actions;
        ready = (has_input
                     ? posix_spawn_file_actions_adddup2(actions, in_read.get(), STDIN_FILENO)
                     : posix_spawn_file_actions_addopen(actions, STDIN_FILENO, "/dev/null",
                                                        O_RDONLY, 0)) == 0;
        if (options.capture_output) {
            ready = ready &&
                    posix_spawn_file_actions_adddup2(actions, out_write.get(), STDOUT_FILENO) ==
                        0 &&
                    posix_spawn_file_actions_adddup2(actions, err_write.get(), STDERR_FILENO) == 0;
        } else {
            // No ensucian la pantalla de FTXUI.
            ready = ready &&
                    posix_spawn_file_actions_addopen(actions, STDOUT_FILENO, "/dev/null",
                                                     O_WRONLY, 0) == 0 &&
                    posix_spawn_file_actions_addopen(actions, STDERR_FILENO, "/dev/null",
                                                     O_WRONLY, 0) == 0;
        }
    }
    // El hijo empieza sin señales bloqueadas y con SIGPIPE en su acción por
    // defecto, sin importar lo que tenga este hilo.
    if (ready) {
        sigset_t none;
        sigemptyset(&none);
        sigset_t defaults;
        sigemptyset(&defaults);
        sigaddset(&defaults, SIGPIPE);
        ready = posix_spawnattr_setsigmask(&setup.attributes, &none) == 0 &&
                posix_spawnattr_setsigdefault(&setup.attributes, &defaults) == 0 &&
                posix_spawnattr_setflags(&setup.attributes,
                                         static_cast<short>(POSIX_SPAWN_SETSIGMASK |
                                                            POSIX_SPAWN_SETSIGDEF)) == 0;
    }
    if (!ready) {
        return result;
    }
    std::vector<std::string> args = argv;
    const std::vector<char*> c_args = c_pointers(args);
    std::vector<std::string> env_storage;
    std::vector<char*> c_env;
    if (!options.env_remove_prefixes.empty() || !options.env_set.empty()) {
        c_env = child_environment(options.env_remove_prefixes, options.env_set, env_storage);
    }
    pid_t pid = -1;
    const int spawned = posix_spawnp(&pid, c_args.front(), &setup.actions, &setup.attributes,
                                     c_args.data(), c_env.empty() ? environ : c_env.data());
    if (spawned != 0) {
        result.status = spawned == ENOENT ? ProcessResult::Status::NotFound
                                          : ProcessResult::Status::Failed;
        return result;
    }
    // Las puntas del hijo: si se quedan abiertas aquí, nunca llega el EOF.
    in_read.reset();
    out_write.reset();
    err_write.reset();
    if ((in_write.open() && !set_nonblocking(in_write.get())) ||
        (out_read.open() && !set_nonblocking(out_read.get())) ||
        (err_read.open() && !set_nonblocking(err_read.get()))) {
        ::kill(pid, SIGKILL);
    }

    std::string_view input = options.input;
    result.input_written = !has_input;
    int status = 0;
    bool exited = false;
    bool timed_out = false;
    bool cancelled = false;
    while (true) {
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid) {
            exited = true;
            break;
        }
        if (done < 0 && errno != EINTR) {
            break;
        }
        if (Clock::now() >= deadline) {
            ::kill(pid, SIGKILL);
            timed_out = true;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            break;
        }
        if (options.cancel != nullptr && options.cancel->is_cancelled()) {
            terminate(pid, status);
            cancelled = true;
            break;
        }
        pollfd waiting[3] = {};
        nfds_t count = 0;
        if (in_write.open()) {
            waiting[count++] = pollfd{in_write.get(), POLLOUT, 0};
        }
        if (out_read.open()) {
            waiting[count++] = pollfd{out_read.get(), POLLIN, 0};
        }
        if (err_read.open()) {
            waiting[count++] = pollfd{err_read.get(), POLLIN, 0};
        }
        // Despierta seguido para ver si el hijo ya salió (no hay un
        // descriptor para eso sin pidfd).
        const int wait_ms = std::min(remaining_ms(deadline), 20);
        if (count == 0) {
            ::poll(nullptr, 0, wait_ms);
            continue;
        }
        if (::poll(waiting, count, wait_ms) < 0 && errno != EINTR) {
            break;
        }
        if (in_write.open()) {
            bool closed = false; // EPIPE u otro error: el hijo ya no lee.
            while (!input.empty()) {
                const ssize_t written = ::write(in_write.get(), input.data(), input.size());
                if (written > 0) {
                    input.remove_prefix(static_cast<std::size_t>(written));
                    continue;
                }
                if (written < 0 && errno == EINTR) {
                    continue;
                }
                closed = !(written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
                break;
            }
            if (input.empty() || closed) {
                result.input_written = input.empty();
                in_write.reset(); // EOF para el hijo.
            }
        }
        read_available(out_read, result.out);
        read_available(err_read, result.err);
    }
    // Lo que quedó en los pipes antes de salir.
    read_available(out_read, result.out);
    read_available(err_read, result.err);
    if (cancelled) {
        result.status = ProcessResult::Status::Cancelled;
    } else if (timed_out) {
        result.status = ProcessResult::Status::TimedOut;
    } else if (exited && WIFEXITED(status)) {
        result.status = ProcessResult::Status::Exited;
        result.exit_code = WEXITSTATUS(status);
    } else if (exited && WIFSIGNALED(status)) {
        result.status = ProcessResult::Status::Signaled;
    }
    return result;
}

bool is_executable_file(const std::string& path) {
    struct stat info{};
    return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
           ::access(path.c_str(), X_OK) == 0;
}

std::string exec_program(const std::string& path, const std::vector<std::string>& argv) {
    std::vector<std::string> args = argv;
    const std::vector<char*> c_args = c_pointers(args);
    ::execv(path.c_str(), c_args.data());
    return std::strerror(errno);
}

std::optional<std::string> find_in_path(std::string_view program) {
    const char* path = std::getenv("PATH");
    if (path == nullptr || program.empty() || program.find('/') != std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view rest = path;
    while (true) {
        const std::size_t end = rest.find(':');
        const std::string_view dir = rest.substr(0, end);
        // Una carpeta vacía o relativa ("." o "bin") depende de la carpeta actual: no se usa.
        if (dir.starts_with('/')) {
            std::string candidate = std::string{dir} + "/" + std::string{program};
            if (is_executable_file(candidate)) {
                return candidate;
            }
        }
        if (end == std::string_view::npos) {
            return std::nullopt;
        }
        rest.remove_prefix(end + 1);
    }
}

std::optional<unsigned long> current_user_id() {
    return static_cast<unsigned long>(::getuid());
}

} // namespace chatbot::process
