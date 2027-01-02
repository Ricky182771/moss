// KeyStore (key_store.h) con un llavero y un DPAPI falsos: qué se lee, qué se guarda y que la
// migración no pierda una key en ninguno de sus puntos de corte.

#include "chatbot/key_store.h"

#include "chatbot/config.h"
#include "chatbot/platform.h"
#include "chatbot/system_key_vault.h"

#include "fake_key_vault.hpp"
#include "temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>

using Catch::Matchers::ContainsSubstring;
using chatbot::Credentials;
using chatbot::KeyProblem;
using chatbot::KeyStore;
using chatbot::KeyVault;
using chatbot::StoredKeys;
using chatbot_test::FakeCipher;
using chatbot_test::FakeKeyring;

namespace {

using Keys = std::map<std::string, std::string>;

const Keys kKeys{{"nvidia", "nvapi-clave-ficticia-uno"},
                 {"search:tavily", "tvly-clave-ficticia-dos"},
                 {"desconocida", "ñ \"clave\" ficticia"}};

struct PowerCut : std::runtime_error {
    PowerCut() : std::runtime_error("corte") {}
};

struct Disk {
    chatbot_test::ScopedTempDir dir;
    std::shared_ptr<FakeKeyring> keyring = std::make_shared<FakeKeyring>();
    std::shared_ptr<FakeCipher> cipher = std::make_shared<FakeCipher>();

    [[nodiscard]] std::string path() const { return (dir.path() / "credentials.json").string(); }
    [[nodiscard]] KeyVault with_keyring() const { return {keyring, nullptr}; }
    [[nodiscard]] KeyVault with_cipher() const { return {nullptr, cipher}; }

    void write(const std::string& text) const {
        REQUIRE_FALSE(chatbot::write_file_atomic(path(), text, chatbot::FilePrivacy::Private,
                                                 chatbot::FolderPrivacy::Private));
    }
    void write_plain(const Keys& keys = kKeys) const {
        write(nlohmann::json{{"version", 1}, {"keys", keys}}.dump());
    }
    [[nodiscard]] std::string text() const {
        std::ifstream file{path(), std::ios::binary};
        std::ostringstream out;
        out << file.rdbuf();
        return out.str();
    }
    [[nodiscard]] nlohmann::json json() const { return nlohmann::json::parse(text()); }
    /// Ninguna de las keys está en claro en la carpeta.
    [[nodiscard]] bool clean(const Keys& keys = kKeys) const {
        for (const auto& entry : std::filesystem::directory_iterator{dir.path()}) {
            std::ifstream file{entry.path(), std::ios::binary};
            std::ostringstream out;
            out << file.rdbuf();
            for (const auto& [name, key] : keys) {
                if (out.str().find(key.substr(0, 10)) != std::string::npos) {
                    return false;
                }
            }
        }
        return true;
    }
};

Keys keys_of(KeyStore& store) {
    const chatbot::Result<StoredKeys> stored = store.load();
    REQUIRE(stored.is_ok());
    CHECK(stored.value().problem == KeyProblem::None);
    CHECK(stored.value().message.empty());
    return stored.value().credentials.keys;
}
Keys keys_with(const Disk& disk, const KeyVault& vault) {
    KeyStore store{disk.path(), vault};
    return keys_of(store);
}

/// Ningún mensaje lleva una key.
bool tells_no_key(const std::string& message) {
    for (const auto& [name, key] : kKeys) {
        if (message.find(key) != std::string::npos) {
            return false;
        }
    }
    return true;
}

KeyStore::Saved put(KeyStore& store, const std::string& name, const std::string& key) {
    return store.update([&](Credentials& credentials) { credentials.keys[name] = key; });
}

} // namespace

