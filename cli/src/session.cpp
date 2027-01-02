#include "session.h"

#include "command_parser.h"
#include "downloads.h"

#include "chatbot/credentials.h"
#include "chatbot/error.h"
#include "chatbot/markdown/markdown.h"
#include "chatbot/platform.h"
#include "chatbot/search_context.h"
#include "chatbot/system_prompt.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <set>
#include <utility>
#include <vector>

namespace chatbot::cli {

namespace {

/// Una variable vacía cuenta como no definida (igual que en load_config).
std::optional<std::string> non_empty(const chatbot::EnvLookup& env, std::string_view name) {
    const std::string_view value = env(name);
    return value.empty() ? std::nullopt : std::optional<std::string>{value};
}

void append_warning(std::vector<std::string>& warnings, std::string warning) {
    if (!warning.empty()) {
        warnings.push_back(std::move(warning));
    }
}

SubmitOutcome outcome(SubmitOutcome::Type type, std::string status = {}, bool clear = false) {
    SubmitOutcome result;
    result.type = type;
    result.status = std::move(status);
    result.clear = clear;
    return result;
}

ChatError config_error(std::string message) {
    return ChatError{ErrorKind::Config, 0, std::move(message), std::nullopt};
}

constexpr std::string_view kModelLockedMessage = "El modelo está fijado por CHAT_MODEL.";

/// kNoKeyNote, kKeyClosedNote o "" para el proveedor elegido en form.
std::string_view provider_note(const ProviderSettings& form) {
    const std::string& url = form.effective_base_url();
    if (!form.key_locked() && !form.has_saved_key() && !is_local_base_url(url)) {
        return form.key_problem().empty() ? kNoKeyNote : kKeyClosedNote;
    }
    return {};
}

} // namespace

std::string provider_switched_notice(std::string_view model, std::string_view label) {
    return "Ahora se usa " + std::string{model} + " de " + std::string{label} + ".";
}

std::string model_params_hint(std::string_view model) {
    return "Puede ser un ajuste de " + std::string{model} +
           ": revísalo en Configuración del modelo.";
}

std::optional<std::string> gui_settings_problem(std::string_view json) {
    // ordered_json: se guarda con las llaves en el orden en que llegaron.
    const nlohmann::ordered_json value = nlohmann::ordered_json::parse(json, nullptr, false);
    if (value.is_discarded() || !value.is_object()) {
        return "Las preferencias de la GUI tienen que ser un objeto JSON.";
    }
    if (value.dump().size() > kMaxGuiSettingsBytes) {
        return "Las preferencias de la GUI pasan de 64 KiB.";
    }
    return std::nullopt;
}

Session::Session(SessionEnvironment environment, Config initial, Post post,
                 OnFinished on_finished)
    : env_(std::move(environment)), config_(std::move(initial)), post_(std::move(post)),
      on_finished_(std::move(on_finished)), system_prompt_(kDefaultSystemPrompt),
      store_(env_.data_dir), conversation_(system_prompt_) {
    if (env_.keys == nullptr && env_.credentials_path.has_value()) {
        env_.keys = std::make_shared<KeyStore>(*env_.credentials_path, KeyVault{}, true);
    }
    // Instrucciones de config.json ("system_prompt"). Una llave que no es
    // cadena usa las predeterminadas y deja un aviso.
    if (env_.config_path.has_value()) {
        const Result<std::optional<std::string>> loaded =
            load_system_prompt_value(*env_.config_path);
        system_prompt_stored_ = loaded.is_ok() && loaded.value().has_value();
        ResolvedSystemPrompt resolved = resolve_system_prompt(loaded);
        system_prompt_ = std::move(resolved.text);
        append_warning(startup_warnings_, std::move(resolved.warning));
        conversation_ = Conversation{system_prompt_};
    }
    for (const std::string& warning : config_.warnings) {
        // Endpoints y ajustes ignorados de config.json: traen texto del archivo.
        append_warning(startup_warnings_, md::sanitize(warning));
    }
    // Con CHAT_API_KEY puede que nadie haya abierto el llavero: no se abre hasta buscar, y si ahí
    // no hay key de búsqueda, tampoco entonces.
    const std::set<std::string> closed =
        env_.keys != nullptr && !non_empty(env_.env, "CHAT_SEARCH_API_KEY").has_value()
            ? env_.keys->closed_names()
            : std::set<std::string>{};
    search_closed_ = closed.contains(std::string{kSearchCredentialsKey});
    if (closed.empty()) {
        search_provider_ = load_search(search_problem_);
        if (search_problem_ != config_.key_problem) { // setup_problem() ya lo dice.
            append_warning(startup_warnings_, search_problem_);
        }
    }
    for (const std::string& warning : startup_warnings_) {
        startup_warning_ += (startup_warning_.empty() ? "" : " ") + warning;
    }
    if (!validate_config(config_).has_value()) {
        connect();
    }
}

void Session::connect() {
    runner_.reset();
    client_ = env_.make_client(config_);
    runner_ = std::make_unique<RequestRunner>(*client_, config_.history_limit_bytes, post_);
    model_ = config_.model;
}

std::string Session::setup_problem() const {
    if (!config_.provider_error.empty()) {
        return config_.provider_error;
    }
    return config_.key_problem.empty() ? std::string{kSetupNotice} : config_.key_problem;
}

std::string Session::search_problem() const {
    return search_problem_.empty() ? std::string{kMissingSearchKey} : search_problem_;
}

std::string Session::take_key_notice() { return std::exchange(key_notice_, {}); }

std::string Session::key_problem() const {
    if (env_.keys == nullptr || !env_.keys->closed_names().empty()) {
        return {};
    }
    const Result<StoredKeys> stored = env_.keys->load();
    return stored.is_ok() ? stored.value().message : std::string{};
}

bool Session::retry_keys() {
    if (env_.keys == nullptr || busy()) {
        return false;
    }
    env_.keys->forget_problem();
    bool changed = false;
    if (!configured() && !config_.key_problem.empty()) {
        ConfigOptions options = config_options();
        options.allow_missing_key_and_model = true;
        if (const Result<Config> fresh = load_config(options); fresh.is_ok()) {
            config_ = fresh.value();
            if (!validate_config(config_).has_value()) {
                connect();
                changed = true;
            }
        }
    }
    if (search_provider_ == nullptr && !search_problem_.empty()) {
        search_provider_ = load_search(search_problem_);
        changed = changed || search_provider_ != nullptr;
    }
    return changed;
}

ConfigOptions Session::config_options() const {
    ConfigOptions options;
    options.env = env_.env;
    options.path = [path = env_.config_path] { return path; };
    options.credentials_path = [path = env_.credentials_path] { return path; };
    options.keys = env_.keys.get();
    return options;
}

std::shared_ptr<SearchProvider> Session::load_search(std::string& warning) const {
    warning.clear();
    if (const auto key = non_empty(env_.env, "CHAT_SEARCH_API_KEY")) {
        return env_.make_search(*key);
    }
    if (env_.keys == nullptr) {
        return nullptr;
    }
    const Result<std::string> key = load_search_api_key(env_.env, *env_.keys);
    if (key.is_error()) {
        warning = key.error().message;
        return nullptr;
    }
    if (key.value().empty()) {
        return nullptr;
    }
    return env_.make_search(key.value());
}

CommandContext Session::command_context() {
    CommandContext context;
    context.configured = configured();
    context.has_search_key = has_search_key();
    context.has_code_blocks = !code_blocks().blocks().empty();
    context.has_turns = conversation_.has_turns();
    context.busy = busy();
    context.model_locked = model_locked();
    return context;
}

const CodeBlockIndex& Session::code_blocks() {
    code_blocks_.update(conversation_.entries());
    return code_blocks_;
}

SubmitOutcome Session::submit(std::string_view text) {
    using Type = ParsedCommand::Type;
    const ParsedCommand command = parse_command(
        text,
        [this](std::string_view id) {
            const Result<ProviderSettings> form = provider_form();
            return form.is_ok() && form.value().find_provider(endpoint_provider(id)).has_value();
        },
        CommandMode::Chat);
    SubmitOutcome result;
    switch (command.type) {
    case Type::Copy:
    case Type::CopyUsage:
    case Type::Save:
    case Type::SaveUsage:
    case Type::Export:
    case Type::ExportUsage:
        // No necesitan modelo: funcionan aunque falte la configuración.
        result = run_local_command(command);
        result.command = command.type;
        return result;
    case Type::Model:
    case Type::ModelUsage:
        // Sin configurar también: sirve para elegir un proveedor con key.
        result = run_model_command(command);
        result.command = command.type;
        return result;
    default:
        break;
    }
    // /buscar sin consulta es una búsqueda vacía: send da Empty en el mismo
    // orden que antes (después de la configuración y la respuesta en curso).
    const bool search = command.type == Type::Search || command.type == Type::SearchEmpty;
    const SendResult sent =
        send(text, search ? std::optional<std::string>{command.text} : std::nullopt);
    switch (sent) {
    case SendResult::Sent:
        result = outcome(SubmitOutcome::Type::Started, {}, true);
        break;
    case SendResult::NotConfigured:
        result = outcome(SubmitOutcome::Type::Status, setup_problem());
        break;
    case SendResult::Busy:
        break; // Enter no hace nada mientras hay una respuesta en curso.
    case SendResult::Empty:
        // /buscar sin consulta: el uso, y el texto se queda en la caja.
        if (search) {
            result = outcome(SubmitOutcome::Type::Status, std::string{kSearchUsage});
        }
        break; // Caja vacía: Ignored.
    case SendResult::MissingSearchKey:
        result = outcome(SubmitOutcome::Type::Status, search_problem());
        break;
    }
    result.command = command.type;
    result.sent = sent;
    return result;
}

SendResult Session::send(std::string_view text, std::optional<std::string> search) {
    if (runner_ == nullptr) {
        return SendResult::NotConfigured;
    }
    if (runner_->busy()) {
        return SendResult::Busy;
    }
    if (search.has_value() && std::all_of(search->begin(), search->end(), [](char c) {
            return std::isspace(static_cast<unsigned char>(c)) != 0;
        })) {
        return SendResult::Empty;
    }
    if (search.has_value() && search_closed_) {
        search_closed_ = false;
        search_provider_ = load_search(search_problem_);
    }
    if (search.has_value() && search_provider_ == nullptr) {
        return SendResult::MissingSearchKey;
    }
    std::optional<std::vector<Message>> messages = conversation_.submit(text);
    if (!messages.has_value()) {
        return SendResult::Empty;
    }
    const auto on_delta = [this](StreamDelta::Kind kind, std::string delta) {
        if (kind == StreamDelta::Kind::Reasoning) {
            conversation_.append_reasoning(delta);
        } else {
            conversation_.append_delta(delta);
        }
    };
    const auto on_done = [this](Result<CompletionInfo> result, std::size_t dropped) {
        searching_ = false;
        last_dropped_ = dropped;
        Finished finished;
        finished.dropped = dropped;
        if (result.is_ok()) {
            // Antes de cerrar: el mismo error que pondrá finish_success si no hubo texto.
            ChatError empty = conversation_.empty_answer_error(result.value().finish_reason);
            finished.restored = conversation_.finish_success(result.value().finish_reason, model_);
            if (finished.restored.has_value()) {
                finished.error = std::move(empty);
            } else {
                finished.finish_reason = result.value().finish_reason;
            }
        } else {
            ChatError error = result.error();
            // config_ no cambia con una respuesta en curso: es lo que llevó la petición, menos
            // la ventana, que nunca se manda.
            ModelParams sent = config_.model_params;
            sent.context_window.reset();
            if (error.kind == ErrorKind::InvalidRequest &&
                (error.http_status == 400 || error.http_status == 422) &&
                !sent.empty()) {
                error.message += " " + model_params_hint(model_);
            }
            finished.error = error;
            finished.restored = conversation_.finish_error(error);
        }
        if (!finished.restored.has_value()) {
            // Par usuario/asistente completo: es lo único que se guarda.
            finished.saved = save_conversation(conversation_, store_);
        }
        on_finished_(std::move(finished));
    };
    if (!search.has_value()) {
        runner_->start(std::move(*messages), on_delta, on_done);
    } else {
        // La fecha se guarda con la búsqueda (AAAA-MM-DD) y el bloque la
        // lleva en español.
        const std::string date = local_iso_date(env_.now());
        searching_ = true;
        runner_->start_with_search(
            std::move(*messages), *search, search_provider_, spanish_date(date),
            [this, date](RequestRunner::SearchContext found) {
                searching_ = false;
                (void)conversation_.attach_search(std::move(found.response), date,
                                                  std::move(found.block));
            },
            on_delta, on_done);
    }
    return SendResult::Sent;
}

SubmitOutcome Session::run_local_command(const ParsedCommand& command) {
    using Type = ParsedCommand::Type;
    const auto status = [](std::string text) {
        return outcome(SubmitOutcome::Type::Status, std::move(text));
    };
    // Lo que no se pudo ni intentar va a la línea de estado; el resultado,
    // al historial, y la caja se vacía si salió bien.
    const auto done = [this, &status](FileOutcome file) {
        if (file.status != FileOutcome::Status::Attempted) {
            return status(std::move(file.result.message));
        }
        report(file.result);
        SubmitOutcome result = outcome(SubmitOutcome::Type::Done, {}, !file.result.error);
        result.action = std::move(file.result);
        return result;
    };
    if (busy()) {
        return status("Espera a que termine la respuesta");
    }
    switch (command.type) {
    case Type::CopyUsage:
        return status(std::string{kCopyUsage});
    case Type::SaveUsage:
        return status(std::string{kSaveUsage});
    case Type::ExportUsage:
        return status(std::string{kExportUsage});
    case Type::Export:
        return done(export_to_downloads());
    case Type::Save:
        return done(save_code_block(command.block, command.file_name));
    default:
        break;
    }
    const CodeBlockChoice choice = choose_code_block(code_blocks().blocks(), command.block);
    if (choice.block == nullptr) {
        return status(choice.problem);
    }
    // Copy: la caja se vacía aunque no se haya podido copiar.
    SubmitOutcome copy = outcome(SubmitOutcome::Type::Copy, {}, true);
    copy.block = *choice.block;
    return copy;
}

SubmitOutcome Session::run_model_command(const ParsedCommand& command) {
    const auto status = [](std::string text) {
        return outcome(SubmitOutcome::Type::Status, std::move(text));
    };
    if (command.type == ParsedCommand::Type::ModelUsage) {
        return status(command.text);
    }
    if (model_locked()) {
        return status(std::string{kModelLockedMessage});
    }
    if (busy()) {
        return status(std::string{kWaitOrCancel});
    }
    if (command.model.has_value()) {
        ModelSwitch change = switch_model(command.provider, *command.model);
        if (change.status != ModelSwitch::Status::Switched) {
            return status(std::move(change.message));
        }
        SubmitOutcome result = outcome(SubmitOutcome::Type::Done, {}, true);
        result.action = {std::move(change.message), false};
        return result;
    }
    if (command.provider.has_value()) {
        if (std::optional<std::string> problem = provider_problem(*command.provider)) {
            return status(std::move(*problem));
        }
    }
    SubmitOutcome result = outcome(SubmitOutcome::Type::OpenModelPicker, {}, true);
    result.picker_provider = command.provider;
    return result;
}

FileOutcome Session::save_code_block(std::optional<int> number, std::string_view file_name) {
    const CodeBlockChoice choice = choose_code_block(code_blocks().blocks(), number);
    if (choice.block == nullptr) {
        return {FileOutcome::Status::Invalid, {choice.problem, true}};
    }
    if (!file_name.empty()) {
        if (std::optional<std::string> reason = validate_file_name(file_name)) {
            return {FileOutcome::Status::Invalid, {std::move(*reason), true}};
        }
    }
    const std::optional<std::string> base = env_.download_base();
    if (!base.has_value()) {
        return {FileOutcome::Status::NoFolder,
                {std::string{no_download_dir_message(current_os())}, true}};
    }
    return {FileOutcome::Status::Attempted,
            save_block(*choice.block, file_name, *base, env_.home)};
}

FileOutcome Session::export_to_downloads() {
    if (!conversation_.has_turns()) {
        return {FileOutcome::Status::Invalid, {"Todavía no hay respuestas que exportar.", true}};
    }
    const std::optional<std::string> base = env_.download_base();
    if (!base.has_value()) {
        return {FileOutcome::Status::NoFolder,
                {std::string{no_download_dir_message(current_os())}, true}};
    }
    return {FileOutcome::Status::Attempted,
            export_conversation(conversation_, env_.now(), *base, env_.home)};
}

FileOutcome Session::export_stored(const std::string& id) {
    const LoadResult loaded = store_.load(id);
    if (!loaded.conversation.has_value()) {
        return {FileOutcome::Status::Unreadable, {loaded.error, true}};
    }
    const std::optional<std::string> base = env_.download_base();
    if (!base.has_value()) {
        return {FileOutcome::Status::NoFolder,
                {std::string{no_download_dir_message(current_os())}, true}};
    }
    return {FileOutcome::Status::Attempted,
            export_conversation(*loaded.conversation, env_.now(), *base, env_.home)};
}

void Session::cancel() {
    if (runner_ != nullptr) {
        runner_->cancel(); // Sin petición en curso no hace nada.
    }
}

void Session::report(const ActionResult& result) {
    if (result.error) {
        conversation_.add_error(result.message);
    } else {
        conversation_.add_notice(result.message);
    }
}

std::optional<std::string> Session::new_conversation() {
    if (busy()) {
        return std::string{kWaitOrCancel};
    }
    // La actual ya quedó guardada si tenía pares.
    conversation_ = Conversation{system_prompt_};
    last_dropped_ = 0;
    return std::nullopt;
}

std::optional<std::string> Session::open(const std::string& id) {
    if (busy()) {
        return std::string{kWaitOrCancel};
    }
    const LoadResult loaded = store_.load(id);
    if (!loaded.conversation.has_value()) {
        return loaded.error;
    }
    conversation_ = Conversation::from_stored(*loaded.conversation, system_prompt_);
    const std::string used = conversation_.last_model();
    if (!used.empty() && !model_.empty() && used != model_) {
        conversation_.add_notice("Esta conversación usó " + used + "; se continúa con " + model_ +
                                 ".");
    }
    last_dropped_ = 0;
    return std::nullopt;
}

std::optional<std::string> Session::remove(const std::string& id) {
    if (busy()) {
        return std::string{kWaitOrCancel};
    }
    if (const std::optional<std::string> error = store_.remove(id)) {
        return "No se pudo borrar la conversación: " + *error;
    }
    if (id == conversation_.id()) {
        (void)new_conversation(); // Se borró la que estaba abierta.
    }
    return std::nullopt;
}

RenameOutcome Session::rename_conversation(const std::string& id, std::string_view title) {
    if (id.empty()) {
        return {RenameOutcome::Status::Invalid, std::string{kNothingToRename}};
    }
    TitleCheck checked = normalize_title(title);
    if (!checked.error.empty()) {
        return {RenameOutcome::Status::Invalid, std::move(checked.error)};
    }
    if (const std::optional<std::string> error = store_.rename(id, checked.title)) {
        return {RenameOutcome::Status::Failed, *error};
    }
    if (id == conversation_.id()) {
        conversation_.set_title(checked.title);
    }
    return {RenameOutcome::Status::Renamed, std::move(checked.title)};
}

Result<ProviderSettings> Session::provider_form() const {
    if (!env_.config_path.has_value() || !env_.credentials_path.has_value()) {
        return config_error(missing_config_dir_message(current_os()));
    }
    const Result<ConfigFileValues> values = load_config_file_values(*env_.config_path);
    if (values.is_error()) {
        return values.error();
    }
    const Result<StoredKeys> stored = env_.keys->load();
    if (stored.is_error()) {
        return stored.error();
    }
    SettingsEnv env;
    env.stored = stored.value();
    env.base_url = non_empty(env_.env, "CHAT_BASE_URL");
    env.model = non_empty(env_.env, "CHAT_MODEL");
    env.api_key = non_empty(env_.env, "CHAT_API_KEY");
    return ProviderSettings(values.value(), stored.value().credentials, std::move(env));
}

Result<SearchSettings> Session::search_form() const {
    if (!env_.credentials_path.has_value()) {
        return config_error(missing_config_dir_message(current_os()));
    }
    const Result<StoredKeys> stored = env_.keys->load();
    if (stored.is_error()) {
        return stored.error();
    }
    const std::map<std::string, std::string>& keys = stored.value().credentials.keys;
    const auto saved = keys.find(std::string{kSearchCredentialsKey});
    return SearchSettings(saved != keys.end() ? saved->second : std::string{},
                          non_empty(env_.env, "CHAT_SEARCH_API_KEY"),
                          stored.value().hides(kSearchCredentialsKey));
}

std::optional<std::string> Session::save_provider(const ProviderSettings& form) {
    if (busy()) {
        return std::string{kWaitOrCancel};
    }
    if (std::optional<std::string> error = form.validate()) {
        return error;
    }
    if (!env_.config_path.has_value() || !env_.credentials_path.has_value()) {
        return missing_config_dir_message(current_os());
    }
    // Primero la key: si falla, config.json no apunta a un proveedor sin key.
    std::string key_notice;
    if (const auto update = form.credential_update()) {
        KeyStore::Saved saved = env_.keys->update([&update](Credentials& credentials) {
            credentials.keys[update->first] = update->second;
        });
        if (saved.error.has_value()) {
            return saved.error->message;
        }
        key_notice = std::move(saved.notice);
    }
    if (const auto error = save_config_file(*env_.config_path, form.file_values())) {
        return error->message + (key_notice.empty() ? "" : " " + key_notice);
    }
    // Lo que quedó guardado más el entorno, validado como al arrancar.
    const Result<Config> fresh = load_config(config_options());
    if (fresh.is_error()) {
        return fresh.error().message;
    }
    config_ = fresh.value();
    connect();
    conversation_.add_notice(provider_switched_notice(model_, form.provider_label()) +
                             (key_notice.empty() ? "" : " " + key_notice));
    key_notice_ = std::move(key_notice);
    return std::nullopt;
}

EndpointDeletion Session::delete_endpoint(std::string_view id) {
    using Status = EndpointDeletion::Status;
    if (busy()) {
        return {Status::Busy, std::string{kWaitOrCancel}};
    }
    if (!env_.config_path.has_value() || !env_.credentials_path.has_value()) {
        return {Status::Failed, missing_config_dir_message(current_os())};
    }
    Result<ConfigFileValues> loaded = load_config_file_values(*env_.config_path);
    if (loaded.is_error()) {
        return {Status::Failed, loaded.error().message};
    }
    ConfigFileValues values = loaded.value();
    const std::string_view bare = endpoint_id(id).value_or(id);
    const auto it = std::find_if(values.endpoints.begin(), values.endpoints.end(),
                                 [bare](const Endpoint& endpoint) { return endpoint.id == bare; });
    if (bare.empty() || it == values.endpoints.end()) {
        return {Status::Invalid, "Ese endpoint ya no existe."};
    }
    const std::string provider = endpoint_provider(it->id);
    if (values.provider == provider) {
        return {Status::Invalid, "Cambia de proveedor antes de borrar este endpoint."};
    }
    const std::string name = it->name;
    // Sin poder abrir el llavero, su key se quedaría: antes de tocar nada.
    const Result<StoredKeys> stored = env_.keys->load();
    if (stored.is_error()) {
        return {Status::Failed, stored.error().message};
    }
    if (stored.value().problem != KeyProblem::None &&
        stored.value().problem != KeyProblem::Missing) {
        return {Status::Failed, stored.value().message};
    }
    values.endpoints.erase(it);
    // Primero config.json: si después falla credentials.json, solo queda una key sin uso.
    if (const auto error = save_config_file(*env_.config_path, values)) {
        return {Status::Failed, error->message};
    }
    const KeyStore::Saved saved = env_.keys->update([&provider](Credentials& credentials) {
        credentials.keys.erase(credentials_key(provider));
    });
    if (saved.error.has_value()) {
        return {Status::Failed, saved.error->message};
    }
    // Al último sus ajustes: un endpoint nuevo con el mismo id no los hereda.
    if (const auto error = remove_provider_params(*env_.config_path, provider)) {
        return {Status::Failed, error->message};
    }
    return {Status::Deleted, "Se borró el endpoint " + name + "." +
                                 (saved.notice.empty() ? "" : " " + saved.notice)};
}

bool Session::model_locked() const { return non_empty(env_.env, "CHAT_MODEL").has_value(); }

Result<ProviderSettings> Session::form_for(std::string_view id,
                                           std::optional<std::string>& problem) const {
    Result<ProviderSettings> loaded = provider_form();
    if (loaded.is_error() || id.empty()) {
        return loaded;
    }
    ProviderSettings form = loaded.value();
    std::string lower{id};
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    const std::optional<std::size_t> index = form.find_provider(lower);
    if (!index.has_value() || form.provider_list()[*index].add) {
        problem = unknown_provider_message(id);
        return form;
    }
    if (*index != form.provider() && form.base_url_locked()) {
        problem = "El proveedor está fijado por CHAT_BASE_URL.";
        return form;
    }
    form.select_provider(*index);
    const std::string_view note = provider_note(form);
    if (note == kKeyClosedNote) {
        problem = form.key_problem();
    } else if (note == kNoKeyNote) {
        problem = "Falta la key de " + form.provider_label() + ". Agrégala en F2 → Proveedor de IA.";
    }
    return form;
}

Result<std::vector<ProviderChoice>> Session::provider_choices() const {
    const Result<ProviderSettings> loaded = provider_form();
    if (loaded.is_error()) {
        return loaded.error();
    }
    std::vector<ProviderChoice> choices;
    const std::vector<ProviderEntry> list = loaded.value().provider_list();
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (list[i].add) {
            continue;
        }
        ProviderSettings form = loaded.value();
        form.select_provider(i);
        ProviderChoice choice;
        choice.id = list[i].id;
        choice.name = list[i].name;
        choice.base_url = list[i].base_url;
        choice.needs_key = list[i].needs_key;
        choice.endpoint = list[i].endpoint;
        choice.current = i == loaded.value().saved_provider();
        choice.key_saved = form.has_saved_key();
        if (choice.key_saved || form.key_locked()) {
            choice.key_status = form.key_status();
        }
        choice.local = is_local_base_url(form.effective_base_url());
        choice.note = std::string{provider_note(form)};
        choice.selectable = choice.note.empty();
        choices.push_back(std::move(choice));
    }
    return choices;
}

