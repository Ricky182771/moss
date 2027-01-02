// En las pruebas, en lugar de chatbot::key_vault: la que llegue al llavero de verdad de quien la
// corre, aunque sea por load_startup_config, termina aquí.

#include "chatbot/system_key_vault.h"

#include <cstdio>
#include <cstdlib>

namespace chatbot {

KeyVault system_key_vault() {
    std::fputs("Una prueba pidió el llavero del sistema: usa fake_key_vault.hpp.\n", stderr);
    std::abort();
}

} // namespace chatbot
