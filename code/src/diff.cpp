#include "chatbot/code/diff.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <utility>

namespace chatbot::code {

namespace {

/// Tope de trabajo de Myers, en comparaciones de líneas cortas (una larga cuenta más). Con 1 MiB
/// por lado deja el diff completo por debajo de 100 ms.
constexpr std::size_t kMaxWork = 1'000'000;
/// Tope de diferencias: lo que se guarda para reconstruir el camino crece con su cuadrado.
constexpr std::size_t kMaxDifferences = 1500;

struct Line {
    std::string_view text; ///< Con su '\n', si lo tiene.
    std::size_t hash = 0;
};

std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    lines.reserve(static_cast<std::size_t>(std::ranges::count(text, '\n')) + 1);
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::size_t size = end == std::string_view::npos ? text.size() : end + 1;
        lines.push_back(text.substr(0, size));
        text.remove_prefix(size);
    }
    return lines;
}

std::vector<Line> hashed(const std::vector<std::string_view>& lines, std::size_t first,
                         std::size_t last) {
    std::vector<Line> result;
    result.reserve(last - first);
    for (std::size_t i = first; i < last; ++i) {
        result.push_back(Line{lines[i], std::hash<std::string_view>{}(lines[i])});
    }
    return result;
}

/// Qué líneas de cada lado cambian.
struct Changes {
    std::vector<bool> removed;
    std::vector<bool> added;
};

/// Myers voraz; nullopt si se pasa de los topes. levels[d] guarda, para cada diagonal
/// k = -d, -d+2, …, d, hasta dónde llega x con d diferencias.
std::optional<Changes> myers(const std::vector<Line>& a, const std::vector<Line>& b) {
    using Index = std::ptrdiff_t;
    const Index n = std::ssize(a);
    const Index m = std::ssize(b);
    const auto at = [](const std::vector<Index>& level, Index d, Index k) {
        return level[static_cast<std::size_t>((k + d) / 2)];
    };
    // true si el camino llega a la diagonal k agregando una línea de b (desde k + 1).
    const auto comes_from_insert = [&at](const std::vector<Index>& previous, Index d, Index k) {
        return k == -d || (k != d && at(previous, d - 1, k - 1) < at(previous, d - 1, k + 1));
    };
    std::vector<std::vector<Index>> levels;
    std::size_t work = 0;
    Index found = -1;
    for (Index d = 0; found < 0; ++d) {
        if (static_cast<std::size_t>(d) > kMaxDifferences) {
            return std::nullopt;
        }
        std::vector<Index> level;
        level.reserve(static_cast<std::size_t>(d) + 1);
        for (Index k = -d; k <= d && found < 0; k += 2) {
            Index x = 0;
            if (d > 0) {
                const std::vector<Index>& previous = levels.back();
                x = comes_from_insert(previous, d, k) ? at(previous, d - 1, k + 1)
                                                      : at(previous, d - 1, k - 1) + 1;
            }
            Index y = x - k;
            ++work;
            while (x < n && y < m) {
                const Line& left = a[static_cast<std::size_t>(x)];
                const Line& right = b[static_cast<std::size_t>(y)];
                if (left.hash != right.hash || left.text != right.text) {
                    break;
                }
                work += 1 + left.text.size() / 64;
                ++x;
                ++y;
            }
            level.push_back(x);
            if (x >= n && y >= m) {
                found = d;
            }
        }
        if (work > kMaxWork) {
            return std::nullopt;
        }
        levels.push_back(std::move(level));
    }

    Changes changes{std::vector<bool>(a.size()), std::vector<bool>(b.size())};
    Index x = n;
    Index y = m;
    for (Index d = found; d > 0; --d) {
        const std::vector<Index>& previous = levels[static_cast<std::size_t>(d - 1)];
        const Index k = x - y;
        if (comes_from_insert(previous, d, k)) {
            x = at(previous, d - 1, k + 1);
            y = x - (k + 1);
            changes.added[static_cast<std::size_t>(y)] = true;
        } else {
            x = at(previous, d - 1, k - 1);
            y = x - (k - 1);
            changes.removed[static_cast<std::size_t>(x)] = true;
        }
    }
    return changes;
}

/// Un cambio: las líneas [old_first, old_last) pasan a ser [new_first, new_last).
struct Block {
    std::size_t old_first;
    std::size_t old_last;
    std::size_t new_first;
    std::size_t new_last;
};

