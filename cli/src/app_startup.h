#ifndef CHATBOT_CLI_APP_STARTUP_H
#define CHATBOT_CLI_APP_STARTUP_H

#include "session.h"

#include "chatbot/config.h"
#include "chatbot/error.h"
#include "chatbot/result.h"

#include <string>
#include <string_view>

namespace chatbot::cli {

// Arranque común de la TUI (main.cpp) y de moss-rpc, para que las dos
// interfaces carguen lo mismo de los mismos lugares.

/// Modo portable (prepare_portable_data_dir si hay moss.portable) y
/// load_config con allow_missing_key_and_model. El error es el que la TUI
/// imprime al salir (y el RPC devuelve en initialize). Que solo falte la key
/// o el modelo no es error: lo dice validate_config.
[[nodiscard]] Result<Config> load_startup_config();

/// El entorno real del proceso (getenv); una variable que no existe da "".
[[nodiscard]] std::string_view process_env(std::string_view name);

/// SessionEnvironment con el sistema real: rutas por defecto (también en
/// modo portable), el entorno del proceso, CurlTransport, TavilySearch, el
/// reloj y la carpeta de descargas.
[[nodiscard]] SessionEnvironment app_session_environment();

/// Error de arranque de una pantalla de la TUI: por stderr, antes de abrir la
/// pantalla completa. Con doble clic en Windows, la ventana se cerraría al
/// salir sin que nadie leyera el error: ahí se espera un Enter. Devuelve el
/// código de salida (1).
int report_startup_error(const ChatError& error);

} // namespace chatbot::cli

#endif // CHATBOT_CLI_APP_STARTUP_H
