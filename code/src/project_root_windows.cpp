// ProjectRoot en Windows (CMake elige este archivo o project_root_posix.cpp). std::filesystem de
// MinGW no reconoce enlaces simbólicos ni uniones (su lstat es stat) ni corrige mayúsculas o
// nombres cortos (PROGRA~1): cada tramo se mira con FindFirstFileW sin seguirlo y la ruta canónica
// sale de GetFinalPathNameByHandleW. Llamadas W con UTF-16 explícito, sin la página de códigos
// ANSI.

#include "chatbot/code/project_root.h"

#include "chatbot/platform_windows.h"
#include "project_root_internal.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace chatbot::code {

namespace fs = std::filesystem;

namespace {

/// Reintentos de MoveFileExW cuando otro programa (antivirus, indexador) tiene abierto el archivo.
constexpr int kMoveRetries = 5;
constexpr DWORD kMoveRetryDelayMs = 50;

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

struct HandleCloser {
    void operator()(HANDLE handle) const { ::CloseHandle(handle); }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

/// CreateFileW de algo que existe; nullptr si falla (GetLastError dice por qué).
UniqueHandle open_handle(const fs::path& target, DWORD access, DWORD flags,
                         DWORD share = kShareAll) {
    HANDLE raw =
        ::CreateFileW(target.c_str(), access, share, nullptr, OPEN_EXISTING, flags, nullptr);
    return UniqueHandle{raw == INVALID_HANDLE_VALUE ? nullptr : raw};
}

std::error_code windows_error(DWORD code) {
    // Nunca 0: un error_code en 0 se leería como éxito.
    return {static_cast<int>(code != 0 ? code : ERROR_GEN_FAILURE), std::system_category()};
}

bool is_separator(wchar_t c) {
    return c == L'\\' || c == L'/';
}

/// "\\?\C:\x" → "C:\x"; "\\?\UNC\servidor\recurso\x" → "\\servidor\recurso\x".
std::wstring without_extended_prefix(std::wstring_view text) {
    constexpr std::wstring_view unc = L"\\\\?\\UNC\\";
    constexpr std::wstring_view local = L"\\\\?\\";
    if (text.starts_with(unc)) {
        return L"\\\\" + std::wstring{text.substr(unc.size())};
    }
    if (text.starts_with(local)) {
        return std::wstring{text.substr(local.size())};
    }
    return std::wstring{text};
}

/// Ruta final de un archivo abierto: uniones resueltas, con las mayúsculas y los nombres largos
/// que tiene en el disco.
std::wstring final_path(HANDLE handle, std::error_code& error) {
    constexpr DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    std::wstring buffer(MAX_PATH, L'\0');
    DWORD length = ::GetFinalPathNameByHandleW(handle, buffer.data(),
                                               static_cast<DWORD>(buffer.size()), flags);
    if (length >= buffer.size()) {
        buffer.resize(length); // No cupo: length ya cuenta el NUL final.
        length = ::GetFinalPathNameByHandleW(handle, buffer.data(),
                                             static_cast<DWORD>(buffer.size()), flags);
    }
    if (length == 0) {
        error = windows_error(::GetLastError());
        return {};
    }
    if (length >= buffer.size()) {
        error = windows_error(ERROR_INSUFFICIENT_BUFFER);
        return {};
    }
    buffer.resize(length);
    return without_extended_prefix(buffer);
}

/// true si es un punto de reparación que lleva a otra ruta y no es una unión: un enlace simbólico
/// (de Win32 o de WSL) o uno que no conocemos.
bool is_refused_reparse(DWORD attributes, DWORD tag) {
    return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && tag != IO_REPARSE_TAG_MOUNT_POINT &&
           IsReparseTagNameSurrogate(tag) != 0;
}

PathError read_error(DWORD code, std::string_view shown) {
    std::string reason = "Cannot read file: ";
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
        reason = "File not found: ";
    } else if (code == ERROR_ACCESS_DENIED) {
        reason = "Permission denied: ";
    } else if (code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION) {
        reason = "File is in use by another program: ";
    }
    return PathError{PathErrorKind::ReadFailed, reason + std::string{shown}};
}

bool is_missing(DWORD code) {
    return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
}

PathError write_error(DWORD code, std::string_view shown) {
    std::string reason = "Cannot write file: ";
    if (code == ERROR_ACCESS_DENIED) {
        reason = "Permission denied: ";
    } else if (code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION) {
        reason = "File is in use by another program: ";
    } else if (code == ERROR_DISK_FULL || code == ERROR_HANDLE_DISK_FULL) {
        reason = "No space left on the device: ";
    }
    return PathError{PathErrorKind::WriteFailed, reason + std::string{shown}};
}

/// Fecha de modificación de un archivo abierto; nullopt si falla (GetLastError dice por qué).
std::optional<std::int64_t> modified_of(HANDLE file) {
    FILETIME written{};
    if (::GetFileTime(file, nullptr, nullptr, &written) == 0) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>((std::uint64_t{written.dwHighDateTime} << 32) |
                                     written.dwLowDateTime);
}

/// true si la ruta real del handle es target (canónica), sin ninguna unión en medio.
bool is_at(HANDLE handle, const fs::path& target) {
    std::error_code error;
    const fs::path real{final_path(handle, error)};
    // "/ vacío" pone el separador final: la raíz de un recurso de red lo trae y target no.
    return !error && real / fs::path{} == target / fs::path{};
}

/// true si es un enlace simbólico, una unión u otro punto de reparación que lleva a otra ruta.
bool is_link(const FILE_ATTRIBUTE_TAG_INFO& tag) {
    return (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
           IsReparseTagNameSurrogate(tag.ReparseTag) != 0;
}

/// Las carpetas que creó lock_folder. Si la escritura falla, al salir del ámbito se borran (solo si
/// siguen vacías); con keep(), se quedan. Va antes que los candados: abiertas no se pueden borrar.
class CreatedFolders {
public:
    CreatedFolders() = default;
    ~CreatedFolders() {
        for (auto folder = folders_.rbegin(); folder != folders_.rend(); ++folder) {
            ::RemoveDirectoryW(folder->c_str());
        }
    }
    CreatedFolders(const CreatedFolders&) = delete;
    CreatedFolders& operator=(const CreatedFolders&) = delete;

    void add(const fs::path& path) { folders_.push_back(path); }
    /// Sus rutas, de afuera hacia adentro.
    [[nodiscard]] std::vector<fs::path> keep() { return std::exchange(folders_, {}); }

private:
    std::vector<fs::path> folders_;
};

/// Abre la carpeta folder (canónica) y deja el handle en locks: sin FILE_SHARE_DELETE, nadie la
/// puede renombrar ni borrar (ni a sus ancestros) hasta cerrarlo, y con el temporal dentro tampoco
/// se puede volver una unión. Con created, crea las carpetas que falten, cada una dentro de otra ya
/// comprobada, y las anota.
/// shortcut: no escribe justo en una carpeta que es punto de montaje de un volumen (se ve igual que
/// una unión); ampliar comparando el destino si alguien lo necesita.
std::optional<PathError> lock_folder(const fs::path& folder, CreatedFolders* created,
                                     std::string_view shown, std::vector<UniqueHandle>& locks) {
    std::vector<fs::path> missing;
    fs::path current = folder;
    while (::GetFileAttributesW(current.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = ::GetLastError();
        if (!is_missing(code) || !current.has_relative_path()) {
            return write_error(code, shown);
        }
        if (created == nullptr) {
            return changed_error(shown);
        }
        missing.push_back(current.filename());
        current = current.parent_path();
    }
    while (true) {
        // FILE_LIST_DIRECTORY: con acceso 0 el modo de compartición no se aplica.
        UniqueHandle handle =
            open_handle(current, FILE_LIST_DIRECTORY,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                        FILE_SHARE_READ | FILE_SHARE_WRITE);
        FILE_ATTRIBUTE_TAG_INFO tag{};
        if (!handle || ::GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &tag,
                                                      static_cast<DWORD>(sizeof tag)) == 0) {
            return write_error(::GetLastError(), shown);
        }
        if ((tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return PathError{PathErrorKind::WriteFailed,
                             "A parent of this path is not a directory: " + std::string{shown}};
        }
        if (is_link(tag) || !is_at(handle.get(), current)) {
            return moved_error(shown);
        }
        locks.push_back(std::move(handle));
        if (missing.empty()) {
            return std::nullopt;
        }
        current /= missing.back();
        missing.pop_back();
        if (::CreateDirectoryW(current.c_str(), nullptr) != 0) {
            created->add(current);
        } else if (const DWORD code = ::GetLastError(); code != ERROR_ALREADY_EXISTS) {
            // Si ya existe, alguien la creó a la vez: se comprueba igual.
            return write_error(code, shown);
        }
    }
}

/// Lee de file mientras coincida con expected; true si tiene exactamente esos bytes.
bool has_bytes(HANDLE file, std::string_view expected) {
    std::vector<char> buffer(std::size_t{64} * 1024);
    while (true) {
        DWORD got = 0;
        if (::ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) ==
            0) {
            return false;
        }
        const std::string_view piece{buffer.data(), got};
        if (piece.empty()) {
            return expected.empty();
        }
        if (!expected.starts_with(piece)) {
            return false;
        }
        expected.remove_prefix(piece.size());
    }
}

/// nullopt si file, abierto para leer y sin seguir enlaces, es un archivo normal con los bytes
/// expected, está en target y se puede escribir.
std::optional<PathError> check_open_file(HANDLE file, const fs::path& target,
                                         const std::optional<std::string_view>& expected,
                                         std::string_view shown) {
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (::GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag,
                                       static_cast<DWORD>(sizeof tag)) == 0) {
        return write_error(::GetLastError(), shown);
    }
    if ((tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return directory_error(shown);
    }
    if (!expected) {
        return exists_error(shown);
    }
    if (is_link(tag)) {
        return changed_error(shown);
    }
    if (!is_at(file, target)) {
        return moved_error(shown);
    }
    const PathError read_only{PathErrorKind::WriteFailed,
                              "File is read-only: " + std::string{shown}};
    if ((tag.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
        return read_only;
    }
    // Reemplazarlo solo pide permiso en la carpeta: el del archivo (su DACL) se mira aparte.
    if (!open_handle(target, FILE_WRITE_DATA, FILE_FLAG_OPEN_REPARSE_POINT) &&
        ::GetLastError() == ERROR_ACCESS_DENIED) {
        return read_only;
    }
    LARGE_INTEGER size{};
    if (::GetFileSizeEx(file, &size) == 0 ||
        static_cast<std::uint64_t>(size.QuadPart) != expected->size() ||
        !has_bytes(file, *expected)) {
        return changed_error(shown);
    }
    return std::nullopt;
}

/// nullopt si target sigue como se esperaba: con expected, el mismo contenido (queda abierto en
/// file); sin él, que no exista.
std::optional<PathError> check_target(const fs::path& target,
                                      const std::optional<std::string_view>& expected,
                                      std::string_view shown, UniqueHandle& file) {
    // Sin expected basta con saber si hay algo: leerlo pediría permiso.
    file = open_handle(target, expected ? GENERIC_READ : DWORD{FILE_READ_ATTRIBUTES},
                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
    if (!file) {
        const DWORD code = ::GetLastError();
        if (!is_missing(code)) {
            return write_error(code, shown);
        }
        return expected ? std::optional{changed_error(shown)} : std::nullopt;
    }
    return check_open_file(file.get(), target, expected, shown);
}

/// La DACL de un archivo abierto (descriptor autocontenido); vacía si el sistema de archivos no
/// tiene o no se puede leer.
std::vector<unsigned char> read_dacl(HANDLE file) {
    DWORD size = 0;
    ::GetKernelObjectSecurity(file, DACL_SECURITY_INFORMATION, nullptr, 0, &size);
    std::vector<unsigned char> dacl(size);
    if (size == 0 || ::GetKernelObjectSecurity(file, DACL_SECURITY_INFORMATION, dacl.data(), size,
                                               &size) == 0) {
        return {};
    }
    return dacl;
}

/// Borra el temporal al salir del ámbito. Ya renombrado, su nombre no existe y no borra nada.
class TemporaryFile {
public:
    explicit TemporaryFile(fs::path path) : path_(std::move(path)) {}
    ~TemporaryFile() { ::DeleteFileW(path_.c_str()); }
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;

private:
    fs::path path_;
};

/// Crea path (no tiene que existir, en una carpeta ya detenida) con bytes y, si no está vacía, con
/// la DACL dacl; a disco y cerrado. Si falla, no deja nada.
std::optional<PathError> write_new_file(const fs::path& path, std::string_view bytes,
                                        const std::vector<unsigned char>& dacl,
                                        std::string_view shown) {
    HANDLE raw = ::CreateFileW(path.c_str(),
                               GENERIC_WRITE | DELETE | READ_CONTROL | WRITE_DAC, 0, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        return write_error(::GetLastError(), shown);
    }
    const UniqueHandle file{raw};
    const auto discard = [&file](PathError error) {
        // Por el handle, no por la ruta: si la carpeta se volvió una unión, no es la misma.
        FILE_DISPOSITION_INFO disposition{TRUE};
        ::SetFileInformationByHandle(file.get(), FileDispositionInfo, &disposition,
                                     static_cast<DWORD>(sizeof disposition));
        return error;
    };
    // Una carpeta vacía se puede volver una unión aunque esté detenida; con este archivo dentro,
    // ya no. Se comprueba antes de escribir nada.
    if (!is_at(file.get(), path)) {
        return discard(moved_error(shown));
    }
    if (!dacl.empty() && read_dacl(file.get()) != dacl) {
        std::vector<unsigned char> copy = dacl; // La API la pide sin const.
        if (::SetKernelObjectSecurity(file.get(), DACL_SECURITY_INFORMATION, copy.data()) == 0) {
            return discard(write_error(::GetLastError(), shown));
        }
    }
    while (!bytes.empty()) {
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::size_t>(bytes.size(), std::size_t{1} << 30));
        DWORD written = 0;
        if (::WriteFile(file.get(), bytes.data(), chunk, &written, nullptr) == 0) {
            return discard(write_error(::GetLastError(), shown));
        }
        bytes.remove_prefix(written);
    }
    if (::FlushFileBuffers(file.get()) == 0) {
        return discard(write_error(::GetLastError(), shown));
    }
    return std::nullopt;
}

/// Lo que Win32 cambiaría al abrir (un punto final, un dispositivo, un flujo alterno): resolve ya
/// lo rechaza, pero un nombre que dio el disco (creado desde WSL) no pasó por ahí.
std::optional<PathError> check_name(const fs::path& target) {
    return check_path_text(utf16_to_utf8(target.native()), Os::Windows);
}

} // namespace

fs::path ProjectRoot::canonical(const fs::path& absolute, std::error_code& error) {
    error.clear();
    // Win32 quita los ".." antes de mirar el disco (GetFullPathNameW): aquí igual.
    fs::path normal = absolute.lexically_normal();
    normal.make_preferred();
    if (!normal.has_filename() && normal.has_relative_path()) {
        normal = normal.parent_path();
    }

    // Los tramos que existen, de la raíz hacia abajo, mirados sin seguirlos (FindFirstFileW da
    // la etiqueta del punto de reparación en dwReserved0): un enlace hacia \\servidor\x nunca se
    // abre, porque abrirlo ya manda las credenciales de Windows a ese servidor.
    // shortcut: en Windows no se siguen enlaces simbólicos (solo uniones, que son locales);
    // ampliar leyendo el destino con FSCTL_GET_REPARSE_POINT y rechazando solo los UNC.
    fs::path existing = normal.root_path();
    const fs::path relative = normal.relative_path();
    auto part = relative.begin();
    // En \\servidor\recurso\x el recurso es parte de la raíz: FindFirstFileW no lo ve.
    const std::wstring root_name = normal.root_name().native();
    if (root_name.size() > 2 && is_separator(root_name[0]) && is_separator(root_name[1]) &&
        part != relative.end()) {
        existing /= *part;
        ++part;
    }
    for (; part != relative.end(); ++part) {
        const fs::path next = existing / *part;
        WIN32_FIND_DATAW data{};
        HANDLE find = ::FindFirstFileW(next.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            const DWORD code = ::GetLastError();
            // ERROR_DIRECTORY: el tramo anterior es un archivo, así que dentro no hay nada.
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ||
                code == ERROR_DIRECTORY) {
                break; // De aquí en adelante no existe.
            }
            error = windows_error(code);
            return {};
        }
        ::FindClose(find);
        if (is_refused_reparse(data.dwFileAttributes, data.dwReserved0)) {
            error = link_refused();
            return {};
        }
        existing = next;
    }

    // Abrirlo sigue las uniones (locales); una rota no se abre y da error.
    const UniqueHandle handle = open_handle(existing, 0, FILE_FLAG_BACKUP_SEMANTICS);
    if (!handle) {
        error = windows_error(::GetLastError());
        return {};
    }
    fs::path result{final_path(handle.get(), error)};
    if (error) {
        return {};
    }
    for (; part != relative.end(); ++part) {
        result /= *part;
    }
    return result;
}

bool ProjectRoot::same_component(const fs::path& a, const fs::path& b, bool ignore_case) {
    const std::wstring& left = a.native();
    const std::wstring& right = b.native();
    if (!ignore_case) {
        return left == right;
    }
    return ::CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()), right.c_str(),
                                  static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

std::optional<ProjectRoot::Identity> ProjectRoot::identity(const fs::path& target) {
    const UniqueHandle handle = open_handle(target, 0, FILE_FLAG_BACKUP_SEMANTICS);
    if (!handle) {
        return std::nullopt;
    }
    FILE_ID_INFO info{};
    if (::GetFileInformationByHandleEx(handle.get(), FileIdInfo, &info,
                                       static_cast<DWORD>(sizeof info)) != 0) {
        Identity id;
        id.volume = info.VolumeSerialNumber;
        std::memcpy(&id.high, info.FileId.Identifier, sizeof id.high);
        std::memcpy(&id.low, info.FileId.Identifier + sizeof id.high, sizeof id.low);
        return id;
    }
    // Sin FileIdInfo (FAT, algunos recursos de red): el índice de 64 bits.
    BY_HANDLE_FILE_INFORMATION basic{};
    if (::GetFileInformationByHandle(handle.get(), &basic) == 0) {
        return std::nullopt;
    }
    return Identity{basic.dwVolumeSerialNumber, 0,
                    (std::uint64_t{basic.nFileIndexHigh} << 32) | basic.nFileIndexLow};
}

fs::path ProjectRoot::from_utf8(std::string_view text) {
    return fs::path{utf8_to_utf16(text)};
}

std::string ProjectRoot::to_utf8(const fs::path& target) {
    return utf16_to_utf8(target.native());
}

ReadResult ProjectRoot::open_and_read(const fs::path& target, std::size_t max_bytes,
                                      std::string_view shown) const {
    // FILE_FLAG_OPEN_REPARSE_POINT: si el último tramo se volvió un enlace después de resolverlo,
    // se abre el enlace y no su destino (que podría ser \\servidor\x).
    const UniqueHandle file =
        open_handle(target, GENERIC_READ,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT |
                        FILE_FLAG_SEQUENTIAL_SCAN);
    if (!file) {
        return read_error(::GetLastError(), shown);
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (::GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo, &tag,
                                       static_cast<DWORD>(sizeof tag)) == 0) {
        return read_error(::GetLastError(), shown);
    }
    if ((tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return directory_error(shown);
    }
    if (is_refused_reparse(tag.FileAttributes, tag.ReparseTag)) {
        return PathError{PathErrorKind::ReadFailed,
                         "Path changed while it was being opened: " + std::string{shown}};
    }
    if (::GetFileType(file.get()) != FILE_TYPE_DISK) {
        return PathError{PathErrorKind::WrongType,
                         "Not a regular file (device or pipe): " + std::string{shown}};
    }

    // La ruta real de este handle, no la que se pidió: una unión cambiada entre resolver y abrir
    // se nota aquí.
    std::error_code error;
    const fs::path real{final_path(file.get(), error)};
    if (error) {
        return read_error(static_cast<DWORD>(error.value()), shown);
    }
    if (std::optional<PathError> problem = verify(real, shown)) {
        return *std::move(problem);
    }

    LARGE_INTEGER size{};
    const std::optional<std::int64_t> modified = modified_of(file.get());
    if (!modified || ::GetFileSizeEx(file.get(), &size) == 0) {
        return read_error(::GetLastError(), shown);
    }
    FileContent content;
    content.size = static_cast<std::uint64_t>(size.QuadPart);
    content.modified = *modified;
    // Un byte de más para saber si el archivo pasa del tope.
    const std::size_t limit = max_bytes < std::string::npos - 1 ? max_bytes + 1 : max_bytes;
    std::string& bytes = content.bytes;
    std::size_t used = 0;
    while (used < limit) {
        if (used == bytes.size()) {
            bytes.resize(std::min(limit, std::max<std::size_t>(64 * 1024, bytes.size() * 2)));
        }
        const DWORD want =
            static_cast<DWORD>(std::min<std::size_t>(bytes.size() - used, std::size_t{1} << 30));
        DWORD got = 0;
        if (::ReadFile(file.get(), bytes.data() + used, want, &got, nullptr) == 0) {
            return read_error(::GetLastError(), shown);
        }
        if (got == 0) {
            break;
        }
        used += got;
    }
    bytes.resize(used);
    if (bytes.size() > max_bytes) {
        bytes.resize(max_bytes);
        content.truncated = true;
    }
    return content;
}

WriteResult ProjectRoot::replace_or_create(const fs::path& target, std::string_view bytes,
                                           const std::optional<std::string_view>& expected,
                                           std::string_view shown, WriteTarget kind) const {
    if (std::optional<PathError> problem = check_name(target)) {
        return *std::move(problem);
    }
    const fs::path folder = target.parent_path();
    CreatedFolders created;
    std::vector<UniqueHandle> locks; // Hasta terminar: la carpeta no se puede mover.
    if (std::optional<PathError> problem =
            lock_folder(folder, expected ? nullptr : &created, shown, locks)) {
        return *std::move(problem);
    }
    // Otra vez, con las carpetas ya creadas y detenidas: la identidad también cuenta.
    if (std::optional<PathError> problem = kind == WriteTarget::Settings
                                               ? verify(target, shown)
                                               : verify_write(target, shown)) {
        return *std::move(problem);
    }
    UniqueHandle original;
    if (std::optional<PathError> problem = check_target(target, expected, shown, original)) {
        return *std::move(problem);
    }

    const fs::path temporary = folder / temporary_name();
    if (std::optional<PathError> problem = write_new_file(
            temporary, bytes,
            original ? read_dacl(original.get()) : std::vector<unsigned char>{}, shown)) {
        return *std::move(problem);
    }
    const TemporaryFile cleanup{temporary};
    // Ya cerrado: NTFS puede cambiar la fecha al cerrar el handle que escribió.
    std::optional<std::int64_t> modified;
    if (const UniqueHandle file =
            open_handle(temporary, FILE_READ_ATTRIBUTES, FILE_FLAG_OPEN_REPARSE_POINT)) {
        modified = modified_of(file.get());
    }
    if (!modified) {
        return write_error(::GetLastError(), shown);
    }

    const DWORD flags =
        MOVEFILE_WRITE_THROUGH | (expected ? DWORD{MOVEFILE_REPLACE_EXISTING} : DWORD{0});
    for (int attempt = 0;; ++attempt) {
        if (std::optional<PathError> problem = check_target(target, expected, shown, original)) {
            return *std::move(problem);
        }
        original.reset(); // Abierto, ni este proceso lo puede reemplazar.
        if (::MoveFileExW(temporary.c_str(), target.c_str(), flags) != 0) {
            return WrittenFile{*modified, created.keep()};
        }
        const DWORD code = ::GetLastError();
        if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS) {
            return exists_error(shown);
        }
        if ((code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION) ||
            attempt == kMoveRetries) {
            return write_error(code, shown);
        }
        ::Sleep(kMoveRetryDelayMs);
    }
}

std::optional<PathError> ProjectRoot::remove_verified(const fs::path& target,
                                                      std::string_view expected,
                                                      std::string_view shown) const {
    if (std::optional<PathError> problem = check_name(target)) {
        return problem;
    }
    // Sin FILE_SHARE_WRITE y borrado por este mismo handle: no hay un instante en medio.
    const UniqueHandle file = open_handle(target, GENERIC_READ | DELETE,
                                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                          FILE_SHARE_READ | FILE_SHARE_DELETE);
    if (!file) {
        const DWORD code = ::GetLastError();
        return is_missing(code) ? changed_error(shown) : write_error(code, shown);
    }
    if (std::optional<PathError> problem =
            check_open_file(file.get(), target, expected, shown)) {
        return problem;
    }
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (::SetFileInformationByHandle(file.get(), FileDispositionInfo, &disposition,
                                     static_cast<DWORD>(sizeof disposition)) == 0) {
        return write_error(::GetLastError(), shown);
    }
    return std::nullopt;
}

bool ProjectRoot::remove_folder(const fs::path& target) {
    // Por el handle que se comprobó: una unión puesta en su lugar no se sigue.
    const UniqueHandle folder =
        open_handle(target, DELETE | FILE_READ_ATTRIBUTES,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (check_name(target) || !folder ||
        ::GetFileInformationByHandleEx(folder.get(), FileAttributeTagInfo, &tag,
                                       static_cast<DWORD>(sizeof tag)) == 0 ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 || is_link(tag) ||
        !is_at(folder.get(), target)) {
        return false;
    }
    FILE_DISPOSITION_INFO disposition{TRUE}; // Con algo dentro, falla.
    return ::SetFileInformationByHandle(folder.get(), FileDispositionInfo, &disposition,
                                        static_cast<DWORD>(sizeof disposition)) != 0;
}

} // namespace chatbot::code
