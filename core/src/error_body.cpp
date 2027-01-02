#include "error_body.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>

namespace chatbot {
namespace {

using nlohmann::json;

/// Longitud máxima del mensaje extraído del cuerpo de un error.
constexpr std::size_t kMaxErrorMessageLength = 300;

} // namespace

ErrorKind kind_for_http_status(int status) {
    switch (status) {
    case 401:
    case 403:
        return ErrorKind::Auth;
    case 404:
    case 410:
        return ErrorKind::ModelNotFound;
    case 429:
        return ErrorKind::RateLimited;
    case 400:
    case 413:
    case 422:
        return ErrorKind::InvalidRequest;
    default:
        return status >= 500 && status <= 599 ? ErrorKind::Server : ErrorKind::BadResponse;
    }
}

std::string truncate_message(const std::string& text) {
    if (text.size() <= kMaxErrorMessageLength) {
        return text;
    }
    return text.substr(0, kMaxErrorMessageLength) + "...";
}

namespace {

/// "detail" de holder: un texto, o la lista de problemas de FastAPI
/// ([{"loc": ["body", "stream_options"], "msg": "Extra inputs are not permitted"}]).
std::optional<std::string> detail_text(const json& holder) {
    const auto detail = holder.find("detail");
    if (detail == holder.end()) {
        return std::nullopt;
    }
    if (detail->is_string()) {
        return detail->get<std::string>();
    }
    std::string text;
    if (detail->is_array()) {
        for (const json& item : *detail) {
            const auto message = item.is_object() ? item.find("msg") : item.end();
            if (message == item.end() || !message->is_string()) {
                continue;
            }
            text += text.empty() ? "" : "; ";
            if (const auto place = item.find("loc"); place != item.end() && place->is_array()) {
                for (const json& step : *place) {
                    if (step.is_string()) {
                        text += step.get<std::string>() + ": ";
                    }
                }
            }
            text += message->get<std::string>();
        }
    }
    return text.empty() ? std::nullopt : std::optional{text};
}

} // namespace

std::string extract_error_message(const std::string& body, const std::string& fallback) {
    try {
        const json document = json::parse(body);
        if (!document.is_object()) {
            return fallback;
        }
        if (document.contains("error")) {
            const json& error = document.at("error");
            if (error.is_object() && error.contains("message") &&
                error.at("message").is_string()) {
                return truncate_message(error.at("message").get<std::string>());
            }
        }
        if (const std::optional<std::string> detail = detail_text(document)) {
            return truncate_message(*detail);
        }
        // Mistral y vLLM viejos: {"object": "error", "message": "…"}, o con "detail" adentro.
        if (const auto message = document.find("message"); message != document.end()) {
            if (message->is_string() && !message->get_ref<const std::string&>().empty()) {
                return truncate_message(message->get<std::string>());
            }
            if (const std::optional<std::string> detail =
                    message->is_object() ? detail_text(*message) : std::nullopt) {
                return truncate_message(*detail);
            }
        }
    } catch (const json::exception&) {
        // Cuerpo no interpretable: se usa el texto alternativo.
    }
    return fallback;
}

std::string extract_error_code(const std::string& body) {
    const json document = json::parse(body, nullptr, false);
    const auto error = document.is_object() ? document.find("error") : document.end();
    if (error == document.end() || !error->is_object()) {
        return {};
    }
    const auto code = error->find("code");
    return code != error->end() && code->is_string() ? truncate_message(code->get<std::string>())
                                                     : std::string{};
}

} // namespace chatbot
