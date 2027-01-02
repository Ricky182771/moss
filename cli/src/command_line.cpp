#include "command_line.h"

#include "code_command.h"

#include "chatbot/config.h"

#include <iostream>

namespace chatbot::cli {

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
    line.kind = CommandLine::Kind::Usage;
    line.problem = "argumento desconocido: " + first;
    return line;
}

std::string usage_text() {
    return "Uso:\n"
           "  moss                       abre el chat\n"
           "  moss code [carpeta]        Moss Code: el modo de programación\n"
           "  moss code [carpeta] -p <texto>  Moss Code sin pantalla: imprime la respuesta\n"
           "      --modo <preguntar|aceptar|plan>  con qué modo de permisos empieza\n"
           "      --sin-preguntar        aplica todo cambio de archivos sin preguntar\n"
           "      --continuar            sigue la última sesión de esa carpeta\n"
           "  moss --help                esta ayuda\n"
           "  moss --version             la versión\n";
}

std::optional<int> run_command_line(const std::vector<std::string>& args) {
    const CommandLine line = parse_command_line(args);
    switch (line.kind) {
    case CommandLine::Kind::Interface:
        return std::nullopt;
    case CommandLine::Kind::Version: // Sin leer configuración ni buscar moss.portable.
        std::cout << "moss " << CHATBOT_VERSION << '\n';
        return 0;
    case CommandLine::Kind::Help:
        std::cout << usage_text();
        return 0;
    case CommandLine::Kind::Usage:
        std::cerr << "moss: " << line.problem << "\n\n" << usage_text();
        return kExitUsage;
    case CommandLine::Kind::Code:
        break;
    }
    // Sin -p, la pantalla: la abre main.cpp (run_code_screen).
    return line.prompt.has_value() ? std::optional<int>{run_code_command(line)} : std::nullopt;
}

} // namespace chatbot::cli
