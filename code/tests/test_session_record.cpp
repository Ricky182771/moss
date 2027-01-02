// La vista (build_view): lo que se manda, a partir del registro, el resumen y lo podado.

#include "chatbot/code/session_record.h"

#include "chatbot/tool_history.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <random>
#include <string>
#include <vector>

namespace {

using chatbot::Message;
using chatbot::ReasoningKey;
using chatbot::Role;
using chatbot::ToolCall;
using chatbot::code::build_view;
using chatbot::code::ContextState;
using chatbot::code::ContextSummary;

bool same(const Message& a, const Message& b) {
    if (a.role != b.role || a.content != b.content || a.tool_call_id != b.tool_call_id ||
        a.reasoning != b.reasoning || a.reasoning_key != b.reasoning_key ||
        a.tool_calls.size() != b.tool_calls.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.tool_calls.size(); ++i) {
        if (a.tool_calls[i].id != b.tool_calls[i].id ||
            a.tool_calls[i].name != b.tool_calls[i].name ||
            a.tool_calls[i].arguments != b.tool_calls[i].arguments) {
            return false;
        }
    }
    return true;
}

bool starts_with(const std::vector<Message>& whole, const std::vector<Message>& prefix) {
    if (whole.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (!same(whole[i], prefix[i])) {
            return false;
        }
    }
    return true;
}

void check_valid(const std::vector<Message>& view) {
    REQUIRE_FALSE(chatbot::validate_tool_history(view).has_value());
    REQUIRE(view.size() >= 2);
    REQUIRE(view[0].role == Role::System);
    REQUIRE(view[1].role == Role::User);
    for (std::size_t i = 1; i < view.size(); ++i) {
        REQUIRE_FALSE((view[i].role == Role::User && view[i - 1].role == Role::User));
        REQUIRE_FALSE((view[i].content.empty() && view[i].tool_calls.empty()));
    }
}

/// Un registro válido al azar, que crece como lo hace el ciclo del agente.
class RandomRecord {
public:
    explicit RandomRecord(std::mt19937& random) : random_(random) {}

    std::vector<Message> messages{Message{Role::System, "sistema"}};

    std::size_t pick(std::size_t count) { return random_() % count; }

    /// Un paso más: deja el registro como cuando se manda (tras un User o todos los resultados).
    void grow() {
        if (messages.back().role == Role::System ||
            (messages.back().role == Role::Assistant && messages.back().tool_calls.empty()) ||
            (messages.back().role == Role::Tool && pick(6) == 0)) { // Turno cancelado.
            messages.push_back(Message{Role::User, "mensaje " + std::to_string(++count_)});
            return;
        }
        Message assistant{Role::Assistant, "respuesta " + std::to_string(++count_)};
        if (pick(2) == 0) {
            assistant.reasoning = "pienso " + std::to_string(count_);
            assistant.reasoning_key =
                pick(2) == 0 ? ReasoningKey::Reasoning : ReasoningKey::ReasoningContent;
        }
        const std::size_t calls = pick(4);
        for (std::size_t i = 0; i < calls; ++i) {
            assistant.tool_calls.push_back(ToolCall{"id" + std::to_string(++count_), "read", "{}"});
        }
        if (calls > 0 && pick(2) == 0) {
            assistant.content.clear();
        }
        const std::vector<ToolCall> made = assistant.tool_calls;
        messages.push_back(std::move(assistant));
        for (const ToolCall& call : made) {
            Message result{Role::Tool, std::string(pick(3000) + 1, 'x')};
            result.tool_call_id = call.id;
            messages.push_back(std::move(result));
        }
    }

private:
    std::mt19937& random_;
    std::size_t count_ = 0;
};

} // namespace