TEST_CASE("migrar: la versión 1 pasa al llavero o a DPAPI, con un solo aviso", "[keys]") {
    const Disk disk;
    disk.write_plain();
    const bool keyring = GENERATE(true, false);
    const KeyVault vault = keyring ? disk.with_keyring() : disk.with_cipher();

    KeyStore store{disk.path(), vault};
    CHECK(keys_of(store) == kKeys); // Al arrancar se leen antes de migrar.
    CHECK(store.migrate() == (keyring ? "Tus API keys ahora están en el llavero del sistema."
                                      : "Tus API keys ahora están cifradas con tu cuenta de "
                                        "Windows."));
    CHECK(store.closed_names().empty()); // Moss Code las tapa desde este arranque.
    CHECK(keys_of(store) == kKeys);
    CHECK(disk.clean());
    CHECK(disk.json().at("version") == 2);
    CHECK(disk.json().at("store") == (keyring ? "keyring" : "dpapi"));
    if (keyring) {
        CHECK(disk.json().at("id").get<std::string>().size() == 32);
        CHECK(disk.json().at("names") ==
              nlohmann::json::array({"desconocida", "nvidia", "search:tavily"}));
        CHECK(disk.keyring->items.size() == 1);
    }
    const std::string before = disk.text();
    KeyStore again{disk.path(), vault};
    CHECK(again.migrate().empty());
    CHECK(keys_of(again) == kKeys);
    CHECK(disk.text() == before);
}

TEST_CASE("migrar: sin keys no se abre el llavero ni se escribe", "[keys]") {
    const Disk disk;
    KeyStore store{disk.path(), disk.with_keyring()};
    SECTION("sin archivo") {
        CHECK(store.migrate().empty());
        CHECK_FALSE(std::filesystem::exists(disk.path()));
    }
    SECTION("archivo sin keys") {
        disk.write_plain({});
        const std::string before = disk.text();
        CHECK(store.migrate().empty());
        CHECK(disk.text() == before);
    }
    CHECK(disk.keyring->lookups + disk.keyring->stores == 0);
}

TEST_CASE("migrar al llavero: un corte o un fallo en cada paso no pierde nada", "[keys]") {
    const Disk disk;
    disk.write_plain();
    const std::string original = disk.text();
    KeyStore store{disk.path(), disk.with_keyring()};
    bool cut = false;
    bool tells = true;

    SECTION("corte antes de guardar") {
        disk.keyring->before_store = [] { throw PowerCut{}; };
        cut = true;
    }
    SECTION("corte después de guardar") {
        disk.keyring->after_store = [] { throw PowerCut{}; };
        cut = true;
    }
    SECTION("corte después de leer de vuelta") {
        disk.keyring->on_lookup = [](std::string&) { throw PowerCut{}; };
        cut = true;
    }
    SECTION("corte antes de que el llavero escriba en el disco") {
        disk.keyring->on_settle = [&] {
            disk.keyring->items.clear();
            throw PowerCut{};
        };
        cut = true;
    }
    SECTION("no se pudo guardar") { disk.keyring->store_problem = KeyProblem::Failed; }
    SECTION("se canceló el diálogo") { disk.keyring->problem = KeyProblem::Cancelled; }
    SECTION("se acabó el tiempo") { disk.keyring->problem = KeyProblem::TimedOut; }
    SECTION("bloqueado") { disk.keyring->problem = KeyProblem::Locked; }
    SECTION("no hay llavero") {
        disk.keyring->problem = KeyProblem::NoKeyring;
        tells = false; // Como siempre.
    }
    SECTION("se lee otra cosa") {
        disk.keyring->on_lookup = [](std::string& secret) { secret = R"({"nvidia":"otra"})"; };
    }
    SECTION("se lee basura") {
        disk.keyring->on_lookup = [](std::string& secret) { secret.pop_back(); };
    }
    SECTION("deja de responder al leer de vuelta") {
        disk.keyring->after_store = [&] { disk.keyring->problem = KeyProblem::TimedOut; };
    }
    SECTION("no se puede escribir el archivo") {
        std::filesystem::create_directory(disk.path() + ".tmp");
    }

    if (cut) {
        CHECK_THROWS_AS((void)store.migrate(), PowerCut);
    } else {
        const std::string notice = store.migrate();
        CHECK(notice.empty() != tells);
        CHECK(tells_no_key(notice));
        CHECK(notice.find('\n') == std::string::npos);
        CHECK(disk.keyring->items.empty()); // Borró lo que alcanzó a crear.
    }
    CHECK(disk.text() == original);
    CHECK(keys_with(disk, disk.with_keyring()) == kKeys);

    // El siguiente arranque, ya sin fallos.
    std::filesystem::remove(disk.path() + ".tmp");
    disk.keyring->problem = disk.keyring->store_problem = KeyProblem::None;
    disk.keyring->before_store = disk.keyring->after_store = nullptr;
    disk.keyring->on_lookup = nullptr;
    disk.keyring->on_settle = nullptr;
    KeyStore next{disk.path(), disk.with_keyring()};
    CHECK_FALSE(next.migrate().empty());
    CHECK(keys_of(next) == kKeys);
    CHECK(disk.clean());
}

