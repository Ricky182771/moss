#include "history_view.h"

#include "code_blocks.h"
#include "diff_view.h"
#include "markdown_view.h"
#include "sidebar_view.h" // fit_width

#include "chatbot/web_search.h"

#include <ftxui/dom/node.hpp>
#include <ftxui/dom/requirement.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/color.hpp>
#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace chatbot::cli {

namespace {

/// Etiqueta decorada ("Tú:", "(cancelada)"...) en un hbox: dentro del vbox
/// de la entrada se estiraría a todo el ancho, y el estilo con ella.
ftxui::Element label(ftxui::Element element) { return ftxui::hbox({std::move(element)}); }

bool same_sources(const std::vector<SearchResult>& a, const std::vector<SearchResult>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const SearchResult& x, const SearchResult& y) {
                          return x.title == y.title && x.url == y.url &&
                                 x.published_date == y.published_date;
                      });
}

bool same_entry(const Entry& a, const Entry& b) {
    return a.kind == b.kind && a.in_progress == b.in_progress && a.incomplete == b.incomplete &&
           a.cancelled == b.cancelled && a.text == b.text && a.note == b.note &&
           a.reasoning_fold == b.reasoning_fold && a.reasoning == b.reasoning &&
           same_sources(a.sources, b.sources) && a.tool.state == b.tool.state &&
           a.tool.expanded == b.tool.expanded && a.tool.summary == b.tool.summary &&
           a.tool.result == b.tool.result && a.tool.output == b.tool.output &&
           a.tool.diff == b.tool.diff && a.tool.asking == b.tool.asking &&
           a.tool.preview == b.tool.preview;
}

/// Los últimos max_bytes de text como mucho, sin partir un carácter: lo
/// que basta para sus últimas filas, así el pensamiento que llega no se
/// vuelve a dibujar completo.
/// shortcut: el corte puede caer a mitad de un bloque (una valla de código o
/// una lista) y esas filas se ven distintas hasta que se pliega; si molesta,
/// cortar en el inicio de un bloque de primer nivel (md::Document).
std::string_view live_tail(std::string_view text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t start = text.size() - max_bytes;
    while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) {
        ++start;
    }
    return text.substr(start);
}

/// Texto filtrado (md::sanitize) en una sola línea.
std::string one_line(std::string_view text) {
    std::string out = md::sanitize(text);
    std::replace(out.begin(), out.end(), '\n', ' ');
    return out;
}

/// El bloque de fuentes como un párrafo de markdown armado a mano (sin
/// parsear: un título no puede meter markdown): "[n] título — fecha (url)",
/// una fuente por línea (sin fecha si no hay), con el título, la fecha y la
/// URL como enlace. Sin título: "[n] url — fecha". md::render codifica la URL
/// con hyperlink_target. Segunda defensa (TavilySearch y el lector de
/// archivos ya las descartan): una URL que no pasa is_web_url se dibuja como
/// texto plano, sin enlace.
md::Document sources_document(const std::vector<SearchResult>& sources) {
    md::Block paragraph;
    paragraph.kind = md::Block::Kind::Paragraph;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (i > 0) {
            md::Run line_break;
            line_break.kind = md::Run::Kind::LineBreak;
            paragraph.runs.push_back(std::move(line_break));
        }
        const std::string url = one_line(sources[i].url);
        const std::string title = one_line(sources[i].title);
        const std::string date = one_line(sources[i].published_date);
        md::Run number;
        number.text = "[" + std::to_string(i + 1) + "] ";
        paragraph.runs.push_back(std::move(number));
        if (!is_web_url(sources[i].url)) {
            md::Run plain;
            plain.text = title.empty() ? url : title;
            if (!date.empty()) {
                plain.text += " — " + date;
            }
            if (!title.empty()) {
                plain.text += " (" + url + ")";
            }
            paragraph.runs.push_back(std::move(plain));
            continue;
        }
        md::Run link;
        link.text = title.empty() ? url : title;
        link.link = static_cast<int>(paragraph.links.size());
        paragraph.links.push_back(md::Link{url, false});
        md::Run dated;
        dated.text = date.empty() ? std::string{} : " — " + date;
        if (!title.empty()) {
            // Dentro del enlace: md::render agrega " (url)" al cerrarlo.
            link.text += dated.text;
        }
        paragraph.runs.push_back(std::move(link));
        if (title.empty() && !dated.text.empty()) {
            // El texto del enlace ya es la URL: la fecha va fuera, sin repetirla.
            paragraph.runs.push_back(std::move(dated));
        }
    }
    md::Document document;
    document.blocks.push_back(std::move(paragraph));
    return document;
}