std::optional<std::string> Session::provider_problem(std::string_view id) const {
    std::optional<std::string> problem;
    const Result<ProviderSettings> form = form_for(id, problem);
    if (form.is_error()) {
        return form.error().message;
    }
    return problem;
}

Result<Config> Session::models_config(std::string_view id) const {
    std::optional<std::string> problem;
    const Result<ProviderSettings> form = form_for(id, problem);
    if (form.is_error()) {
        return form.error();
    }
    if (problem.has_value()) {
        return config_error(std::move(*problem));
    }
    return form.value().request_config(config_);
}

ModelSwitch Session::switch_model(const std::optional<std::string>& provider,
                                  const std::string& model) {
    using Status = ModelSwitch::Status;
    if (model_locked()) {
        return {Status::Invalid, std::string{kModelLockedMessage}};
    }
    std::optional<std::string> problem;
    Result<ProviderSettings> loaded = form_for(provider.value_or(""), problem);
    if (loaded.is_error()) {
        return {Status::Failed, loaded.error().message};
    }
    if (problem.has_value()) {
        return {Status::Invalid, std::move(*problem)};
    }
    if (busy()) {
        return {Status::Busy, std::string{kWaitOrCancel}};
    }
    ProviderSettings form = loaded.value();
    const bool same_provider = form.provider() == form.saved_provider();
    (void)form.set_model(model); // CHAT_MODEL ya se descartó arriba.
    if (configured() && same_provider && model == model_) {
        return {Status::Unchanged, "Ya estás usando " + model + "."};
    }
    if (std::optional<std::string> error = form.validate()) {
        return {Status::Invalid, std::move(*error)};
    }
    if (std::optional<std::string> error = save_provider(form)) {
        return {Status::Failed, std::move(*error)};
    }
    return {Status::Switched, provider_switched_notice(model_, form.provider_label())};
}

