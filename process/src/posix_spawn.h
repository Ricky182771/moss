#ifndef CHATBOT_PROCESS_SRC_POSIX_SPAWN_H
#define CHATBOT_PROCESS_SRC_POSIX_SPAWN_H

// Lo que comparten run_process (child_process_posix.cpp) y run_command (command_linux.cpp).

#include <algorithm>
#include <chrono>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <unistd.h>

extern char** environ; // NOLINT: lo exige posix_spawnp.

namespace chatbot::process {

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
inline bool make_pipe(Fd& read_end, Fd& write_end) {
    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        return false;
    }
    read_end.reset(fds[0]);
    write_end.reset(fds[1]);
    return true;
}

inline bool set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

/// Milisegundos que faltan para deadline (0 si ya pasó), como int para poll.
inline int remaining_ms(Clock::time_point deadline) {
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (left <= 0) {
        return 0;
    }
    return left > 60000 ? 60000 : static_cast<int>(left);
}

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
inline std::vector<char*> c_pointers(std::vector<std::string>& storage) {
    std::vector<char*> pointers;
    pointers.reserve(storage.size() + 1);
    for (std::string& text : storage) {
        pointers.push_back(text.data());
    }
    pointers.push_back(nullptr);
    return pointers;
}

/// El entorno del hijo (ProcessOptions::env_*): punteros a las cadenas de storage.
inline std::vector<char*> child_environment(const std::vector<std::string>& remove_prefixes,
                                     const std::map<std::string, std::string>& set,
                                     std::vector<std::string>& storage,
                                     const std::vector<std::string>& remove_containing = {}) {
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const std::string_view text{*entry};
        const std::string name{text.substr(0, text.find('='))};
        std::string upper = name;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) {
            return static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
        });
        const bool removed =
            set.contains(name) ||
            std::any_of(remove_containing.begin(), remove_containing.end(),
                        [&upper](const std::string& part) {
                            return upper.find(part) != std::string::npos;
                        }) ||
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

} // namespace chatbot::process

#endif // CHATBOT_PROCESS_SRC_POSIX_SPAWN_H