/// Una herramienta: "● resumen" en una fila; debajo, "  ⎿ resultado" (con
/// "▾" si está desplegada, y hint si cabe) y, desplegada, la salida.
ftxui::Element tool_element(const ToolLine& tool, int width, const Palette& palette, bool hint) {
    const ftxui::Decorator notice = palette.ink(&Theme::notice);
    const std::string mark = std::string{palette.glyph(Glyph::ChosenMark)} + " ";
    ThemeColor Theme::*mark_ink = &Theme::heading_accent;
    if (tool.state == ToolState::Running) {
        mark_ink = &Theme::notice;
    } else if (tool.state == ToolState::Failed) {
        mark_ink = &Theme::error;
    }
    ftxui::Elements lines{ftxui::hbox(
        {ftxui::text(mark) | palette.ink(mark_ink),
         ftxui::text(fit_width(one_line(tool.summary), width - ftxui::string_width(mark)))})};

    const bool running = tool.state == ToolState::Running;
    if (running || !tool.result.empty() || !tool.output.empty()) {
        std::string prefix = "  " + std::string{palette.glyph(Glyph::ToolResult)} + " ";
        if (tool.expanded) {
            prefix += std::string{palette.glyph(Glyph::DropdownClosed)} + " ";
        }
        const int room = width - ftxui::string_width(prefix);
        const bool live = running && !tool.asking;
        const std::string state =
            tool.command && !tool.result.empty() ? "corriendo… " + tool.result : "corriendo…";
        const std::string result = fit_width(live ? state : one_line(tool.result), room);
        ftxui::Elements row{ftxui::text(prefix) | notice};
        if (live || (tool.command && tool.asking)) {
            row.push_back(ftxui::text(result) | notice);
        } else if (tool.state == ToolState::Failed) {
            row.push_back(ftxui::text(result) | palette.ink(&Theme::error));
        } else {
            row.push_back(ftxui::text(result));
        }
        const std::string tail = "   " + std::string{kToolOutputHint};
        if (hint && tool.diff == nullptr &&
            ftxui::string_width(result) + ftxui::string_width(tail) <= room) {
            row.push_back(ftxui::text(tail) | notice);
        }
        lines.push_back(ftxui::hbox(std::move(row)));
    }
    if (tool.diff != nullptr) {
        const bool full = tool.asking || tool.expanded;
        lines.push_back(render_diff(*tool.diff, width, palette,
                                    full ? kMaxDiffRows : kFoldedDiffRows,
                                    full   ? " (es demasiado largo para verlo completo)"
                                    : hint ? " (Ctrl+O)"
                                           : ""));
    } else if (tool.expanded && !tool.output.empty()) {
        lines.push_back(ftxui::hbox(
            {ftxui::text("    "), md::render_plain(tool.output, std::max(width - 4, 1))}));
    } else {
        for (const std::string& line : tool.preview) {
            lines.push_back(ftxui::text("    " + fit_width(one_line(line), width - 4)) | notice);
        }
    }
    return ftxui::vbox(std::move(lines));
}

/// Etiquetas de los botones de un bloque: completas o compactas.
struct ButtonLabels {
    std::string copy;
    std::string save;
};
/// Las etiquetas completas o compactas; copied: después de copiar, el botón
/// de copiar cambia a "[✓ Copiado]" ("[✓]"), con la marca de glyph_table().
ButtonLabels button_labels(bool full, bool copied, Symbols symbols) {
    if (!copied) {
        return full ? ButtonLabels{"[Copiar]", "[Guardar]"} : ButtonLabels{"[C]", "[G]"};
    }
    const std::string check{glyph(Glyph::Check, symbols)};
    return full ? ButtonLabels{"[" + check + " Copiado]", "[Guardar]"}
                : ButtonLabels{"[" + check + "]", "[G]"};
}
/// Columnas libres entre el título del marco y los botones.
constexpr int kTitleMargin = 2;

int labels_width(const ButtonLabels& labels) {
    return ftxui::string_width(labels.copy) + 1 + ftxui::string_width(labels.save);
}