std::vector<Block> blocks_of(const Changes& changes, std::size_t prefix) {
    std::vector<Block> blocks;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < changes.removed.size() || j < changes.added.size()) {
        const std::size_t old_first = i;
        const std::size_t new_first = j;
        while (i < changes.removed.size() && changes.removed[i]) {
            ++i;
        }
        while (j < changes.added.size() && changes.added[j]) {
            ++j;
        }
        if (i == old_first && j == new_first) {
            ++i; // Igual en los dos lados.
            ++j;
            continue;
        }
        blocks.push_back(Block{prefix + old_first, prefix + i, prefix + new_first, prefix + j});
    }
    return blocks;
}

DiffLine make_line(DiffLineKind kind, std::string_view text, std::size_t old_line,
                   std::size_t new_line) {
    DiffLine line{kind, old_line, new_line, text, !text.ends_with('\n')};
    if (!line.no_newline) {
        line.text.remove_suffix(1);
    }
    return line;
}

} // namespace

FileDiff diff_text(std::string before, std::string after) {
    FileDiff diff;
    diff.before = std::make_shared<const std::string>(std::move(before));
    diff.after = std::make_shared<const std::string>(std::move(after));
    const std::vector<std::string_view> a = split_lines(*diff.before);
    const std::vector<std::string_view> b = split_lines(*diff.after);

    const std::size_t shortest = std::min(a.size(), b.size());
    std::size_t prefix = 0;
    while (prefix < shortest && a[prefix] == b[prefix]) {
        ++prefix;
    }
    std::size_t suffix = 0;
    while (suffix < shortest - prefix && a[a.size() - 1 - suffix] == b[b.size() - 1 - suffix]) {
        ++suffix;
    }
    const std::size_t old_middle = a.size() - prefix - suffix;
    const std::size_t new_middle = b.size() - prefix - suffix;
    std::optional<Changes> changes;
    // Hacen falta al menos tantas diferencias como líneas le sobran a un lado: si ya se pasa del
    // tope, ni se intenta.
    const std::size_t at_least = std::max(old_middle, new_middle) - std::min(old_middle, new_middle);
    if (old_middle != 0 && new_middle != 0 && at_least <= kMaxDifferences) {
        changes = myers(hashed(a, prefix, a.size() - suffix), hashed(b, prefix, b.size() - suffix));
    }
    if (!changes) {
        changes = Changes{std::vector<bool>(old_middle, true), std::vector<bool>(new_middle, true)};
    }

    const std::vector<Block> blocks = blocks_of(*changes, prefix);
    std::size_t context_from = 0; // Primera línea de a que todavía puede ser contexto.
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        const Block& block = blocks[i];
        // Con el contexto de los dos pegado o encimado, es el mismo bloque.
        const bool joined =
            i > 0 && block.old_first - blocks[i - 1].old_last <= 2 * kDiffContextLines;
        if (!joined) {
            diff.hunks.emplace_back();
            context_from = block.old_first - std::min(block.old_first, kDiffContextLines);
            diff.hunks.back().lines.reserve((block.old_last - block.old_first) +
                                            (block.new_last - block.new_first) +
                                            2 * kDiffContextLines);
        }
        std::vector<DiffLine>& lines = diff.hunks.back().lines;
        for (std::size_t line = context_from; line < block.old_first; ++line) {
            const std::size_t new_line = block.new_first - (block.old_first - line);
            lines.push_back(make_line(DiffLineKind::Context, a[line], line + 1, new_line + 1));
        }
        for (std::size_t line = block.old_first; line < block.old_last; ++line) {
            lines.push_back(make_line(DiffLineKind::Removed, a[line], line + 1, 0));
        }
        for (std::size_t line = block.new_first; line < block.new_last; ++line) {
            lines.push_back(make_line(DiffLineKind::Added, b[line], 0, line + 1));
        }
        diff.removed += block.old_last - block.old_first;
        diff.added += block.new_last - block.new_first;
        context_from = block.old_last;
        const bool joins_next =
            i + 1 < blocks.size() &&
            blocks[i + 1].old_first - block.old_last <= 2 * kDiffContextLines;
        if (!joins_next) {
            const std::size_t end = std::min(a.size(), block.old_last + kDiffContextLines);
            for (std::size_t line = block.old_last; line < end; ++line) {
                const std::size_t new_line = block.new_last + (line - block.old_last);
                lines.push_back(make_line(DiffLineKind::Context, a[line], line + 1, new_line + 1));
            }
        }
    }
    return diff;
}

} // namespace chatbot::code
