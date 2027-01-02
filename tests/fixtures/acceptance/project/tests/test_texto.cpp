#include "texto/texto.h"

#include <iostream>

namespace {

int failures = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::cerr << __FILE__ << ":" << __LINE__ << ": falló " #condition "\n";                \
            ++failures;                                                                            \
        }                                                                                          \
    } while (false)

void test_trim() {
    CHECK(texto::trim("  hola \n") == "hola");
    CHECK(texto::trim("dos palabras") == "dos palabras");
    CHECK(texto::trim(" \t ").empty());
}

void test_repeat() {
    CHECK(texto::repeat("ab", 3, "-") == "ab-ab-ab");
    CHECK(texto::repeat("ab", 1, "-") == "ab");
    CHECK(texto::repeat("ab", 0, "-").empty());
}

} // namespace

int main() {
    test_trim();
    test_repeat();
    if (failures > 0) {
        std::cerr << failures << " comprobaciones fallaron\n";
        return 1;
    }
    std::cout << "todo bien\n";
    return 0;
}
