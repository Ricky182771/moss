#include "sse.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace {

using chatbot::sse::decode_event;
using chatbot::sse::decode_openai_chunk;
using chatbot::sse::Event;
using chatbot::sse::EventType;
using chatbot::sse::Parser;

/// Chunk OpenAI con delta.content y su evento SSE ya armado.
std::string chunk_event(const std::string& text) {
    return "data: {\"choices\":[{\"delta\":{\"content\":\"" + text + "\"}}]}\n\n";
}

} // namespace

TEST_CASE("feed: un evento completo en un solo trozo", "[sse][parser]") {
    Parser parser;
    parser.feed("data: hola\n\n");
    const std::optional<std::string> event = parser.next_event();
    REQUIRE(event.has_value());
    CHECK(*event == "data: hola");
    CHECK_FALSE(parser.has_partial_data());
    CHECK_FALSE(parser.next_event().has_value());
}

TEST_CASE("feed: evento partido entre dos trozos", "[sse][parser]") {
    Parser parser;
    parser.feed("data: ho");
    CHECK_FALSE(parser.next_event().has_value());
    CHECK(parser.has_partial_data());
    parser.feed("la\n\n");
    const std::optional<std::string> event = parser.next_event();
    REQUIRE(event.has_value());
    CHECK(*event == "data: hola");
}

TEST_CASE("feed: separadores CRLF", "[sse][parser]") {
    Parser parser;
    parser.feed("data: hola\r\n\r\n");
    const std::optional<std::string> event = parser.next_event();
    REQUIRE(event.has_value());
    CHECK(*event == "data: hola");
}

TEST_CASE("feed: trozo con dos eventos los entrega en orden", "[sse][parser]") {
    Parser parser;
    parser.feed("data: uno\n\ndata: dos\n\n");
    const std::optional<std::string> first = parser.next_event();
    const std::optional<std::string> second = parser.next_event();
    REQUIRE(first.has_value());
    CHECK(*first == "data: uno");
    REQUIRE(second.has_value());
    CHECK(*second == "data: dos");
    CHECK_FALSE(parser.next_event().has_value());
}

TEST_CASE("feed: datos multilínea se unen con salto de línea", "[sse][parser]") {
    Parser parser;
    parser.feed("data: uno\ndata: dos\n\n");
    const std::optional<std::string> event = parser.next_event();
    REQUIRE(event.has_value());
    CHECK(*event == "data: uno\ndata: dos");
}

TEST_CASE("feed: sin línea en blanco no completa evento", "[sse][parser]") {
    Parser parser;
    parser.feed("data: incompleto");
    CHECK_FALSE(parser.next_event().has_value());
    CHECK(parser.has_partial_data());
}

TEST_CASE("decode_event: comentario puro se ignora", "[sse]") {
    const chatbot::Result<Event> event = decode_event(": keep-alive");
    REQUIRE(event.is_ok());
    CHECK(event.value().type == EventType::Comment);
}

TEST_CASE("decode_event: sentinela [DONE]", "[sse]") {
    const chatbot::Result<Event> event = decode_event("data: [DONE]");
    REQUIRE(event.is_ok());
    CHECK(event.value().type == EventType::Done);
}

TEST_CASE("decode_event: delta normal", "[sse]") {
    const chatbot::Result<Event> event = decode_event("data: {\"x\":1}");
    REQUIRE(event.is_ok());
    CHECK(event.value().type == EventType::Delta);
    CHECK(event.value().data == "{\"x\":1}");
}

TEST_CASE("decode_event: sin espacio tras data: también vale", "[sse]") {
    const chatbot::Result<Event> event = decode_event("data:{\"x\":1}");
    REQUIRE(event.is_ok());
    CHECK(event.value().type == EventType::Delta);
    CHECK(event.value().data == "{\"x\":1}");
}

TEST_CASE("decode_event: campos event/id/retry se ignoran sin fallar", "[sse]") {
    const chatbot::Result<Event> event = decode_event("event: add\ndata: {\"x\":1}\nid: 7");
    REQUIRE(event.is_ok());
    CHECK(event.value().type == EventType::Delta);
    CHECK(event.value().data == "{\"x\":1}");
}