std::optional<std::string> Session::model_params_problem() const {
    if (config_.provider.empty() || !config_.provider_error.empty() || config_.model.empty()) {
        return std::string{kNoModelForParams};
    }
    return std::nullopt;
}

ModelParamsCheck Session::check_model_params(const ModelParams& draft) const {
    ModelParamsCheck check;
    if (std::optional<std::string> problem = model_params_problem()) {
        check.problems.push_back({"model", std::move(*problem)});
        return check;
    }
    check.problems = validate_model_params(draft, config_.provider);
    if (check.problems.empty()) {
        // El historial (con el mensaje de sistema) más el siguiente mensaje.
        check.preview = request_preview(config_.model, config_.provider, draft,
                                        conversation_.history().size() + 1);
    }
    return check;
}

std::optional<std::string> Session::save_model_params(const ModelParams& draft) {
    if (busy()) {
        return std::string{kWaitOrCancel};
    }
    if (std::optional<std::string> problem = model_params_problem()) {
        return problem;
    }
    if (!env_.config_path.has_value()) {
        return missing_config_dir_message(current_os());
    }
    if (const std::vector<FieldProblem> problems = validate_model_params(draft, config_.provider);
        !problems.empty()) {
        return problems.front().message;
    }
    if (const auto error =
            chatbot::save_model_params(*env_.config_path, config_.provider, config_.model, draft)) {
        return error->message;
    }
    // Lo que quedó escrito (extra compacto), como al arrancar.
    std::vector<std::string> ignored;
    Result<ModelParams> stored =
        load_model_params(*env_.config_path, config_.provider, config_.model, ignored);
    config_.model_params = stored.is_ok() ? stored.value() : draft;
    if (configured()) {
        connect(); // El cliente tiene su copia de Config.
    }
    conversation_.add_notice("Ajustes de " + config_.model +
                             " guardados: valen desde el siguiente mensaje.");
    return std::nullopt;
}

