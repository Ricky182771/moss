#ifndef CHATBOT_CODE_UNDO_H
#define CHATBOT_CODE_UNDO_H

#include "chatbot/code/project_root.h"
#include "chatbot/code/tool.h"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace chatbot::code {

/// Tope de lo que se guarda en memoria para deshacer un turno (antes y después de cada cambio).
inline constexpr std::size_t kMaxUndoBytes = 64 * 1024 * 1024;

/// Lo que hizo /deshacer, con rutas para mostrar (ProjectRoot::display).
struct UndoReport {
    std::vector<std::string> restored;
    std::vector<std::string> deleted; ///< Los que creó el turno.
    /// Los que se quedaron como están: la ruta y por qué, en español.
    std::vector<std::pair<std::string, std::string>> failed;
    /// Desde el turno que se deshace, o en el último si no hay nada que deshacer, corrió algún
    /// comando: lo que haya hecho no se revierte.
    bool commands = false;

    [[nodiscard]] bool nothing() const {
        return restored.empty() && deleted.empty() && failed.empty();
    }
};

/// Los cambios del último turno que escribió algo, para deshacerlos.
class UndoLog {
public:
    explicit UndoLog(std::size_t max_bytes = kMaxUndoBytes) : max_bytes_(max_bytes) {}

    /// Empieza un turno: lo anterior se guarda hasta que este escriba algo.
    void start_turn() {
        new_turn_ = true;
        turn_commands_ = false;
    }

    /// Corrió un comando del modelo.
    void note_command() { turn_commands_ = commands_ = true; }

    /// true si change cabe; si no, add lo anota como que no se puede deshacer.
    [[nodiscard]] bool fits(const PreparedChange& change) const;

    void add(std::shared_ptr<const PreparedChange> change,
             std::vector<std::filesystem::path> created_folders);

    /// Revierte en orden inverso, por root. Un archivo solo se toca si sigue exactamente como lo
    /// dejó el último cambio. Saca los archivos de reads. Después queda vacío.
    [[nodiscard]] UndoReport undo(const ProjectRoot& root, ToolState& state);

private:
    struct Entry {
        std::filesystem::path path;
        std::string shown;
        std::shared_ptr<const PreparedChange> change; ///< nullptr: no cupo.
        std::vector<std::filesystem::path> created_folders;
    };

    std::size_t max_bytes_;
    std::size_t bytes_ = 0;
    bool new_turn_ = false;
    bool turn_commands_ = false; ///< En el turno en curso.
    bool commands_ = false;      ///< Desde el turno de entries_.
    std::vector<Entry> entries_;
};

} // namespace chatbot::code

#endif // CHATBOT_CODE_UNDO_H