TEST_CASE("decode_openai_chunk: extrae el delta de texto", "[sse]") {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"content":"Hol"},"index":0}]})");
    REQUIRE(delta.is_ok());
    REQUIRE(delta.value().has_value());
    CHECK(*delta.value() == "Hol");
}

TEST_CASE("decode_openai_chunk: chunk de cierre sin content no aporta texto", "[sse]") {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":{},"finish_reason":"stop"}]})");
    REQUIRE(delta.is_ok());
    CHECK_FALSE(delta.value().has_value());
}

TEST_CASE("decode_openai_chunk: delta no objeto es BadResponse", "[sse]") {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":"texto"}]})");
    REQUIRE(delta.is_error());
    CHECK(delta.error().kind == chatbot::ErrorKind::BadResponse);
}

TEST_CASE("decode_openai_chunk: JSON malformado es BadResponse", "[sse]") {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk("{oops");
    REQUIRE(delta.is_error());
    CHECK(delta.error().kind == chatbot::ErrorKind::BadResponse);
}

TEST_CASE("decode_openai_chunk: sin choices es BadResponse", "[sse]") {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(R"({"id":1})");
    REQUIRE(delta.is_error());
    CHECK(delta.error().kind == chatbot::ErrorKind::BadResponse);
}

TEST_CASE("decode_openai_chunk: choices vacío (chunk de usage) no aporta texto", "[sse][null]") {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[],"usage":{"prompt_tokens":5,"completion_tokens":2}})");
    REQUIRE(delta.is_ok());
    CHECK_FALSE(delta.value().has_value());
}

TEST_CASE("decode_openai_chunk: usage en sus cuatro formas, y lo que no es creíble se ignora",
          "[sse][uso]") {
    std::optional<chatbot::TokenUsage> usage;
    const auto feed = [&usage](const std::string& choices, const std::string& value) {
        const auto result = chatbot::sse::decode_openai_chunk(
            "{\"choices\":" + choices + ",\"usage\":" + value + "}", nullptr, nullptr, nullptr,
            nullptr, &usage);
        REQUIRE(result.is_ok());
        return result.value();
    };
    const std::string text = R"([{"delta":{"content":"a"}}])";
    CHECK(feed(text, "null") == "a"); // null, junto con el texto, al final y en todos.
    CHECK_FALSE(usage.has_value());
    CHECK(feed(text, R"({"prompt_tokens":10,"completion_tokens":1})") == "a");
    REQUIRE(usage.has_value());
    CHECK(usage->input == 10);
    CHECK(usage->output == 1);
    CHECK_FALSE(usage->cached.has_value());
    CHECK_FALSE(feed("[]", R"({"prompt_tokens":11,"completion_tokens":2,
        "prompt_tokens_details":{"cached_tokens":8}})").has_value());
    CHECK(usage->input == 11);
    CHECK(usage->cached == 8U);

    for (const char* bad :
         {"null", "3", "[]", "{}", R"({"prompt_tokens":-1,"completion_tokens":2})",
          R"({"prompt_tokens":1.5,"completion_tokens":2})",
          R"({"prompt_tokens":"9","completion_tokens":2})",
          R"({"prompt_tokens":0,"completion_tokens":0})",
          R"({"prompt_tokens":18446744073709551615,"completion_tokens":2})",
          R"({"prompt_tokens":9,"completion_tokens":-2})"}) {
        INFO(bad);
        (void)feed("[]", bad);
        CHECK(usage->input == 11); // Queda el último válido.
        CHECK(usage->output == 2);
    }
    (void)feed("[]", R"({"prompt_tokens":5,"completion_tokens":1,"prompt_cache_hit_tokens":9})");
    CHECK(usage->input == 5);
    CHECK_FALSE(usage->cached.has_value()); // Más caché que entrada no es creíble.
}

TEST_CASE("decode_openai_chunk: content null no aporta texto", "[sse][null]") {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"role":"assistant","content":null}}]})");
    REQUIRE(delta.is_ok());
    CHECK_FALSE(delta.value().has_value());
}

