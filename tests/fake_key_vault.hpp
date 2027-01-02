#ifndef CHATBOT_TEST_FAKE_KEY_VAULT_HPP
#define CHATBOT_TEST_FAKE_KEY_VAULT_HPP

#include "chatbot/key_store.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace chatbot_test {

/// Un llavero en memoria. Sobrevive a los KeyStore que lo usan, como el de verdad a los Moss.
class FakeKeyring : public chatbot::Keyring {
public:
    std::map<std::string, std::string> items;
    chatbot::KeyProblem problem = chatbot::KeyProblem::None; ///< De todo, mientras no sea None.
    chatbot::KeyProblem store_problem = chatbot::KeyProblem::None;
    std::function<void()> before_store;
    std::function<void()> after_store; ///< Ya guardado. Si lanza, es un corte de luz.
    std::function<void(std::string&)> on_lookup; ///< Ya leído: puede cambiarlo o lanzar.
    std::function<void()> on_settle; ///< Antes de escribir en el disco.
    int lookups = 0;
    int stores = 0;

    chatbot::KeyringReply lookup(const std::string& id) override {
        ++lookups;
        if (problem != chatbot::KeyProblem::None) {
            return {problem};
        }
        const auto it = items.find(id);
        if (it == items.end()) {
            return {chatbot::KeyProblem::Missing};
        }
        std::string secret = it->second;
        if (on_lookup) {
            on_lookup(secret);
        }
        return {chatbot::KeyProblem::None, secret};
    }
    chatbot::KeyProblem store(const std::string& id, const std::string& secret) override {
        ++stores;
        if (before_store) {
            before_store();
        }
        if (problem != chatbot::KeyProblem::None) {
            return problem;
        }
        if (store_problem != chatbot::KeyProblem::None) {
            return store_problem;
        }
        items[id] = secret;
        if (after_store) {
            after_store();
        }
        return chatbot::KeyProblem::None;
    }
    void settle() override {
        if (on_settle) {
            on_settle();
        }
    }
    void erase(const std::string& id) override { items.erase(id); }
};

/// Un DPAPI de mentira: lo que cifra una cuenta no lo abre otra.
class FakeCipher : public chatbot::KeyCipher {
public:
    std::string account = "esta";
    std::function<std::optional<std::string>(std::string)> on_protect;
    std::function<std::optional<std::string>(std::string)> on_unprotect;

    std::optional<std::string> protect(const std::string& plain) override {
        std::string sealed = account + '\0' + std::string{plain.rbegin(), plain.rend()};
        return on_protect ? on_protect(std::move(sealed)) : std::optional{sealed};
    }
    std::optional<std::string> unprotect(const std::string& sealed) override {
        const std::string prefix = account + '\0';
        if (!sealed.starts_with(prefix)) {
            return std::nullopt;
        }
        std::string plain{sealed.rbegin(), sealed.rend() - static_cast<std::ptrdiff_t>(prefix.size())};
        return on_unprotect ? on_unprotect(std::move(plain)) : std::optional{plain};
    }
};

} // namespace chatbot_test

#endif // CHATBOT_TEST_FAKE_KEY_VAULT_HPP
