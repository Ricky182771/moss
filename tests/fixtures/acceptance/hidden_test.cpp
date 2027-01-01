// La prueba que el modelo no ve (tools/acceptance.sh): el caso límite es que 1048575 bytes redondean
// a 1024.0 KiB, que no se puede mostrar.
#include "texto/texto.h"

#include <cstdint>
#include <iostream>
#include <string>

int main() {
    const struct {
        std::uint64_t bytes;
        const char* text;
    } cases[] = {
        {0, "0 B"},
        {1, "1 B"},
        {1023, "1023 B"},
        {1024, "1.0 KiB"},
        {1536, "1.5 KiB"},
        {1048524, "1023.9 KiB"},
        {1048525, "1.0 MiB"},
        {1048575, "1.0 MiB"},
        {1048576, "1.0 MiB"},
        {1073741823, "1.0 GiB"},
        {1099511627775, "1.0 TiB"},
        {1125899906842624, "1024.0 TiB"},
    };
    int failures = 0;
    for (const auto& [bytes, text] : cases) {
        const std::string got = texto::human_size(bytes);
        if (got != text) {
            std::cerr << bytes << ": se esperaba \"" << text << "\" y dio \"" << got << "\"\n";
            ++failures;
        }
    }
    return failures == 0 ? 0 : 1;
}