std::optional<std::string> Session::save_system_prompt(const std::optional<std::string>& stored) {
    if (busy()) {
        return std::string{kWaitOrCancel};
    }
    if (!env_.config_path.has_value()) {
        return missing_config_dir_message(current_os());
    }
    if (const auto error = chatbot::save_system_prompt(*env_.config_path, stored)) {
        return error->message;
    }
    // Valen desde el siguiente mensaje, sin perder la conversación.
    system_prompt_ = stored.value_or(std::string{kDefaultSystemPrompt});
    system_prompt_stored_ = stored.has_value();
    (void)conversation_.set_system_prompt(system_prompt_);
    conversation_.add_notice(system_prompt_.empty()
                                 ? "Sin instrucciones del sistema desde el siguiente mensaje."
                                 : "Instrucciones del sistema actualizadas: valen desde el "
                                   "siguiente mensaje.");
    if (const std::optional<std::string> warning =
            system_prompt_limit_warning(system_prompt_, config_.history_limit_bytes)) {
        conversation_.add_notice(*warning);
    }
    return std::nullopt;
}

std::optional<std::string> Session::save_system_prompt_text(const std::string& text) {
    if (std::optional<std::string> error = validate_system_prompt(text)) {
        return error;
    }
    return save_system_prompt(system_prompt_to_store(text));
}

