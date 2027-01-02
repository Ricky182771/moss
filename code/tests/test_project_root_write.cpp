// Escribir y borrar (write_file, remove_file y remove_empty_folder de project_root.h), en carpetas
// temporales. Con uniones y DACL: test_project_root_windows.cpp.

#include "project_root_fixture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#ifndef _WIN32
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <csignal>
#endif

using namespace project_root_test;

namespace {

PathErrorKind remove_failure(const ProjectRoot& root, const fs::path& path,
                             std::string_view expected) {
    const std::optional<PathError> error = root.remove_file(path, expected);
    REQUIRE(error.has_value());
    return error->kind;
}

} // namespace

TEST_CASE("write_file: crea un archivo y lo reemplaza", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    const fs::path file = resolved(root, "src/nuevo.txt");

    const WrittenFile first = written(root.write_file(file, "uno", std::nullopt));
    CHECK(first.created_folders.empty());
    CHECK(read_ok(root, file, 100).bytes == "uno");
    CHECK(read_ok(root, file, 100).modified == first.modified);

    const WrittenFile second = written(root.write_file(file, "dos más", "uno"));
    CHECK(read_ok(root, file, 100).modified == second.modified);
    const std::string binary{"a\0\r\n\xFF", 5}; // Bytes tal cual, sin traducir.
    written(root.write_file(file, binary, "dos más"));
    CHECK(disk(file) == binary);
    written(root.write_file(file, "", binary));
    CHECK(disk(file).empty());
    written(root.write_file(file, "x", ""));
    CHECK(names_in(project.proy / "src") == std::vector<std::string>{"a.txt", "nuevo.txt"});
}

TEST_CASE("write_file: crea las carpetas que faltan y dice cuáles", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    const WrittenFile file =
        written(root.write_file(resolved(root, "src/dos tres/ñandú/canción.md"), "x", std::nullopt));
    CHECK(disk(project.proy / "src" / "dos tres" / from_utf8("ñandú") / from_utf8("canción.md")) ==
          "x");
    CHECK(file.created_folders ==
          std::vector<fs::path>{root.path() / "src" / "dos tres",
                                root.path() / "src" / "dos tres" / from_utf8("ñandú")});

    written(root.write_file(resolved(root, "nada/../otra/b.txt"), "b", std::nullopt));
    CHECK(disk(project.proy / "otra" / "b.txt") == "b");
    CHECK_FALSE(fs::exists(project.proy / "nada"));

    CHECK(failure_kind(root, "nada/../../fuera/x.txt") == PathErrorKind::Outside);
    CHECK(failure_kind(root, utf8(project.outside / "x.txt")) == PathErrorKind::Outside);
    // Un archivo en medio de la ruta no es una carpeta.
    CHECK(failure(root.write_file(root.path() / "src" / "a.txt" / "b.txt", "x", std::nullopt))
              .kind == PathErrorKind::WriteFailed);
    CHECK(disk(project.proy / "src" / "a.txt") == "a");
    // Una ruta con ".." que no pasó por resolve no sale de la raíz.
    CHECK(std::holds_alternative<PathError>(
        root.write_file(root.path() / ".." / "fuera" / "x.txt", "x", std::nullopt)));
    CHECK(names_in(project.outside) == std::vector<std::string>{"secreto.txt"});
}

TEST_CASE("write_file: no pisa un archivo que no se esperaba", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    const fs::path file = resolved(root, "src/a.txt");
    const PathError error = failure(root.write_file(file, "pisado", std::nullopt));
    CHECK(error.kind == PathErrorKind::AlreadyExists);
    CHECK(error.message == "The file already exists; read it before changing it: src/a.txt");
    CHECK(disk(file) == "a");
    CHECK(failure(root.write_file(root.path() / "src", "x", std::nullopt)).kind ==
          PathErrorKind::WrongType);
    CHECK(names_in(project.proy / "src") == std::vector<std::string>{"a.txt"});
    CHECK(names_in(project.proy) == std::vector<std::string>{"src"});
}

