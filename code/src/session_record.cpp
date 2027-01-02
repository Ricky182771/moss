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
        // Nunca un Tool sin su llamada: se conserva desde el asistente que lo pidió.
        while (from > 1 && from < record.size() && record[from].role == Role::Tool) {
            --from;
        }
        std::string text = state.summary->text + "\n\n";
        const bool next = from < record.size() && record[from].role == Role::User;
        if (!next || record[from - 1].role == Role::Tool) {
            // A medio turno: el User de ese turno quedó atrás.
            const auto asked =
                std::find_if(std::make_reverse_iterator(
                                 std::next(record.begin(), static_cast<std::ptrdiff_t>(from))),
                             record.rend(),
                             [](const Message& message) { return message.role == Role::User; });
            if (asked != record.rend()) {
                text += std::string{next ? "The user's previous request, which was interrupted"
                                         : "The user's request for the turn in progress"} +
                        ", verbatim:\n\n" + asked->content + "\n\n";
            }
            text += next ? "The user's new message:\n\n"
                         : "[You are in the middle of that turn. Continue from where the summary "
                           "ends.]";
        }
        if (next) {
            text += record[from].content;
            ++from;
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