TEST_CASE("migrar a DPAPI: un corte o un fallo en cada paso no pierde nada", "[keys]") {
    const Disk disk;
    disk.write_plain();
    const std::string original = disk.text();
    KeyStore store{disk.path(), disk.with_cipher()};
    bool cut = false;

    SECTION("corte al cifrar") {
        disk.cipher->on_protect = [](std::string) -> std::optional<std::string> { throw PowerCut{}; };
        cut = true;
    }
    SECTION("corte al abrir de vuelta") {
        disk.cipher->on_unprotect = [](std::string) -> std::optional<std::string> {
            throw PowerCut{};
        };
        cut = true;
    }
    SECTION("no cifra") {
        disk.cipher->on_protect = [](std::string) { return std::optional<std::string>{}; };
    }
    SECTION("no abre lo que cifró") {
        disk.cipher->on_unprotect = [](std::string) { return std::optional<std::string>{}; };
    }
    SECTION("abre otra cosa") {
        disk.cipher->on_unprotect = [](std::string plain) { return std::optional{plain + "x"}; };
    }
    SECTION("no se puede escribir el archivo") {
        std::filesystem::create_directory(disk.path() + ".tmp");
    }
    SECTION("otro Moss guarda entre leer y reemplazar") {
        disk.cipher->on_unprotect = [&disk, &original](std::string plain) {
            disk.write(original + " ");
            return std::optional{plain};
        };
    }

    if (cut) {
        CHECK_THROWS_AS((void)store.migrate(), PowerCut);
    } else {
        const std::string notice = store.migrate();
        CHECK_FALSE(notice.empty());
        CHECK(tells_no_key(notice));
    }
    CHECK(disk.json() == nlohmann::json::parse(original));
    disk.cipher->on_protect = disk.cipher->on_unprotect = nullptr;
    CHECK(keys_with(disk, disk.with_cipher()) == kKeys);
}

TEST_CASE("migrar: un Moss anterior guarda entre leer y reemplazar", "[keys]") {
    const Disk disk;
    disk.write_plain();
    Keys newer = kKeys;
    newer["openai"] = "sk-clave-ficticia-tres";
    const auto other = [&] { disk.write_plain(newer); }; // Sin el candado.
    SECTION("antes de guardar en el llavero") { disk.keyring->before_store = other; }
    SECTION("después de leer de vuelta") {
        disk.keyring->on_lookup = [&](std::string&) { other(); };
    }
    KeyStore store{disk.path(), disk.with_keyring()};
    CHECK_THAT(store.migrate(), ContainsSubstring("cambiaron"));
    CHECK(keys_of(store) == newer);
    CHECK(disk.keyring->items.empty());

    disk.keyring->before_store = nullptr;
    disk.keyring->on_lookup = nullptr;
    KeyStore next{disk.path(), disk.with_keyring()};
    CHECK_FALSE(next.migrate().empty());
    CHECK(keys_of(next) == newer);
}

