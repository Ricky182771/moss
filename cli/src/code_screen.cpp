#include "code_screen.h"

#include "app_startup.h"
#include "appearance_startup.h"
#include "clipboard.h"
#include "code_command.h"
#include "command_menu_view.h"
#include "input_edit.h"
#include "interrupt.h"
#include "markdown_view.h"
#include "model_picker_view.h"
#include "status_line.h"
#include "task_list_view.h"
#include "terminal_reply.h"

#include "chatbot/config.h"
#include "chatbot/curl_transport.h"
#include "chatbot/error.h"
#include "chatbot/markdown/markdown.h"
#include "chatbot/platform.h"

#include <ftxui/component/component.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/string.hpp>

#include <algorithm>
#include <utility>

namespace chatbot::cli {

CodeScreen::CodeScreen(CodeScreenContext context)
    : mode_(context.mode), palette_(context.palette), size_(std::move(context.size)),
      app_(context.app), clock_(std::move(context.clock)),
      input_area_(make_text_area(
          {.palette = &context.palette,
           .min_rows = 1,
           .max_rows = kMaxInputLines,
           .enter = EnterKey::Submit,
           .on_enter =
               [this] {
                   send();
                   if (app_ != nullptr) {
                       app_->PostEvent(ftxui::Event::Custom);
                   }
               },
           .on_change = {},
           .placeholder =
               [this](int columns) {
                   if (draft_.has_value()) {
                       return std::string{"qué hacer en su lugar (opcional)"};
                   }
                   return mode_.configured() ? std::string{input_placeholder(columns)}
                                             : mode_.setup_problem() + " (F2)";
               }})),
      model_picker_(
          [this](std::string_view provider) { return mode_.session().models_config(provider); },
          std::move(context.picker_transport), context.post),
      menus_{.command_menu = command_menu_,
             .model_picker = model_picker_,
             .session = context.mode.session(),
             .input = *input_area_,
             .scroll = scroll_,
             .flash = flash_,
             .send = [this] { send(); },
             .mode = CommandMode::Code,
             // El cliente del siguiente turno y el aviso "Ahora se usa …".
             .on_switch =
                 [this](const ModelSwitch& change) {
                     if (change.status == ModelSwitch::Status::Switched) {
                         (void)mode_.config_changed();
                     }
                 }},
      settings_context_{.session = context.mode.session(),
                        .appearance = context.appearance,
                        .palette = context.palette,
                        .detected_symbols = context.detected_symbols,
                        // El proveedor y el modelo aplican desde el siguiente turno.
                        .on_saved =
                            [this] {
                                (void)mode_.config_changed();
                                scroll_.to_bottom();
                            },
                        .on_open = [this] { right_tab_ = 1; },
                        .on_close =
                            [this] {
                                // F2 → Addons guarda keys en credentials.json sin on_saved: los
                                // secretos que se tapan se recalculan al cerrar.
                                (void)mode_.config_changed();
                                right_tab_ = 0;
                                input_area_->TakeFocus();
                            }},
      settings_(make_settings_screen(context.models_loader, settings_context_)),
      // Un pegado no contesta una pregunta: se ignora, como en la barra lateral del chat.
      screen_input_(settings_, *input_area_, flash_,
                    [this] {
                        return !settings_.is_open() && mode_.question().has_value() &&
                               !draft_.has_value();
                    }),
      key_log_(environment_value("CHAT_DEBUG_KEYS")) {
    if (app_ != nullptr) {
        control_.emplace(*app_);
    }
    history_.set_style(HistoryStyle::Code);
    history_.set_buttons_visible(false);
    bind_settings(settings_, settings_context_, std::move(context.post));

    // A la vista, el modo código o la configuración (F2).
    const ftxui::Component code = ftxui::Renderer(input_area_, [this] { return render(); });
    const ftxui::Component tabs =
        ftxui::Container::Tab({code, settings_.component()}, &right_tab_);
    const ftxui::Component layout = ftxui::Renderer(tabs, [this, tabs] {
        // Con un pegado abierto, cada cuadro cuenta como procesado y pide el siguiente
        // (como en el chat, main.cpp).
        if (screen_input_.bracketed_paste().active()) {
            screen_input_.bracketed_paste().frame();
            if (app_ != nullptr) {
                app_->RequestAnimationFrame();
            }
        }
        return tabs->Render() | palette_.base();
    });
    root_ = ftxui::CatchEvent(layout,
                              [this](ftxui::Event event) { return handle_event(std::move(event)); });
}

void CodeScreen::start(const std::string& warning) {
    flash_ = warning;
    finished(mode_.take_unsent()); // --continuar.
    if (!mode_.configured()) {
        // Como el chat: F2 abierto con el aviso (y el de la apariencia, si hay).
        const std::string notice =
            warning.empty() ? mode_.setup_problem() : mode_.setup_problem() + " " + warning;
        open_settings(notice);
        flash_ = notice; // Si no se pudo abrir, al menos el aviso.
    } else {
        input_area_->TakeFocus();
    }
}

void CodeScreen::finished(std::optional<std::string> restored) {
    if (restored.has_value() && input_area_->text().empty()) {
        input_area_->set_text(std::move(*restored)); // Reenviar es solo Enter.
    }
}

void CodeScreen::run() {
    if (control_.has_value()) {
        control_->run(root_);
    }
}

void CodeScreen::send() {
    using Type = SubmitOutcome::Type;
    const SubmitOutcome outcome = mode_.submit(input_area_->text());
    if (outcome.type == Type::Ignored) {
        return; // Turno en curso o caja vacía: el texto se queda.
    }
    if (outcome.type == Type::Status) {
        flash_ = outcome.status; // El texto se queda en la caja.
        return;
    }
    if (outcome.type == Type::OpenModelPicker) {
        // Como el chat (main.cpp): los proveedores de la Session de apoyo.
        Session& session = mode_.session();
        const Result<std::vector<ProviderChoice>> choices = session.provider_choices();
        if (choices.is_error()) {
            flash_ = choices.error().message;
            return;
        }
        const ModelPickerAction opened =
            model_picker_.open(choices.value(), outcome.picker_provider, session.model());
        if (opened.type == ModelPickerAction::Type::Status) {
            flash_ = opened.text;
            return;
        }
    }
    if (outcome.clear) {
        input_area_->set_text("");
    }
    finished(mode_.take_unsent()); // /reanudar: el mensaje que se quedó sin respuesta.
    scroll_.to_bottom();
}

void CodeScreen::open_settings(std::string notice) {
    // La Session de apoyo nunca está ocupada: quien tiene el turno es CodeMode.
    if (mode_.busy()) {
        flash_ = std::string{kWaitOrCancel};
        return;
    }
    if (const std::optional<std::string> problem =
            chatbot::cli::open_settings(settings_, settings_context_, std::move(notice))) {
        flash_ = *problem;
    }
}

ftxui::Element CodeScreen::render() {
    const ftxui::Dimensions size = size_();
    const int width = size.dimx;
    ftxui::Element body = scroll_.apply(history_.render(mode_.entries(), width, palette_));

    const CodeStatus status = mode_.status();
    StatusZones zones;
    zones.left = {status.mode + (status.alert.empty() ? "" : " · " + status.alert),
                  palette_.ink(status.warn ? &Theme::error : &Theme::notice)};
    zones.activity = status.activity;
    zones.hint = std::string{kCancelHint};
    if (!flash_.empty()) {
        zones.center.push_back({flash_, ftxui::bold});
    }
    if (scroll_.has_more_below()) {
        // Con texto en la caja, End mueve el cursor: el aviso sugiere PgDn.
        zones.center.push_back({input_area_->text().empty() ? "↓ Hay más abajo (End)"
                                                            : "↓ Hay más abajo (PgDn)",
                                ftxui::bold, true});
    }
    zones.right = {md::sanitize(status.model), palette_.ink(&Theme::notice)};
    zones.meter = {status.context,
                   palette_.ink(status.context_level == CodeStatus::Level::High ? &Theme::error
                                : status.context_level == CodeStatus::Level::Warning
                                    ? &Theme::alert_warning
                                    : &Theme::notice)};

    // El selector de /model o el menú de "/", como en el chat (main.cpp): mientras el selector
    // está abierto, lo escrito es su filtro y el menú de "/" no se abre.
    if (settings_.is_open()) {
        model_picker_.close();
    }
    model_picker_.update(input_area_->text());
    if (model_picker_.is_open() && !model_picker_.models_error().empty()) {
        zones.center.push_back({md::sanitize(model_picker_.models_error()), ftxui::bold});
    }
    const bool asking = mode_.question().has_value();
    command_menu_.update(input_area_->text(),
                         input_area_->Focused() && !model_picker_.is_open() && !asking,
                         CommandMode::Code);
    ftxui::Element menu = ftxui::emptyElement();
    if (model_picker_.is_open()) {
        menu_boxes_.model_picker_first = model_picker_.first();
        menu = render_model_picker(model_picker_, width, palette_,
                                   &menu_boxes_.model_picker_rows) |
               ftxui::reflect(menu_boxes_.model_picker);
    } else {
        menu_boxes_.model_picker_rows.clear();
        menu_boxes_.model_picker = ftxui::Box{};
    }
    if (command_menu_.is_open()) {
        menu = render_command_menu(command_menu_, command_availability(mode_.command_context()),
                                   width, palette_, &menu_boxes_.command_menu_rows) |
               ftxui::reflect(menu_boxes_.command_menu);
    } else {
        menu_boxes_.command_menu_rows.clear();
        menu_boxes_.command_menu = ftxui::Box{};
    }

    input_area_->set_max_rows(input_max_rows(size.dimy));
    return ftxui::vbox({
        title_bar(mode_.title(), width, palette_, ExportButton{.shown = false}, kCodeTitleHelp,
                  export_box_),
        std::move(body),
        ftxui::separator() | palette_.ink(&Theme::border),
        zoned_status_line(zones, width),
        render_task_list(mode_.tasks(), width, palette_),
        std::move(menu),
        asking ? render_question(width) : ftxui::emptyElement(),
        ftxui::hbox({ftxui::text(draft_.has_value() ? "Motivo: " : "> ") | ftxui::bold |
                         palette_.ink(&Theme::user_label),
                     input_area_->Render()}),
    });
}

ftxui::Element CodeScreen::render_question(int width) {
    const CodeQuestion& question = *mode_.question();
    guard_.drawn(question.number, clock_());
    ftxui::Elements lines;
    if (!question.subject.empty()) {
        lines.push_back(md::render_plain(question.subject + "  (PgUp/PgDn lo recorren)", width,
                                     palette_.ink(&Theme::notice)));
    }
    if (draft_.has_value()) {
        lines.push_back(md::render_plain("Enter lo rechaza con este motivo; Esc regresa a la pregunta.",
                                     width, ftxui::bold));
        return ftxui::vbox(std::move(lines));
    }
    if (!question.warning.empty()) {
        lines.push_back(md::render_plain(question.warning, width, palette_.ink(&Theme::error)));
    }
    std::string row = question.text;
    for (const std::string& option : question.options) {
        row += "  " + option;
    }
    if (ftxui::string_width(row) <= width) {
        lines.push_back(md::render_plain(row, width, ftxui::bold));
    } else {
        lines.push_back(md::render_plain(question.text, width, ftxui::bold));
        for (const std::string& option : question.options) {
            lines.push_back(md::render_plain(option, width, ftxui::bold));
        }
    }
    return ftxui::vbox(std::move(lines));
}

void CodeScreen::start_reason() {
    draft_ = input_area_->text();
    input_area_->set_text("");
}

std::string CodeScreen::end_reason() {
    std::string reason = input_area_->text();
    input_area_->set_text(std::exchange(draft_, std::nullopt).value_or(std::string{}));
    return reason;
}

bool CodeScreen::question_event(ftxui::Event event) {
    if (event.is_mouse()) {
        (void)wheel_event(event, scroll_, *input_area_); // Un clic no contesta nada.
        return true;
    }
    if (control_.has_value() && control_->suspend(event)) {
        return false; // POSIX, Ctrl+Z.
    }
    if (screen_input_.paste_shortcut(event, key_log_)) {
        return true;
    }
    if (event == ftxui::Event::PageUp || event == ftxui::Event::PageDown) {
        return scroll_key(event, scroll_, *input_area_);
    }
    const bool escape = event == ftxui::Event::Escape;
    if (draft_.has_value()) {
        if (event == ftxui::Event::Return) {
            std::string reason = end_reason();
            std::replace(reason.begin(), reason.end(), '\n', ' '); // De un pegado.
            mode_.answer(ApprovalKey::No, reason);
            scroll_.to_bottom();
        } else if (escape) {
            (void)end_reason();
        } else if (event != ftxui::Event::Tab && event != ftxui::Event::TabReverse) {
            (void)input_area_->OnEvent(event);
        }
        return true;
    }
    const CodeQuestion& question = *mode_.question();
    // Esc no espera: detener nunca aplica nada.
    if (!escape && !guard_.accepts(question.number, clock_())) {
        return true;
    }
    const ApprovalKey key =
        approval_key(escape, event.is_character() ? event.character() : std::string{});
    if (key == ApprovalKey::No && !question.yes_no()) {
        start_reason();
    } else if (key != ApprovalKey::Ignore) {
        mode_.answer(key);
        scroll_.to_bottom();
    }
    return true;
}

bool CodeScreen::handle_mouse(ftxui::Event event) {
    if (settings_.is_open()) {
        return false;
    }
    const ftxui::Mouse& mouse = event.mouse();
    // Sobre un menú abierto, nada llega al historial (prompt_menus.h).
    if (menus_mouse(menus_, menu_boxes_, mouse)) {
        return true;
    }
    if (mouse.button == ftxui::Mouse::Left && mouse.motion == ftxui::Mouse::Pressed) {
        // La línea "●" de una herramienta o la del pensamiento (del último cuadro).
        if (const std::optional<ButtonHit> hit = history_.hit_test(mouse.x, mouse.y)) {
            if (hit->tool.has_value()) {
                (void)mode_.toggle_tool(*hit->tool);
            } else if (hit->reasoning.has_value()) {
                mode_.toggle_reasoning(*hit->reasoning);
            }
            return true;
        }
    }
    // La rueda: la caja o el historial (screen_input.h).
    return wheel_event(event, scroll_, *input_area_);
}

bool CodeScreen::handle_event(ftxui::Event event) {
    if (key_log_.enabled()) {
        screen_input_.log_event(key_log_, event);
    }
    if (control_.has_value()) {
        control_->resume();
    }
    // Una respuesta de la terminal que FTXUI no entendió no es una tecla.
    if (!event.is_character() && !event.is_mouse() && is_terminal_reply(event.input())) {
        return true;
    }
    // Lo que llega entre las marcas del pegado es texto, aunque sea Enter o Ctrl+C.
    if (screen_input_.feed_paste(event)) {
        return true;
    }
    if (event == ftxui::Event::CtrlC) {
        // Sale del loop; al destruirse, CodeMode cancela el turno y une su hilo.
        if (control_.has_value()) {
            control_->quit();
        }
        return true;
    }
    if (event == ftxui::Event::Custom) {
        return false; // Solo pide redibujar.
    }
    // Con una pregunta (s/n) de F2 abierta, todo evento es de ella (yes_no.h).
    if (settings_.is_open() && settings_.asking()) {
        (void)settings_.component()->OnEvent(event);
        return true;
    }
    if (!settings_.is_open() && mode_.question().has_value()) {
        flash_.clear();
        return question_event(std::move(event));
    }
    if (event.is_mouse()) {
        return handle_mouse(std::move(event));
    }
    flash_.clear(); // El aviso dura hasta la siguiente tecla.
    if (control_.has_value() && control_->suspend(event)) {
        return false; // POSIX, Ctrl+Z: FTXUI suspende el proceso.
    }
    if (screen_input_.paste_shortcut(event, key_log_)) {
        return true; // Windows: Ctrl+V o Shift+Insert.
    }
    if (event == ftxui::Event::F2) {
        if (settings_.is_open()) {
            (void)settings_.request_close();
        } else {
            open_settings({});
        }
        return true;
    }
    if (event == ftxui::Event::CtrlT) {
        mode_.toggle_all_reasoning();
        return true;
    }
    if (event == ftxui::Event::CtrlO) {
        (void)mode_.toggle_last_tool(); // Sin herramientas con salida, nada.
        return true;
    }
    if (settings_.is_open()) {
        (void)settings_.component()->OnEvent(event);
        return true;
    }
    if (event == ftxui::Event::TabReverse) {
        mode_.next_mode();
        return true;
    }
    // Con el selector o el menú de "/" abierto, ↑/↓, Tab, Enter y Esc son suyos: el primer Esc
    // los cierra y solo el siguiente detiene el turno.
    if (menus_key(menus_, event)) {
        return true;
    }
    // "\" + Enter, Alt+Enter, flechas y Tab (screen_input.h).
    if (input_key(event, *input_area_)) {
        return true;
    }
    if (event == ftxui::Event::Escape) {
        mode_.cancel(); // Sin turno en curso no hace nada (no borra la caja).
        return true;
    }
    // PgUp/PgDn y, con la caja vacía, Home/End (screen_input.h).
    return scroll_key(event, scroll_, *input_area_);
}

int run_code_screen(const CommandLine& line) {
    const InterruptGuard guard; // Hasta que CodeMode detenga el comando en curso.
    // Se destruye al último: CodeMode (su hilo usa post) y lo de F2 se destruyen antes. Construir
    // la App no toca la terminal; Loop sí.
    ftxui::App app = ftxui::App::Fullscreen();
    const RequestRunner::Post post = screen_post(app);
    CodeScreen* shown = nullptr; ///< La pantalla, para el OnFinished de CodeMode.
    // Sin terminal no hay F2 que abrir: que falte la key o el modelo es error, como en el chat.
    OpenedCodeMode opened = open_code_mode(
        line, post,
        [&shown](std::optional<std::string> restored) {
            if (shown != nullptr) {
                shown->finished(std::move(restored));
            }
        },
        !stdio_is_terminal());
    // Por stderr, antes de abrir la pantalla completa (app_startup.h).
    if (opened.error.has_value()) {
        return report_startup_error(*opened.error);
    }
    CodeMode& mode = *opened.mode;

    const StartupAppearance startup = load_startup_appearance();
    Appearance appearance = startup.appearance;
    Palette palette{appearance};
    ModelsLoader models_loader([] { return std::make_unique<CurlTransport>(); }, post);
    CodeScreen screen({.mode = mode,
                       .models_loader = models_loader,
                       .appearance = appearance,
                       .palette = palette,
                       .detected_symbols = startup.detected_symbols,
                       .post = post,
                       .picker_transport = [] { return std::make_unique<CurlTransport>(); },
                       .app = &app,
                       .size = ftxui::Terminal::Size});
    shown = &screen;
    screen.start(startup.warning);
    screen.run();
    shown = nullptr;
    return 0;
}

} // namespace chatbot::cli