/// Las etiquetas que caben en un marco de frame_width columnas con un título
/// de title_width: los botones terminan una columna antes del borde derecho
/// y empiezan al menos kTitleMargin columnas después del título (que va
/// desde la columna 1). nullopt si ni las compactas caben. copied: con
/// [✓ Copiado], que también tiene que caber.
std::optional<ButtonLabels> fitting_labels(int frame_width, int title_width, bool copied,
                                           Symbols symbols) {
    for (const bool full : {true, false}) {
        ButtonLabels labels = button_labels(full, copied, symbols);
        const int start = frame_width - 1 - labels_width(labels);
        if (start >= 1 + title_width + kTitleMargin) {
            return labels;
        }
    }
    return std::nullopt;
}

} // namespace

/// Nodo que muestra una entrada ya dibujada: copia solo las celdas que caen
/// dentro de la zona visible (el stencil que deja yframe), así que el costo
/// de cada cuadro no crece con el largo del historial. Después dibuja los
/// botones de sus bloques de código, que dependen de la zona visible y del
/// puntero, no de la entrada.
class HistoryView::Picture : public ftxui::Node {
public:
    /// hits: donde se anotan los botones dibujados (HistoryView::hits_).
    /// toggle: filas de la línea del pensamiento o de la "●" de una
    /// herramienta; un clic ahí es de la entrada index.
    Picture(std::shared_ptr<const ftxui::Screen> image, std::vector<CodeFrame> frames,
            const HistoryView& view, std::vector<ButtonHit>* hits, std::size_t index,
            Toggle toggle)
        : image_(std::move(image)), frames_(std::move(frames)), view_(view), hits_(hits),
          index_(index), toggle_(toggle) {}

    void ComputeRequirement() override {
        requirement_ = ftxui::Requirement{};
        requirement_.min_x = image_->dimx();
        requirement_.min_y = image_->dimy();
    }

    void Render(ftxui::Screen& screen) override {
        const int y_begin = std::max(box_.y_min, screen.stencil.y_min);
        const int y_end = std::min({box_.y_max, screen.stencil.y_max, box_.y_min + image_->dimy() - 1});
        const int x_begin = std::max(box_.x_min, screen.stencil.x_min);
        const int x_end = std::min({box_.x_max, screen.stencil.x_max, box_.x_min + image_->dimx() - 1});
        for (int y = y_begin; y <= y_end; ++y) {
            for (int x = x_begin; x <= x_end; ++x) {
                ftxui::Cell cell = image_->CellAt(x - box_.x_min, y - box_.y_min);
                // Los bordes ya se fusionaron al dibujar la imagen; si no se
                // apaga, se fusionarían con lo que rodea al historial.
                cell.automerge = false;
                if (cell.hyperlink != 0) {
                    // Los identificadores de enlace son de cada pantalla.
                    cell.hyperlink = screen.RegisterHyperlink(image_->Hyperlink(cell.hyperlink));
                }
                screen.CellAt(x, y) = std::move(cell);
            }
        }
        if (view_.buttons_visible_) {
            for (const CodeFrame& frame : frames_) {
                draw_buttons(screen, frame);
            }
        }
        // La línea del pensamiento o de la herramienta no es un botón:
        // siempre se puede pulsar.
        if (toggle_.rows > 0 && hits_ != nullptr) {
            const ftxui::Box line{box_.x_min, box_.x_min + image_->dimx() - 1,
                                  box_.y_min + toggle_.top,
                                  box_.y_min + toggle_.top + toggle_.rows - 1};
            const ftxui::Box box = ftxui::Box::Intersection(line, screen.stencil);
            if (!box.IsEmpty()) {
                ButtonHit hit{box, 0, BlockAction::Copy, std::nullopt, std::nullopt};
                (toggle_.tool ? hit.tool : hit.reasoning) = index_;
                hits_->push_back(hit);
            }
        }
    }

private:
    void draw_buttons(ftxui::Screen& screen, const CodeFrame& frame) const {
        const ftxui::Box& stencil = screen.stencil;
        const int top = box_.y_min + frame.box.y_min;     // Borde superior del bloque.
        const int bottom = box_.y_min + frame.box.y_max;  // Borde inferior del bloque.
        const int row = std::max(top, stencil.y_min);
        if (row > bottom - 1 || row > stencil.y_max) {
            return; // Ya no queda a la vista ninguna fila de contenido.
        }
        const int left = box_.x_min + frame.box.x_min;
        const int right = box_.x_min + frame.box.x_max;
        const std::optional<ButtonLabels> labels =
            fitting_labels(right - left + 1, frame.title_width,
                           frame.number == view_.copied_block_, view_.palette_.symbols());
        if (!labels.has_value()) {
            return;
        }
        int x = right - labels_width(*labels);
        // Si la celda de la izquierda es la mitad de un carácter ancho que
        // los botones taparían, se cambia por un espacio.
        if (x - 1 >= stencil.x_min && x - 1 <= stencil.x_max &&
            ftxui::string_width(screen.CellAt(x - 1, row).character) == 2) {
            screen.CellAt(x - 1, row).character = " ";
        }
        x = put(screen, x, row, labels->copy);
        hit(screen, x - ftxui::string_width(labels->copy), x - 1, row, frame.number,
            BlockAction::Copy);
        x = put(screen, x, row, " ", false);
        const int save_begin = x;
        x = put(screen, x, row, labels->save);
        hit(screen, save_begin, x - 1, row, frame.number, BlockAction::Save);
    }

