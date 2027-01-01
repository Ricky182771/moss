#include "chatbot/code/undo.h"

#include "tool_internal.h"

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

namespace chatbot::code {

namespace {

std::size_t size_of(const PreparedChange& change) {
    return change.diff.before->size() + change.diff.after->size();
}

} // namespace

bool UndoLog::fits(const PreparedChange& change) const {
    return size_of(change) + (new_turn_ ? 0 : bytes_) <= max_bytes_;
}

void UndoLog::add(std::shared_ptr<const PreparedChange> change,
                  std::vector<std::filesystem::path> created_folders) {
    const bool kept = fits(*change);
    if (new_turn_) {
        new_turn_ = false;
        bytes_ = 0;
        entries_.clear();
        commands_ = turn_commands_;
    }
    bytes_ += kept ? size_of(*change) : 0;
    Entry entry{change->path, change->shown, nullptr, std::move(created_folders)};
    if (kept) {
        entry.change = std::move(change);
    }
    entries_.push_back(std::move(entry));
}

UndoReport UndoLog::undo(const ProjectRoot& root, ToolState& state) {
    const std::vector<Entry> entries = std::exchange(entries_, {});
    const bool commands = std::exchange(commands_, false);
    bytes_ = 0;

    enum class Done { Restored, Deleted, Failed };
    struct File {
        std::filesystem::path path;
        std::string shown;
        Done done = Done::Restored;
        std::string why{};
    };
    std::vector<File> files; // Un archivo con varios cambios sale una vez, con lo último que pasó.
    for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry) {
        auto file = std::find_if(files.begin(), files.end(),
                                 [&](const File& known) { return known.path == entry->path; });
        if (file == files.end()) {
            file = files.insert(files.end(), File{entry->path, entry->shown});
            state.reads.erase(entry->path);
        } else if (file->done == Done::Failed) {
            continue; // Sus cambios anteriores dependen del que no se pudo.
        }
        if (entry->change == nullptr) {
            file->done = Done::Failed;
            file->why = "era demasiado grande para guardarlo";
            continue;
        }
        const FileDiff& diff = entry->change->diff;
        std::optional<PathError> error;
        if (entry->change->creates) {
            error = root.remove_file(entry->path, *diff.after);
        } else {
            const WriteResult written =
                root.write_file(entry->path, *diff.before, std::string_view{*diff.after});
            if (const auto* problem = std::get_if<PathError>(&written)) {
                error = *problem;
            }
        }
        if (error) {
            file->done = Done::Failed;
            file->why = error->kind == PathErrorKind::Changed
                            ? "cambió después de la edición"
                            : path_error_result(*error).display;
            continue;
        }
        file->done = entry->change->creates ? Done::Deleted : Done::Restored;
        if (entry->change->creates) {
            for (auto folder = entry->created_folders.rbegin();
                 folder != entry->created_folders.rend(); ++folder) {
                if (!root.remove_empty_folder(*folder)) {
                    break; // Tiene algo más: sus padres tampoco están vacíos.
                }
            }
        }
    }

    UndoReport report;
    report.commands = entries.empty() ? turn_commands_ : commands;
    for (File& file : files) {
        if (file.done == Done::Restored) {
            report.restored.push_back(std::move(file.shown));
        } else if (file.done == Done::Deleted) {
            report.deleted.push_back(std::move(file.shown));
        } else {
            report.failed.emplace_back(std::move(file.shown), std::move(file.why));
        }
    }
    return report;
}

} // namespace chatbot::code
