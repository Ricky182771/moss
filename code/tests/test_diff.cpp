// diff_text: sin disco ni pantalla.

#include "chatbot/code/diff.h"

#include "performance.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using chatbot::code::diff_text;
using chatbot::code::DiffHunk;
using chatbot::code::DiffLine;
using chatbot::code::DiffLineKind;
using chatbot::code::FileDiff;

namespace {

std::vector<std::string> split(std::string_view text) {
    std::vector<std::string> lines;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::size_t size = end == std::string_view::npos ? text.size() : end + 1;
        lines.emplace_back(text.substr(0, size));
        text.remove_prefix(size);
    }
    return lines;
}

/// Aplica el diff a before usando solo sus líneas y números: comprueba de paso el contexto, lo
/// quitado, la numeración y los conteos.
std::string patched(const std::string& before, const FileDiff& diff) {
    const std::vector<std::string> old_lines = split(before);
    std::string result;
    std::size_t next_old = 1;
    std::size_t next_new = 1;
    std::size_t added = 0;
    std::size_t removed = 0;
    for (const DiffHunk& hunk : diff.hunks) {
        REQUIRE_FALSE(hunk.lines.empty());
        // Hasta la primera línea del bloque, lo anterior pasa igual.
        std::size_t start = old_lines.size() + 1;
        for (const DiffLine& line : hunk.lines) {
            if (line.old_line != 0) {
                start = line.old_line;
                break;
            }
        }
        if (hunk.lines.front().kind == DiffLineKind::Added) {
            start = next_old + (hunk.lines.front().new_line - next_new);
        }
        for (; next_old < start; ++next_old, ++next_new) {
            result += old_lines.at(next_old - 1);
        }
        for (const DiffLine& line : hunk.lines) {
            const std::string text = std::string{line.text} + (line.no_newline ? "" : "\n");
            if (line.kind != DiffLineKind::Added) {
                REQUIRE(line.old_line == next_old);
                REQUIRE(old_lines.at(next_old - 1) == text);
                ++next_old;
            } else {
                REQUIRE(line.old_line == 0);
                ++added;
            }
            if (line.kind != DiffLineKind::Removed) {
                REQUIRE(line.new_line == next_new);
                ++next_new;
                result += text;
            } else {
                REQUIRE(line.new_line == 0);
                ++removed;
            }
        }
    }
    for (; next_old <= old_lines.size(); ++next_old) {
        result += old_lines[next_old - 1];
    }
    REQUIRE(added == diff.added);
    REQUIRE(removed == diff.removed);
    return result;
}

/// "-a +b  c": una marca y el texto por línea; "|" entre bloques.
std::string brief(const FileDiff& diff) {
    std::string text;
    for (const DiffHunk& hunk : diff.hunks) {
        text += text.empty() ? "" : "|";
        for (const DiffLine& line : hunk.lines) {
            text += line.kind == DiffLineKind::Added     ? '+'
                    : line.kind == DiffLineKind::Removed ? '-'
                                                         : ' ';
            text += line.text;
            text += line.no_newline ? "$" : "";
        }
    }
    return text;
}

std::string brief(const std::string& before, const std::string& after) {
    const FileDiff diff = diff_text(before, after);
    CHECK(patched(before, diff) == after);
    return brief(diff);
}

} // namespace

TEST_CASE("el diff enseña lo cambiado con tres líneas de contexto", "[code][diff]") {
    CHECK(brief("", "").empty());
    CHECK(brief("a\nb\n", "a\nb\n").empty());
    CHECK(brief("", "a\nb\n") == "+a+b");
    CHECK(brief("a\nb\n", "") == "-a-b");
    CHECK(brief("a\nb\nc\n", "x\nb\nc\n") == "-a+x b c");
    CHECK(brief("a\nb\nc\n", "a\nb\nx\n") == " a b-c+x");
    CHECK(brief("1\n2\n3\n4\n5\n6\n7\n8\n9\n", "1\n2\n3\n4\nx\n6\n7\n8\n9\n") ==
          " 2 3 4-5+x 6 7 8");
}

TEST_CASE("el diff distingue el salto final y el \\r", "[code][diff]") {
    CHECK(brief("a\nb", "a\nb\n") == " a-b$+b");
    CHECK(brief("a\nb\n", "a\nb") == " a-b+b$");
    CHECK(brief("a", "b") == "-a$+b$");
    CHECK(brief("a\r\nb\r\n", "a\r\nc\r\n") == " a\r-b\r+c\r");
    CHECK(brief("a\r\n", "a\n") == "-a\r+a");
}

