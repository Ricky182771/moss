#ifndef CHATBOT_CLI_INTERRUPT_H
#define CHATBOT_CLI_INTERRUPT_H

namespace chatbot::cli {

/// Avisa de Ctrl+C mientras vive, sin matar el proceso: el primero solo marca requested(); el
/// segundo vuelve al manejador por defecto y mata el proceso (por si el aviso no basta). Al
/// destruirla se restaura el manejador de antes. Solo hay una a la vez. En POSIX, SIGTERM y SIGHUP
/// cuentan igual, sin matar nunca. La pantalla de Moss Code también la tiene: FTXUI sale de su
/// ciclo con esas señales y las vuelve a lanzar, y sin esto el proceso moriría antes de detener el
/// comando en curso.
/// Implementación por sistema: interrupt_posix.cpp o interrupt_windows.cpp (CMake elige).
class InterruptGuard {
public:
    InterruptGuard();
    ~InterruptGuard();
    InterruptGuard(const InterruptGuard&) = delete;
    InterruptGuard& operator=(const InterruptGuard&) = delete;

    /// true desde el primer aviso. Segura entre hilos y desde un manejador de señal.
    [[nodiscard]] static bool requested();
};

} // namespace chatbot::cli

#endif // CHATBOT_CLI_INTERRUPT_H
