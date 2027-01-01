#include "edit_text.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace chatbot::code {

namespace {

constexpr std::string_view kBom = "\xEF\xBB\xBF";
constexpr std::size_t kMaxListedLines = 5;

/// Dónde aparece needle (no vacío) en text, sin encimarse. KMP: lineal también con un texto
/// hecho para que la búsqueda normal tarde (lo manda el modelo).
std::vector<std::size_t> find_all(std::string_view text, std::string_view needle) {
    std::vector<std::size_t> border(needle.size(), 0);
    for (std::size_t i = 1, matched = 0; i < needle.size(); ++i) {
        while (matched > 0 && needle[i] != needle[matched]) {
            matched = border[matched - 1];
        }
        matched += needle[i] == needle[matched] ? 1U : 0U;
        border[i] = matched;
    }
    std::vector<std::size_t> found;
    for (std::size_t i = 0, matched = 0; i < text.size(); ++i) {
        while (matched > 0 && text[i] != needle[matched]) {
            matched = border[matched - 1];
        }
        matched += text[i] == needle[matched] ? 1U : 0U;
        if (matched == needle.size()) {
            found.push_back(i + 1 - needle.size());
            matched = 0;
        }
    }
    return found;
}

/// true si hay saltos de línea y todos son \r\n.
bool all_crlf(std::string_view text) {
    bool any = false;
    for (std::size_t at = text.find('\n'); at != std::string_view::npos;
         at = text.find('\n', at + 1)) {
        if (at == 0 || text[at - 1] != '\r') {
            return false;
        }
        any = true;
    }
    return any;
}

std::string to_crlf(std::string_view text) {
    std::string result;
    for (const char c : text) {
        if (c == '\n' && !result.ends_with('\r')) {
            result += '\r';
        }
        result += c;
    }
    return result;
}

/// Cada línea sin espacios al principio ni al final, entre saltos de línea ("\na\nb\n").
std::string without_margins(std::string_view text) {
    constexpr std::string_view kSpaces = " \t\r\f\v";
    std::string result = "\n";
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        const std::size_t first = line.find_first_not_of(kSpaces);
        if (first != std::string_view::npos) {
            line = line.substr(first, line.find_last_not_of(kSpaces) - first + 1);
            result += line;
        }
        result += '\n';
    }
    return result;
}

EditError not_found(std::string_view text, std::string_view old_string) {
    const std::string loose = without_margins(old_string);
    if (loose.find_first_not_of('\n') != std::string::npos &&
        !find_all(without_margins(text), loose).empty()) {
        return EditError{"old_string was found with different whitespace; read the file again and "
                         "copy the text exactly, with its indentation.",
                         "El texto está, pero con otros espacios"};
    }
    return EditError{"old_string was not found in the file. Copy it exactly as it is in the file, "
                     "without the line numbers that `read` adds.",
                     "No se encontró el texto"};
}

EditError several(std::string_view text, const std::vector<std::size_t>& found) {
    std::string lines;
    std::size_t line = 1;
    std::size_t from = 0;
    for (std::size_t i = 0; i < std::min(found.size(), kMaxListedLines); ++i) {
        line += static_cast<std::size_t>(std::count(
            text.begin() + static_cast<std::ptrdiff_t>(from),
            text.begin() + static_cast<std::ptrdiff_t>(found[i]), '\n'));
        from = found[i];
        lines += (lines.empty() ? "" : ", ") + std::to_string(line);
    }
    if (found.size() > kMaxListedLines) {
        lines += ", ...";
    }
    const std::string times = std::to_string(found.size());
    return EditError{"old_string appears " + times + " times (lines " + lines +
                         "). Add surrounding lines to make it unique, or set replace_all to true.",
                     "El texto aparece " + times + " veces"};
}

} // namespace

EditResult apply_edit(std::string_view original, std::string_view old_string,
                      std::string_view new_string, bool replace_all) {
    if (original.size() > kMaxFileBytes) {
        return EditError{"The file is too large to edit (the limit is 10 MiB).",
                         "Archivo demasiado grande"};
    }
    if (original.find('\0') != std::string_view::npos) {
        return EditError{"Cannot edit a binary file.", "Archivo binario"};
    }
    std::string_view text = original;
    std::string_view bom;
    if (text.starts_with(kBom)) {
        bom = text.substr(0, kBom.size());
        text.remove_prefix(kBom.size());
        // read enseña el BOM pegado a la primera línea: el modelo lo puede copiar o no.
        for (std::string_view* side : {&old_string, &new_string}) {
            if (side->starts_with(kBom)) {
                side->remove_prefix(kBom.size());
            }
        }
    }
    if (old_string.empty()) {
        return EditError{"old_string is empty. Give the exact text to replace; to create a file or "
                         "replace all of its content, use write.",
                         "Falta el texto a cambiar"};
    }
    std::string old_crlf;
    std::string new_crlf;
    const bool crlf = all_crlf(text);
    if (crlf) {
        old_crlf = to_crlf(old_string);
        new_crlf = to_crlf(new_string);
        old_string = old_crlf;
        new_string = new_crlf;
    }
    if (old_string == new_string) {
        return EditError{"old_string and new_string are the same: there is nothing to change.",
                         "No cambia nada"};
    }

    const std::vector<std::size_t> found = find_all(text, old_string);
    if (found.empty()) {
        return not_found(text, old_string);
    }
    if (found.size() > 1 && !replace_all) {
        return several(text, found);
    }
    // Antes de armarlo: muchas apariciones por un texto largo no caben en memoria.
    const std::size_t kept = text.size() - found.size() * old_string.size();
    if (new_string.size() > (kMaxFileBytes - std::min(kept, kMaxFileBytes)) / found.size()) {
        return EditError{"The edited file would be too large (the limit is 10 MiB).",
                         "Quedaría demasiado grande"};
    }
    std::string result{bom};
    result.reserve(bom.size() + kept + found.size() * new_string.size());
    std::size_t from = 0;
    for (const std::size_t at : found) {
        result += text.substr(from, at - from);
        result += new_string;
        from = at + old_string.size();
    }
    result += text.substr(from);

    if (result.size() > bom.size()) {
        if (text.ends_with('\n') && !result.ends_with('\n')) {
            result += crlf ? "\r\n" : "\n";
        }
        while (!text.ends_with('\n') && result.ends_with('\n')) {
            result.pop_back();
            if (crlf && result.ends_with('\r')) {
                result.pop_back();
            }
        }
    }
    if (result == original) {
        return EditError{"The edit changes nothing: edit keeps the end of the file with or without "
                         "its final newline, as it was. Use write to change that.",
                         "No cambia nada"};
    }
    return result;
}

} // namespace chatbot::code
