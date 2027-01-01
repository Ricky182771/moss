#include "diff_view.h"

#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>

namespace chatbot::cli {

namespace {

/// text en pedazos de room columnas como mucho, sin partir un carácter.
std::vector<std::string> wrap(const std::string& text, int room) {
    std::vector<std::string> pieces{std::string{}};
    int used = 0;
    std::vector<std::string> glyphs = ftxui::Utf8ToGlyphs(text);
    std::size_t kept = 0;
    for (const std::string& glyph : glyphs) {
        kept += glyph.size();
    }
    if (kept < text.size()) {
        // FTXUI tira los acentos combinantes que no tienen letra antes: aquí la letra es un espacio.
        glyphs = ftxui::Utf8ToGlyphs(" " + text);
    }
    for (const std::string& glyph : glyphs) {
        const int columns = ftxui::string_width(glyph);
        if (used > 0 && used + columns > room) {
            pieces.emplace_back();
            used = 0;
        }
        pieces.back() += glyph;
        used += columns;
    }
    return pieces;
}

} // namespace

ftxui::Element render_diff(const std::vector<DiffRow>& rows, int width, const Palette& palette,
                           int max_rows, std::string_view hint) {
    std::size_t last = 0;
    for (const DiffRow& row : rows) {
        last = std::max(last, row.line);
    }
    const std::size_t digits = std::to_string(last).size();
    // Con muy pocas columnas se quita la sangría antes que el texto.
    const int fixed = static_cast<int>(digits) + 3; // " + "
    const int indent = width - fixed >= 24 ? 4 : 0;
    const int room = std::max(width - fixed - indent, 1);
    const ftxui::Decorator notice = palette.ink(&Theme::notice);

    ftxui::Elements lines;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const DiffRow& row = rows[i];
        const std::string number = row.line == 0 ? std::string{} : std::to_string(row.line);
        std::string gutter(static_cast<std::size_t>(indent) + digits - number.size(), ' ');
        gutter += number;
        ftxui::Decorator ink = ftxui::nothing;
        std::string sign = "   ";
        std::string text = row.text;
        switch (row.kind) {
        case DiffRow::Kind::Context:
            break;
        case DiffRow::Kind::Added:
            sign = " + ";
            ink = palette.ink(&Theme::diff_added);
            break;
        case DiffRow::Kind::Removed:
            sign = " − ";
            ink = palette.ink(&Theme::diff_removed);
            break;
        case DiffRow::Kind::Gap:
            text = "…";
            ink = notice;
            break;
        case DiffRow::Kind::Note:
            ink = notice;
            break;
        }
        const std::vector<std::string> pieces = wrap(text, room);
        const auto needed = static_cast<int>(pieces.size());
        // Siempre se deja lugar para decir cuántas faltan.
        const int reserved = i + 1 < rows.size() ? 1 : 0;
        if (static_cast<int>(lines.size()) + needed + reserved > max_rows) {
            const std::size_t left = rows.size() - i;
            lines.push_back(ftxui::text(std::string(static_cast<std::size_t>(indent), ' ') + "… " +
                                        std::to_string(left) +
                                        (left == 1 ? " línea más" : " líneas más") +
                                        std::string{hint}) |
                            notice);
            break;
        }
        for (std::size_t piece = 0; piece < pieces.size(); ++piece) {
            const std::string blank(gutter.size(), ' ');
            lines.push_back(ftxui::hbox({ftxui::text(piece == 0 ? gutter : blank) | notice,
                                         ftxui::text(piece == 0 ? sign : "   ") | ink,
                                         ftxui::text(pieces[piece]) | ink}));
        }
    }
    return ftxui::vbox(std::move(lines));
}

} // namespace chatbot::cli
