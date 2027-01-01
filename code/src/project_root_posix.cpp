// ProjectRoot en POSIX (CMake elige este archivo o project_root_windows.cpp): las rutas son
// bytes y los nombres distinguen mayúsculas.

#include "chatbot/code/project_root.h"

#include "project_root_internal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace chatbot::code {

namespace fs = std::filesystem;

namespace {

/// Cierra el descriptor al salir del ámbito.
class UniqueFd {
public:
    explicit UniqueFd(int fd) : fd_(fd) {}
    ~UniqueFd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    [[nodiscard]] int get() const { return fd_; }

private:
    int fd_;
};

PathError read_error(int code, std::string_view shown) {
    std::string reason = "Cannot read file: ";
    if (code == ENOENT || code == ENOTDIR) {
        reason = "File not found: ";
    } else if (code == EACCES || code == EPERM) {
        reason = "Permission denied: ";
    } else if (code == ELOOP) {
        // O_NOFOLLOW: el último tramo se volvió un enlace después de resolverlo.
        reason = "Path changed while it was being opened: ";
    }
    return PathError{PathErrorKind::ReadFailed, reason + std::string{shown}};
}

PathError write_error(int code, std::string_view shown) {
    std::string reason = "Cannot write file: ";
    if (code == EACCES || code == EPERM) {
        reason = "Permission denied: ";
    } else if (code == EROFS) {
        reason = "Read-only file system: ";
    } else if (code == ENOSPC || code == EDQUOT) {
        reason = "No space left on the device: ";
    } else if (code == ENAMETOOLONG) {
        reason = "File name too long: ";
    } else if (code == ENOTDIR) {
        reason = "A parent of this path is not a directory: ";
    } else if (code == ELOOP) {
        reason = "Path changed while it was being opened: ";
    }
    return PathError{PathErrorKind::WriteFailed, reason + std::string{shown}};
}

PathError not_regular_error(std::string_view shown) {
    return PathError{PathErrorKind::WrongType,
                     "Not a regular file (device, FIFO or socket): " + std::string{shown}};
}

std::int64_t modified_of(const struct stat& info) {
    return static_cast<std::int64_t>(info.st_mtim.tv_sec) * 1'000'000'000 +
           static_cast<std::int64_t>(info.st_mtim.tv_nsec);
}

/// Las carpetas que creó open_folder. Si la escritura falla, al salir del ámbito se borran (solo
/// si siguen vacías); con keep(), se quedan.
class CreatedFolders {
public:
    CreatedFolders() = default;
    ~CreatedFolders() {
        for (auto folder = folders_.rbegin(); folder != folders_.rend(); ++folder) {
            ::unlinkat(folder->parent.get(), folder->path.filename().c_str(), AT_REMOVEDIR);
        }
    }
    CreatedFolders(const CreatedFolders&) = delete;
    CreatedFolders& operator=(const CreatedFolders&) = delete;

