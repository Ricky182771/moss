// edit y write: preparan un cambio (PreparedChange) y apply_change lo escribe.

#include "chatbot/hide_secret.h"

#include "edit_text.h"
#include "output_cap.h"
#include "tool_internal.h"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace chatbot::code {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

constexpr std::size_t kMaxWriteBytes = 1024 * 1024;
/// Líneas del archivo nuevo que se le regresan al modelo alrededor de lo que cambió.
constexpr std::size_t kMaxSnippetLines = 30;
constexpr std::size_t kMaxSnippetLineChars = 200;

constexpr std::string_view kEditDescription =
    "Edits a text file by replacing old_string with new_string. Read the file first with `read`. "
    "old_string must match the file exactly (without the line numbers that `read` adds), "
    "including indentation, and must appear exactly once: add surrounding lines to make it "
    "unique, or set replace_all to change every occurrence. Prefer this over `write` to change "
    "an existing file.";

constexpr std::string_view kEditSchema = R"({
    "type": "object",
    "properties": {
        "path": {"type": "string",
                 "description": "File path, relative to the project root or absolute."},
        "old_string": {"type": "string", "description": "The exact text to replace."},
        "new_string": {"type": "string", "description": "The text to put in its place."},
        "replace_all": {"type": "boolean",
                        "description": "Replace every occurrence. Default false."}
    },
    "required": ["path", "old_string", "new_string"]
})";

constexpr std::string_view kWriteDescription =
    "Creates a text file, or replaces the whole content of an existing one (read it first with "
    "`read`). Missing folders are created. At most 1 MiB. To change part of a file, use `edit`.";

constexpr std::string_view kWriteSchema = R"({
    "type": "object",
    "properties": {
        "path": {"type": "string",
                 "description": "File path, relative to the project root or absolute."},
        "content": {"type": "string", "description": "The complete new content of the file."}
    },
    "required": ["path", "content"]
})";

ToolResult failed(std::string text, std::string display) {
    return ToolResult{std::move(text), std::move(display), ToolStatus::Error};
}

/// path resuelta y que se puede escribir, o el error.
std::variant<fs::path, ToolResult> writable_path(const json& arguments,
                                                 const ToolContext& context) {
    ResolvedPath resolved = context.root.resolve(arguments.at("path").get<std::string>());
    if (const auto* error = std::get_if<PathError>(&resolved)) {
        return path_error_result(*error);
    }
    fs::path path = std::get<fs::path>(std::move(resolved));
    if (const std::optional<PathError> error = context.root.check_writable(path)) {
        return path_error_result(*error);
    }
    return path;
}

/// true si algún tramo de path antes del último existe y no es una carpeta: no se puede crear.
bool under_a_file(const fs::path& path) {
    for (fs::path parent = path.parent_path(); parent.has_relative_path();
         parent = parent.parent_path()) {
        std::error_code error;
        const fs::file_status status = fs::status(parent, error);
        if (fs::exists(status)) {
            return !fs::is_directory(status);
        }
    }
    return false;
}

/// El contenido actual de un archivo que el modelo ya leyó y que no ha cambiado desde entonces.
std::variant<std::string, ToolResult> current_content(const fs::path& path,
                                                      const std::string& shown,
                                                      const ToolContext& context) {
    ReadResult read = context.root.read_file(path, kMaxFileBytes);
    if (const auto* error = std::get_if<PathError>(&read)) {
        return path_error_result(*error);
    }
    FileContent& content = std::get<FileContent>(read);
    const auto record = context.state.reads.find(path);
    if (record == context.state.reads.end()) {
        return failed("Read the file first: " + shown, "Falta leerlo primero");
    }
    if (record->second.size != content.size || record->second.modified != content.modified) {
        return failed("The file changed since you read it; read it again: " + shown,
                      "El archivo cambió desde que se leyó");
    }
    if (content.truncated) {
        return failed("File is too large to edit: " + shown + " (the limit is 10 MiB).",
                      "Archivo demasiado grande");
    }
    return std::move(content.bytes);
}

std::size_t hidden_keys(std::string_view text) {
    std::size_t count = 0;
    for (std::size_t at = text.find(kHiddenKey); at != std::string_view::npos;
         at = text.find(kHiddenKey, at + kHiddenKey.size())) {
        ++count;
    }
    return count;
}

/// El cambio de before (nullopt: el archivo no existe) a after.
PrepareResult prepared(fs::path path, std::string shown, std::optional<std::string> before,
                       std::string after) {
    // El modelo ve kHiddenKey donde hay una key: escribirlo de regreso la borraría.
    if (hidden_keys(after) > hidden_keys(before.value_or(std::string{}))) {
        return failed("The new content has \"" + std::string{kHiddenKey} +
                          "\", which Moss shows you in place of a secret. Writing it would destroy "
                          "the real value. Use edit on the other lines and leave that one as it is.",
                      "Borraría una key oculta");
    }
    auto change = std::make_shared<PreparedChange>();
    change->path = std::move(path);
    change->shown = std::move(shown);
    change->creates = !before.has_value();
    change->diff = diff_text(std::move(before).value_or(std::string{}), std::move(after));
    return std::shared_ptr<const PreparedChange>{std::move(change)};
}