    /// Anota el botón de las columnas begin a end (lo que se ve de él).
    void hit(const ftxui::Screen& screen, int begin, int end, int y, int block,
             BlockAction action) const {
        const ftxui::Box box =
            ftxui::Box::Intersection(ftxui::Box{begin, end, y, y}, screen.stencil);
        if (hits_ != nullptr && !box.IsEmpty()) {
            hits_->push_back(ButtonHit{box, block, action, std::nullopt, std::nullopt});
        }
    }

    /// Escribe label desde (x, y), con la tinta notice sobre el fondo que ya
    /// tiene la celda (y la selección si es un botón con el puntero encima).
    /// Devuelve la columna siguiente.
    int put(ftxui::Screen& screen, int x, int y, std::string_view label,
            bool button = true) const {
        const int end = x + ftxui::string_width(std::string{label}) - 1;
        const bool hovered = button && view_.hover_.has_value() && view_.hover_->second == y &&
                             view_.hover_->first >= x && view_.hover_->first <= end;
        for (const std::string& glyph : ftxui::Utf8ToGlyphs(std::string{label})) {
            if (x >= screen.stencil.x_min && x <= screen.stencil.x_max) {
                ftxui::Cell& cell = screen.CellAt(x, y);
                const ftxui::Color background = cell.background_color;
                cell = ftxui::Cell{};
                cell.character = glyph;
                cell.background_color = background;
                cell.automerge = false;
                view_.palette_.ink_cell(cell, &Theme::notice);
                if (hovered) {
                    view_.palette_.select_cell(cell);
                }
            }
            ++x;
        }
        return x;
    }

    std::shared_ptr<const ftxui::Screen> image_;
    std::vector<CodeFrame> frames_;
    const HistoryView& view_;
    std::vector<ButtonHit>* hits_;
    std::size_t index_;
    Toggle toggle_;
};


const md::Document& HistoryView::document_for(Cached& cached, const std::string& text) {
    if (!cached.parsed || cached.source != text) {
        cached.document = md::parse(text);
        cached.source = text;
        cached.parsed = true;
        ++parse_count_;
    }
    return cached.document;
}