TEST_CASE("dos Moss migran a la vez: uno lo hace y el otro sigue con sus keys", "[keys]") {
    const Disk disk;
    disk.write_plain();
    KeyStore first{disk.path(), disk.with_keyring()};
    KeyStore second{disk.path(), disk.with_keyring()};
    disk.keyring->before_store = [&] {
        disk.keyring->before_store = nullptr;
        CHECK(second.migrate().empty());
        CHECK(keys_of(second) == kKeys);
    };
    CHECK_FALSE(first.migrate().empty());
    CHECK(keys_of(first) == kKeys);
    CHECK(keys_of(second) == kKeys); // Ya de la versión 2.
    CHECK(disk.keyring->items.size() == 1);
}

TEST_CASE("leer la versión 2: cada problema con su mensaje, nunca como si no hubiera keys",
          "[keys]") {
    const Disk disk;
    disk.write_plain();
    REQUIRE_FALSE(KeyStore(disk.path(), disk.with_keyring()).migrate().empty());
    const std::string before = disk.text();
    const auto [problem, text] = GENERATE(table<KeyProblem, std::string>({
        {KeyProblem::NoKeyring, "aquí no hay uno"},
        {KeyProblem::Locked, "bloqueado"},
        {KeyProblem::Cancelled, "se canceló"},
        {KeyProblem::TimedOut, "no respondió a tiempo"},
        {KeyProblem::Failed, "dio un error"},
    }));
    INFO(text);
    disk.keyring->problem = problem;
    KeyStore store{disk.path(), disk.with_keyring()};
    CHECK(store.closed_names().contains("nvidia"));
    const StoredKeys stored = store.load().value();
    CHECK(stored.problem == problem);
    CHECK_THAT(stored.message, ContainsSubstring(text));
    CHECK(stored.credentials.keys.empty());
    CHECK(stored.hides("nvidia"));
    CHECK(store.closed_names().empty());

    // Guardar no toca nada, ni el archivo ni el llavero.
    const auto items = disk.keyring->items;
    const KeyStore::Saved saved = put(store, "nvidia", "nvapi-otra-clave");
    REQUIRE(saved.error.has_value());
    CHECK_THAT(saved.error->message, ContainsSubstring("No se guardó nada"));
    CHECK(disk.text() == before);
    CHECK(disk.keyring->items == items);

    // Se recuerda el fallo: un diálogo cancelado no sale tres veces.
    const int lookups = disk.keyring->lookups;
    (void)store.load();
    CHECK(disk.keyring->lookups == lookups);
    disk.keyring->problem = KeyProblem::None;
    store.forget_problem();
    CHECK(keys_of(store) == kKeys);
}

TEST_CASE("sin el llavero de este sistema, la versión 2 tampoco se toca", "[keys]") {
    const Disk disk;
    disk.write_plain();
    const bool keyring = GENERATE(true, false);
    REQUIRE_FALSE(
        KeyStore(disk.path(), keyring ? disk.with_keyring() : disk.with_cipher()).migrate().empty());
    const std::string before = disk.text();
    KeyStore store{disk.path(), keyring ? disk.with_cipher() : disk.with_keyring()};
    CHECK(store.migrate().empty());
    CHECK(store.load().value().problem == KeyProblem::NoKeyring);
    CHECK_THAT(store.load().value().message, ContainsSubstring("CHAT_API_KEY"));
    CHECK(put(store, "nvidia", "nvapi-otra").error.has_value());
    CHECK(disk.text() == before);
}

TEST_CASE("el elemento no está: se piden las keys y se guardan con el mismo id", "[keys]") {
    const Disk disk;
    disk.write_plain();
    REQUIRE_FALSE(KeyStore(disk.path(), disk.with_keyring()).migrate().empty());
    const std::string id = disk.json().at("id");
    const auto there = disk.keyring->items; // El llavero de la otra computadora.
    disk.keyring->items.clear();

    KeyStore store{disk.path(), disk.with_keyring()};
    const StoredKeys stored = store.load().value();
    CHECK(stored.problem == KeyProblem::Missing);
    CHECK_THAT(stored.message, ContainsSubstring("viene de otra"));
    const KeyStore::Saved saved = put(store, "nvidia", "nvapi-nueva-de-aqui");
    CHECK_FALSE(saved.error.has_value());
    CHECK(keys_of(store) == Keys{{"nvidia", "nvapi-nueva-de-aqui"}});
    CHECK(disk.json().at("id") == id);

    disk.keyring->items = there; // De regreso en la primera, las suyas siguen ahí.
    CHECK(keys_with(disk, disk.with_keyring()) == kKeys);
}