TEST_CASE("decode_openai_chunk: error en el flujo devuelve el mensaje del servidor",
          "[sse][null]") {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"error":{"message":"Modelo sobrecargado, intenta de nuevo"}})");
    REQUIRE(delta.is_error());
    CHECK(delta.error().kind == chatbot::ErrorKind::BadResponse);
    CHECK(delta.error().message == "Modelo sobrecargado, intenta de nuevo");
}

TEST_CASE("decode_openai_chunk: error se revisa antes que choices y se trunca", "[sse][null]") {
    const std::string long_message(1000, 'x');
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"content":"no"}}],"error":{"message":")" + long_message +
        R"("}})");
    REQUIRE(delta.is_error());
    CHECK(delta.error().kind == chatbot::ErrorKind::BadResponse);
    CHECK(delta.error().message.size() < long_message.size());
    CHECK(delta.error().message.substr(0, 10) == "xxxxxxxxxx");
}

TEST_CASE("decode_openai_chunk: content que no es cadena es BadResponse", "[sse]") {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"content":42}}]})");
    REQUIRE(delta.is_error());
    CHECK(delta.error().kind == chatbot::ErrorKind::BadResponse);
}

TEST_CASE("flujo completo: trozos arbitrarios producen los deltas en orden", "[sse][parser]") {
    const std::string flow =
        ": ping\n\n" + chunk_event("Ho") + chunk_event("la") +
        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n" +
        "data: [DONE]\n\n";

    for (const std::size_t size : {std::size_t{1}, std::size_t{3}, std::size_t{7},
                                   std::size_t{64}}) {
        Parser parser;
        std::string joined;
        for (std::size_t begin = 0; begin < flow.size(); begin += size) {
            parser.feed(flow.substr(begin, size));
            while (const std::optional<std::string> raw = parser.next_event()) {
                const chatbot::Result<Event> event = decode_event(*raw);
                REQUIRE(event.is_ok());
                if (event.value().type != EventType::Delta) {
                    continue;
                }
                const chatbot::Result<std::optional<std::string>> delta =
                    decode_openai_chunk(event.value().data);
                REQUIRE(delta.is_ok());
                if (delta.value().has_value()) {
                    joined += *delta.value();
                }
            }
        }
        CHECK(joined == "Hola");
    }
}

namespace {
chatbot::ErrorKind stream_error_kind(const std::string& data) {
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(data);
    REQUIRE(delta.is_error());
    return delta.error().kind;
}
} // namespace

TEST_CASE("decode_openai_chunk: error con código numérico se clasifica como estado HTTP",
          "[sse][error-flujo]") {
    CHECK(stream_error_kind(R"j({"error":{"message":"ResourceExhausted: Worker local total request limit reached (917/16)","type":"internal_server_error","code":500}})j") ==
          chatbot::ErrorKind::Server);
    CHECK(stream_error_kind(R"j({"error":{"message":"m","code":503}})j") == chatbot::ErrorKind::Server);
    CHECK(stream_error_kind(R"j({"error":{"message":"m","code":429}})j") ==
          chatbot::ErrorKind::RateLimited);
    CHECK(stream_error_kind(R"j({"error":{"message":"m","code":400}})j") ==
          chatbot::ErrorKind::InvalidRequest);
    CHECK(stream_error_kind(R"j({"error":{"message":"m","code":401}})j") == chatbot::ErrorKind::Auth);
}

TEST_CASE("decode_openai_chunk: código como cadena numérica", "[sse][error-flujo]") {
    CHECK(stream_error_kind(R"j({"error":{"message":"m","code":"429"}})j") ==
          chatbot::ErrorKind::RateLimited);
    CHECK(stream_error_kind(R"j({"error":{"message":"m","code":"502"}})j") ==
          chatbot::ErrorKind::Server);
}

