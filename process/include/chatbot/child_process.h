#ifndef CHATBOT_PROCESS_CHILD_PROCESS_H
#define CHATBOT_PROCESS_CHILD_PROCESS_H

#include "chatbot/cancel_token.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Programas externos. Los usan cli/ (el portapapeles: wl-copy, xclip…;
/// systemctl, loginctl, journalctl y moss-telegram --config-version) y
/// chatbot_code (git y rg). Sin shell: posix_spawnp con los argumentos tal
/// cual; run_command, además, aísla al hijo en su sesión para los comandos de
/// Moss Code. CMake compila child_process_posix.cpp o child_process_windows.cpp
/// (ahí solo lo mínimo para compilar: no se lanzan programas). Nunca desde el
/// hilo de la interfaz si puede tardar.
namespace chatbot::process {

/// Tope de lo que se guarda de stdout y de stderr; el resto se lee y se tira
/// (el programa no se queda esperando a que alguien lea).
inline constexpr std::size_t kMaxProcessOutput = 1024 * 1024;

struct ProcessOptions {
    /// Lo que recibe por stdin (vacío: /dev/null).
    std::string_view input;
    /// Tope total; después se mata con SIGKILL.
    std::chrono::milliseconds timeout{5000};
    /// true: stdout y stderr se capturan; false: van a /dev/null (para un
    /// programa que deja un hijo con la salida abierta, como wl-copy).
    bool capture_output = true;
    /// Al cancelarse: SIGTERM al hijo, unos 200 ms para que salga y después
    /// SIGKILL. Quien lo pasa lo mantiene vivo mientras corre.
    const CancelToken* cancel = nullptr;
    /// Entorno del hijo. Con los dos vacíos (por defecto) hereda el de este
    /// proceso tal cual. Si no, el de este proceso sin las variables cuyo
    /// nombre empieza con alguno de env_remove_prefixes (un nombre completo
    /// también sirve; "ENV=" es exactamente ENV), más env_set, que reemplaza a las que ya estén. En
    /// Windows no aplica: run_process no lanza nada.
    std::vector<std::string> env_remove_prefixes{};
    std::map<std::string, std::string> env_set{};
};

struct ProcessResult {
    enum class Status {
        Exited,   ///< Terminó (exit_code).
        Signaled, ///< Lo mató una señal que no fue el tope.
        TimedOut, ///< Se pasó del tope y se mató.
        Cancelled, ///< Se canceló (ProcessOptions::cancel) y se mató.
        NotFound, ///< No existe el programa.
        Failed,   ///< No se pudo lanzar (o en Windows).
    };
    Status status = Status::Failed;
    int exit_code = -1;          ///< Solo con Exited.
    bool input_written = false;  ///< Recibió todo ProcessOptions::input.
    std::string out;             ///< stdout, hasta kMaxProcessOutput.
    std::string err;             ///< stderr, hasta kMaxProcessOutput.