TEST_CASE("guardar en el llavero: lee lo último, reemplaza completo y lo comprueba", "[keys]") {
    const Disk disk;
    disk.write_plain();
    KeyStore store{disk.path(), disk.with_keyring()};
    REQUIRE_FALSE(store.migrate().empty());
    REQUIRE(keys_of(store) == kKeys);
    KeyStore other{disk.path(), disk.with_keyring()};
    REQUIRE_FALSE(put(other, "openai", "sk-clave-de-otro-moss").error.has_value());

    const KeyStore::Saved saved = put(store, "nvidia", "nvapi-cambiada-aqui");
    CHECK_FALSE(saved.error.has_value());
    CHECK(saved.notice.empty());
    Keys expected = kKeys;
    expected["openai"] = "sk-clave-de-otro-moss";
    expected["nvidia"] = "nvapi-cambiada-aqui";
    CHECK(keys_of(store) == expected);
    CHECK(disk.keyring->items.size() == 1);
    CHECK(disk.json().at("names").size() == 4);

    CHECK_FALSE(store.update([](Credentials& c) { c.keys.erase("openai"); }).error.has_value());
    CHECK(disk.json().at("names").size() == 3);
    CHECK(disk.clean(expected));

    SECTION("si no queda lo que se guardó, es un error y vuelve lo de antes") {
        int reads = 0;
        disk.keyring->on_lookup = [&reads](std::string& secret) {
            if (++reads == 2) { // La de comprobar.
                secret = "{}";
            }
        };
        const KeyStore::Saved bad = put(store, "nvidia", "nvapi-que-no-queda");
        disk.keyring->on_lookup = nullptr;
        REQUIRE(bad.error.has_value());
        CHECK(tells_no_key(bad.error->message));
        CHECK(keys_of(store).at("nvidia") == "nvapi-cambiada-aqui");
    }
    SECTION("si otro Moss tiene el candado, se dice") {
        std::string why;
        const auto lock = chatbot::FileLock::try_lock(disk.path() + ".lock", why);
        REQUIRE(lock != nullptr);
        const KeyStore::Saved busy = put(store, "nvidia", "nvapi-otra");
        REQUIRE(busy.error.has_value());
        CHECK_THAT(busy.error->message, ContainsSubstring("otro Moss"));
    }
}

TEST_CASE("la primera key se guarda cifrada, y si no se puede se dice", "[keys]") {
    const Disk disk;
    const std::string key = "nvapi-la-primera-clave";
    SECTION("llavero") {
        KeyStore store{disk.path(), disk.with_keyring()};
        const KeyStore::Saved saved = put(store, "nvidia", key);
        CHECK_FALSE(saved.error.has_value());
        CHECK(saved.notice.empty());
        CHECK(disk.json().at("store") == "keyring");
        CHECK(disk.clean({{"nvidia", key}}));
        CHECK(keys_of(store) == Keys{{"nvidia", key}});
    }
    SECTION("DPAPI") {
        KeyStore store{disk.path(), disk.with_cipher()};
        CHECK(put(store, "nvidia", key).notice.empty());
        CHECK(disk.json().at("store") == "dpapi");
        CHECK(disk.clean({{"nvidia", key}}));
    }
    SECTION("sin llavero, versión 1") {
        const auto [problem, text] = GENERATE(table<KeyProblem, std::string>({
            {KeyProblem::NoKeyring, "aquí no hay un llavero"},
            {KeyProblem::Locked, "bloqueado"},
            {KeyProblem::Cancelled, "se canceló"},
        }));
        disk.keyring->problem = problem;
        KeyStore store{disk.path(), disk.with_keyring()};
        const KeyStore::Saved saved = put(store, "nvidia", key);
        CHECK_FALSE(saved.error.has_value());
        CHECK_THAT(saved.notice, ContainsSubstring("sin cifrar") && ContainsSubstring(text));
        CHECK(disk.json() ==
              nlohmann::json{{"version", 1}, {"keys", {{"nvidia", key}}}});
        CHECK(chatbot::check_secret_file(disk.path()) == chatbot::SecretFileState::Private);
        // Quitarla no dice nada.
        CHECK(store.update([](Credentials& c) { c.keys.clear(); }).notice.empty());
    }
}