TEST_CASE("decode_openai_chunk: sin código se clasifica por error.type", "[sse][error-flujo]") {
    CHECK(stream_error_kind(R"j({"error":{"message":"Service temporarily overloaded","type":"overloaded_error"}})j") ==
          chatbot::ErrorKind::Server);
    CHECK(stream_error_kind(R"j({"error":{"message":"m","type":"Service_Unavailable"}})j") ==
          chatbot::ErrorKind::Server);
    CHECK(stream_error_kind(R"j({"error":{"message":"m","type":"internal_server_error"}})j") ==
          chatbot::ErrorKind::Server);
    CHECK(stream_error_kind(R"j({"error":{"message":"m","type":"RATE_LIMIT"}})j") ==
          chatbot::ErrorKind::RateLimited);
    CHECK(stream_error_kind(R"j({"error":{"message":"m","type":"ResourceExhausted"}})j") ==
          chatbot::ErrorKind::RateLimited);
    // Código no numérico: se ignora y manda el tipo.
    CHECK(stream_error_kind(R"j({"error":{"message":"m","code":"abc","type":"overloaded"}})j") ==
          chatbot::ErrorKind::Server);
}

TEST_CASE("decode_openai_chunk: error sin código ni tipo reconocible es BadResponse",
          "[sse][error-flujo]") {
    CHECK(stream_error_kind(R"j({"error":{"message":"algo raro","type":"invalid_thing"}})j") ==
          chatbot::ErrorKind::BadResponse);
    CHECK(stream_error_kind(R"j({"error":{"message":"algo raro"}})j") ==
          chatbot::ErrorKind::BadResponse);
    const chatbot::Result<std::optional<std::string>> delta =
        decode_openai_chunk(R"j({"error":{"message":"Service temporarily overloaded","code":503}})j");
    REQUIRE(delta.is_error());
    CHECK(delta.error().message == "Service temporarily overloaded");
}

TEST_CASE("decode_openai_chunk: sin código ni tipo se clasifica por error.message",
          "[sse][error-flujo]") {
    CHECK(stream_error_kind(R"j({"error":{"message":"Service temporarily overloaded"}})j") ==
          chatbot::ErrorKind::Server);
    CHECK(stream_error_kind(R"j({"error":{"message":"Model TEMPORARILY UNAVAILABLE, retry"}})j") ==
          chatbot::ErrorKind::Server);
    CHECK(stream_error_kind(R"j({"error":{"message":"Rate limit exceeded"}})j") ==
          chatbot::ErrorKind::RateLimited);
    CHECK(stream_error_kind(R"j({"error":{"message":"Too Many Requests"}})j") ==
          chatbot::ErrorKind::RateLimited);
    // Un tipo desconocido no impide mirar el mensaje.
    CHECK(stream_error_kind(R"j({"error":{"message":"overloaded","type":"weird"}})j") ==
          chatbot::ErrorKind::Server);
    CHECK(stream_error_kind(R"j({"error":{"message":"algo distinto"}})j") ==
          chatbot::ErrorKind::BadResponse);
    // El código numérico sigue teniendo prioridad.
    CHECK(stream_error_kind(R"j({"error":{"message":"overloaded","code":400}})j") ==
          chatbot::ErrorKind::InvalidRequest);
}

// Pensamiento (M3): reasoning_content (NIM, DeepSeek) o reasoning (OpenRouter).

TEST_CASE("decode_openai_chunk: reasoning_content va al pensamiento, sin texto", "[sse][pensamiento]") {
    std::string reasoning = "viejo";
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"reasoning_content":"Veamos"}}]})", nullptr, &reasoning);
    REQUIRE(delta.is_ok());
    CHECK_FALSE(delta.value().has_value());
    CHECK(reasoning == "Veamos");
}

TEST_CASE("decode_openai_chunk: reasoning (estilo OpenRouter) va al pensamiento",
          "[sse][pensamiento]") {
    std::string reasoning;
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"reasoning":"Hmm"}}]})", nullptr, &reasoning);
    REQUIRE(delta.is_ok());
    CHECK_FALSE(delta.value().has_value());
    CHECK(reasoning == "Hmm");
}

TEST_CASE("decode_openai_chunk: con los dos campos gana reasoning_content", "[sse][pensamiento]") {
    std::string reasoning;
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"reasoning":"B","reasoning_content":"A"}}]})", nullptr,
        &reasoning);
    REQUIRE(delta.is_ok());
    CHECK(reasoning == "A");
}