TEST_CASE("write_file: si varios crean el mismo archivo, solo uno lo logra", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    fs::create_directories(project.proy / "c");
    for (int round = 0; round < 20; ++round) {
        const fs::path file = root.path() / "c" / (std::to_string(round) + ".txt");
        std::vector<std::optional<WriteResult>> results(4);
        std::vector<std::thread> threads;
        for (std::size_t i = 0; i < results.size(); ++i) {
            threads.emplace_back([&root, &file, &results, i] {
                results[i] = root.write_file(file, std::to_string(i), std::nullopt);
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        std::size_t winners = 0;
        for (std::size_t i = 0; i < results.size(); ++i) {
            REQUIRE(results[i].has_value());
            if (std::holds_alternative<WrittenFile>(*results[i])) {
                ++winners;
                CHECK(disk(file) == std::to_string(i));
            } else {
                CHECK(failure(*results[i]).kind == PathErrorKind::AlreadyExists);
            }
        }
        CHECK(winners == 1);
    }
    CHECK(names_in(project.proy / "c").size() == 20); // Ningún temporal.
}

TEST_CASE("write_file y remove_file: el archivo cambió desde que se leyó", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    const fs::path file = resolved(root, "src/a.txt");
    const auto check_changed = [&] {
        const PathError error = failure(root.write_file(file, "modelo", "a"));
        CHECK(error.kind == PathErrorKind::Changed);
        CHECK(error.message == "The file changed since you read it; read it again: src/a.txt");
        CHECK(remove_failure(root, file, "a") == PathErrorKind::Changed);
    };
    SECTION("otro tamaño") {
        write_file(file, "ab");
        check_changed();
        CHECK(disk(file) == "ab");
    }
    SECTION("mismo tamaño y misma fecha") {
        const fs::file_time_type before = fs::last_write_time(file);
        write_file(file, "b");
        fs::last_write_time(file, before);
        check_changed();
        CHECK(disk(file) == "b");
    }
    SECTION("ya no existe") {
        fs::remove(file);
        check_changed();
        CHECK_FALSE(fs::exists(file));
        fs::remove(project.proy / "src"); // Ni su carpeta: no se vuelve a crear.
        check_changed();
        CHECK_FALSE(fs::exists(project.proy / "src"));
        return;
    }
    SECTION("ahora es una carpeta") {
        fs::remove(file);
        fs::create_directories(file);
        CHECK(failure(root.write_file(file, "x", "a")).kind == PathErrorKind::WrongType);
        CHECK(remove_failure(root, file, "a") == PathErrorKind::WrongType);
        CHECK(fs::is_directory(file));
    }
    CHECK(names_in(project.proy / "src") == std::vector<std::string>{"a.txt"});
}

TEST_CASE("remove_file y remove_empty_folder: solo lo que sigue igual y lo vacío",
          "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    const fs::path file = resolved(root, "nueva/b.txt");
    written(root.write_file(file, "b", std::nullopt));
    CHECK_FALSE(root.remove_empty_folder(file.parent_path()));
    CHECK_FALSE(root.remove_empty_folder(file)); // Un archivo no es una carpeta.
    CHECK_FALSE(root.remove_file(file, "b").has_value());
    CHECK(names_in(project.proy / "nueva").empty());
    CHECK(root.remove_empty_folder(file.parent_path()));
    CHECK_FALSE(fs::exists(project.proy / "nueva"));
    CHECK_FALSE(root.remove_empty_folder(file.parent_path()));

    CHECK(remove_failure(root, project.outside / "secreto.txt", "secreto") ==
          PathErrorKind::Outside);
    fs::create_directories(project.outside / "vacia");
    CHECK_FALSE(root.remove_empty_folder(project.outside / "vacia"));
    CHECK_FALSE(root.remove_empty_folder(root.path()));
    CHECK(names_in(project.outside) == std::vector<std::string>{"secreto.txt", "vacia"});
}

TEST_CASE("write_file: .git y .moss están protegidos en cualquier nivel", "[project_root]") {
    const Project project;
    fs::create_directories(project.proy / ".git" / "hooks");
    fs::create_directories(project.proy / "sub");
    write_file(project.proy / ".git" / "config", "[core]\n");
    write_file(project.proy / "sub" / ".git", "gitdir: ../.git/modules/sub\n"); // Submódulo.
    const ProjectRoot root = open_root(project.proy);
    for (const char* request :
         {".git/config", ".git/hooks/pre-commit", ".git", "src/../.git/config", "sub/.git",
          "sub/.git/x", ".moss/settings.json", "src/.moss/settings.local.json", ".moss",
          ".GIT/config", ".Moss/settings.json", "HEAD", "sub/head"}) {
        INFO(request);
        const fs::path path = resolved(root, request);
        const std::optional<PathError> denied = root.check_writable(path);
        REQUIRE(denied.has_value());
        CHECK(denied->kind == PathErrorKind::Protected);
        CHECK(failure(root.write_file(path, "x", std::nullopt)).kind == PathErrorKind::Protected);
        CHECK(failure(root.write_file(path, "x", "[core]\n")).kind == PathErrorKind::Protected);
        CHECK(remove_failure(root, path, "[core]\n") == PathErrorKind::Protected);
        CHECK_FALSE(root.remove_empty_folder(path));
    }
    CHECK(root.check_writable(resolved(root, ".git/config"))->message ==
          "Path is protected (.git is never written, in any mode): .git/config");
    // Leer sí, y los nombres parecidos no son esos.
    CHECK(read_ok(root, resolved(root, ".git/config"), 100).bytes == "[core]\n");
    for (const char* request : {".gitignore", ".github/a.yml", "git/x", "a.git/x", ".mossy"}) {
        INFO(request);
        CHECK_FALSE(root.check_writable(resolved(root, request)).has_value());
        written(root.write_file(resolved(root, request), "x", std::nullopt));
    }
    CHECK(disk(project.proy / ".git" / "config") == "[core]\n");
    CHECK(names_in(project.proy / ".git") == std::vector<std::string>{"config", "hooks"});
    CHECK_FALSE(fs::exists(project.proy / ".moss"));
    CHECK_FALSE(fs::exists(project.proy / "src" / ".moss"));
}

TEST_CASE("write_file: un enlace hacia .git o .moss también está protegido", "[project_root]") {
    const Project project;
    fs::create_directories(project.proy / ".git");
    symlink_or_skip(project.proy / ".git", project.proy / "normal");
    const ProjectRoot root = open_root(project.proy);
    const fs::path path = resolved(root, "normal/config");
    CHECK(failure(root.write_file(path, "x", std::nullopt)).kind == PathErrorKind::Protected);
    CHECK(names_in(project.proy / ".git").empty());

    // La carpeta se cambia por el enlace después de resolver.
    const fs::path swapped = resolved(root, "src/nuevo.txt");
    fs::rename(project.proy / "src", project.proy / "vieja");
    symlink_or_skip(project.proy / ".git", project.proy / "src");
    // "src" ya es la misma carpeta que .git: se niega por identidad, antes de abrir nada.
    CHECK(failure(root.write_file(swapped, "x", std::nullopt)).kind == PathErrorKind::Protected);
    CHECK(names_in(project.proy / ".git").empty());
}

TEST_CASE("write_file: enlaces puestos después de resolver", "[project_root]") {
    const Project project;
    for (const char* dir : {"d-fuera", "d-moss"}) {
        fs::create_directories(project.proy / dir);
    }
    write_file(project.proy / "d-fuera" / "secreto.txt", "secreto");
    const ProjectRoot root = open_root(project.proy, {project.moss});
    const fs::path last = resolved(root, "src/a.txt");
    const fs::path new_last = resolved(root, "src/nuevo.txt");
    const fs::path through = resolved(root, "d-fuera/secreto.txt");
    const fs::path new_through = resolved(root, "d-fuera/sub/nuevo.txt");
    const fs::path moss = resolved(root, "d-moss/credentials.json");

    fs::remove(project.proy / "src" / "a.txt");
    symlink_or_skip(project.outside / "secreto.txt", project.proy / "src" / "a.txt");
    // Roto: abrirlo para escribir crearía su destino.
    symlink_or_skip(project.outside / "creado.txt", project.proy / "src" / "nuevo.txt");
    fs::rename(project.proy / "d-fuera", project.proy / "vieja");
    symlink_or_skip(project.outside, project.proy / "d-fuera");
    fs::remove(project.proy / "d-moss");
    symlink_or_skip(project.moss, project.proy / "d-moss");

    CHECK(failure(root.write_file(last, "x", "secreto")).kind == PathErrorKind::Changed);
    CHECK(failure(root.write_file(new_last, "x", std::nullopt)).kind ==
          PathErrorKind::AlreadyExists);
    // El archivo de fuera tiene los bytes esperados: solo la ruta lo delata.
    const PathError swapped = failure(root.write_file(through, "x", "secreto"));
    CHECK(swapped.kind == PathErrorKind::WriteFailed);
    CHECK(swapped.message == "Path changed while it was being opened: d-fuera/secreto.txt");
    CHECK(failure(root.write_file(new_through, "x", std::nullopt)).kind ==
          PathErrorKind::WriteFailed);
    CHECK(failure(root.write_file(moss, "x", std::nullopt)).kind == PathErrorKind::Blocked);
    CHECK(remove_failure(root, through, "secreto") == PathErrorKind::WriteFailed);
    CHECK(remove_failure(root, last, "secreto") == PathErrorKind::Changed);
    fs::create_directories(project.outside / "sub");
    CHECK_FALSE(root.remove_empty_folder(new_through.parent_path()));

    // Nada cambió fuera ni en la carpeta de Moss, y no quedó ningún temporal.
    CHECK(names_in(project.outside) == std::vector<std::string>{"secreto.txt", "sub"});
    CHECK(disk(project.outside / "secreto.txt") == "secreto");
    CHECK(names_in(project.moss) == std::vector<std::string>{"credentials.json"});
    CHECK(names_in(project.proy / "src") == std::vector<std::string>{"a.txt", "nuevo.txt"});
}

TEST_CASE("write_file: archivos con nombres de temporal plantados no se tocan",
          "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    symlink_or_skip(project.outside / "secreto.txt", project.proy / "src" / "a.txt.tmp");
    written(root.write_file(resolved(root, "src/a.txt"), "nuevo", "a"));
    CHECK(disk(project.outside / "secreto.txt") == "secreto");
    CHECK(fs::is_symlink(project.proy / "src" / "a.txt.tmp"));
}

TEST_CASE("write_file y remove_file: la carpeta de Moss, también si no existe todavía",
          "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy, {project.proy / "datos", project.moss});
    for (const fs::path& file :
         {root.path() / "datos" / "config.json", root.path() / "datos", root.path() / "DATOS" / "x",
          project.moss / "config.json", project.moss / "credentials.json"}) {
        INFO(utf8(file));
        CHECK(failure(root.write_file(file, "{}", std::nullopt)).kind == PathErrorKind::Blocked);
        CHECK(remove_failure(root, file, "{}") == PathErrorKind::Blocked);
    }
    CHECK(names_in(project.proy) == std::vector<std::string>{"src"});
    CHECK(names_in(project.moss) == std::vector<std::string>{"credentials.json"});
}

#ifndef _WIN32
TEST_CASE("write_file: conserva los permisos y usa la umask en lo nuevo", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    const auto mode = [](const fs::path& path) {
        struct stat info {};
        REQUIRE(::stat(path.c_str(), &info) == 0);
        return info.st_mode & 07777U;
    };
    const fs::path file = resolved(root, "src/a.txt");
    for (const mode_t wanted : {0755U, 0600U, 0666U}) {
        REQUIRE(::chmod(file.c_str(), wanted) == 0);
        written(root.write_file(file, "a", "a"));
        CHECK(mode(file) == wanted);
    }
    const mode_t previous = ::umask(027);
    const WriteResult created =
        root.write_file(root.path() / "dir" / "nuevo.txt", "x", std::nullopt);
    ::umask(previous);
    written(created);
    CHECK(mode(root.path() / "dir") == 0750U);
    CHECK(mode(root.path() / "dir" / "nuevo.txt") == 0640U);
}

TEST_CASE("write_file: reemplazar no amplía quién puede leer", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    const fs::path file = resolved(root, "src/a.txt");
    REQUIRE(::chmod(file.c_str(), 0640) == 0);
    // ACL en binario (linux/posix_acl_xattr.h): versión 2 y entradas {tipo, permisos, id}.
    const auto acl_with = [](unsigned short named) {
        struct Entry {
            unsigned short tag;
            unsigned short permissions;
            unsigned int id;
        };
        constexpr unsigned int none = 0xFFFFFFFFU;
        const std::vector<Entry> entries{{0x01, 6, none}, {0x02, named, 12345}, {0x04, 0, none},
                                         {0x10, 6, none}, {0x20, 0, none}};
        std::string bytes{"\x02\0\0\0", 4};
        bytes.append(reinterpret_cast<const char*>(entries.data()),
                     entries.size() * sizeof(Entry));
        return bytes;
    };
    const auto acl_of = [](const fs::path& path) {
        std::string bytes(4096, '\0');
        const ssize_t size =
            ::getxattr(path.c_str(), "system.posix_acl_access", bytes.data(), bytes.size());
        bytes.resize(size > 0 ? static_cast<std::size_t>(size) : 0);
        return bytes;
    };
    const std::string acl = acl_with(6);
    if (::setxattr(file.c_str(), "system.posix_acl_access", acl.data(), acl.size(), 0) != 0) {
        SKIP("sin ACL en este sistema de archivos");
    }
    const std::string before = acl_of(file);
    REQUIRE_FALSE(before.empty());
    written(root.write_file(file, "b", "a"));
    CHECK(acl_of(file) == before);

    // Un archivo sin ACL en una carpeta con ACL por defecto no la gana al reemplazarlo.
    const fs::path plain = resolved(root, "src/b.txt");
    write_file(plain, "b");
    REQUIRE(::chmod(plain.c_str(), 0640) == 0);
    REQUIRE(::setxattr((project.proy / "src").c_str(), "system.posix_acl_default", acl.data(),
                       acl.size(), 0) == 0);
    written(root.write_file(plain, "c", "b"));
    CHECK(acl_of(plain).empty());
}

TEST_CASE("write_file: solo lectura, carpeta sin permiso y FIFO", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    const fs::path fifo = root.path() / "tubo";
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
    CHECK(failure(root.write_file(fifo, "x", "")).kind == PathErrorKind::WrongType);
    CHECK(remove_failure(root, fifo, "") == PathErrorKind::WrongType);

    if (::geteuid() == 0) {
        SKIP("root puede escribir en todo");
    }
    const fs::path file = resolved(root, "src/a.txt");
    REQUIRE(::chmod(file.c_str(), 0444) == 0);
    const PathError read_only = failure(root.write_file(file, "x", "a"));
    CHECK(read_only.kind == PathErrorKind::WriteFailed);
    CHECK(read_only.message == "File is read-only: src/a.txt");
    CHECK(remove_failure(root, file, "a") == PathErrorKind::WriteFailed);
    REQUIRE(::chmod(file.c_str(), 0644) == 0);

    const fs::path folder = root.path() / "src";
    REQUIRE(::chmod(folder.c_str(), 0555) == 0);
    const WriteResult replaced = root.write_file(file, "x", "a");
    const WriteResult created = root.write_file(folder / "b.txt", "x", std::nullopt);
    const WriteResult nested = root.write_file(folder / "c" / "b.txt", "x", std::nullopt);
    REQUIRE(::chmod(folder.c_str(), 0755) == 0);
    for (const WriteResult& result : {replaced, created, nested}) {
        CHECK(failure(result).kind == PathErrorKind::WriteFailed);
        CHECK(failure(result).message.starts_with("Permission denied: src/"));
    }
    CHECK(names_in(folder) == std::vector<std::string>{"a.txt"});
    CHECK(disk(file) == "a");
}

TEST_CASE("write_file: si falla a la mitad no queda nada", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    // Tope de tamaño por proceso: write falla después de crear el temporal, como un disco lleno.
    struct FileSizeLimit {
        rlimit previous{};
        void (*handler)(int) = std::signal(SIGXFSZ, SIG_IGN);
        FileSizeLimit() {
            REQUIRE(::getrlimit(RLIMIT_FSIZE, &previous) == 0);
            const rlimit limit{1024, previous.rlim_max};
            REQUIRE(::setrlimit(RLIMIT_FSIZE, &limit) == 0);
        }
        ~FileSizeLimit() {
            ::setrlimit(RLIMIT_FSIZE, &previous);
            std::signal(SIGXFSZ, handler);
        }
    };
    const std::string large(4096, 'x');
    const auto results = [&] {
        const FileSizeLimit limit;
        return std::vector<WriteResult>{
            root.write_file(root.path() / "src" / "a.txt", large, "a"),
            root.write_file(root.path() / "uno" / "dos" / "b.txt", large, std::nullopt)};
    }();
    for (const WriteResult& result : results) {
        CHECK(failure(result).kind == PathErrorKind::WriteFailed);
    }
    CHECK(disk(project.proy / "src" / "a.txt") == "a");
    CHECK(names_in(project.proy / "src") == std::vector<std::string>{"a.txt"});
    CHECK_FALSE(fs::exists(project.proy / "uno"));
}

TEST_CASE("write_file: un enlace duro deja de compartir el contenido", "[project_root]") {
    const Project project;
    const ProjectRoot root = open_root(project.proy);
    fs::create_hard_link(project.outside / "secreto.txt", project.proy / "duro.txt");
    written(root.write_file(resolved(root, "duro.txt"), "cambiado", "secreto"));
    CHECK(disk(project.outside / "secreto.txt") == "secreto");
}
#endif