TEST_CASE("un archivo en claro con keys sigue en claro al guardar, sin otro diálogo", "[keys]") {
    const Disk disk;
    disk.write_plain();
    disk.keyring->problem = KeyProblem::Cancelled;
    KeyStore store{disk.path(), disk.with_keyring()};
    REQUIRE_FALSE(store.migrate().empty());
    const int stores = disk.keyring->stores;
    const KeyStore::Saved saved = put(store, "nvidia", "nvapi-cambiada");
    CHECK_FALSE(saved.error.has_value());
    CHECK_THAT(saved.notice, ContainsSubstring("se canceló"));
    CHECK(disk.keyring->stores == stores);
    CHECK(keys_of(store).at("nvidia") == "nvapi-cambiada");
    CHECK(keys_of(store).size() == kKeys.size());
}

TEST_CASE("DPAPI: una key que no se abre no tumba a las demás y se conserva tal cual", "[keys]") {
    const Disk disk;
    disk.write_plain({{"ajena", "clave-de-otra-cuenta"}, {"otra", "clave-ajena-dos"}});
    disk.cipher->account = "otra-pc";
    REQUIRE_FALSE(KeyStore(disk.path(), disk.with_cipher()).migrate().empty());
    const nlohmann::json foreign = disk.json().at("keys");
    disk.cipher->account = "esta";

    KeyStore store{disk.path(), disk.with_cipher()};
    REQUIRE_FALSE(put(store, "nvidia", "nvapi-clave-de-aqui").error.has_value());
    const StoredKeys stored = store.load().value();
    CHECK(stored.problem == KeyProblem::Missing);
    CHECK_THAT(stored.message, ContainsSubstring("ajena, otra"));
    CHECK(stored.credentials.keys == Keys{{"nvidia", "nvapi-clave-de-aqui"}});
    CHECK(stored.hides("ajena"));
    CHECK_FALSE(stored.hides("nvidia"));
    CHECK_FALSE(stored.hides("openai"));
    CHECK(disk.json().at("keys").at("ajena") == foreign.at("ajena"));

    // Escribirla otra vez la reemplaza; borrar su endpoint la quita. La que no cambia, igual.
    const nlohmann::json mine = disk.json().at("keys").at("nvidia");
    REQUIRE_FALSE(put(store, "ajena", "clave-nueva-de-aqui").error.has_value());
    REQUIRE_FALSE(store.update([](Credentials& c) { c.keys.erase("otra"); }).error.has_value());
    CHECK(keys_of(store) == Keys{{"ajena", "clave-nueva-de-aqui"}, {"nvidia", "nvapi-clave-de-aqui"}});
    CHECK(disk.json().at("keys").at("nvidia") == mine);
}