    /// Salió con 0.
    [[nodiscard]] bool ok() const { return status == Status::Exited && exit_code == 0; }
};

/// Lanza argv[0] (buscado en PATH si no trae '/') con argv, sin shell; el
/// hijo empieza sin señales bloqueadas. Lee su salida mientras corre y
/// regresa en cuanto termina (aunque un nieto se quede con la salida
/// abierta), al pasar el tope o al cancelarse.
[[nodiscard]] ProcessResult run_process(const std::vector<std::string>& argv,
                                        const ProcessOptions& options = {});

/// Lo que run_command guarda del principio y del final de la salida; lo de en
/// medio se lee y se tira.
inline constexpr std::size_t kCommandKeep = 512 * 1024;

struct CommandOptions {
    std::string directory; ///< Carpeta de trabajo (ruta absoluta); vacía, la de este proceso.
    /// Al pasarse: SIGTERM al grupo, hasta 1.5 s para que salga y SIGKILL.
    std::chrono::milliseconds timeout{120000};
    /// Al cancelarse, lo mismo. Quien los pasa los mantiene vivos mientras corre.
    const CancelToken* cancel = nullptr;
    /// Al cancelarse: SIGKILL ya, sin esa espera (al cerrar la app).
    const CancelToken* kill = nullptr;
    /// Como en ProcessOptions.
    std::vector<std::string> env_remove_prefixes{};
    /// Además, las variables cuyo nombre (en mayúsculas) contiene alguno.
    std::vector<std::string> env_remove_containing{};
    std::map<std::string, std::string> env_set{};
    /// Cada pedazo de salida conforme llega, desde el hilo que llamó a run_command; cada 20 ms sin
    /// salida, uno vacío (para quien junta los avisos).
    std::function<void(std::string_view piece)> on_output{};
};

struct CommandResult {
    enum class Status {
        Exited,    ///< Terminó (exit_code).
        Signaled,  ///< Lo mató una señal (signal).
        TimedOut,  ///< Se pasó del tope y se mató.
        Cancelled, ///< Se canceló y se mató.
        NotFound,  ///< No existe el programa.
        Failed,    ///< No se pudo lanzar, no existe la carpeta o no es Linux.
    };
    Status status = Status::Failed;
    int exit_code = -1; ///< Solo con Exited.
    int signal = 0;     ///< Solo con Signaled.
    /// Terminó, pero dejó procesos en segundo plano. Se mataron, salvo el que llamó a setsid.
    bool background_left = false;
    /// stdout y stderr juntos, en el orden en que llegaron: los primeros kCommandKeep bytes, los
    /// últimos y cuántos se tiraron entre los dos.
    std::string head;
    std::string tail;
    std::uint64_t dropped = 0;
};

/// Lanza argv[0] con argv para un comando de Moss Code (Linux): en una sesión nueva (setsid), así
/// que no tiene terminal que abrir para pedir una contraseña; stdin es /dev/null, stdout y stderr
/// van al mismo pipe y no hereda ningún otro descriptor. Las señales van al grupo entero, y al
/// terminar se mata lo que siga vivo en su sesión: si algo se queda con la salida abierta, espera
/// como mucho 200 ms. Un nieto que llama a setsid se escapa. Donde commands_supported() es
/// false no lanza nada.
[[nodiscard]] CommandResult run_command(const std::vector<std::string>& argv,
                                        const CommandOptions& options);

/// true en Linux: run_command funciona.
[[nodiscard]] bool commands_supported();

/// Corre work en un hilo propio, y espera, sin que lo que lance pueda conectarse a los sockets
/// abstractos de afuera (X11, IBus…), que un espacio de montajes no tapa. scoped: false si el kernel
/// no sabe hacerlo (Landlock, Linux 6.12); entonces work corre igual y decide. Relanza lo que lance.
void without_abstract_sockets(const std::function<void(bool scoped)>& work);

/// true si alguien escucha en un socket abstracto de esta red, o si no se pudo saber.
[[nodiscard]] bool abstract_sockets_listening();

/// Un archivo normal (no carpeta) que se puede ejecutar. En Windows, false.
[[nodiscard]] bool is_executable_file(const std::string& path);

/// Reemplaza este proceso por path con argv (execv, sin shell ni PATH). Solo
/// regresa si falla, con el motivo. En Windows, siempre falla.
[[nodiscard]] std::string exec_program(const std::string& path,
                                       const std::vector<std::string>& argv);

/// El UID numérico de este proceso (getuid). En Windows, nullopt.
[[nodiscard]] std::optional<unsigned long> current_user_id();

/// La ruta del primer archivo ejecutable con ese nombre en las carpetas de
/// PATH, o nullopt. Solo usa las carpetas absolutas: salta las vacías y las
/// relativas ("." o "bin"), que dependen de la carpeta actual. Un nombre con
/// '/' no se busca.
/// En Windows, siempre nullopt: ahí no se lanzan programas.
[[nodiscard]] std::optional<std::string> find_in_path(std::string_view program);

/// Igual, pero salta los programas que están en avoid, una carpeta canónica, o que se alcanzan por
/// ella (un entorno virtual o node_modules/.bin del proyecto en el PATH). Vacía: ninguno.
[[nodiscard]] std::optional<std::string> find_in_path_outside(std::string_view program,
                                                              const std::string& avoid);

} // namespace chatbot::process

#endif // CHATBOT_PROCESS_CHILD_PROCESS_H
