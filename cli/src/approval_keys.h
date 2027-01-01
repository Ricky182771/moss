#ifndef CHATBOT_CLI_APPROVAL_KEYS_H
#define CHATBOT_CLI_APPROVAL_KEYS_H

#include <chrono>
#include <cstddef>
#include <optional>
#include <string_view>

namespace chatbot::cli {

/// Lo que contesta una tecla a una pregunta del modo código.
enum class ApprovalKey { Yes, Always, No, Cancel, Ignore };

/// La regla de sus teclas, como la de yes_no.h y con una respuesta más: s/S sí, t/T sí a todo, n/N
/// no y Esc cancela. Lo demás se ignora, también Enter. character: el texto del evento si es un
/// carácter; si no, vacío.
[[nodiscard]] constexpr ApprovalKey approval_key(bool escape, std::string_view character) {
    if (escape) {
        return ApprovalKey::Cancel;
    }
    if (character == "s" || character == "S") {
        return ApprovalKey::Yes;
    }
    if (character == "t" || character == "T") {
        return ApprovalKey::Always;
    }
    if (character == "n" || character == "N") {
        return ApprovalKey::No;
    }
    return ApprovalKey::Ignore;
}

/// Las teclas que ya iban en camino cuando apareció la pregunta no la contestan: se ignoran las de
/// los primeros kQuiet desde que se dibujó, y cada una de ellas reinicia la cuenta.
class ApprovalGuard {
public:
    using TimePoint = std::chrono::steady_clock::time_point;
    static constexpr std::chrono::milliseconds kQuiet{400};

    /// La pregunta number se dibujó en now; solo cuenta la primera vez.
    void drawn(std::size_t number, TimePoint now) {
        if (number_ != number) {
            number_ = number;
            since_ = now;
            open_ = false;
        }
    }

    /// true si una tecla en now puede contestar la pregunta number.
    [[nodiscard]] bool accepts(std::size_t number, TimePoint now) {
        if (number_ != number) {
            return false; // Todavía no se ve.
        }
        if (!open_ && now - since_ < kQuiet) {
            since_ = now;
            return false;
        }
        open_ = true;
        return true;
    }

private:
    std::optional<std::size_t> number_;
    TimePoint since_{};
    bool open_ = false;
};

} // namespace chatbot::cli

#endif // CHATBOT_CLI_APPROVAL_KEYS_H
