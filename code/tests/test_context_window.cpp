// Lo que dicen los servidores cuando la petición no cabe, y la cuenta de tokens.

#include "context_window.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <optional>
#include <string>

using chatbot::ChatError;
using chatbot::ErrorKind;
using chatbot::code::context_overflow;
using chatbot::code::ContextOverflow;

TEST_CASE("contexto: las frases de los servidores", "[contexto]") {
    struct Row {
        std::string message;
        std::optional<std::size_t> window;
    };
    const Row rows[] = {
        {"This model's maximum context length is 131072 tokens. However, you requested 140000 "
         "tokens (136000 in the messages, 4000 in the completion).", 131072},
        {"Error code: 400 - maximum context length is 8,192 tokens", 8192},
        {"Prompt contains 40000 tokens and 0 draft tokens, too large for model with 32768 maximum "
         "context length", 32768},
        {"'max_tokens' is too large: 4096. This model's maximum context length is 16384 tokens and "
         "your request has 15000 input tokens", 16384},
        {"The input (9000 tokens) is longer than the model's maximum context length", std::nullopt},
        {"The input token count (1200000) exceeds the maximum number of tokens allowed (1048576).",
         1048576},
        {"the request exceeds the available context size (4096 tokens), try increasing it", 4096},
        {"Your input exceeds the context window of this model. Please adjust your input.",
         std::nullopt},
        {"prompt is too long: 212345 tokens > 200000 maximum", 200000},
        {"input length and `max_tokens` exceed context limit: 188240 + 21333 > 200000", 200000},
        {"Input length 40000 exceeds the limit", std::nullopt},
        {"CONTEXT_LENGTH_EXCEEDED", std::nullopt},
        // Un número absurdo no es una ventana.
        {"maximum context length is 12 tokens", std::nullopt},
        {"maximum context length is 99999999999999999999999 tokens", std::nullopt},
    };
    for (const Row& row : rows) {
        INFO(row.message);
        for (const int status : {400, 413}) {
            const std::optional<ContextOverflow> overflow =
                context_overflow(ChatError{ErrorKind::InvalidRequest, status, row.message, {}});
            REQUIRE(overflow.has_value());
            CHECK(overflow->window == row.window);
        }
        CHECK_FALSE(context_overflow(ChatError{ErrorKind::Server, 500, row.message, {}}));
    }
    ChatError by_code{ErrorKind::InvalidRequest, 400, "Bad request", {}};
    CHECK_FALSE(context_overflow(by_code));
    by_code.code = "context_length_exceeded";
    CHECK(context_overflow(by_code).has_value());
}

TEST_CASE("contexto: otros 400 no son de contexto", "[contexto]") {
    for (const char* message :
         {"Unsupported parameter: temperature", "stream_options is not supported", "",
          "Invalid tool schema: maximum depth", "messages: roles must alternate",
          "input length must be positive"}) {
        INFO(message);
        CHECK_FALSE(context_overflow(ChatError{ErrorKind::InvalidRequest, 400, message, {}}));
    }
}

TEST_CASE("contexto: la ventana sale de la primera fuente que haya", "[contexto]") {
    using chatbot::code::ContextMeter;
    using chatbot::code::WindowSource;
    ContextMeter meter;
    CHECK(meter.window() == 128000);
    CHECK(meter.source() == WindowSource::Default);
    meter.set_provider_window(64000);
    CHECK(meter.window() == 64000);
    CHECK(meter.source() == WindowSource::Provider);
    meter.set_error_window(32000);
    CHECK(meter.window() == 32000);
    CHECK(meter.source() == WindowSource::Error);

    meter.set_model(100000); // Otro modelo: lo anterior ya no vale.
    CHECK(meter.window() == 100000);
    CHECK(meter.source() == WindowSource::Config);
    CHECK(meter.real_window() == 100000);
    meter.set_provider_window(8000);
    meter.set_error_window(16000);
    CHECK(meter.window() == 100000); // Lo tuyo gana, pero no cabe más de lo que dijo el servidor.
    CHECK(meter.real_window() == 16000);
}

TEST_CASE("contexto: la cuenta parte de la última medida", "[contexto]") {
    chatbot::code::ContextMeter meter;
    CHECK(meter.estimate(7000) == 2000);
    CHECK(meter.bytes_in(1000) == 3500);
    meter.measure(7000, chatbot::TokenUsage{3500, 10, {}}); // 2 bytes por token.
    CHECK(meter.estimate(7000) == 3500);
    CHECK(meter.estimate(7350) == 3600); // Lo nuevo, a 3.5.
    CHECK(meter.estimate(700) == 350);   // Encogió: en proporción.
    CHECK(meter.bytes_in(1000) == 2000);
    meter.measure(7000, chatbot::TokenUsage{1000, 10, {}}); // Rinde más: no se confía.
    CHECK(meter.bytes_in(1000) == 3500);
    meter.measure(0, chatbot::TokenUsage{1000, 10, {}});
    CHECK(meter.estimate(7) == 2);
}

TEST_CASE("contexto: los tokens redondean hacia arriba y el porcentaje hacia abajo", "[contexto]") {
    using chatbot::code::ContextUsage;
    using chatbot::code::estimated_tokens;
    CHECK(estimated_tokens(0) == 0);
    CHECK(estimated_tokens(1) == 1);
    CHECK(estimated_tokens(7) == 2);
    CHECK(estimated_tokens(8) == 3);
    CHECK(ContextUsage{.tokens = 799, .window = 1000}.percent() == 79);
    CHECK(ContextUsage{.tokens = 800, .window = 1000}.percent() == 80);
    CHECK(ContextUsage{.tokens = 2500, .window = 1000}.percent() == 250);
}