PrepareResult prepare_edit(const json& arguments, ToolContext& context) {
    auto path = writable_path(arguments, context);
    if (auto* error = std::get_if<ToolResult>(&path)) {
        return std::move(*error);
    }
    fs::path& target = std::get<fs::path>(path);
    std::string shown = context.root.display(target);
    auto current = current_content(target, shown, context);
    if (auto* error = std::get_if<ToolResult>(&current)) {
        return std::move(*error);
    }
    std::string& before = std::get<std::string>(current);
    const std::string old_string = arguments.at("old_string").get<std::string>();
    EditResult edited = apply_edit(before, old_string, arguments.at("new_string").get<std::string>(),
                                   arguments.value("replace_all", false));
    if (auto* error = std::get_if<EditError>(&edited)) {
        std::string message = std::move(error->message);
        if (hidden_keys(old_string) > hidden_keys(before)) {
            message += " \"" + std::string{kHiddenKey} +
                       "\" stands for a secret that Moss hides from you: leave it out of "
                       "old_string.";
        }
        return failed(message + " File: " + shown, std::move(error->display));
    }
    return prepared(std::move(target), std::move(shown), std::move(before),
                    std::get<std::string>(std::move(edited)));
}

PrepareResult prepare_write(const json& arguments, ToolContext& context) {
    auto path = writable_path(arguments, context);
    if (auto* error = std::get_if<ToolResult>(&path)) {
        return std::move(*error);
    }
    fs::path& target = std::get<fs::path>(path);
    std::string shown = context.root.display(target);
    std::string content = arguments.at("content").get<std::string>();
    if (content.size() > kMaxWriteBytes) {
        return failed("content is too large (the limit is 1 MiB): " + shown,
                      "Contenido demasiado grande");
    }
    if (content.find('\0') != std::string::npos) {
        return failed("content has a NUL byte, and write only creates text files: " + shown,
                      "Contenido binario");
    }
    std::error_code error;
    if (fs::symlink_status(target, error).type() == fs::file_type::not_found) {
        if (under_a_file(target)) {
            return failed("A parent of this path is a file, not a directory: " + shown,
                          "No es una carpeta");
        }
        return prepared(std::move(target), std::move(shown), std::nullopt, std::move(content));
    }
    auto current = current_content(target, shown, context);
    if (auto* problem = std::get_if<ToolResult>(&current)) {
        return std::move(*problem);
    }
    std::string& before = std::get<std::string>(current);
    if (before == content) {
        return ToolResult{"The file already has exactly that content; nothing was written: " +
                              shown,
                          "Sin cambios", ToolStatus::Ok};
    }
    return prepared(std::move(target), std::move(shown), std::move(before), std::move(content));
}

/// Las líneas del archivo nuevo alrededor de lo que cambió, numeradas como read.
std::string snippet(const FileDiff& diff, const std::vector<std::string>& secrets) {
    std::string text;
    std::size_t count = 0;
    std::size_t previous = 0;
    for (const DiffHunk& hunk : diff.hunks) {
        for (const DiffLine& line : hunk.lines) {
            if (line.kind == DiffLineKind::Removed) {
                continue;
            }
            if (count == kMaxSnippetLines) {
                return text + "...\n";
            }
            if (previous != 0 && line.new_line != previous + 1) {
                text += "...\n";
            }
            previous = line.new_line;
            std::string shown{line.text};
            for (const std::string& secret : secrets) {
                shown = hide_secret(std::move(shown), secret); // Antes de recortar la línea.
            }
            text += std::to_string(line.new_line) + "\t" +
                    shown_line(shown, kMaxSnippetLineChars) + "\n";
            ++count;
        }
    }
    return text;
}

std::string summarize_path(const json& arguments) {
    return shorten(arguments.at("path").get<std::string>(), 200);
}

} // namespace

ToolResult apply_change(std::shared_ptr<const PreparedChange> change, ToolContext& context) {
    try {
        const FileDiff& diff = change->diff;
        const WriteResult result = context.root.write_file(
            change->path, *diff.after,
            change->creates ? std::nullopt : std::optional<std::string_view>{*diff.before});
        if (const auto* error = std::get_if<PathError>(&result)) {
            return finished(path_error_result(*error), context);
        }
        const WrittenFile& file = std::get<WrittenFile>(result);
        context.state.reads[change->path] = ReadRecord{diff.after->size(), file.modified};

        const std::string added = std::to_string(diff.added);
        const std::string removed = std::to_string(diff.removed);
        ToolResult done;
        if (change->creates) {
            done.text = "Created " + change->shown + " (" + added + " lines).";
            if (!file.created_folders.empty()) {
                done.text += " New folders:";
                for (const fs::path& folder : file.created_folders) {
                    done.text += " " + context.root.display(folder) + "/";
                }
            }
            done.created_folders = file.created_folders;
            done.display = "+" + added;
        } else {
            done.text = "Edited " + change->shown + " (+" + added + " -" + removed +
                        "). The changed part now reads:\n" + snippet(diff, context.secrets);
            done.display = "+" + added + " \xE2\x88\x92" + removed; // −
        }
        done.change = std::move(change);
        return finished(std::move(done), context);
    } catch (...) {
        return ToolResult{"Internal error while writing the file; read it again to see its state.",
                          "Error interno", ToolStatus::Error};
    }
}

std::shared_ptr<const Tool> make_edit_tool() {
    return std::make_shared<const Tool>(Tool{"edit", std::string{kEditDescription},
                                             json::parse(kEditSchema), "Editar", summarize_path,
                                             {}, prepare_edit});
}

std::shared_ptr<const Tool> make_write_tool() {
    return std::make_shared<const Tool>(Tool{"write", std::string{kWriteDescription},
                                             json::parse(kWriteSchema), "Escribir",
                                             summarize_path, {}, prepare_write});
}

} // namespace chatbot::code
