#include "context_window.h"

#include "chatbot/model_params.h"

#include <algorithm>
#include <string>
#include <string_view>

namespace chatbot::code {

namespace {

bool digit(char c) {
    return c >= '0' && c <= '9';
}

/// El primer número de text ("131072" o "131,072"), si empieza en los primeros reach bytes y es una
/// ventana posible.
std::optional<std::size_t> window_in(std::string_view text, std::size_t reach) {
    const auto first = std::find_if(text.begin(), text.end(), digit);
    if (first == text.end() || static_cast<std::size_t>(first - text.begin()) >= reach) {
        return std::nullopt;
    }
    std::size_t value = 0;
    for (auto at = first; at != text.end(); ++at) {
        if (digit(*at)) {
            value = value * 10 + static_cast<std::size_t>(*at - '0');
            if (value > kMaxContextWindow) {
                return std::nullopt;
            }
        } else if (*at != ',' || at + 1 == text.end() || !digit(*(at + 1))) {
            break;
        }
    }
    return value < kMinContextWindow ? std::nullopt : std::optional{value};
}

/// El número que termina justo antes de text ("32768 maximum context length").
std::optional<std::size_t> window_before(std::string_view text) {
    while (text.ends_with(' ')) {
        text.remove_suffix(1);
    }
    std::size_t start = text.size();
    while (start > 0 && (digit(text[start - 1]) || text[start - 1] == ',')) {
        --start;
    }
    return window_in(text.substr(start), 1);
}

/// Una frase (en minúsculas) y otra que también tiene que estar (vacía: ninguna).
struct Phrase {
    std::string_view text;
    std::string_view also{};
};

constexpr Phrase kPhrases[] = {
    {"maximum context length"},                 // OpenAI, NIM, vLLM, Mistral.
    {"maximum number of tokens allowed"},       // Gemini.
    {"available context size"},                 // llama.cpp.
    {"context window", "exceed"},               // OpenAI, Ollama.
    {"context limit", "exceed"},                // Anthropic con max_tokens.
    {"context length", "exceed"},
    {"context_length_exceeded"},
    {"prompt is too long"},                     // Anthropic.
    {"exceed", "input length"}, // Lo que cabe, si viene, va después de "exceeds".
};

} // namespace

std::optional<ContextOverflow> context_overflow(const ChatError& error) {
    if (error.kind != ErrorKind::InvalidRequest) {
        return std::nullopt;
    }
    std::string text = error.message + " " + error.code;
    std::transform(text.begin(), text.end(), text.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    });
    const std::string_view view{text};
    for (const Phrase& phrase : kPhrases) {
        const std::size_t at = view.find(phrase.text);
        if (at == std::string_view::npos || view.find(phrase.also) == std::string_view::npos) {
            continue;
        }
        // "212345 tokens > 200000 maximum", "188240 + 21333 > 200000": lo que cabe va después.
        if (const std::size_t greater = view.find("> "); greater != std::string_view::npos) {
            return ContextOverflow{window_in(view.substr(greater), 4)};
        }
        // "is 131072 tokens", "of 8192", "(4096 tokens)", "(allowed) is: 32768".
        std::optional<std::size_t> window = window_in(view.substr(at + phrase.text.size()), 16);
        if (!window && phrase.text == kPhrases[0].text) {
            window = window_before(view.substr(0, at));
        }
        return ContextOverflow{window};
    }
    return std::nullopt;
}

void ContextMeter::set_model(std::optional<std::size_t> configured) {
    configured_ = configured;
    error_.reset();
    provider_.reset();
}

std::size_t ContextMeter::window() const {
    return configured_.value_or(error_.value_or(provider_.value_or(kDefaultContextWindow)));
}

WindowSource ContextMeter::source() const {
    return configured_ ? WindowSource::Config
           : error_    ? WindowSource::Error
           : provider_ ? WindowSource::Provider
                       : WindowSource::Default;
}

std::size_t ContextMeter::real_window() const {
    return std::min(window(), error_.value_or(window()));
}

void ContextMeter::measure(std::size_t body_bytes, const TokenUsage& usage) {
    measured_bytes_ = body_bytes;
    measured_tokens_ = body_bytes == 0 ? 0 : usage.input;
}

std::size_t ContextMeter::estimate(std::size_t body_bytes) const {
    if (measured_tokens_ == 0) {
        return estimated_tokens(body_bytes);
    }
    if (body_bytes >= measured_bytes_) {
        return measured_tokens_ + estimated_tokens(body_bytes - measured_bytes_);
    }
    return (measured_tokens_ * body_bytes + measured_bytes_ - 1) / measured_bytes_;
}

std::size_t ContextMeter::bytes_in(std::size_t tokens) const {
    const std::size_t usual = tokens * 7 / 2;
    return measured_tokens_ == 0 ? usual
                                 : std::min(usual, tokens * measured_bytes_ / measured_tokens_);
}

} // namespace chatbot::code