TEST_CASE("CHAT_KEY_STORE=file: nunca abre el llavero, salvo para salir de él", "[keys]") {
    const Disk disk;
    SECTION("archivo en claro o sin archivo") {
        KeyStore store{disk.path(), disk.with_keyring(), true};
        CHECK(store.migrate().empty());
        CHECK(put(store, "nvidia", "nvapi-en-claro").notice.empty());
        CHECK(store.migrate().empty());
        CHECK(keys_of(store) == Keys{{"nvidia", "nvapi-en-claro"}});
        CHECK(disk.json().at("version") == 1);
        CHECK(disk.keyring->lookups + disk.keyring->stores == 0);
    }
    SECTION("de la versión 2 a la 1, diciéndolo") {
        disk.write_plain();
        const KeyVault vault = GENERATE(true, false) ? disk.with_keyring() : disk.with_cipher();
        REQUIRE_FALSE(KeyStore(disk.path(), vault).migrate().empty());
        KeyStore store{disk.path(), vault, true};
        CHECK_THAT(store.migrate(), ContainsSubstring("sin cifrar"));
        CHECK(disk.json() == nlohmann::json{{"version", 1}, {"keys", kKeys}});
    }
    SECTION("si no se pueden abrir, al guardar se conserva el archivo anterior") {
        disk.write_plain();
        REQUIRE_FALSE(KeyStore(disk.path(), disk.with_keyring()).migrate().empty());
        const std::string before = disk.text();
        disk.keyring->problem = KeyProblem::NoKeyring;
        KeyStore store{disk.path(), disk.with_keyring(), true};
        CHECK(store.migrate().empty());
        CHECK(disk.text() == before);
        const KeyStore::Saved saved = put(store, "nvidia", "nvapi-del-servidor");
        CHECK_FALSE(saved.error.has_value());
        CHECK_THAT(saved.notice, ContainsSubstring(".v2-1"));
        CHECK(keys_of(store) == Keys{{"nvidia", "nvapi-del-servidor"}});
        std::ifstream kept{disk.path() + ".v2-1", std::ios::binary};
        std::ostringstream text;
        text << kept.rdbuf();
        CHECK(text.str() == before);
    }
    SECTION("si se abren hasta guardar, pasan todas y se dice") {
        disk.write_plain();
        REQUIRE_FALSE(KeyStore(disk.path(), disk.with_keyring()).migrate().empty());
        disk.keyring->problem = KeyProblem::Cancelled;
        KeyStore store{disk.path(), disk.with_keyring(), true};
        CHECK(store.migrate().empty());
        disk.keyring->problem = KeyProblem::None;
        CHECK_THAT(put(store, "openai", "sk-clave-ficticia-tres").notice,
                   ContainsSubstring("sin cifrar") && ContainsSubstring("llavero"));
        CHECK(keys_of(store).size() == kKeys.size() + 1);
    }
    std::string warning;
    CHECK(chatbot::key_store_forces_file("file", warning));
    CHECK_FALSE(chatbot::key_store_forces_file("", warning));
    CHECK(warning.empty());
    CHECK_FALSE(chatbot::key_store_forces_file("keyring", warning));
    CHECK_THAT(warning, ContainsSubstring("CHAT_KEY_STORE"));
}

TEST_CASE("credentials.json que no se entiende: error, sin migrar ni tocarlo", "[keys]") {
    const Disk disk;
    const std::string secret = "nvapi-clave-ficticia-uno";
    const std::string text = GENERATE_COPY(
        std::string{"{\"version\":1,\"keys\":{\"nvidia\":\""} + secret,
        std::string{"[1]"}, std::string{"{}"}, std::string{R"({"version":"1"})"},
        R"({"version":3,"keys":{"nvidia":")" + secret + "\"}}",
        R"({"version":1,"keys":{"nvidia":[")" + secret + "\"]}}",
        R"({"version":1,"keys":[")" + secret + "\"]}",
        std::string{R"({"version":2})"}, std::string{R"({"version":2,"store":"otro"})"},
        std::string{R"({"version":2,"store":5,"id":"a"})"},
        std::string{R"({"version":2,"store":"keyring"})"},
        std::string{R"({"version":2,"store":"keyring","id":""})"},
        std::string{R"({"version":2,"store":"keyring","id":7})"},
        std::string{R"({"version":2,"store":"dpapi","keys":{"nvidia":5}})"},
        std::string{R"({"version":2,"store":"dpapi","keys":{"nvidia":"no es base64"}})"});
    INFO(text);
    disk.write(text);
    KeyStore store{disk.path(), {disk.keyring, disk.cipher}};
    CHECK(store.migrate().empty());
    const chatbot::Result<StoredKeys> stored = store.load();
    REQUIRE(stored.is_error());
    CHECK(stored.error().message.find(secret) == std::string::npos);
    CHECK(put(store, "nvidia", "nvapi-otra").error.has_value());
    CHECK(disk.text() == text);
    CHECK(disk.keyring->items.empty());
}

