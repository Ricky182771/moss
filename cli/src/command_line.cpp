#include "addon_launcher.h"

#include "code_command.h"

#include "chatbot/child_process.h"

#include "chatbot/config.h"

#include <iostream>

namespace chatbot::cli {

namespace settings = addon_settings;

namespace {

CommandLine usage(std::string problem) {
    CommandLine line;
    line.kind = CommandLine::Kind::Usage;
    line.problem = std::move(problem);
    return line;
}

} // namespace

CommandLine parse_command_line(const std::vector<std::string>& args) {
    CommandLine line;
    if (args.empty()) {
        return line;
    }
    const std::string& first = args.front();
    if (first == "--help" || first == "-h" || first == "--version") {
        if (args.size() == 1) {
            line.kind = first == "--version" ? CommandLine::Kind::Version : CommandLine::Kind::Help;
        } else {
            line.kind = CommandLine::Kind::Usage;
            line.problem = first + " no lleva más argumentos.";
        }
        return line;
    }
    if (first == "code") {
        line.kind = CommandLine::Kind::Code;
        for (std::size_t i = 1; i < args.size(); ++i) {
            const std::string& argument = args[i];
            if (argument == "-p") {
                if (line.prompt.has_value()) {
                    return usage("-p solo puede ir una vez.");
                }
                if (i + 1 >= args.size()) {
                    return usage("-p necesita un texto.");
                }
                std::string text = args[++i];
                if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
                    return usage("el texto de -p está vacío.");
                }
                line.prompt = std::move(text);
            } else if (argument == "--modo") {
                if (!line.mode.empty()) {
                    return usage("--modo solo puede ir una vez.");
                }
                const std::string value = i + 1 < args.size() ? args[++i] : std::string{};
                if (value != "preguntar" && value != "aceptar" && value != "plan") {
                    return usage("--modo es preguntar, aceptar o plan.");
                }
                line.mode = value;
            } else if (argument == "--sin-preguntar") {
                line.no_questions = true;
            } else if (argument == "--continuar") {
                line.resume = true;
            } else if (argument.starts_with('-')) {
                return usage("opción desconocida para code: " + argument);
            } else if (!line.folder.empty()) {
                return usage("code lleva una sola carpeta.");
            } else if (argument.empty()) {
                return usage("la carpeta de code está vacía.");
            } else {
                line.folder = argument;
            }
        }
        if (line.no_questions && !line.mode.empty()) {
            return usage("--modo y --sin-preguntar no van juntos.");
        }
        return line;
    }
    if (const settings::AddonInfo* addon = settings::find_addon(first)) {
        line.kind = CommandLine::Kind::Addon;
        line.addon = addon;
        line.arguments.assign(args.begin() + 1, args.end());
        return line;
    }
    line.kind = CommandLine::Kind::Usage;
    line.problem = "argumento desconocido: " + first;
    return line;
}

std::optional<std::string> find_addon_executable(const settings::AddonInfo& addon,
                                                 const std::string& executable_dir,
                                                 bool portable,
                                                 const ExecutableCheck& is_executable,
                                                 const PathSearch& search_path) {
    if (!executable_dir.empty()) {
        const std::string beside = executable_dir + "/" + std::string{addon.executable};
        if (is_executable(beside)) {
            return beside;
        }
    }
    if (portable) {
        return std::nullopt;
    }
    return search_path(addon.executable);
}

std::optional<std::string> locate_addon(const settings::AddonInfo& addon) {
    if (current_os() == Os::Windows) {
        return std::nullopt;
    }
    return find_addon_executable(addon, executable_dir().value_or(""),
                                 process_portable_data_dir().has_value(),
                                 process::is_executable_file, process::find_in_path);
}

std::string addon_not_found_message(const settings::AddonInfo& addon, bool portable) {
    return "No encontré " + std::string{addon.executable} + " junto a moss" +
           (portable ? "." : " ni en el PATH.");
}

std::string usage_text(Os os, bool portable, const AddonLocator& locate) {
    std::string text =
        "Uso:\n"
        "  moss                       abre el chat\n"
        "  moss <addon> [argumentos]  arranca un addon\n"
        "  moss code [carpeta]        Moss Code: el modo de programación\n"
        "  moss code [carpeta] -p <texto>  Moss Code sin pantalla: imprime la respuesta\n"
        "      --modo <preguntar|aceptar|plan>  con qué modo de permisos empieza\n"
        "      --sin-preguntar        aplica todo cambio de archivos sin preguntar\n"
        "      --continuar            sigue la última sesión de esa carpeta\n"
        "  moss --help                esta ayuda\n"
        "  moss --version             la versión\n"
        "\n"
        "Addons:\n";
    if (os == Os::Windows) {
        return text + "  " + std::string{settings::kAddonsUnavailableOnWindows} + "\n";
    }
    for (const settings::AddonInfo& addon : settings::known_addons()) {
        text += "  " + std::string{addon.name} + "  " + std::string{addon.title} + ": ";
        if (const std::optional<std::string> path = locate(addon)) {
            text += "instalado en " + *path + "\n";
        } else {
            text += "no instalado (copia " + std::string{addon.executable} + " junto a moss" +
                    (portable ? "" : " o en el PATH") + ")\n";
        }
    }
    return text;
}

std::optional<int> run_command_line(const std::vector<std::string>& args) {
    const CommandLine line = parse_command_line(args);
    // Antes de buscar moss.portable: --version no lee nada.
    if (line.kind == CommandLine::Kind::Version) {
        std::cout << "moss " << CHATBOT_VERSION << '\n';
        return 0;
    }
    const bool portable = process_portable_data_dir().has_value();
    switch (line.kind) {
    case CommandLine::Kind::Interface:
        return std::nullopt;
    case CommandLine::Kind::Version: // Ya atendido arriba.
    case CommandLine::Kind::Help:
        std::cout << usage_text(current_os(), portable, locate_addon);
        return 0;
    case CommandLine::Kind::Usage:
        std::cerr << "moss: " << line.problem << "\n\n"
                  << usage_text(current_os(), portable, locate_addon);
        return kExitUsage;
    case CommandLine::Kind::Code:
        // Sin -p, la pantalla: la abre main.cpp (run_code_screen).
        return line.prompt.has_value() ? std::optional<int>{run_code_command(line)} : std::nullopt;
    case CommandLine::Kind::Addon:
        break;
    }
    if (current_os() == Os::Windows) {
        std::cerr << "moss: " << settings::kAddonsUnavailableOnWindows << '\n';
        return 1;
    }
    const std::optional<std::string> path = locate_addon(*line.addon);
    if (!path.has_value()) {
        std::cerr << "moss: " << addon_not_found_message(*line.addon, portable) << '\n';
        return kExitUnavailable;
    }
    std::vector<std::string> argv{*path};
    argv.insert(argv.end(), line.arguments.begin(), line.arguments.end());
    const std::string error = process::exec_program(*path, argv);
    std::cerr << "moss: no se pudo arrancar " << *path << ": " << error << '\n';
    return 1;
}

} // namespace chatbot::cli