ftxui::Element HistoryView::entry_element(Cached& cached, const Entry& entry, int width,
                                          const Palette& palette, int first_code, bool hint) {
    const ftxui::Decorator notice = palette.ink(&Theme::notice);
    const bool chat = style_ == HistoryStyle::Chat;
    cached.toggle = Toggle{};
    switch (entry.kind) {
    case EntryKind::User:
        if (!chat) {
            return ftxui::hbox(
                {ftxui::text("> ") | ftxui::bold | palette.ink(&Theme::user_label),
                 md::render_plain(entry.text, std::max(width - 2, 1))});
        }
        return ftxui::vbox(
            {label(ftxui::text("Tú:") | ftxui::bold | palette.ink(&Theme::user_label)),
             md::render_plain(entry.text, width)});
    case EntryKind::Assistant: {
        ftxui::Elements lines;
        if (chat) {
            lines.push_back(label(ftxui::text("Asistente:") | ftxui::bold |
                                  palette.ink(&Theme::assistant_label)));
        }
        // La línea del pensamiento va debajo de "Asistente:", o arriba sin él.
        cached.toggle.top = chat ? 1 : 0;
        if (reasoning_view(entry) != ReasoningView::None) {
            lines.push_back(reasoning_element(cached, entry, width, palette));
        }
        if (!entry.text.empty() || cached.toggle.rows == 0) {
            // Con solo pensamiento (llegando o cancelada), sin la fila vacía.
            lines.push_back(md::render(document_for(cached, entry.text), width, palette,
                                       first_code, first_code > 0 ? &cached.code_boxes : nullptr));
        }
        if (entry.cancelled) {
            lines.push_back(label(ftxui::text("(cancelada)") | notice));
        } else if (entry.incomplete) {
            lines.push_back(label(ftxui::text("(respuesta incompleta)") | notice));
        } else if (!entry.note.empty()) {
            lines.push_back(md::render_plain(entry.note, width, notice));
        }
        return ftxui::vbox(std::move(lines));
    }
    case EntryKind::Error:
        return md::render_plain(entry.text, width, palette.ink(&Theme::error));
    case EntryKind::Notice:
        return md::render_plain(entry.text, width, notice);
    case EntryKind::Sources:
        return ftxui::vbox({label(ftxui::text("Fuentes:") | ftxui::bold | notice),
                            md::render(sources_document(entry.sources), width, palette)});
    case EntryKind::Tool:
        cached.toggle = Toggle{0, 1, true}; // La "●" es siempre una fila.
        return tool_element(entry.tool, width, palette, hint);
    }
    return ftxui::text("");
}

ftxui::Element HistoryView::reasoning_element(Cached& cached, const Entry& entry, int width,
                                              const Palette& palette) {
    const ftxui::Decorator notice = palette.ink(&Theme::notice);
    const ReasoningView view = reasoning_view(entry);
    // Abierto, el mismo "▾" de las listas desplegables.
    const Glyph mark =
        view == ReasoningView::Folded ? Glyph::ReasoningClosed : Glyph::DropdownClosed;
    ftxui::Element line = md::render_plain(
        std::string{palette.glyph(mark)} + " " + reasoning_summary(entry.reasoning),
        width, notice);
    line->ComputeRequirement();
    cached.toggle.rows = std::max(line->requirement().min_y, 1);
    if (view == ReasoningView::Folded) {
        return line;
    }
    // Markdown atenuado con sangría de 2; sus bloques de código, sin número
    // ni botones (no entran a collect_code_blocks).
    const int inner = std::max(width - 2, 1);
    ftxui::Element body;
    if (view == ReasoningView::Live) {
        // Solo las últimas filas, para no empujar la pantalla. Se dibuja solo
        // el final del texto: con hasta 4 bytes por columna, (filas + 2)
        // filas llenas caben en esos bytes, aunque el texto sea un párrafo.
        const std::size_t max_bytes =
            static_cast<std::size_t>(inner) * 4 * static_cast<std::size_t>(kLiveReasoningRows + 2);
        body = md::render(md::parse(live_tail(entry.reasoning, max_bytes)), inner, palette) |
               ftxui::focusPositionRelative(0.F, 1.F) | ftxui::yframe |
               ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN, kLiveReasoningRows);
        body = std::move(body) | notice;
    } else {
        // Abierto: en su propia imagen, para que el texto que llega debajo no
        // lo vuelva a dibujar (un pensamiento largo tarda).
        const std::string palette_key = palette.key();
        if (!cached.reasoning_parsed || cached.reasoning_source != entry.reasoning) {
            cached.reasoning_document = md::parse(entry.reasoning);
            cached.reasoning_source = entry.reasoning;
            cached.reasoning_parsed = true;
            cached.reasoning_image.reset();
        }
        if (!cached.reasoning_image || cached.reasoning_width != inner ||
            cached.reasoning_palette != palette_key) {
            ftxui::Element element =
                md::render(cached.reasoning_document, inner, palette) | notice | palette.base();
            element->ComputeRequirement();
            auto image =
                std::make_shared<ftxui::Screen>(inner, std::max(element->requirement().min_y, 1));
            ftxui::Render(*image, element);
            cached.reasoning_image = std::move(image);
            cached.reasoning_width = inner;
            cached.reasoning_palette = palette_key;
        }
        body = std::make_shared<Picture>(cached.reasoning_image, std::vector<CodeFrame>{}, *this,
                                         nullptr, 0, Toggle{});
    }
    return ftxui::vbox({std::move(line), ftxui::hbox({ftxui::text("  "), std::move(body)})});
}