    void add(int parent, fs::path path) {
        folders_.push_back({UniqueFd{::fcntl(parent, F_DUPFD_CLOEXEC, 0)}, std::move(path)});
    }
    /// Sus rutas, de afuera hacia adentro.
    [[nodiscard]] std::vector<fs::path> keep() {
        std::vector<fs::path> paths;
        for (Folder& folder : folders_) {
            paths.push_back(std::move(folder.path));
        }
        folders_.clear();
        return paths;
    }

private:
    struct Folder {
        UniqueFd parent;
        fs::path path;
    };
    std::vector<Folder> folders_;
};

/// Abre la carpeta folder (canónica) tramo por tramo desde "/", sin seguir ningún enlace: lo que se
/// abra o cree con este descriptor queda exactamente ahí, aunque cambien la ruta después. Con
/// created, crea los tramos que falten y los anota. Si falla, el descriptor es -1 y code es el errno (ELOOP: un
/// tramo es un enlace). O_PATH: basta con poder atravesar cada carpeta, no listarla.
UniqueFd open_folder(const fs::path& folder, CreatedFolders* created, int& code) {
    constexpr int flags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    UniqueFd current{::open("/", flags)};
    code = errno;
    fs::path walked = "/";
    for (const fs::path& part : folder.relative_path()) {
        if (current.get() < 0) {
            break;
        }
        if (part == "." || part == "..") {
            code = EINVAL; // No la devolvió resolve.
            return UniqueFd{-1};
        }
        walked /= part;
        UniqueFd next{::openat(current.get(), part.c_str(), flags)};
        code = errno;
        if (next.get() < 0 && code == ENOENT && created != nullptr) {
            if (::mkdirat(current.get(), part.c_str(), 0777) == 0) {
                created->add(current.get(), walked);
            } else if (errno != EEXIST) { // EEXIST: alguien la creó a la vez; se abre igual.
                code = errno;
                return UniqueFd{-1};
            }
            next = UniqueFd{::openat(current.get(), part.c_str(), flags)};
            code = errno;
        }
        struct stat info {};
        if (next.get() < 0 && code == ENOTDIR &&
            ::fstatat(current.get(), part.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISLNK(info.st_mode)) {
            code = ELOOP;
        }
        current = std::move(next);
    }
    return current;
}

/// true si la ruta real de folder es expected: nadie la movió con todo y lo que tiene dentro. Sin
/// /proc no se puede saber y cuenta como que sí.
bool is_at(int folder, const fs::path& expected) {
    std::error_code error;
    const fs::path real = fs::read_symlink("/proc/self/fd/" + std::to_string(folder), error);
    return error || real == expected;
}

/// Lee de file mientras coincida con expected; true si tiene exactamente esos bytes.
bool has_bytes(int file, std::string_view expected) {
    std::vector<char> buffer(std::size_t{64} * 1024);
    while (true) {
        const ssize_t got = ::read(file, buffer.data(), buffer.size());
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        const std::string_view piece{buffer.data(), static_cast<std::size_t>(got)};
        if (piece.empty()) {
            return expected.empty();
        }
        if (!expected.starts_with(piece)) {
            return false;
        }
        expected.remove_prefix(piece.size());
    }
}

/// nullopt si name, en folder, sigue como se esperaba: con expected, un archivo normal con esos
/// bytes y con permiso para escribirlo, que queda abierto en file; sin expected, que no exista.
std::optional<PathError> check_target(int folder, const std::string& name,
                                      const std::optional<std::string_view>& expected,
                                      std::string_view shown, UniqueFd& file) {
    struct stat info {};
    if (::fstatat(folder, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno != ENOENT) {
            return write_error(errno, shown);
        }
        return expected ? std::optional{changed_error(shown)} : std::nullopt;
    }
    if (S_ISDIR(info.st_mode)) {
        return directory_error(shown);
    }
    if (!expected) {
        return exists_error(shown);
    }
    if (S_ISLNK(info.st_mode)) {
        return changed_error(shown);
    }
    if (!S_ISREG(info.st_mode)) {
        return not_regular_error(shown);
    }
    // Renombrar encima solo pide permiso en la carpeta: el del archivo se mira aparte.
    if (::faccessat(folder, name.c_str(), W_OK, 0) != 0) {
        if (errno == EACCES) {
            return PathError{PathErrorKind::WriteFailed,
                             "File is read-only: " + std::string{shown}};
        }
        return write_error(errno, shown);
    }
    file = UniqueFd{
        ::openat(folder, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    if (file.get() < 0) {
        return errno == ELOOP || errno == ENOENT ? changed_error(shown) : write_error(errno, shown);
    }
    // Otra vez, sobre el descriptor: entre fstatat y openat pudo volverse otra cosa.
    if (::fstat(file.get(), &info) != 0 || !S_ISREG(info.st_mode) ||
        static_cast<std::uint64_t>(info.st_size) != expected->size() ||
        !has_bytes(file.get(), *expected)) {
        return changed_error(shown);
    }
    return std::nullopt;
}

/// Le da a file (nuevo, 0600) el grupo, la ACL y los permisos de original, para que lo puedan usar
/// los mismos. Si el grupo o la ACL no se pueden copiar, deja solo los permisos del dueño: nunca
/// amplía quién lo lee.
bool copy_access(int original, int file) {
    struct stat info {};
    struct stat own {};
    if (::fstat(original, &info) != 0 || ::fstat(file, &own) != 0) {
        return false;
    }
    constexpr const char* kAcl = "system.posix_acl_access";
    bool same = own.st_gid == info.st_gid ||
                ::fchown(file, static_cast<uid_t>(-1), info.st_gid) == 0;
    std::vector<char> acl(64 * 1024); // XATTR_SIZE_MAX.
    const ssize_t size = ::fgetxattr(original, kAcl, acl.data(), acl.size());
    if (size > 0) {
        same = ::fsetxattr(file, kAcl, acl.data(), static_cast<std::size_t>(size), 0) == 0 && same;
    } else if (errno == ENODATA) {
        // La carpeta pudo darle a file su ACL por defecto, que original no tiene.
        same = (::fremovexattr(file, kAcl) == 0 || errno == ENODATA) && same;
    } else if (errno != ENOTSUP) {
        same = false;
    }
    return ::fchmod(file, info.st_mode & (same ? 0777U : 0700U)) == 0;
}

/// Borra el temporal al salir del ámbito. Ya renombrado, su nombre no existe y no borra nada.
class TemporaryFile {
public:
    TemporaryFile(int folder, std::string name) : folder_(folder), name_(std::move(name)) {}
    ~TemporaryFile() { ::unlinkat(folder_, name_.c_str(), 0); }
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;

private:
    int folder_;
    std::string name_;
};

bool write_all(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const ssize_t written = ::write(fd, bytes.data(), bytes.size());
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        bytes.remove_prefix(static_cast<std::size_t>(written));
    }
    return true;
}

/// Renombra from a to en la misma carpeta sin reemplazar: EEXIST si to ya existe.
bool rename_new(int folder, const std::string& from, const std::string& to) {
    if (::renameat2(folder, from.c_str(), folder, to.c_str(), RENAME_NOREPLACE) == 0) {
        return true;
    }
    // EINVAL: el sistema de archivos no lo tiene (NFS); ahí un enlace duro tampoco reemplaza (el
    // nombre temporal lo quita TemporaryFile).
    return (errno == EINVAL || errno == ENOSYS) &&
           ::linkat(folder, from.c_str(), folder, to.c_str(), 0) == 0;
}

/// La carpeta a disco, para que el cambio de nombre aguante un apagón. Si no se puede, el archivo
/// ya quedó escrito: no es un error.
void sync_folder(int folder) {
    const UniqueFd readable{::openat(folder, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (readable.get() >= 0) {
        ::fsync(readable.get());
    }
}

} // namespace

fs::path ProjectRoot::canonical(const fs::path& absolute, std::error_code& error) {
    return fs::weakly_canonical(absolute, error);
}

bool ProjectRoot::same_component(const fs::path& a, const fs::path& b, bool ignore_case) {
    const std::string& left = a.native();
    const std::string& right = b.native();
    const auto lower = [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return std::equal(left.begin(), left.end(), right.begin(), right.end(),
                      [&lower, ignore_case](char x, char y) {
                          return x == y || (ignore_case && lower(x) == lower(y));
                      });
}

std::optional<ProjectRoot::Identity> ProjectRoot::identity(const fs::path& target) {
    struct stat info {};
    if (::stat(target.c_str(), &info) != 0) {
        return std::nullopt;
    }
    return Identity{static_cast<std::uint64_t>(info.st_dev), 0,
                    static_cast<std::uint64_t>(info.st_ino)};
}

fs::path ProjectRoot::from_utf8(std::string_view text) {
    return fs::path{std::string{text}};
}

std::string ProjectRoot::to_utf8(const fs::path& target) {
    return target.native();
}

ReadResult ProjectRoot::open_and_read(const fs::path& target, std::size_t max_bytes,
                                      std::string_view shown) const {
    // O_NONBLOCK: abrir una FIFO no espera a quien escriba (después se rechaza por no ser un
    // archivo normal).
    const UniqueFd file{
        ::open(target.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    if (file.get() < 0) {
        return read_error(errno, shown);
    }
    struct stat info {};
    if (::fstat(file.get(), &info) != 0) {
        return read_error(errno, shown);
    }
    if (S_ISDIR(info.st_mode)) {
        return directory_error(shown);
    }
    if (!S_ISREG(info.st_mode)) {
        return not_regular_error(shown);
    }

    // La ruta real de este descriptor, no la que se pidió: un enlace cambiado entre resolver y
    // abrir (en cualquier tramo) se nota aquí.
    std::error_code error;
    const fs::path real = fs::read_symlink("/proc/self/fd/" + std::to_string(file.get()), error);
    if (!error) {
        if (std::optional<PathError> problem = verify(real, shown)) {
            return *std::move(problem);
        }
    } else {
        // Sin /proc: la ruta resuelta tiene que seguir llevando a este mismo archivo.
        struct stat again {};
        if (::stat(target.c_str(), &again) != 0 || again.st_dev != info.st_dev ||
            again.st_ino != info.st_ino) {
            return read_error(ELOOP, shown);
        }
    }

    FileContent content;
    content.size = static_cast<std::uint64_t>(info.st_size);
    content.modified = modified_of(info);
    // Un byte de más para saber si el archivo pasa del tope.
    const std::size_t limit = max_bytes < std::string::npos - 1 ? max_bytes + 1 : max_bytes;
    std::string& bytes = content.bytes;
    std::size_t used = 0;
    while (used < limit) {
        if (used == bytes.size()) {
            bytes.resize(std::min(limit, std::max<std::size_t>(64 * 1024, bytes.size() * 2)));
        }
        const ssize_t got = ::read(file.get(), bytes.data() + used, bytes.size() - used);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return read_error(errno, shown);
        }
        if (got == 0) {
            break;
        }
        used += static_cast<std::size_t>(got);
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
    int code = 0;
    const fs::path parent = target.parent_path();
    CreatedFolders created;
    const UniqueFd folder = open_folder(parent, expected ? nullptr : &created, code);
    if (folder.get() < 0) {
        return expected && code == ENOENT ? changed_error(shown) : write_error(code, shown);
    }
    const std::string name = target.filename().native();
    UniqueFd original{-1};
    if (std::optional<PathError> problem =
            check_target(folder.get(), name, expected, shown, original)) {
        return *std::move(problem);
    }

    // Un archivo que se reemplaza puede ser privado: el temporal lo es hasta tener sus permisos.
    const std::string temporary = temporary_name();
    const UniqueFd file{::openat(folder.get(), temporary.c_str(),
                                 O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                                 expected ? 0600 : 0666)};
    if (file.get() < 0) {
        return write_error(errno, shown);
    }
    const TemporaryFile cleanup{folder.get(), temporary};
    struct stat written {};
    if (!write_all(file.get(), bytes) || (expected && !copy_access(original.get(), file.get())) ||
        ::fsync(file.get()) != 0 || ::fstat(file.get(), &written) != 0) {
        return write_error(errno, shown);
    }

    // Lo último antes de reemplazar: el archivo sigue igual, la carpeta abierta sigue en su ruta y
    // esa ruta, ya con las carpetas creadas, sigue dentro de la raíz y sin proteger.
    if (std::optional<PathError> problem =
            check_target(folder.get(), name, expected, shown, original)) {
        return *std::move(problem);
    }
    if (!is_at(folder.get(), parent)) {
        return moved_error(shown);
    }
    if (std::optional<PathError> problem = kind == WriteTarget::Settings
                                               ? verify(target, shown)
                                               : verify_write(target, shown)) {
        return *std::move(problem);
    }
    if (expected) {
        if (::renameat(folder.get(), temporary.c_str(), folder.get(), name.c_str()) != 0) {
            return write_error(errno, shown);
        }
    } else if (!rename_new(folder.get(), temporary, name)) {
        return errno == EEXIST ? exists_error(shown) : write_error(errno, shown);
    }
    sync_folder(folder.get());
    return WrittenFile{modified_of(written), created.keep()};
}

std::optional<PathError> ProjectRoot::remove_verified(const fs::path& target,
                                                      std::string_view expected,
                                                      std::string_view shown) const {
    int code = 0;
    const UniqueFd folder = open_folder(target.parent_path(), nullptr, code);
    if (folder.get() < 0) {
        return code == ENOENT ? changed_error(shown) : write_error(code, shown);
    }
    const std::string name = target.filename().native();
    UniqueFd original{-1};
    if (std::optional<PathError> problem =
            check_target(folder.get(), name, expected, shown, original)) {
        return problem;
    }
    if (!is_at(folder.get(), target.parent_path())) {
        return moved_error(shown);
    }
    if (::unlinkat(folder.get(), name.c_str(), 0) != 0) {
        return write_error(errno, shown);
    }
    sync_folder(folder.get());
    return std::nullopt;
}

bool ProjectRoot::remove_folder(const fs::path& target) {
    int code = 0;
    const UniqueFd parent = open_folder(target.parent_path(), nullptr, code);
    return parent.get() >= 0 && is_at(parent.get(), target.parent_path()) &&
           ::unlinkat(parent.get(), target.filename().c_str(), AT_REMOVEDIR) == 0;
}

} // namespace chatbot::code