TEST_CASE("vista: propiedades con registros al azar", "[vista]") {
    std::mt19937 random{20270101};
    for (int round = 0; round < 3000; ++round) {
        RandomRecord record{random};
        record.grow();
        ContextState state;
        std::vector<Message> before = build_view(record.messages, state);
        check_valid(before);
        const std::size_t steps = record.pick(12) + 1;
        for (std::size_t step = 0; step < steps; ++step) {
            record.grow();
            const std::vector<Message> view = build_view(record.messages, state);
            check_valid(view);
            if (!state.summary && state.pruned.empty()) {
                REQUIRE(view.size() == record.messages.size());
                REQUIRE(starts_with(view, record.messages));
            }
            // Estable: lo que ya se mandó sigue igual. Tras compactar a medio turno, un User nuevo
            // sin que haya llegado ningún asistente ocupa el lugar de la petición anterior.
            if (!(state.summary && state.summary->from + 1 == record.messages.size() &&
                  record.messages.back().role == Role::User)) {
                REQUIRE(starts_with(view, before));
            }
            REQUIRE(starts_with(build_view(record.messages, state), view));
            before = view;

            if (record.pick(4) == 0) { // Poda.
                for (std::size_t i = 1; i < record.messages.size(); ++i) {
                    if (record.messages[i].role == Role::Tool && record.pick(2) == 0) {
                        state.pruned.insert(i);
                    }
                }
                before = build_view(record.messages, state);
                check_valid(before);
                REQUIRE(before.size() == view.size());
            }
            if (record.pick(6) == 0) { // Compacta donde lo hace el ciclo.
                const bool user = record.messages.back().role == Role::User;
                state.summary = ContextSummary{"resumen", record.messages.size() - (user ? 1 : 0)};
                before = build_view(record.messages, state);
                check_valid(before);
                REQUIRE(before.size() == 2);
            }
        }
    }
}

TEST_CASE("vista: lo podado y el resumen dicen lo que falta", "[vista]") {
    std::vector<Message> record{Message{Role::System, "s"}, Message{Role::User, "arregla esto"}};
    Message assistant{Role::Assistant, {}};
    assistant.tool_calls = {ToolCall{"a", "read", "{}"}};
    assistant.reasoning = "veo";
    assistant.reasoning_key = ReasoningKey::Reasoning;
    record.push_back(assistant);
    Message result{Role::Tool, "uno\ndos\ntres"};
    result.tool_call_id = "a";
    record.push_back(result);

    ContextState state;
    state.pruned = {1, 3}; // Lo que no es Tool no se poda.
    std::vector<Message> view = build_view(record, state);
    CHECK(view[1].content == "arregla esto");
    CHECK(view[2].reasoning == "veo");
    CHECK(view[2].reasoning_key == ReasoningKey::Reasoning);
    CHECK(view[3].content == "[Old tool output removed to save context: 3 lines. Call the tool "
                             "again if you need it.]");

    SECTION("a medio turno lleva la petición textual") {
        state.summary = ContextSummary{"RESUMEN", record.size()};
        view = build_view(record, state);
        REQUIRE(view.size() == 2);
        CHECK(view[1].content.starts_with("RESUMEN\n\n"));
        CHECK(view[1].content.find("verbatim:\n\narregla esto\n\n") != std::string::npos);
        CHECK(view[1].content.ends_with("Continue from where the summary ends.]"));
    }
    SECTION("si ese turno se cancela, el mensaje nuevo lleva también la petición interrumpida") {
        record.insert(record.begin() + 1, {Message{Role::User, "lo primero"},
                                           Message{Role::Assistant, "hecho"}});
        state.summary = ContextSummary{"RESUMEN", record.size()};
        record.push_back(Message{Role::User, "mejor esto"});
        view = build_view(record, state);
        REQUIRE(view.size() == 2);
        CHECK(view[1].content.find("interrupted, verbatim:\n\narregla esto\n\n") !=
              std::string::npos);
        CHECK(view[1].content.ends_with("The user's new message:\n\nmejor esto"));
        CHECK(view[1].content.find("lo primero") == std::string::npos);
    }
    SECTION("un resumen que empieza en un Tool conserva la llamada") {
        state.summary = ContextSummary{"RESUMEN", 3};
        view = build_view(record, state);
        REQUIRE(view.size() == 4);
        CHECK_FALSE(chatbot::validate_tool_history(view).has_value());
    }
    SECTION("entre turnos va al principio del siguiente mensaje") {
        record.push_back(Message{Role::Assistant, "listo"});
        state.summary = ContextSummary{"RESUMEN", record.size()};
        record.push_back(Message{Role::User, "ahora otra cosa"});
        view = build_view(record, state);
        REQUIRE(view.size() == 2);
        CHECK(view[1].content == "RESUMEN\n\nahora otra cosa");
    }
    SECTION("un índice fuera del registro no rompe nada") {
        state.summary = ContextSummary{"RESUMEN", 9999};
        state.pruned.insert(9999);
        CHECK(build_view(record, state).size() == 2);
        CHECK(build_view({}, state).empty());
    }
}
