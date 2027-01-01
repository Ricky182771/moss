// Las teclas de las preguntas del modo código y las que se ignoran por adelantadas.

#include "approval_keys.h"

#include <catch2/catch_test_macros.hpp>

using chatbot::cli::approval_key;
using chatbot::cli::ApprovalGuard;
using chatbot::cli::ApprovalKey;
using std::chrono::milliseconds;

TEST_CASE("approval_key: s, t, n y Esc; lo demás se ignora", "[pregunta]") {
    CHECK(approval_key(false, "s") == ApprovalKey::Yes);
    CHECK(approval_key(false, "S") == ApprovalKey::Yes);
    CHECK(approval_key(false, "t") == ApprovalKey::Always);
    CHECK(approval_key(false, "T") == ApprovalKey::Always);
    CHECK(approval_key(false, "n") == ApprovalKey::No);
    CHECK(approval_key(false, "N") == ApprovalKey::No);
    CHECK(approval_key(true, "") == ApprovalKey::Cancel);
    for (const char* other : {"", "y", "a", "sí", "ss", " ", "\n", "ş"}) {
        CHECK(approval_key(false, other) == ApprovalKey::Ignore);
    }
}

TEST_CASE("ApprovalGuard: 400 ms desde que se dibujó, y cada tecla los reinicia", "[pregunta]") {
    ApprovalGuard guard;
    ApprovalGuard::TimePoint now{};
    CHECK_FALSE(guard.accepts(1, now)); // No se ha dibujado.
    guard.drawn(1, now);
    now += milliseconds{399};
    CHECK_FALSE(guard.accepts(1, now));
    guard.drawn(1, now); // Redibujar no reinicia nada.
    now += milliseconds{399};
    CHECK_FALSE(guard.accepts(1, now));
    now += milliseconds{400};
    CHECK(guard.accepts(1, now));
    now += milliseconds{1};
    CHECK(guard.accepts(1, now)); // Ya abierta, no vuelve a esperar.
    CHECK_FALSE(guard.accepts(2, now));
    guard.drawn(2, now);
    CHECK_FALSE(guard.accepts(2, now));
}
