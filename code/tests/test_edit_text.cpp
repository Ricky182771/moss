// apply_edit: sin disco.

#include "edit_text.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <string>
#include <string_view>

using Catch::Matchers::ContainsSubstring;
using chatbot::code::apply_edit;
using chatbot::code::EditError;
using chatbot::code::EditResult;
using chatbot::code::kMaxFileBytes;

namespace {

std::string edited(std::string_view original, std::string_view from, std::string_view to,
                   bool all = false) {
    const EditResult result = apply_edit(original, from, to, all);
    if (const auto* error = std::get_if<EditError>(&result)) {
        return "ERROR: " + error->message;
    }
    return std::get<std::string>(result);
}

} // namespace

TEST_CASE("edit cambia una sola aparición y no toca lo demás", "[code][edit]") {
    CHECK(edited("uno\ndos\ntres\n", "dos", "2") == "uno\n2\ntres\n");
    CHECK(edited("uno\ndos\ntres\n", "dos\n", "") == "uno\ntres\n");
    CHECK(edited("a b a", " b ", "-") == "a-a");
    CHECK(edited("a b a", "a", "c", true) == "c b c");
    // Sin encimarse, y lo nuevo no se vuelve a buscar.
    CHECK(edited("aaaa", "aa", "aaa", true) == "aaaaaa");
    CHECK(edited("único", "único", "añadido") == "añadido");
}

TEST_CASE("edit dice qué corregir", "[code][edit]") {
    CHECK_THAT(edited("x", "", "y"), ContainsSubstring("old_string is empty"));
    CHECK_THAT(edited("x", "x", "x"), ContainsSubstring("are the same"));
    CHECK_THAT(edited("x\n", "nada", "y"), ContainsSubstring("was not found in the file"));
    CHECK_THAT(edited(std::string_view{"a\0b", 3}, "a", "c"), ContainsSubstring("binary"));
    CHECK_THAT(edited(std::string(kMaxFileBytes + 1, 'x'), "x", "y"),
               ContainsSubstring("too large"));
}

TEST_CASE("edit cuenta las apariciones y dice en qué líneas", "[code][edit]") {
    CHECK_THAT(edited("x\na\nx\n", "x", "y"),
               ContainsSubstring("appears 2 times (lines 1, 3). "));
    CHECK_THAT(edited("x\nx\nx\nx\nx\nx\n", "x", "y"),
               ContainsSubstring("appears 6 times (lines 1, 2, 3, 4, 5, ...). "));
    CHECK_THAT(edited("x x\n", "x", "y"), ContainsSubstring("(lines 1, 1)"));
}

TEST_CASE("edit avisa si solo cambian los espacios, sin aplicarlo", "[code][edit]") {
    constexpr std::string_view file = "if (a) {\n\treturn 1;\n}\n";
    CHECK_THAT(edited(file, "if (a) {\n    return 1;\n}", "x"),
               ContainsSubstring("found with different whitespace; read the file again"));
    CHECK_THAT(edited(file, "return 1;  ", "x"), ContainsSubstring("different whitespace"));
    // Espacios de más en medio de la línea no cuentan, ni un texto de puros espacios.
    CHECK_THAT(edited(file, "return  1;", "x"), ContainsSubstring("was not found"));
    CHECK_THAT(edited(file, "   \n  ", "x"), ContainsSubstring("was not found"));
}

TEST_CASE("edit respeta los finales de línea", "[code][edit]") {
    SECTION("todo CRLF: los \\n del modelo son \\r\\n") {
        CHECK(edited("a\r\nb\r\nc\r\n", "a\nb\n", "x\ny\nz\n") == "x\r\ny\r\nz\r\nc\r\n");
        CHECK(edited("a\r\nb\r\n", "a\r\nb", "x\ny") == "x\r\ny\r\n");
        CHECK_THAT(edited("a\r\nb\r\n", "a\nb", "a\r\nb"), ContainsSubstring("are the same"));
    }
    SECTION("mixto: tal cual") {
        constexpr std::string_view mixed = "a\r\nb\nc\r\n";
        CHECK(edited(mixed, "b\n", "x\ny\n") == "a\r\nx\ny\nc\r\n");
        CHECK_THAT(edited(mixed, "a\nb", "x"), ContainsSubstring("different whitespace"));
    }
    SECTION("sin CR, un \\r\\n del modelo no aparece") {
        CHECK_THAT(edited("a\nb\n", "a\r\nb", "x"), ContainsSubstring("different whitespace"));
    }
}

TEST_CASE("edit conserva el BOM y el final del archivo", "[code][edit]") {
    const std::string bom = "\xEF\xBB\xBF";
    CHECK(edited(bom + "a\nb\n", "a", "c") == bom + "c\nb\n");
    CHECK(edited(bom + "a\nb\n", bom + "a", "c") == bom + "c\nb\n");
    CHECK(edited(bom + "a\nb\n", bom + "a", bom + "c") == bom + "c\nb\n");
    CHECK_THAT(edited(bom + "a", bom, "c"), ContainsSubstring("old_string is empty"));

    CHECK(edited("a\nb", "a", "c") == "c\nb");
    CHECK(edited("a\nb", "b", "c\n") == "a\nc");
    CHECK(edited("a\nb", "b", "") == "a");
    CHECK(edited("a\nb\n", "b\n", "c") == "a\nc\n");
    CHECK(edited("a\r\nb\r\n", "b\n", "c") == "a\r\nc\r\n");
    CHECK(edited("a\r\nb", "b", "c\n") == "a\r\nc");
    CHECK(edited("a\n", "a\n", "") == "");
    CHECK_THAT(edited("a", "a", "a\n"), ContainsSubstring("Use write"));
}

TEST_CASE("edit no se cuelga ni llena la memoria con textos hostiles", "[code][edit]") {
    const std::string file(4 * 1024 * 1024, 'a');
    std::string needle(1024 * 1024, 'a');
    needle += 'b';
    CHECK_THAT(edited(file, needle, "x"), ContainsSubstring("was not found"));
    CHECK_THAT(edited(file, "a", std::string(1024 * 1024, 'b'), true),
               ContainsSubstring("would be too large"));
}
