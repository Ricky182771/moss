#include "interrupt.h"

#include <array>
#include <atomic>
#include <csignal>

namespace chatbot::cli {

namespace {

std::atomic<bool> interrupted{false};
static_assert(std::atomic<bool>::is_always_lock_free, "se usa dentro de un manejador de señal");
/// SIGTERM y SIGHUP (se cerró la terminal) también terminan en orden: un comando de Moss Code no
/// queda vivo.
constexpr std::array<int, 3> kSignals{SIGINT, SIGTERM, SIGHUP};
std::array<struct sigaction, 3> previous_actions{};

void on_interrupt(int) {
    interrupted.store(true);
}

} // namespace

InterruptGuard::InterruptGuard() {
    interrupted.store(false);
    struct sigaction action {};
    action.sa_handler = on_interrupt;
    sigemptyset(&action.sa_mask);
    for (std::size_t i = 0; i < kSignals.size(); ++i) {
        // SA_RESETHAND: después del primer Ctrl+C vuelve el manejador por defecto, y el segundo
        // mata. Al cerrar la terminal, en cambio, SIGHUP suele llegar más de una vez.
        action.sa_flags = kSignals[i] == SIGINT ? static_cast<int>(SA_RESETHAND) : 0;
        sigaction(kSignals[i], &action, &previous_actions[i]);
        if (kSignals[i] == SIGHUP && previous_actions[i].sa_handler == SIG_IGN) {
            sigaction(SIGHUP, &previous_actions[i], nullptr); // nohup: así lo pidieron.
        }
    }
}

InterruptGuard::~InterruptGuard() {
    for (std::size_t i = 0; i < kSignals.size(); ++i) {
        sigaction(kSignals[i], &previous_actions[i], nullptr);
    }
}

bool InterruptGuard::requested() {
    return interrupted.load();
}

} // namespace chatbot::cli