TEST_CASE("decode_openai_chunk: pensamiento y texto en el mismo chunk", "[sse][pensamiento]") {
    std::string reasoning;
    std::string finish;
    const chatbot::Result<std::optional<std::string>> delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"reasoning_content":"pienso","content":"digo"},"finish_reason":"stop"}]})",
        &finish, &reasoning);
    REQUIRE(delta.is_ok());
    REQUIRE(delta.value().has_value());
    CHECK(*delta.value() == "digo");
    CHECK(reasoning == "pienso");
    CHECK(finish == "stop");
}

TEST_CASE("decode_openai_chunk: pensamiento null u otro tipo se ignora sin error",
          "[sse][pensamiento]") {
    std::string reasoning = "viejo";
    SECTION("null") {
        const auto delta = decode_openai_chunk(
            R"({"choices":[{"delta":{"reasoning_content":null,"content":"x"}}]})", nullptr,
            &reasoning);
        REQUIRE(delta.is_ok());
        CHECK(*delta.value() == "x");
        CHECK(reasoning.empty());
    }
    SECTION("número u objeto") {
        const auto delta = decode_openai_chunk(
            R"({"choices":[{"delta":{"reasoning_content":5,"reasoning":{"a":1},"content":"x"}}]})",
            nullptr, &reasoning);
        REQUIRE(delta.is_ok());
        CHECK(*delta.value() == "x");
        CHECK(reasoning.empty());
    }
    SECTION("reasoning_content de otro tipo: cuenta reasoning") {
        const auto delta = decode_openai_chunk(
            R"({"choices":[{"delta":{"reasoning_content":[1],"reasoning":"r"}}]})", nullptr,
            &reasoning);
        REQUIRE(delta.is_ok());
        CHECK(reasoning == "r");
    }
}

TEST_CASE("decode_openai_chunk: extra_content con thought_signature se ignora",
          "[sse][pensamiento]") {
    std::string reasoning = "viejo";
    const auto delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"content":"Hola","extra_content":{"google":{"thought_signature":"c2ln"}}}}]})",
        nullptr, &reasoning);
    REQUIRE(delta.is_ok());
    CHECK(*delta.value() == "Hola");
    CHECK(reasoning.empty());
}

TEST_CASE("decode_openai_chunk: el chunk de cierre deja el pensamiento vacío",
          "[sse][pensamiento]") {
    std::string reasoning = "viejo";
    const auto delta = decode_openai_chunk(
        R"({"choices":[{"delta":{},"finish_reason":"stop"}]})", nullptr, &reasoning);
    REQUIRE(delta.is_ok());
    CHECK_FALSE(delta.value().has_value());
    CHECK(reasoning.empty());
}

// Llamadas a herramientas (guias/18-moss-code.md, 3.3) y llave del pensamiento (3.4).

TEST_CASE("decode_openai_chunk: llave del pensamiento", "[sse][pensamiento]") {
    chatbot::ReasoningKey key = chatbot::ReasoningKey::Reasoning;
    std::string reasoning;
    SECTION("reasoning_content") {
        REQUIRE(decode_openai_chunk(R"({"choices":[{"delta":{"reasoning_content":"a"}}]})",
                                    nullptr, &reasoning, &key)
                    .is_ok());
        CHECK(key == chatbot::ReasoningKey::ReasoningContent);
    }
    SECTION("reasoning") {
        key = chatbot::ReasoningKey::ReasoningContent;
        REQUIRE(decode_openai_chunk(R"({"choices":[{"delta":{"reasoning":"a"}}]})", nullptr,
                                    &reasoning, &key)
                    .is_ok());
        CHECK(key == chatbot::ReasoningKey::Reasoning);
    }
    SECTION("las dos: gana reasoning_content, como el texto") {
        REQUIRE(decode_openai_chunk(
                    R"({"choices":[{"delta":{"reasoning":"b","reasoning_content":"a"}}]})",
                    nullptr, &reasoning, &key)
                    .is_ok());
        CHECK(key == chatbot::ReasoningKey::ReasoningContent);
    }
    SECTION("sin pensamiento no se toca") {
        REQUIRE(decode_openai_chunk(R"({"choices":[{"delta":{"content":"x"}}]})", nullptr,
                                    &reasoning, &key)
                    .is_ok());
        CHECK(key == chatbot::ReasoningKey::Reasoning);
    }
}