std::optional<std::string> Session::save_search_key(const std::string& key) {
    if (busy()) {
        return std::string{kWaitOrCancel};
    }
    if (!env_.credentials_path.has_value()) {
        return missing_config_dir_message(current_os());
    }
    const KeyStore::Saved saved = env_.keys->update([&key](Credentials& credentials) {
        credentials.keys[std::string{kSearchCredentialsKey}] = key;
    });
    if (saved.error.has_value()) {
        return saved.error->message;
    }
    search_closed_ = false;
    search_provider_ = load_search(search_problem_);
    if (!search_problem_.empty()) {
        return search_problem_;
    }
    conversation_.add_notice("Key de búsqueda guardada: usa /buscar <consulta>." +
                             (saved.notice.empty() ? "" : " " + saved.notice));
    key_notice_ = saved.notice;
    return std::nullopt;
}

Result<std::optional<std::string>> Session::gui_settings() const {
    if (!env_.config_path.has_value()) {
        return config_error(missing_config_dir_message(current_os()));
    }
    return load_config_section(*env_.config_path, "gui");
}

std::optional<std::string> Session::save_gui_settings(const std::optional<std::string>& json) {
    if (!env_.config_path.has_value()) {
        return missing_config_dir_message(current_os());
    }
    std::optional<std::string> compact;
    if (json.has_value()) {
        if (std::optional<std::string> problem = gui_settings_problem(*json)) {
            return problem;
        }
        compact = nlohmann::ordered_json::parse(*json).dump();
    }
    if (const auto error = save_config_section(*env_.config_path, "gui", compact)) {
        return error->message;
    }
    return std::nullopt;
}

} // namespace chatbot::cli