const std::vector<CodeFrame>& HistoryView::code_frames(std::size_t entry) const {
    static const std::vector<CodeFrame> kNone;
    return entry < cache_.size() ? cache_[entry].code_frames : kNone;
}

std::optional<ButtonHit> HistoryView::hit_test(int x, int y) const {
    for (const ButtonHit& hit : hits_) {
        if (hit.box.Contain(x, y)) {
            return hit;
        }
    }
    return std::nullopt;
}

void HistoryView::set_hover(int x, int y) {
    hover_ = std::pair{x, y};
    if (copied_block_ != 0) {
        const std::optional<ButtonHit> hit = hit_test(x, y);
        if (!hit.has_value() || hit->action != BlockAction::Copy || hit->block != copied_block_) {
            copied_block_ = 0; // El puntero salió del botón.
        }
    }
}

void HistoryView::clear_hover() {
    hover_.reset();
    copied_block_ = 0;
}

void HistoryView::show_copied(int block) {
    copied_block_ = block;
    copied_at_ = clock_();
}

ftxui::Element HistoryView::render(const std::vector<Entry>& entries, int width,
                                   const Palette& palette,
                                   const std::vector<int>& first_code_numbers) {
    width = std::max(width, 1);
    palette_ = palette;
    hits_.clear(); // Los de este cuadro los anota Picture::Render.
    if (copied_block_ != 0 && clock_() - copied_at_ >= kCopiedFor) {
        copied_block_ = 0;
    }
    const std::string palette_key = palette.key();
    // Si cambió la conversación, las entradas se comparan por contenido: las
    // iguales se reusan y las demás se vuelven a dibujar.
    cache_.resize(entries.size());
    // La última herramienta con salida lleva la pista de Ctrl+O.
    std::size_t hinted = entries.size();
    for (std::size_t i = entries.size(); i-- > 0;) {
        if (entries[i].kind == EntryKind::Tool &&
            (!entries[i].tool.output.empty() || entries[i].tool.diff != nullptr)) {
            hinted = i;
            break;
        }
    }
    ftxui::Elements rows;
    rows.reserve(entries.size() * 2);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        Cached& cached = cache_[i];
        const Entry& entry = entries[i];
        const int first_code = i < first_code_numbers.size() ? first_code_numbers[i] : 0;
        const bool hint = i == hinted && !entry.tool.expanded;
        if (!cached.image || cached.width != width || cached.palette_key != palette_key ||
            cached.first_code != first_code || cached.style != style_ || cached.hint != hint ||
            !same_entry(cached.drawn, entry)) {
            // Con el fondo y el texto de la paleta: Picture copia las celdas
            // tal cual, también su fondo.
            cached.code_boxes.clear();
            ftxui::Element element =
                entry_element(cached, entry, width, palette, first_code, hint) | palette.base();
            // El ajuste de líneas es propio (sin flexbox), así que el alto
            // mínimo es el alto final: no hace falta Dimension::Fit.
            element->ComputeRequirement();
            const int height = std::max(element->requirement().min_y, 1);
            auto image = std::make_shared<ftxui::Screen>(width, height);
            ftxui::Render(*image, element);
            // Render dejó las cajas de los marcos en coordenadas de la imagen,
            // que son las de la entrada.
            cached.code_frames.clear();
            if (!cached.code_boxes.empty()) {
                const std::vector<CodeBlock> blocks = code_blocks_of(cached.document);
                for (std::size_t b = 0; b < cached.code_boxes.size() && b < blocks.size(); ++b) {
                    const int number = first_code + static_cast<int>(b);
                    cached.code_frames.push_back(
                        CodeFrame{number, cached.code_boxes[b],
                                  ftxui::string_width(md::code_title(number, blocks[b].info))});
                }
            }
            cached.image = std::move(image);
            cached.width = width;
            cached.palette_key = palette_key;
            cached.first_code = first_code;
            cached.style = style_;
            cached.hint = hint;
            cached.drawn = entry;
            ++draw_count_;
        }
        // Dos herramientas seguidas van juntas, como en la maqueta.
        if (!rows.empty() &&
            !(entry.kind == EntryKind::Tool && entries[i - 1].kind == EntryKind::Tool)) {
            rows.push_back(ftxui::text(""));
        }
        rows.push_back(std::make_shared<Picture>(cached.image, cached.code_frames, *this, &hits_, i,
                                                 cached.toggle));
    }
    return ftxui::vbox(std::move(rows));
}

} // namespace chatbot::cli