TEST_CASE("los cambios cercanos van en un bloque y los lejanos en dos", "[code][diff]") {
    // Seis líneas iguales en medio: los contextos se tocan. Siete: quedan separados.
    CHECK(brief("A\n1\n2\n3\n4\n5\n6\nB\n", "a\n1\n2\n3\n4\n5\n6\nb\n") == "-A+a 1 2 3 4 5 6-B+b");
    CHECK(brief("A\n1\n2\n3\n4\n5\n6\n7\nB\n", "a\n1\n2\n3\n4\n5\n6\n7\nb\n") ==
          "-A+a 1 2 3| 5 6 7-B+b");
}

TEST_CASE("el diff se puede copiar y guardar sin los textos originales", "[code][diff]") {
    FileDiff copy;
    {
        const FileDiff diff = diff_text("a\nb\n", "a\nc\n");
        copy = diff;
    }
    CHECK(brief(copy) == " a-b+c");
}

TEST_CASE("aplicar el diff da exactamente el texto nuevo", "[code][diff]") {
    std::mt19937 random{20261214};
    const auto below = [&random](std::size_t limit) {
        return static_cast<std::size_t>(random() % static_cast<unsigned>(limit));
    };
    const std::vector<std::string> pieces{"a\n", "b\n", "c\n", "\n", "a\r\n", "dd\n", "é\n"};
    for (int round = 0; round < 400; ++round) {
        std::vector<std::string> lines;
        for (std::size_t i = below(60); i > 0; --i) {
            lines.push_back(pieces[below(pieces.size())]);
        }
        std::string before;
        for (const std::string& line : lines) {
            before += line;
        }
        for (std::size_t edits = below(12); edits > 0; --edits) {
            const auto at = static_cast<std::ptrdiff_t>(below(lines.size() + 1));
            if (at < std::ssize(lines) && below(2) == 0) {
                lines.erase(lines.begin() + at);
            } else {
                lines.insert(lines.begin() + at, pieces[below(pieces.size())]);
            }
        }
        std::string after;
        for (const std::string& line : lines) {
            after += line;
        }
        before += below(3) == 0 ? "fin" : "";
        after += below(3) == 0 ? "fin" : "";
        REQUIRE(patched(before, diff_text(before, after)) == after);
    }
}

TEST_CASE("el diff tiene tope de trabajo y sigue siendo correcto", "[code][diff]") {
    constexpr std::size_t size = 1024 * 1024;
    const auto lines_of = [](std::size_t bytes, unsigned seed, unsigned variety) {
        std::mt19937 random{seed};
        std::string text;
        while (text.size() < bytes) {
            text += std::to_string(random() % variety) + "\n";
        }
        return text;
    };
    const auto check = [](const std::string& before, const std::string& after) {
        const auto start = std::chrono::steady_clock::now();
        const FileDiff diff = diff_text(before, after);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        WARN("diff de " << before.size() << " y " << after.size() << " bytes: " << elapsed.count()
                        << " ms");
        if (chatbot_test::strict_performance()) {
            CHECK(elapsed < std::chrono::milliseconds{100});
        }
        CHECK(diff.added > 0);
        return diff;
    };
    SECTION("nada en común") {
        check(lines_of(size, 1, 1'000'000'000), lines_of(size, 2, 1'000'000'000));
    }
    SECTION("pocas líneas distintas, muy repetidas") {
        check(lines_of(size, 1, 3), lines_of(size, 2, 3));
    }
    SECTION("casi puros saltos de línea") {
        check(std::string(size, '\n'), "x\n" + std::string(size / 2, '\n') + "y\n");
    }
    SECTION("líneas largas iguales corridas una posición") {
        std::string line(4000, 'x');
        line += '\n';
        std::string before = "a\n";
        std::string after = "b\n";
        while (before.size() < size) {
            before += line;
            after += line;
        }
        check(before + "c\n", after + line + "d\n");
    }
    SECTION("un cambio chico en un archivo grande es mínimo") {
        const std::string before = lines_of(size, 1, 1'000'000'000);
        std::string after = before;
        after.insert(after.find('\n', size / 2) + 1, "nueva\n");
        after.insert(after.find('\n', size / 4) + 1, "otra\n");
        const FileDiff diff = check(before, after);
        CHECK(diff.added == 2);
        CHECK(diff.removed == 0);
    }
}
