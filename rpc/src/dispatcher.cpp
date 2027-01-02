#include "dispatcher.h"

#include "block_actions.h"
#include "code_blocks.h"
#include "commands.h"
#include "chatbot/providers.h"
#include "search_settings.h"
#include "sidebar.h"

#include "chatbot/model_params.h"
#include "chatbot/system_prompt.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <system_error>
#include <utility>

namespace chatbot::rpc {

namespace {

constexpr std::string_view kServerName = "moss-rpc";
constexpr std::string_view kEmptyMessage = "El mensaje está vacío.";
constexpr std::string_view kAlreadyInitialized = "initialize ya se llamó.";
constexpr std::string_view kAlreadyShutDown = "El servidor ya se apagó: solo queda exit.";
constexpr std::string_view kSearchKeyLocked =
    "La key de búsqueda está definida por CHAT_SEARCH_API_KEY; no se puede cambiar aquí.";
constexpr std::string_view kSearchKeyEmpty = "Escribe la key de búsqueda.";

Json optional_string(const std::optional<std::string>& value) {
    return value.has_value() ? Json(*value) : Json(nullptr);
}

/// Solo la usa Moss Code, que no está en el protocolo: no se enseña, y se conserva al guardar.
constexpr const char* kContextWindow = "context_window";

/// Los ajustes como en config.json, con todas las llaves (null = Predeterminado).
Json model_params_json(const ModelParams& params) {
    Json out = Json::parse(model_params_to_json(params));
    out.erase("extra"); // Va aparte, como texto.
    out.erase(kContextWindow);
    for (const char* field : {"reasoning", "temperature", "top_p", "top_k", "max_tokens",
                              "frequency_penalty", "presence_penalty", "seed"}) {
        if (!out.contains(field)) {
            out[field] = nullptr;
        }
    }
    return out;
}

/// params y extra de settings.model_params.check/save. Un campo de otro tipo
/// o desconocido da el data de -32602 ({"fields": ["params.<campo>"]}). Un campo
/// numérico también puede ser cadena, tal como se escribió: lo lee el formulario
/// de F2 y lo que no es número va a text_problems.
std::optional<Json> read_model_params(const Json& params, ModelParams& out,
                                      std::vector<FieldProblem>& text_problems) {
    Json object = params.at("params");
    cli::ModelParamsForm form;
    const std::vector<ParamLimit> limits = model_param_limits("");
    for (std::size_t i = 0; object.is_object() && i < limits.size(); ++i) {
        const auto field = object.find(std::string{limits[i].field});
        if (field != object.end() && field->is_string()) {
            form.numbers[i] = field->get<std::string>();
            object.erase(field);
        }
    }
    std::vector<std::string> fields;
    form.numbers.back().clear();
    if (params.at("params").contains(kContextWindow)) {
        object.erase(kContextWindow);
        fields.push_back("params." + std::string{kContextWindow});
    }
    const Result<ParsedModelParams> parsed = model_params_from_json(object.dump());
    if (parsed.is_error()) {
        // make_optional: GCC 11 marca con -Wconversion el Json → optional implícito.
        return std::make_optional<Json>(Json{{"fields", Json::array({"params"})}});
    }
    {
        for (const auto* list : {&parsed.value().invalid_fields, &parsed.value().unknown_fields}) {
            for (const std::string& field : *list) {
                fields.push_back("params." + field);
            }
        }
        out = parsed.value().params;
    }
    form.apply_numbers(out, &text_problems);
    if (params.at("params").contains("extra")) {
        fields.emplace_back("params.extra"); // extra va aparte, como texto.
    }
    if (!fields.empty()) {
        return std::make_optional<Json>(Json{{"fields", fields}});
    }
    const auto extra = params.find("extra");
    out.extra = extra != params.end() && extra->is_string() ? extra->get<std::string>() : "";
    return std::nullopt;
}

Json non_empty_or_null(const std::string& value) {
    return value.empty() ? Json(nullptr) : Json(value);
}

std::string_view outcome_name(const cli::Session::Finished& finished) {
    if (!finished.error.has_value()) {
        return "ok";
    }
    switch (finished.error->kind) {
    case ErrorKind::Cancelled:
        return "cancelled";
    case ErrorKind::NoSearchResults:
        return "no_results";
    default:
        return "error";
    }
}

std::string_view reason_name(const cli::CodeBlock& block) {
    switch (block.complete ? cli::IncompleteReason::None : block.reason) {
    case cli::IncompleteReason::None:
        break;
    case cli::IncompleteReason::Cancelled:
        return "cancelled";
    case cli::IncompleteReason::Error:
        return "error";
    case cli::IncompleteReason::InProgress:
        return "in_progress";
    }
    return "none";
}

/// mode de settings.system_prompt.*: la llave ausente usa las predeterminadas.
std::string_view prompt_mode(const cli::Session& session) {
    if (!session.system_prompt_stored()) {
        return "default";
    }
    return session.system_prompt().empty() ? "none" : "custom";
}

/// El number de blocks.*, o nullopt si no cabe en un int.
std::optional<int> block_number(const Json& params) {
    const Json& number = params.at("number");
    constexpr int kMax = std::numeric_limits<int>::max();
    if (number.is_number_unsigned()) { // Los positivos llegan así.
        const auto value = number.get<std::uint64_t>();
        return value <= kMax ? std::optional<int>{static_cast<int>(value)} : std::nullopt;
    }
    const auto value = number.get<std::int64_t>();
    return value >= std::numeric_limits<int>::min() && value <= kMax
               ? std::optional<int>{static_cast<int>(value)}
               : std::nullopt;
}

} // namespace

Dispatcher::Dispatcher(ServerInfo info, SessionFactory make_session,
                       cli::ModelsLoader::TransportFactory models_transport,
                       cli::Session::Post post, Write write, Now now)
    : info_(std::move(info)), make_session_(std::move(make_session)),
      models_transport_(std::move(models_transport)),
      post_(std::move(post)),
      write_(std::move(write)), now_(std::move(now)) {}

Dispatcher::~Dispatcher() { close_session(); }

void Dispatcher::on_line(std::string_view line) {
    // Lo pendiente sale antes que cualquier respuesta.
    sync(true);
    const Json message = Json::parse(line.begin(), line.end(), nullptr, false);
    if (message.is_discarded()) {
        write_(error_response(nullptr, RpcError::ParseError));
        return;
    }
    if (!message.is_object()) { // Incluye los lotes (arreglos).
        write_(error_response(nullptr, RpcError::InvalidRequest));
        return;
    }
    const auto id_field = message.find("id");
    const bool has_id = id_field != message.end();
    if (has_id && !id_field->is_number_integer() && !id_field->is_string()) {
        write_(error_response(nullptr, RpcError::InvalidRequest));
        return;
    }
    const Json id = has_id ? *id_field : Json(nullptr);
    const auto version = message.find("jsonrpc");
    const auto method = message.find("method");
    if (version == message.end() || *version != "2.0" || method == message.end() ||
        !method->is_string()) {
        // Sin id válido tampoco es una notificación: se responde con id null.
        write_(error_response(id, RpcError::InvalidRequest));
        return;
    }
    const auto params = message.find("params");
    try {
        dispatch(method->get<std::string>(), params != message.end() ? &*params : nullptr, id,
                 has_id);
    } catch (const std::exception&) {
        fail(id, has_id, RpcError::InternalError);
    }
    sync(false); // Los eventos que provocó, después de la respuesta.
}

void Dispatcher::on_oversized_line() {
    sync(true);
    write_(error_response(nullptr, RpcError::InvalidRequest,
                          message_data("La línea pasa de 1 MiB y se descartó.")));
}

void Dispatcher::after_task() { sync(false); }

void Dispatcher::flush_due() {
    if (pending_since_.has_value() && now_() >= *pending_since_ + kDeltaWindow) {
        sync(true);
    }
}

std::optional<Dispatcher::TimePoint> Dispatcher::next_deadline() const {
    if (!pending_since_.has_value()) {
        return std::nullopt;
    }
    return *pending_since_ + kDeltaWindow;
}

void Dispatcher::on_eof() { close_session(); }

void Dispatcher::dispatch(const std::string& method, const Json* params, const Json& id,
                          bool has_id) {
    if (method == "exit") {
        // main cierra la sesión (on_eof) y sale con este código.
        exit_code_ = state_ == State::ShutDown ? 0 : 1;
        reply(id, has_id, Json::object());
        return;
    }
    if (state_ == State::ShutDown) {
        fail(id, has_id, RpcError::InvalidRequest, message_data(kAlreadyShutDown));
        return;
    }
    if (method == "shutdown") {
        if (const auto bad = check_params(params, {})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        shutdown(id, has_id);
        return;
    }
    if (method == "$/cancel") {
        // Solo las largas quedan pendientes; con otro id no hace nada.
        if (const auto bad = check_params(params, {{"id", Param::Type::IntegerOrString}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (models_id_.has_value() && *models_id_ == params->at("id")) {
            models_->cancel();
            cancel_models();
        }
        reply(id, has_id, Json::object());
        return;
    }
    if (method == "initialize") {
        initialize(params, id, has_id);
        return;
    }
    if (state_ != State::Running) {
        fail(id, has_id, RpcError::NotInitialized);
        return;
    }
    if (method == "app.status") {
        if (const auto bad = check_params(params, {})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        reply(id, has_id, status());
    } else if (method == "conversation.new") {
        if (const auto bad = check_params(params, {})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (const std::optional<std::string> error = session_->new_conversation()) {
            fail(id, has_id, RpcError::Busy, message_data(*error)); // kWaitOrCancel
            return;
        }
        write_(notification("conversation.closed",
                            {{"conversation", handle_}, {"reason", "replaced"}}));
        start_conversation();
        reply(id, has_id, snapshot());
    } else if (method == "conversation.get") {
        if (const auto bad = check_params(params, {{"conversation"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (check_handle(*params, id, has_id)) {
            reply(id, has_id, snapshot());
        }
    } else if (method == "chat.send") {
        if (const auto bad = check_params(
                params, {{"conversation"}, {"text"}, {"search", Param::Type::String, false}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (!check_handle(*params, id, has_id)) {
            return;
        }
        const auto search = params->find("search");
        const cli::SendResult sent =
            session_->send(params->at("text").get<std::string>(),
                           search != params->end()
                               ? std::optional<std::string>{search->get<std::string>()}
                               : std::nullopt);
        if (sent == cli::SendResult::Sent) {
            reply(id, has_id, {{"accepted", true}});
        } else {
            fail_send(sent, id, has_id, kEmptyMessage);
        }
    } else if (method == "chat.cancel") {
        if (const auto bad = check_params(params, {{"conversation"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (check_handle(*params, id, has_id)) {
            const bool cancelled = session_->busy();
            session_->cancel();
            reply(id, has_id, {{"cancelled", cancelled}});
        }
    } else if (method == "conversations.list") {
        if (const auto bad = check_params(params, {})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        reply(id, has_id, {{"items", conversation_list()}});
    } else if (method == "conversation.open" || method == "conversation.delete") {
        if (const auto bad = check_params(params, {{"id"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        // Antes que Session: Busy no se confunde con un error del almacén.
        if (session_->busy()) {
            fail(id, has_id, RpcError::Busy, message_data(cli::kWaitOrCancel));
            return;
        }
        const std::string target = params->at("id").get<std::string>();
        const bool is_open = !target.empty() && target == session_->conversation().id();
        if (method == "conversation.open") {
            if (is_open) {
                reply(id, has_id, snapshot()); // Ya es la abierta: sin recargar.
                return;
            }
            if (const std::optional<std::string> error = session_->open(target)) {
                fail(id, has_id, RpcError::StorageError, message_data(*error));
                return;
            }
            write_(notification("conversation.closed",
                                {{"conversation", handle_}, {"reason", "replaced"}}));
            start_conversation();
            reply(id, has_id, snapshot());
            return;
        }
        if (const std::optional<std::string> error = session_->remove(target)) {
            fail(id, has_id, RpcError::StorageError, message_data(*error));
            return;
        }
        Json replaced_by = nullptr;
        if (is_open) { // Session empezó una nueva.
            write_(notification("conversation.closed",
                                {{"conversation", handle_}, {"reason", "deleted"}}));
            start_conversation();
            replaced_by = snapshot();
        }
        reply(id, has_id, {{"replaced_by", std::move(replaced_by)}});
        write_(notification("conversations.changed", Json::object()));
    } else if (method == "conversation.rename") {
        if (const auto bad = check_params(params, {{"id"}, {"title"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        const std::string target = params->at("id").get<std::string>();
        const cli::RenameOutcome renamed =
            session_->rename_conversation(target, params->at("title").get<std::string>());
        if (renamed.status != cli::RenameOutcome::Status::Renamed) {
            fail(id, has_id,
                 renamed.status == cli::RenameOutcome::Status::Invalid
                     ? RpcError::ValidationFailed
                     : RpcError::StorageError,
                 message_data(renamed.message));
            return;
        }
        reply(id, has_id, {{"title", renamed.message}});
        if (target == session_->conversation().id()) {
            emit_conversation("conversation.renamed", {{"title", renamed.message}});
        }
        write_(notification("conversations.changed", Json::object()));
    } else if (method == "conversation.export") {
        // Uno de los dos: la abierta por su handle o una guardada por su id.
        const auto bad = check_params(params, {{"conversation", Param::Type::String, false},
                                               {"id", Param::Type::String, false}});
        const bool by_handle = !bad && params != nullptr && params->contains("conversation");
        const bool by_id = !bad && params != nullptr && params->contains("id");
        if (bad || by_handle == by_id) {
            fail(id, has_id, RpcError::InvalidParams,
                 bad ? *bad : Json{{"fields", Json::array({"conversation", "id"})}});
            return;
        }
        if (by_id) {
            reply_file(session_->export_stored(params->at("id").get<std::string>()), id, has_id);
        } else if (check_handle(*params, id, has_id)) {
            reply_file(session_->export_to_downloads(), id, has_id);
        }
    } else if (method == "commands.list") {
        if (const auto bad = check_params(params, {{"conversation"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (check_handle(*params, id, has_id)) {
            reply(id, has_id, {{"commands", command_list()}});
        }
    } else if (method == "commands.run") {
        if (const auto bad = check_params(params, {{"conversation"}, {"text"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (check_handle(*params, id, has_id)) {
            run_command(params->at("text").get<std::string>(), id, has_id);
        }
    } else if (method == "blocks.list") {
        if (const auto bad = check_params(params, {{"conversation"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (!check_handle(*params, id, has_id)) {
            return;
        }
        Json blocks = Json::array();
        for (const cli::CodeBlock& block : session_->code_blocks().blocks()) {
            blocks.push_back({{"number", block.number},
                              {"entry", block.entry},
                              {"language", block.info},
                              {"lines", cli::count_lines(block.code)},
                              {"complete", block.complete},
                              {"reason", std::string{reason_name(block)}}});
        }
        reply(id, has_id, {{"blocks", std::move(blocks)}});
    } else if (method == "blocks.get" || method == "blocks.save") {
        const bool save = method == "blocks.save";
        if (const auto bad =
                save ? check_params(params, {{"conversation"},
                                             {"number", Param::Type::Integer},
                                             {"file_name", Param::Type::String, false}})
                     : check_params(params, {{"conversation"}, {"number", Param::Type::Integer}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (!check_handle(*params, id, has_id)) {
            return;
        }
        const std::optional<int> number = block_number(*params);
        if (!number.has_value()) {
            fail(id, has_id, RpcError::InvalidParams, {{"fields", {"number"}}});
            return;
        }
        if (save) {
            reply_file(session_->save_code_block(number, params->value("file_name", "")), id,
                       has_id);
            return;
        }
        const cli::CodeBlockChoice choice =
            cli::choose_code_block(session_->code_blocks().blocks(), number);
        if (choice.block == nullptr) {
            fail(id, has_id, RpcError::ValidationFailed, message_data(choice.problem));
            return;
        }
        reply(id, has_id,
              {{"code", choice.block->code},
               {"language", choice.block->info},
               {"complete", choice.block->complete},
               {"reason", std::string{reason_name(*choice.block)}}});
    } else if (method.starts_with("settings.") || method == "models.list") {
        settings(method, params, id, has_id);
    } else {
        fail(id, has_id, RpcError::MethodNotFound);
    }
}

void Dispatcher::settings(const std::string& method, const Json* params, const Json& id,
                          bool has_id) {
    const auto changed = [this](std::string_view section) {
        write_(notification("settings.changed", {{"section", std::string{section}}}));
    };
    // Los guardados que tocan el chat no van con una respuesta en curso
    // (F2 no abre); gui sí.
    const auto busy = [&] {
        if (!session_->busy()) {
            return false;
        }
        fail(id, has_id, RpcError::Busy, message_data(cli::kWaitOrCancel));
        return true;
    };
    if (method == "settings.provider.get") {
        if (const auto bad = check_params(params, {})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (!keys_retried_.has_value() || now_() >= *keys_retried_ + kKeysRetryPause) {
            if (session_->retry_keys()) {
                changed("provider");
            }
            keys_retried_ = now_();
        }
        const Result<cli::ProviderSettings> form = session_->provider_form();
        if (form.is_error()) {
            fail(id, has_id, RpcError::StorageError, message_data(form.error().message));
            return;
        }
        const Result<std::vector<cli::ProviderChoice>> choices = session_->provider_choices();
        if (choices.is_error()) {
            fail(id, has_id, RpcError::StorageError, message_data(choices.error().message));
            return;
        }
        const cli::ProviderSettings& f = form.value();
        Json providers = Json::array();
        for (const cli::ProviderChoice& choice : choices.value()) {
            providers.push_back({{"id", choice.id},
                                 {"kind", choice.endpoint ? "endpoint" : "builtin"},
                                 {"name", choice.name},
                                 {"base_url", choice.base_url},
                                 {"needs_key", choice.needs_key},
                                 {"key_saved", choice.key_saved},
                                 {"key_status", non_empty_or_null(choice.key_status)},
                                 {"selectable", choice.selectable},
                                 {"note", choice.note}});
        }
        reply(id, has_id,
              {{"providers", std::move(providers)},
               {"saved",
                {{"provider", f.saved().provider},
                 {"base_url", f.saved().base_url},
                 {"model", f.saved().model}}},
               {"effective",
                {{"base_url", session_->config().base_url}, {"model", session_->config().model}}},
               {"locks",
                {{"base_url", f.base_url_locked()},
                 {"model", f.model_locked()},
                 {"api_key", f.key_locked()}}},
               {"key_status", f.key_status()}});
    } else if (method == "settings.provider.switch") {
        if (const auto bad = check_params(params, {{"provider", Param::Type::String, false},
                                                   {"model"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        std::optional<std::string> provider;
        if (const auto it = params->find("provider"); it != params->end()) {
            provider = it->get<std::string>();
        }
        using Status = cli::ModelSwitch::Status;
        const cli::ModelSwitch change =
            session_->switch_model(provider, params->at("model").get<std::string>());
        switch (change.status) {
        case Status::Switched:
            reply(id, has_id, {{"ready", session_->configured()}});
            changed("provider");
            break;
        case Status::Unchanged:
            reply(id, has_id, {{"ready", session_->configured()}});
            break;
        case Status::Invalid:
            fail(id, has_id, RpcError::ValidationFailed, message_data(change.message));
            break;
        case Status::Busy:
            fail(id, has_id, RpcError::Busy, message_data(change.message));
            break;
        case Status::Failed:
            fail(id, has_id, RpcError::StorageError, message_data(change.message));
            break;
        }
    } else if (method == "settings.provider.check" || method == "settings.provider.save" ||
               method == "models.list") {
        if (const auto bad = check_params(params, {{"draft", Param::Type::Object}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        const std::optional<cli::ProviderSettings> form = provider_draft(*params, id, has_id);
        if (!form.has_value()) {
            return;
        }
        if (method == "settings.provider.check") {
            const std::optional<cli::ProviderProblem> problem = form->problem();
            reply(id, has_id,
                  {{"error", problem ? Json(problem->message) : Json(nullptr)},
                   {"error_field", problem && !problem->field.empty()
                                       ? Json(std::string{problem->field})
                                       : Json(nullptr)},
                   {"hint", optional_string(form->base_url_hint())},
                   {"can_request_models", form->can_request_models()},
                   {"dirty", form->dirty()}});
        } else if (method == "models.list") {
            models_list(*form, id, has_id);
        } else if (!busy()) {
            const std::string provider = form->provider_id(); // El id generado, si es nuevo.
            if (const std::optional<std::string> error = form->validate()) {
                fail(id, has_id, RpcError::ValidationFailed, message_data(*error));
            } else if (const std::optional<std::string> failed = session_->save_provider(*form)) {
                fail(id, has_id, RpcError::StorageError, message_data(*failed));
            } else {
                reply(id, has_id, {{"ready", session_->configured()}, {"provider", provider}});
                changed("provider");
            }
        }
    } else if (method == "settings.endpoint.delete") {
        if (const auto bad = check_params(params, {{"id"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        using Status = cli::EndpointDeletion::Status;
        const cli::EndpointDeletion deletion =
            session_->delete_endpoint(params->at("id").get<std::string>());
        switch (deletion.status) {
        case Status::Deleted:
            reply(id, has_id, Json::object());
            changed("provider");
            break;
        case Status::Invalid:
            fail(id, has_id, RpcError::ValidationFailed, message_data(deletion.message));
            break;
        case Status::Busy:
            fail(id, has_id, RpcError::Busy, message_data(deletion.message));
            break;
        case Status::Failed:
            fail(id, has_id, RpcError::StorageError, message_data(deletion.message));
            break;
        }
    } else if (method == "settings.system_prompt.get") {
        if (const auto bad = check_params(params, {})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        const std::string& text = session_->system_prompt();
        reply(id, has_id,
              {{"mode", std::string{prompt_mode(*session_)}},
               {"text", text},
               {"default_text", std::string{kDefaultSystemPrompt}},
               {"max_bytes", kMaxSystemPromptBytes},
               {"warning", optional_string(system_prompt_limit_warning(
                               text, session_->config().history_limit_bytes))}});
    } else if (method == "settings.system_prompt.check" ||
               method == "settings.system_prompt.save") {
        if (const auto bad = check_params(params, {{"text"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        const std::string text = params->at("text").get<std::string>();
        const std::optional<std::string> error = validate_system_prompt(text);
        if (method == "settings.system_prompt.check") {
            reply(id, has_id,
                  {{"error", optional_string(error)},
                   {"warning", optional_string(system_prompt_limit_warning(
                                   text, session_->config().history_limit_bytes))},
                   {"bytes", text.size()}});
        } else if (!busy()) {
            if (error.has_value()) {
                fail(id, has_id, RpcError::ValidationFailed, message_data(*error));
            } else if (const std::optional<std::string> failed =
                           session_->save_system_prompt_text(text)) {
                fail(id, has_id, RpcError::StorageError, message_data(*failed));
            } else {
                reply(id, has_id, {{"mode", std::string{prompt_mode(*session_)}}});
                changed("system_prompt");
            }
        }
    } else if (method == "settings.model_params.get") {
        if (const auto bad = check_params(params, {})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (const std::optional<std::string> problem = session_->model_params_problem()) {
            fail(id, has_id, RpcError::NotConfigured, message_data(*problem));
            return;
        }
        const Config& config = session_->config();
        const ModelParams& saved = session_->model_params();
        Json limits = Json::object();
        for (const ParamLimit& limit : model_param_limits(config.provider)) {
            if (limit.field == kContextWindow) {
                continue;
            }
            const auto number = [&limit](double value) {
                return limit.integer ? Json(static_cast<std::int64_t>(value)) : Json(value);
            };
            limits[std::string{limit.field}] = {{"min", number(limit.min)},
                                                {"max", number(limit.max)},
                                                {"min_exclusive", limit.min_exclusive},
                                                {"integer", limit.integer}};
        }
        reply(id, has_id,
              {{"provider", config.provider},
               {"model", config.model},
               {"params", model_params_json(saved)},
               {"extra", format_extra(saved.extra)},
               {"reasoning_style",
                std::string{reasoning_style_name(reasoning_style(config.provider))}},
               {"limits", std::move(limits)},
               {"help",
                {{"reasoning", cli::reasoning_help(config.provider)},
                 {"top_k", std::string{cli::kTopKNote}},
                 {"extra", std::string{cli::kExtraNote}}}},
               {"preview", optional_string(session_->check_model_params(saved).preview)}});
    } else if (method == "settings.model_params.check" ||
               method == "settings.model_params.save") {
        if (const auto bad = check_params(params, {{"params", Param::Type::Object},
                                                   {"extra", Param::Type::String, false}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        ModelParams draft;
        std::vector<FieldProblem> text_problems;
        if (const auto bad = read_model_params(*params, draft, text_problems)) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (const std::optional<std::string> problem = session_->model_params_problem()) {
            fail(id, has_id, RpcError::NotConfigured, message_data(*problem));
            return;
        }
        draft.context_window = session_->model_params().context_window;
        cli::ModelParamsCheck check = session_->check_model_params(draft);
        if (!text_problems.empty()) {
            // Como F2: lo que no es número va primero; Session no lo vio (quedó
            // en Predeterminado).
            check.problems.insert(check.problems.begin(), text_problems.begin(),
                                  text_problems.end());
            check.preview.reset();
        }
        Json field_errors = Json::object();
        Json extra_error = nullptr;
        for (const FieldProblem& problem : check.problems) {
            if (problem.field == "extra") {
                extra_error = problem.message;
            } else {
                field_errors[problem.field] = problem.message;
            }
        }
        if (method == "settings.model_params.check") {
            ModelParams saved = session_->model_params();
            saved.extra = format_extra(saved.extra); // El JSON como lo da get.
            reply(id, has_id,
                  {{"field_errors", std::move(field_errors)},
                   {"extra_error", std::move(extra_error)},
                   {"preview", optional_string(check.preview)},
                   {"dirty", !text_problems.empty() || draft != saved}});
        } else if (!busy()) {
            if (!check.problems.empty()) {
                fail(id, has_id, RpcError::ValidationFailed,
                     {{"message", check.problems.front().message},
                      {"field_errors", std::move(field_errors)}});
            } else if (const std::optional<std::string> failed =
                           session_->save_model_params(draft)) {
                fail(id, has_id, RpcError::StorageError, message_data(*failed));
            } else {
                reply(id, has_id, Json::object());
                changed("model_params");
            }
        }
    } else if (method == "settings.search.get" || method == "settings.search.check" ||
               method == "settings.search.save") {
        const bool get = method == "settings.search.get";
        const bool save = method == "settings.search.save";
        if (const auto bad = get ? check_params(params, {}) : check_params(params, {{"api_key"}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        if (save && busy()) {
            return;
        }
        const Result<cli::SearchSettings> form = session_->search_form();
        if (form.is_error()) {
            fail(id, has_id, RpcError::StorageError, message_data(form.error().message));
            return;
        }
        cli::SearchSettings f = form.value();
        if (get) {
            reply(id, has_id,
                  {{"configured", session_->has_search_key()},
                   {"locked", f.key_locked()},
                   {"key_status", f.key_status()}});
            return;
        }
        std::optional<std::string> error;
        if (f.key_locked()) {
            error = std::string{kSearchKeyLocked};
        } else {
            (void)f.set_key(params->at("api_key").get<std::string>());
            error = f.validate();
        }
        const auto update = f.credential_update();
        if (!error.has_value() && !update.has_value()) { // Vacía: en F2 no se guarda nada.
            error = std::string{kSearchKeyEmpty};
        }
        if (!save) {
            reply(id, has_id, {{"error", optional_string(error)}});
            return;
        }
        if (error.has_value()) {
            fail(id, has_id, RpcError::ValidationFailed, message_data(*error));
            return;
        }
        if (const std::optional<std::string> failed = session_->save_search_key(update->second)) {
            fail(id, has_id, RpcError::StorageError, message_data(*failed));
            return;
        }
        reply(id, has_id, {{"saved", true}});
        changed("search");
    } else if (method == "settings.gui.get") {
        if (const auto bad = check_params(params, {})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        const Result<std::optional<std::string>> value = session_->gui_settings();
        if (value.is_error()) {
            fail(id, has_id, RpcError::StorageError, message_data(value.error().message));
            return;
        }
        reply(id, has_id,
              {{"value", value.value().has_value() ? Json::parse(*value.value()) : Json(nullptr)}});
    } else if (method == "settings.gui.set") {
        if (const auto bad = check_params(params, {{"value", Param::Type::Any}})) {
            fail(id, has_id, RpcError::InvalidParams, *bad);
            return;
        }
        const Json& value = params->at("value");
        std::optional<std::string> json;
        if (!value.is_null()) {
            json = value.dump();
            if (const std::optional<std::string> problem = cli::gui_settings_problem(*json)) {
                fail(id, has_id, RpcError::ValidationFailed, message_data(*problem));
                return;
            }
        }
        if (const std::optional<std::string> failed = session_->save_gui_settings(json)) {
            fail(id, has_id, RpcError::StorageError, message_data(*failed));
            return;
        }
        reply(id, has_id, Json::object());
        changed("gui");
    } else {
        fail(id, has_id, RpcError::MethodNotFound);
    }
}

std::optional<cli::ProviderSettings> Dispatcher::provider_draft(const Json& params, const Json& id,
                                                                bool has_id) {
    const Json& draft = params.at("draft");
    std::optional<Json> bad = check_params(&draft, {{"provider"},
                                                    {"name", Param::Type::String, false},
                                                    {"base_url"},
                                                    {"model"},
                                                    {"api_key", Param::Type::String, false}});
    const Result<cli::ProviderSettings> loaded = session_->provider_form();
    if (loaded.is_error()) {
        fail(id, has_id, RpcError::StorageError, message_data(loaded.error().message));
        return std::nullopt;
    }
    std::optional<std::size_t> index;
    if (!bad.has_value()) {
        // Un id de la tabla, "custom:<id>" (o el id solo) o "custom:" (uno nuevo).
        index = loaded.value().find_provider(draft.at("provider").get<std::string>());
        if (!index.has_value()) {
            bad = Json{{"fields", Json::array({"provider"})}};
        }
    }
    if (bad.has_value()) {
        Json fields = Json::array();
        for (const Json& field : bad->at("fields")) {
            fields.push_back("draft." + field.get<std::string>());
        }
        fail(id, has_id, RpcError::InvalidParams, {{"fields", std::move(fields)}});
        return std::nullopt;
    }
    // Como F2: un campo fijado por CHAT_* (o la URL de un proveedor conocido)
    // no se edita, y sus setters no cambian nada.
    cli::ProviderSettings form = loaded.value();
    form.select_provider(*index);
    if (const auto name = draft.find("name"); name != draft.end()) {
        (void)form.set_name(name->get<std::string>()); // Solo cambia algo en un endpoint.
    }
    (void)form.set_base_url(draft.at("base_url").get<std::string>());
    if (const auto key = draft.find("api_key"); key != draft.end()) {
        (void)form.set_key(key->get<std::string>());
    }
    (void)form.set_model(draft.at("model").get<std::string>());
    return form;
}

void Dispatcher::models_list(const cli::ProviderSettings& form, const Json& id, bool has_id) {
    if (!form.can_request_models()) {
        fail(id, has_id, RpcError::ValidationFailed, message_data(cli::kModelsNeedUrlAndKey));
        return;
    }
    cancel_models(); // start descarta la anterior sin llamar a su on_done.
    if (has_id) {
        models_id_ = id;
    }
    models_->start(form.request_config(session_->config()),
                   [this](const Result<std::vector<std::string>>& result) {
                       sync(true); // El delta pendiente sale antes que la respuesta.
                       const std::optional<Json> request =
                           std::exchange(models_id_, std::nullopt);
                       if (!request.has_value()) {
                           return;
                       }
                       if (result.is_ok()) {
                           reply(*request, true, {{"models", result.value()}});
                       } else {
                           fail(*request, true, RpcError::ValidationFailed,
                                message_data(cli::models_error_text(result.error())));
                       }
                   });
}

void Dispatcher::cancel_models() {
    if (const std::optional<Json> request = std::exchange(models_id_, std::nullopt)) {
        fail(*request, true, RpcError::RequestCancelled);
    }
}

void Dispatcher::fail_send(cli::SendResult result, const Json& id, bool has_id,
                           std::string_view empty) {
    switch (result) {
    case cli::SendResult::Sent:
        break;
    case cli::SendResult::NotConfigured:
        fail(id, has_id, RpcError::NotConfigured, message_data(session_->setup_problem()));
        break;
    case cli::SendResult::Busy:
        fail(id, has_id, RpcError::Busy, message_data(cli::kWaitOrCancel));
        break;
    case cli::SendResult::Empty:
        fail(id, has_id, RpcError::ValidationFailed, message_data(empty));
        break;
    case cli::SendResult::MissingSearchKey:
        fail(id, has_id, RpcError::ValidationFailed, message_data(session_->search_problem()));
        break;
    }
}

void Dispatcher::reply_file(const cli::FileOutcome& file, const Json& id, bool has_id) {
    if (file.status == cli::FileOutcome::Status::Invalid) {
        fail(id, has_id, RpcError::ValidationFailed, message_data(file.result.message));
    } else if (file.result.error) { // Sin carpeta, falló la escritura o no se pudo cargar.
        fail(id, has_id, RpcError::StorageError, message_data(file.result.message));
    } else {
        reply(id, has_id, {{"path", optional_string(file.result.path)},
                           {"message", file.result.message}});
    }
}

Json Dispatcher::conversation_list() const {
    const cli::CalendarDay today =
        cli::local_day(session_->now()).value_or(cli::CalendarDay{});
    const std::string& open_id = session_->conversation().id();
    Json items = Json::array();
    for (const cli::ConversationSummary& summary : session_->store().list()) {
        items.push_back(
            {{"id", summary.id},
             {"title", summary.title},
             {"updated_at", summary.updated_at},
             {"message_count", summary.message_count},
             {"last_model", summary.last_model},
             {"readable", summary.readable},
             {"error", summary.error},
             {"group", cli::group_for(summary, today)},
             {"used_search", summary.used_search},
             {"open_as", !open_id.empty() && summary.id == open_id ? Json(handle_) : Json(nullptr)}});
    }
    return items;
}

Json Dispatcher::command_list() const {
    const std::vector<cli::CommandAvailability> availability =
        cli::command_availability(session_->command_context());
    Json commands = Json::array();
    for (std::size_t i = 0; i < cli::kCommands.size(); ++i) {
        const cli::CommandInfo& command = cli::kCommands[i];
        if (!cli::command_in_mode(command.mode, cli::CommandMode::Chat)) {
            continue; // El RPC es el chat: /clear y /ayuda son del modo código.
        }
        commands.push_back({{"name", std::string{command.name}},
                            {"arguments", std::string{command.arguments}},
                            {"description", std::string{command.description}},
                            {"needs_argument", command.needs_argument},
                            {"available", availability[i].available},
                            {"note", std::string{availability[i].note}}});
    }
    return commands;
}

void Dispatcher::run_command(const std::string& text, const Json& id, bool has_id) {
    using Type = cli::SubmitOutcome::Type;
    const cli::SubmitOutcome outcome = session_->submit(text);
    if (outcome.sent.has_value()) { // Texto para el modelo: como chat.send.
        const bool search = outcome.command != cli::ParsedCommand::Type::Normal;
        if (*outcome.sent == cli::SendResult::Sent) {
            reply(id, has_id, {{"kind", search ? "search" : "message"}, {"clear", true}});
        } else {
            // /buscar sin consulta: el uso de la TUI.
            fail_send(*outcome.sent, id, has_id, search ? cli::kSearchUsage : kEmptyMessage);
        }
        return;
    }
    switch (outcome.type) {
    case Type::Copy: {
        // La GUI siempre puede copiar: el aviso va al historial, como en la TUI.
        const std::string message = cli::copied_message(outcome.block);
        session_->report({message, false});
        reply(id, has_id,
              {{"kind", "copy"},
               {"number", outcome.block.number},
               {"language", outcome.block.info},
               {"text", outcome.block.code},
               {"message", message},
               {"clear", outcome.clear}});
        break;
    }
    case Type::Done:
        if (outcome.command == cli::ParsedCommand::Type::Model) {
            reply(id, has_id,
                  {{"kind", "model"}, {"message", outcome.action.message}, {"clear", true}});
            write_(notification("settings.changed", {{"section", "provider"}}));
            break;
        }
        reply(id, has_id,
              {{"kind", outcome.command == cli::ParsedCommand::Type::Save ? "save" : "export"},
               {"path", optional_string(outcome.action.path)},
               {"message", outcome.action.message},
               {"error", outcome.action.error},
               {"clear", outcome.clear}});
        break;
    case Type::OpenModelPicker:
        reply(id, has_id,
              {{"kind", "model_picker"},
               {"provider", optional_string(outcome.picker_provider)},
               {"clear", true}});
        break;
    case Type::Status:
    case Type::Started: // Sin sent no pasan.
    case Type::Ignored:
        reply(id, has_id, {{"kind", "status"}, {"message", outcome.status}, {"clear", false}});
        break;
    }
}

void Dispatcher::reply(const Json& id, bool has_id, const Json& result) {
    if (has_id) {
        write_(response(id, result));
    }
}

void Dispatcher::fail(const Json& id, bool has_id, RpcError code, const Json& data) {
    if (has_id) {
        write_(error_response(id, code, data));
    }
}

void Dispatcher::initialize(const Json* params, const Json& id, bool has_id) {
    if (state_ == State::Running) {
        fail(id, has_id, RpcError::InvalidRequest, message_data(kAlreadyInitialized));
        return;
    }
    if (const auto bad = check_params(params, {{"protocol_version", Param::Type::Integer},
                                               {"client", Param::Type::Object, false}})) {
        fail(id, has_id, RpcError::InvalidParams, *bad);
        return;
    }
    if (params->at("protocol_version") != kProtocolVersion) {
        fail(id, has_id, RpcError::ProtocolMismatch, {{"server", kProtocolVersion}});
        return;
    }
    if (info_.startup_error.has_value()) {
        fail(id, has_id, RpcError::StartupFailed, message_data(*info_.startup_error));
        return;
    }
    alive_ = std::make_shared<int>(0);
    // Lo que el runner encole mientras se destruye la sesión (join) se queda
    // en la cola de main: al sacarlo, la sesión ya no existe y no corre.
    cli::Session::Post guarded = [post = post_, alive = std::weak_ptr<int>{alive_}](
                                     cli::RequestRunner::Task task) {
        post([alive, task = std::move(task)] {
            if (!alive.expired()) {
                task();
            }
        });
    };
    models_ = std::make_unique<cli::ModelsLoader>(models_transport_, guarded);
    session_ = make_session_(std::move(guarded), [this](cli::Session::Finished finished) {
        finished_ = std::move(finished);
    });
    state_ = State::Running;
    start_conversation();
    const bool ready = session_->configured();
    reply(id, has_id,
          {{"protocol_version", kProtocolVersion},
           {"server", {{"name", std::string{kServerName}}, {"version", info_.version}}},
           {"platform", info_.platform},
           {"portable", info_.portable},
           {"conversation", handle_},
           {"paths",
            {{"config", optional_string(info_.config_path)},
             {"conversations", optional_string(info_.conversations_path)},
             {"downloads", optional_string(info_.downloads_path)}}},
           {"ready", ready},
           {"problem", ready ? Json(nullptr) : Json(session_->setup_problem())},
           {"warnings", session_->startup_warnings()},
           // Lo que soporta este servidor; no cambia durante la sesión.
           {"capabilities", {{"search", true}}}});
}

void Dispatcher::shutdown(const Json& id, bool has_id) {
    if (session_ != nullptr) {
        // Una respuesta en curso se cancela sin chat.finished: el cliente se va.
        write_(notification("conversation.closed",
                            {{"conversation", handle_}, {"reason", "shutdown"}}));
    }
    close_session();
    state_ = State::ShutDown;
    reply(id, has_id, Json::object());
}

void Dispatcher::close_session() {
    alive_.reset();
    models_id_.reset(); // Pendiente al apagar o en EOF: sin respuesta, como chat.send.
    models_.reset();    // Cancela y hace join, antes que la sesión.
    session_.reset();   // Cancela y hace join.
    finished_.reset();
    pending_since_.reset();
}

bool Dispatcher::check_handle(const Json& params, const Json& id, bool has_id) {
    if (params.at("conversation") != handle_) {
        fail(id, has_id, RpcError::UnknownConversation);
        return false;
    }
    return true;
}

void Dispatcher::start_conversation() {
    handle_ = "c" + std::to_string(++handle_number_);
    rev_ = 0;
    seen_ = remember(session_->conversation().entries());
    phase_ = current_phase();
    pending_since_.reset();
}

Phase Dispatcher::current_phase() const {
    if (!session_->busy()) {
        return Phase::Idle;
    }
    if (session_->searching()) {
        return Phase::Searching;
    }
    const std::vector<cli::Entry>& entries = session_->conversation().entries();
    // Mientras solo llega pensamiento sigue en thinking.
    if (!entries.empty() && entries.back().kind == cli::EntryKind::Assistant &&
        entries.back().in_progress && !entries.back().text.empty()) {
        return Phase::Streaming;
    }
    return Phase::Thinking;
}

Json Dispatcher::snapshot() const {
    const cli::Conversation& conversation = session_->conversation();
    Json entries = Json::array();
    for (const cli::Entry& entry : conversation.entries()) {
        entries.push_back(encode_entry(entry));
    }
    return {{"conversation", handle_},
            {"rev", rev_},
            {"id", non_empty_or_null(conversation.id())},
            {"title", conversation.title()},
            {"created_at", non_empty_or_null(conversation.created_at())},
            {"last_model", conversation.last_model()},
            {"phase", std::string{phase_name(phase_)}},
            {"entries", std::move(entries)}};
}

Json Dispatcher::status() const {
    const bool ready = session_->configured();
    return {{"ready", ready},
            {"problem", ready ? Json(nullptr) : Json(session_->setup_problem())},
            {"busy", session_->busy()},
            {"conversation", handle_},
            {"env_locks", info_.env_locks},
            {"has_search_key", session_->has_search_key()}};
}

void Dispatcher::sync(bool flush) {
    if (session_ == nullptr) {
        return;
    }
    const cli::Conversation& conversation = session_->conversation();
    const std::vector<cli::Entry>& entries = conversation.entries();
    const EntriesDiff diff = diff_entries(seen_, entries);
    const Phase phase = current_phase();
    const bool other =
        diff.updated || diff.added(seen_) || phase != phase_ || finished_.has_value();
    const bool grown = diff.grown || diff.reasoning_grown;
    if (!grown && !other) {
        return;
    }
    if (!grown) {
        text_first_ = false;
    } else if (!pending_since_.has_value()) {
        // Lo que empezó a llegar primero en la ventana sale primero (cada
        // delta es una tarea aparte; con los dos a la vez, el pensamiento).
        text_first_ = !diff.reasoning_grown;
    }
    if (!other && !flush) {
        // Solo texto o pensamiento agregado a la respuesta en curso: espera
        // a juntarse.
        if (!pending_since_.has_value()) {
            pending_since_ = now_();
        }
        return;
    }
    // Lo pendiente sale antes que cualquier otro evento, también antes de
    // entry_updated (que de todos modos trae la entrada completa).
    const std::size_t last = seen_.count - 1;
    const auto emit_text = [&] {
        if (diff.grown) {
            emit_conversation(
                "conversation.entry_delta",
                {{"index", last}, {"text", entries[last].text.substr(seen_.last_text_size)}});
        }
    };
    const auto emit_reasoning = [&] {
        if (diff.reasoning_grown) {
            const std::string& reasoning = entries[last].reasoning;
            emit_conversation(
                "conversation.reasoning_delta",
                {{"index", last},
                 {"text", reasoning.substr(seen_.last_reasoning_size)},
                 {"reasoning_words", cli::reasoning_word_count(reasoning)}});
        }
    };
    if (text_first_) {
        emit_text();
        emit_reasoning();
    } else {
        emit_reasoning();
        emit_text();
    }
    if (diff.updated) {
        emit_conversation("conversation.entry_updated",
                          {{"index", last}, {"entry", encode_entry(entries[last])}});
    }
    for (std::size_t index = seen_.count; index < diff.added_end; ++index) {
        emit_conversation("conversation.entry_added",
                          {{"index", index}, {"entry", encode_entry(entries[index])}});
    }
    seen_ = remember(entries);
    pending_since_.reset();
    if (finished_.has_value() && finished_->saved) {
        emit_conversation("conversation.saved",
                          {{"id", conversation.id()}, {"title", conversation.title()}});
        write_(notification("conversations.changed", Json::object()));
    }
    if (phase != phase_) {
        phase_ = phase;
        emit_conversation("conversation.phase", {{"phase", std::string{phase_name(phase)}}});
    }
    if (finished_.has_value()) {
        const cli::Session::Finished finished = std::move(*finished_);
        finished_.reset();
        const std::string_view outcome = outcome_name(finished);
        emit_conversation(
            "chat.finished",
            {{"outcome", std::string{outcome}},
             {"finish_reason", finished.finish_reason},
             {"dropped_messages", finished.dropped},
             {"error", outcome == "error" ? encode_error(*finished.error) : Json(nullptr)},
             {"restore_text", optional_string(finished.restored)}});
    }
}

void Dispatcher::emit_conversation(std::string_view method, Json params) {
    Json full{{"conversation", handle_}, {"rev", ++rev_}};
    full.update(params);
    write_(notification(method, full));
}

} // namespace chatbot::rpc
