// DPAPI: cada key cifrada con la cuenta del usuario de Windows (nunca CRYPTPROTECT_LOCAL_MACHINE)
// y sin ventanas.

#include "chatbot/system_key_vault.h"

#include <windows.h>
// Después de windows.h: WIN32_LEAN_AND_MEAN los deja fuera.
#include <wincrypt.h>
#include <dpapi.h>

#include <limits>
#include <memory>
#include <optional>
#include <string>

namespace chatbot {

namespace {

/// Lo que devuelve DPAPI: se borra de memoria y se libera al salir.
struct Output {
    DATA_BLOB blob{};
    Output() = default;
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;
    ~Output() {
        if (blob.pbData != nullptr) {
            ::SecureZeroMemory(blob.pbData, blob.cbData);
            ::LocalFree(blob.pbData);
        }
    }
    [[nodiscard]] std::string text() const {
        return {reinterpret_cast<const char*>(blob.pbData), blob.cbData};
    }
};

std::optional<DATA_BLOB> input_of(const std::string& data) {
    if (data.size() > std::numeric_limits<DWORD>::max()) {
        return std::nullopt;
    }
    // DPAPI no escribe en la entrada, pero la pide sin const.
    return DATA_BLOB{static_cast<DWORD>(data.size()),
                     reinterpret_cast<BYTE*>(const_cast<char*>(data.data()))};
}

class DpapiCipher : public KeyCipher {
public:
    std::optional<std::string> protect(const std::string& plain) override {
        std::optional<DATA_BLOB> input = input_of(plain);
        Output output;
        if (!input.has_value() ||
            ::CryptProtectData(&*input, L"Moss: API key", nullptr, nullptr, nullptr,
                               CRYPTPROTECT_UI_FORBIDDEN, &output.blob) == 0) {
            return std::nullopt;
        }
        return output.text();
    }

    std::optional<std::string> unprotect(const std::string& sealed) override {
        std::optional<DATA_BLOB> input = input_of(sealed);
        Output output;
        if (!input.has_value() ||
            ::CryptUnprotectData(&*input, nullptr, nullptr, nullptr, nullptr,
                                 CRYPTPROTECT_UI_FORBIDDEN, &output.blob) == 0) {
            return std::nullopt;
        }
        return output.text();
    }
};

} // namespace

std::shared_ptr<KeyCipher> make_dpapi_cipher() { return std::make_shared<DpapiCipher>(); }

} // namespace chatbot
