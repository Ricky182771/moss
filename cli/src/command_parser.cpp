#include "command_parser.h"

#include "commands.h"
#include "chatbot/providers.h"

#include <algorithm>
#include <cctype>
#include <utility>
#include <vector>

namespace chatbot::cli {

namespace {

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }

/// Separa los argumentos por espacios (cualquier cantidad).
std::vector<std::string_view> split_words(std::string_view text) {
    std::vector<std::string_view> words;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && is_space(text[i])) {
            ++i;
        }
        const std::size_t begin = i;
        while (i < text.size() && !is_space(text[i])) {
            ++i;
        }
        if (i > begin) {
            words.push_back(text.substr(begin, i - begin));
        }
    }
    return words;
}

/// Número de bloque: solo dígitos, a lo más 9 (cabe en int).
std::optional<int> block_number(std::string_view word) {
    if (word.empty() || word.size() > 9 ||
        !std::all_of(word.begin(), word.end(),
                     [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
        return std::nullopt;
    }
    int value = 0;
    for (const char c : word) {
        value = value * 10 + (c - '0');
    }
    return value;
}

/// El proveedor de word sin distinguir mayúsculas (ver parse_command), o
/// nullopt.
std::optional<std::string> provider_id(std::string_view word, const EndpointLookup& is_endpoint) {
    std::string lower{word};
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (provider_index(lower).has_value() || endpoint_id(lower).has_value()) {
        return lower;
    }
    if (is_endpoint && is_endpoint(lower)) {
        return endpoint_provider(lower);
    }
    return std::nullopt;
}

ParsedCommand parse_model_command(const std::vector<std::string_view>& args,
                                  const EndpointLookup& is_endpoint) {
    ParsedCommand command;
    command.type = ParsedCommand::Type::Model;
    if (args.size() > 2) {
        command.type = ParsedCommand::Type::ModelUsage;
        command.text = std::string{kModelUsage};
        return command;
    }
    if (!args.empty()) {
        command.provider = provider_id(args[0], is_endpoint);
    }
    if (args.size() == 2 && !command.provider.has_value()) {
        command.type = ParsedCommand::Type::ModelUsage;
        command.text = unknown_provider_message(args[0]);
        return command;
    }
    if (args.size() == 2) {
        command.model = std::string{args[1]};
    } else if (args.size() == 1 && !command.provider.has_value()) {
        command.model = std::string{args[0]};
    }
    return command;
}

/// /copiar, /guardar, /exportar, /model y los del modo código. input ya viene recortado. nullopt
/// si no es ninguno de ellos (por ejemplo "/copiarx").
std::optional<ParsedCommand> parse_block_command(std::string_view input,
                                                const EndpointLookup& is_endpoint) {
    const std::size_t end = static_cast<std::size_t>(
        std::find_if(input.begin(), input.end(), is_space) - input.begin());
    const std::string_view name = input.substr(0, end);
    const std::vector<std::string_view> args = split_words(input.substr(end));
    ParsedCommand command;
    if (name == kCopyCommand) {
        command.type = ParsedCommand::Type::Copy;
        if (args.size() == 1) {
            command.block = block_number(args[0]);
        }
        if (args.size() > 1 || (args.size() == 1 && !command.block.has_value())) {
            return ParsedCommand{ParsedCommand::Type::CopyUsage, "", std::nullopt, "", std::nullopt, std::nullopt};
        }
        return command;
    }
    if (name == kSaveCommand) {
        command.type = ParsedCommand::Type::Save;
        if (!args.empty()) {
            command.block = block_number(args[0]);
        }
        if (args.size() == 2) {
            command.file_name = std::string{args[1]};
        }
        if (args.size() > 2 || (!args.empty() && !command.block.has_value())) {
            return ParsedCommand{ParsedCommand::Type::SaveUsage, "", std::nullopt, "", std::nullopt, std::nullopt};
        }
        return command;
    }
    if (name == kModelCommand) {
        return parse_model_command(args, is_endpoint);
    }
    if (name == kExportCommand) {
        command.type = args.empty() ? ParsedCommand::Type::Export
                                    : ParsedCommand::Type::ExportUsage;
        return command;
    }
    if (name == kClearCommand) {
        command.type = args.empty() ? ParsedCommand::Type::Clear : ParsedCommand::Type::ClearUsage;
        return command;
    }
    if (name == kUndoCommand) {
        command.type = args.empty() ? ParsedCommand::Type::Undo : ParsedCommand::Type::UndoUsage;
        return command;
    }
    if (name == kContextCommand) {
        command.type =
            args.empty() ? ParsedCommand::Type::Context : ParsedCommand::Type::ContextUsage;
        return command;
    }
    if (name == kCompactCommand) {
        command.type = ParsedCommand::Type::Compact;
        const std::size_t begin =
            static_cast<std::size_t>(std::find_if_not(input.begin() + static_cast<std::ptrdiff_t>(end),
                                                      input.end(), is_space) -
                                     input.begin());
        command.text = std::string{input.substr(begin)};
        return command;
    }
    if (name == kInitCommand) {
        command.type = args.empty() ? ParsedCommand::Type::Init : ParsedCommand::Type::InitUsage;
        return command;
    }
    if (name == kResumeCommand) {
        const bool remove = args.size() == 2 && args[0] == "borrar";
        command.type = remove ? ParsedCommand::Type::ResumeDelete : ParsedCommand::Type::Resume;
        if (remove || args.size() == 1) {
            command.block = block_number(args.back());
        }
        if (!args.empty() && !command.block.has_value()) {
            command.type = ParsedCommand::Type::ResumeUsage;
        }
        return command;
    }
    if (name == kPermissionsCommand) {
        command.type = ParsedCommand::Type::Permissions;
        if (args.size() == 2 && args[0] == "quitar") {
            command.block = block_number(args[1]);
        }
        if (!args.empty() && !command.block.has_value()) {
            command.type = ParsedCommand::Type::PermissionsUsage;
        }
        return command;
    }
    if (name == kHelpCommand) {
        command.type = args.empty() ? ParsedCommand::Type::Help : ParsedCommand::Type::HelpUsage;
        return command;
    }
    return std::nullopt;
}

} // namespace

std::string unknown_provider_message(std::string_view word) {
    return "Proveedor desconocido: " + std::string{word} + ". Escribe /model para ver la lista.";
}

ParsedCommand parse_command(std::string_view input, const EndpointLookup& is_endpoint,
                            CommandMode mode) {
    // Recortar espacios al inicio y al final.
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
        input.remove_prefix(1);
    }
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
        input.remove_suffix(1);
    }

    // Un comando que no existe en este modo es texto normal.
    const std::string_view word = input.substr(
        0, static_cast<std::size_t>(std::find_if(input.begin(), input.end(), is_space) -
                                    input.begin()));
    if (const CommandInfo* info = find_command(word);
        info != nullptr && !command_in_mode(info->mode, mode)) {
        return {ParsedCommand::Type::Normal, std::string{input}, std::nullopt, "", std::nullopt, std::nullopt};
    }

    if (std::optional<ParsedCommand> command = parse_block_command(input, is_endpoint)) {
        return *std::move(command);
    }

    // Verificar si empieza con "/buscar".
    if (input.size() < kSearchCommand.size() ||
        input.substr(0, kSearchCommand.size()) != kSearchCommand) {
        return {ParsedCommand::Type::Normal, std::string{input}, std::nullopt, "", std::nullopt, std::nullopt};
    }

    // Si es exactamente "/buscar" sin más texto, es un comando vacío.
    if (input.size() == kSearchCommand.size()) {
        return {ParsedCommand::Type::SearchEmpty, "", std::nullopt, "", std::nullopt, std::nullopt};
    }

    // Debe haber un espacio (o un salto de línea) después de "/buscar".
    if (!is_space(input[kSearchCommand.size()])) {
        // Es algo como "/buscarx", no es el comando.
        return {ParsedCommand::Type::Normal, std::string{input}, std::nullopt, "", std::nullopt, std::nullopt};
    }

    // Extraer la consulta (todo después de "/buscar ").
    std::string_view query = input.substr(kSearchCommand.size() + 1);

    // Recortar espacios de la consulta.
    while (!query.empty() && std::isspace(static_cast<unsigned char>(query.front()))) {
        query.remove_prefix(1);
    }
    while (!query.empty() && std::isspace(static_cast<unsigned char>(query.back()))) {
        query.remove_suffix(1);
    }

    // Si la consulta quedó vacía después de recortar, es un comando vacío.
    if (query.empty()) {
        return {ParsedCommand::Type::SearchEmpty, "", std::nullopt, "", std::nullopt, std::nullopt};
    }

    // Tavily recibe una sola línea: los saltos pasan a espacios.
    std::string text{query};
    std::replace(text.begin(), text.end(), '\n', ' ');
    return {ParsedCommand::Type::Search, std::move(text), std::nullopt, "", std::nullopt, std::nullopt};
}

}  // namespace chatbot::cli