TEST_CASE("decode_openai_chunk: pedazos de tool_calls", "[sse][herramientas]") {
    std::vector<chatbot::sse::ToolCallChunk> calls{chatbot::sse::ToolCallChunk{}};
    const auto delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"tool_calls":[)"
        R"({"index":0,"id":"call_1","type":"function","function":{"name":"read","arguments":""}},)"
        R"({"index":1,"function":{"arguments":"{\"p\":"}}]}}]})",
        nullptr, nullptr, nullptr, &calls);
    REQUIRE(delta.is_ok());
    CHECK_FALSE(delta.value().has_value());
    REQUIRE(calls.size() == 2);
    CHECK(calls[0].index == std::optional<std::size_t>{0});
    CHECK(calls[0].id == "call_1");
    CHECK(calls[0].name == "read");
    CHECK(calls[0].arguments.empty());
    CHECK(calls[1].index == std::optional<std::size_t>{1});
    CHECK(calls[1].id.empty());
    CHECK(calls[1].name.empty());
    CHECK(calls[1].arguments == "{\"p\":");

    // El siguiente chunk sin tool_calls deja la lista vacía.
    REQUIRE(decode_openai_chunk(R"({"choices":[{"delta":{},"finish_reason":"tool_calls"}]})",
                                nullptr, nullptr, nullptr, &calls)
                .is_ok());
    CHECK(calls.empty());
}

TEST_CASE("decode_openai_chunk: texto, pensamiento y llamada en el mismo chunk",
          "[sse][herramientas]") {
    std::string reasoning;
    std::vector<chatbot::sse::ToolCallChunk> calls;
    const auto delta = decode_openai_chunk(
        R"({"choices":[{"delta":{"reasoning_content":"pienso","content":"digo",)"
        R"("tool_calls":[{"index":0,"id":"c","function":{"name":"read","arguments":"{}"}}]}}]})",
        nullptr, &reasoning, nullptr, &calls);
    REQUIRE(delta.is_ok());
    CHECK(*delta.value() == "digo");
    CHECK(reasoning == "pienso");
    REQUIRE(calls.size() == 1);
    CHECK(calls[0].name == "read");
}

TEST_CASE("decode_openai_chunk: tipos equivocados en tool_calls se ignoran sin error",
          "[sse][herramientas]") {
    std::vector<chatbot::sse::ToolCallChunk> calls;
    SECTION("campos del pedazo") {
        const auto delta = decode_openai_chunk(
            R"({"choices":[{"delta":{"content":"x","tool_calls":[)"
            R"({"index":"0","id":5,"function":{"name":["read"],"arguments":{"a":1}}},)"
            R"({"index":-1,"function":"read"},)"
            R"({"index":1.5},)"
            R"(7]}}]})",
            nullptr, nullptr, nullptr, &calls);
        REQUIRE(delta.is_ok());
        CHECK(*delta.value() == "x");
        REQUIRE(calls.size() == 3); // El 7 no es objeto.
        for (const chatbot::sse::ToolCallChunk& call : calls) {
            CHECK_FALSE(call.index.has_value());
            CHECK(call.id.empty());
            CHECK(call.name.empty());
            CHECK(call.arguments.empty());
        }
    }
    SECTION("tool_calls que no es arreglo") {
        const auto delta = decode_openai_chunk(
            R"({"choices":[{"delta":{"content":"x","tool_calls":{"index":0}}}]})", nullptr,
            nullptr, nullptr, &calls);
        REQUIRE(delta.is_ok());
        CHECK(calls.empty());
    }
    SECTION("tool_calls null") {
        const auto delta = decode_openai_chunk(
            R"({"choices":[{"delta":{"content":null,"tool_calls":null}}]})", nullptr, nullptr,
            nullptr, &calls);
        REQUIRE(delta.is_ok());
        CHECK(calls.empty());
    }
}