#ifndef _WIN32
TEST_CASE("credentials.json con permisos abiertos no se migra", "[keys]") {
    const Disk disk;
    disk.write_plain();
    std::filesystem::permissions(disk.path(), std::filesystem::perms::group_read,
                                 std::filesystem::perm_options::add);
    KeyStore store{disk.path(), disk.with_keyring()};
    CHECK(store.migrate().empty());
    CHECK_THAT(store.load().error().message, ContainsSubstring("chmod 600"));
    CHECK(disk.keyring->stores == 0);
    CHECK(disk.json().at("version") == 1);
}
#endif

TEST_CASE("load_config con las keys en el llavero", "[keys]") {
    const Disk disk;
    disk.write_plain();
    REQUIRE_FALSE(KeyStore(disk.path(), disk.with_keyring()).migrate().empty());
    const std::string config_path = (disk.dir.path() / "config.json").string();
    std::ofstream{config_path} << R"({"provider":"nvidia","model":"m"})";
    std::map<std::string, std::string> variables;
    KeyStore store{disk.path(), disk.with_keyring()};
    chatbot::ConfigOptions options;
    options.env = [&](std::string_view name) -> std::string_view {
        const auto it = variables.find(std::string{name});
        return it != variables.end() ? std::string_view{it->second} : std::string_view{};
    };
    options.path = [&] { return std::optional{config_path}; };
    options.keys = &store;
    options.allow_missing_key_and_model = true;
    const int lookups = disk.keyring->lookups;

    SECTION("se usa la del proveedor") {
        CHECK(chatbot::load_config(options).value().api_key == kKeys.at("nvidia"));
    }
    SECTION("con CHAT_API_KEY no se abre") {
        variables["CHAT_API_KEY"] = "nvapi-del-entorno";
        CHECK(chatbot::load_config(options).value().api_key == "nvapi-del-entorno");
        CHECK(disk.keyring->lookups == lookups);
    }
    SECTION("cerrado: Moss abre y nunca dice que falta la key") {
        disk.keyring->problem = KeyProblem::Cancelled;
        const chatbot::Config config = chatbot::load_config(options).value();
        CHECK(config.api_key.empty());
        const auto error = chatbot::validate_config(config);
        REQUIRE(error.has_value());
        CHECK_THAT(error->message, ContainsSubstring("se canceló"));
        CHECK_THAT(error->message, !ContainsSubstring("Falta"));
    }
    SECTION("cerrado, con un servidor local: sigue, con aviso") {
        disk.keyring->problem = KeyProblem::Cancelled;
        variables["CHAT_BASE_URL"] = "http://localhost:1/v1";
        const chatbot::Config config = chatbot::load_config(options).value();
        CHECK_FALSE(chatbot::validate_config(config).has_value());
        REQUIRE(config.warnings.size() == 1);
        CHECK_THAT(config.warnings[0], ContainsSubstring("se canceló"));
    }
}

#ifdef _WIN32
TEST_CASE("DPAPI de verdad: cifra, abre y no confunde lo dañado", "[keys][windows]") {
    const auto cipher = chatbot::make_dpapi_cipher();
    for (const auto& [name, key] : kKeys) {
        const std::optional<std::string> sealed = cipher->protect(key);
        REQUIRE(sealed.has_value());
        CHECK(sealed->find(key) == std::string::npos);
        CHECK(cipher->unprotect(*sealed) == key);
        std::string broken = *sealed;
        broken[broken.size() / 2] = static_cast<char>(broken[broken.size() / 2] ^ 1);
        CHECK_FALSE(cipher->unprotect(broken).has_value());
    }
    CHECK_FALSE(cipher->unprotect("").has_value());

    const Disk disk;
    disk.write_plain();
    KeyStore store{disk.path(), {nullptr, cipher}};
    CHECK_FALSE(store.migrate().empty());
    CHECK(keys_with(disk, {nullptr, cipher}) == kKeys);
    CHECK(disk.clean());
}
#endif
