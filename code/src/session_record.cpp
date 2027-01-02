#include "chatbot/code/session_record.h"

#include <algorithm>
#include <iterator>

namespace chatbot::code {

std::string pruned_text(const std::string& content) {
    const auto breaks = std::count(content.begin(), content.end(), '\n');
    const auto lines = breaks + (content.empty() || content.back() == '\n' ? 0 : 1);
    return "[Old tool output removed to save context: " + std::to_string(lines) +
           " lines. Call the tool again if you need it.]";
}

std::vector<Message> build_view(const std::vector<Message>& record, const ContextState& state) {
    std::vector<Message> view;
    if (record.empty()) {
        return view;
    }
    std::size_t from = 1;
    view.reserve(record.size() + 1);
    view.push_back(record.front());
    if (state.summary) {
        from = std::clamp<std::size_t>(state.summary->from, 1, record.size());
        std::string text = state.summary->text + "\n\n";
        if (from < record.size() && record[from].role == Role::User) {
            text += record[from].content;
            ++from;
        } else {
            // A medio turno: lo que sigue es un asistente, y el User de su turno quedó atrás.
            const auto asked =
                std::find_if(std::make_reverse_iterator(
                                 std::next(record.begin(), static_cast<std::ptrdiff_t>(from))),
                             record.rend(),
                             [](const Message& message) { return message.role == Role::User; });
            if (asked != record.rend()) {
                text += "The user's request for the turn in progress, verbatim:\n\n" +
                        asked->content + "\n\n";
            }
            text += "[You are in the middle of that turn. Continue from where the summary ends.]";
        }
        view.push_back(Message{Role::User, std::move(text)});
    }
    for (std::size_t at = from; at < record.size(); ++at) {
        view.push_back(record[at]);
        if (record[at].role == Role::Tool && state.pruned.contains(at)) {
            view.back().content = pruned_text(record[at].content);
        }
    }
    return view;
}

} // namespace chatbot::code
