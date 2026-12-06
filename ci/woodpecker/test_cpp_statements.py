#!/usr/bin/env python3
"""Tests for the C++ statement splitter of the diff-line coverage gate."""

from __future__ import annotations

import importlib.util
from pathlib import Path
import sys
import textwrap
import unittest

MODULE_PATH = Path(__file__).with_name("cpp_statements.py")
SPEC = importlib.util.spec_from_file_location("cpp_statements", MODULE_PATH)
assert SPEC is not None and SPEC.loader is not None
cpp = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = cpp
SPEC.loader.exec_module(cpp)

CODE, DECLARATION, LOCAL = cpp.CODE, cpp.DECLARATION, cpp.LOCAL


def kinds(source: str) -> list[str]:
    """One entry per source line: the kinds of its statements, "-" for none."""
    text = textwrap.dedent(source).strip("\n")
    found = cpp.statements_by_line(text)
    return [
        " ".join(statement.kind for statement in found.get(number, ())) or "-"
        for number in range(1, text.count("\n") + 2)
    ]


def lines_of(source: str, number: int) -> set[int]:
    found = cpp.statements_by_line(textwrap.dedent(source).strip("\n"))
    return set().union(*(statement.lines for statement in found[number]))


class KindTests(unittest.TestCase):
    def assert_kinds(self, source: str, *expected: str) -> None:
        self.assertEqual(kinds(source), list(expected))

    def test_text_without_a_statement(self):
        self.assert_kinds(
            """
            // comment with if (x) { and "quotes"
            /* return 1;
               return 2; */
            #include <vector>
            #define TWICE(x) \\
                do { x; x; } while (0)
            """,
            *["-"] * 6,
        )

    def test_functions_are_code_and_their_declarations_are_not(self):
        self.assert_kinds(
            """
            namespace App
            {
            extern "C" {
            void run();
            int add(int left, int right);
            bool same(const Base::Type& other);
            std::string name(std::vector<int>&& values);
            }
            int add(int left, int right) noexcept
            {
                return left + right;
            }
            auto size() -> std::vector<int>::size_type
            {
                throw Error();
            }
            }
            """,
            DECLARATION, "-", DECLARATION, *[DECLARATION] * 4, "-",
            CODE, "-", CODE, "-", CODE, "-", CODE, "-", "-",
        )

    def test_a_statement_at_file_level_is_not_a_prototype(self):
        self.assert_kinds("return other();\nreturn value;", CODE, CODE)

    def test_objects_at_file_level(self):
        self.assert_kinds(
            """
            int plain;
            int number = 3;
            std::atomic<Hook*> hook {nullptr};
            std::string text = make();
            Registrar registrar(number, 4);
            TYPESYSTEM_SOURCE(App::Widget, App::Object)
            Q_OBJECT
            FC_LOG_LEVEL_INIT("App", true);
            extern int other;
            """,
            DECLARATION, DECLARATION, DECLARATION, CODE, CODE, CODE, DECLARATION, CODE, DECLARATION,
        )

    def test_class_members(self):
        self.assert_kinds(
            """
            template<typename T>
            class [[nodiscard]] Widget final: public Base<T>
            {
                Q_OBJECT
            public:
                using Type = T;
                typedef int Other;
                friend class Maker;
                static_assert(sizeof(T) > 1);
                struct Forward;
                enum class Color : int
                {
                    Red = 1,
                    Green
                };
                explicit Widget(T value)
                    : value(value)
                {}
                Widget(const Widget&) = delete;
                ~Widget() override;
                bool operator==(const Widget& other) const;
                T get() const { return value; }
            private:
                T value;
                int count {0};
                double scale = -1.5;
                int computed = compute();
            };
            """,
            DECLARATION, DECLARATION, "-", DECLARATION, DECLARATION,
            *[DECLARATION] * 5,
            DECLARATION, "-", DECLARATION, DECLARATION, "-",
            CODE, CODE, "-",
            DECLARATION, DECLARATION, DECLARATION,
            f"{CODE} {CODE}",
            DECLARATION, DECLARATION, DECLARATION, DECLARATION,
            CODE, "-",
        )

    def test_final_classes_without_bases_have_declarations_and_executable_methods(self):
        self.assert_kinds(
            """
            class AppExport Guard final
            {
            public:
                explicit Guard(Document& document);
                ~Guard();
                Guard(const Guard&) = delete;
                Guard& operator=(const Guard&) = delete;
                bool active() const { return true; }
            private:
                Document& document;
            };
            struct Value final { int value; };
            """,
            DECLARATION, "-", *[DECLARATION] * 5,
            f"{CODE} {CODE}", DECLARATION, DECLARATION, "-",
            f"{DECLARATION} {DECLARATION}",
        )

    def test_final_methods_with_elaborated_return_types_still_run(self):
        self.assert_kinds(
            """
            class Factory {
                class Result make() final { return {}; }
            };
            """,
            DECLARATION, f"{CODE} {CODE}", "-",
        )

    def test_statements_inside_a_function(self):
        self.assert_kinds(
            """
            void run(Mode mode)
            {
                std::vector<int> values;
                Base::Type* pointer;
                int number = 0;
                (void)mode;
                static_cast<void>(mode);
                value = other;
                call();
                try {
                    if (number) {
                        call();
                    }
                    else {
                        call();
                    }
                }
                catch (const Error&) {
                }
                do {
                    ++number;
                } while (number < 3);
                switch (mode) {
                    case Mode::First:
                        break;
                    default:
                        return;
                }
                {
                    Guard guard;
                }
            }
            """,
            CODE, "-", LOCAL, LOCAL, CODE, LOCAL, LOCAL, CODE, CODE,
            DECLARATION, CODE, CODE, "-", DECLARATION, CODE, "-", "-",
            CODE, "-", DECLARATION, CODE, CODE,
            CODE, LOCAL, CODE, LOCAL, CODE, "-",
            "-", LOCAL, "-", "-",
        )

    def test_a_macro_line_without_a_semicolon_ends_there(self):
        self.assert_kinds(
            """
            PROPERTY_SOURCE(App::Widget, App::Object)
            Widget::Widget()
            {
            }
            """,
            CODE, CODE, "-", "-",
        )

    def test_literals_do_not_confuse_the_splitter(self):
        self.assert_kinds(
            """
            void run()
            {
                call("} ; // no", '{', 1'000, R"x({ ";
                    )x", u8"}");
                call();
            }
            int last;
            """,
            CODE, "-", CODE, CODE, CODE, "-", DECLARATION,
        )

    def test_a_function_with_a_macro_after_the_parameters(self):
        self.assert_kinds("void run() Q_DECL_NOTHROW\n{\n    call();\n}", CODE, "-", CODE, "-")

    def test_unfinished_text_does_not_raise(self):
        for source in ("}", "template<typename T", "[[nodiscard", "Widget widget(one", "#endif\n#else"):
            with self.subTest(source=source):
                cpp.statements_by_line(source)

    def test_an_initializer_after_an_arrow_is_not_a_function_body(self):
        self.assert_kinds("Type value = owner->make(1) + Other {2};", CODE)


class ExtentTests(unittest.TestCase):
    def test_a_statement_owns_all_of_its_lines(self):
        source = """
            void run()
            {
                call(
                    first,
                    Type {1, 2},
                    second
                );
                other();
            }
            """
        self.assertEqual(lines_of(source, 5), {3, 4, 5, 6, 7})
        self.assertEqual(lines_of(source, 8), {8})

    def test_a_lambda_body_does_not_belong_to_the_statement_around_it(self):
        source = """
            void run()
            {
                const auto result = apply([this](int value) {
                    return value;
                }, last);
                values[0] = call();
                return [] {
                    call();
                };
            }
            """
        self.assertEqual(lines_of(source, 3), {3, 5})
        self.assertEqual(lines_of(source, 4), {4})
        self.assertEqual(lines_of(source, 6), {6})
        self.assertEqual(lines_of(source, 7), {7, 9})
        self.assertEqual(lines_of(source, 8), {8})

    def test_conditional_branches_start_from_the_same_nesting(self):
        source = """
            void run()
            {
            #if defined(FIRST)
                if (first) {
            #elif defined(SECOND)
                if (second) {
            #else
                if (third) {
            #endif
                    call();
                }
                last();
            }
            int after;
            """
        found = kinds(source)
        self.assertEqual(found[9], CODE)
        self.assertEqual(found[11], CODE)
        self.assertEqual(found[13], DECLARATION)

    def test_statements_of_one_block_share_its_number(self):
        found = cpp.statements_by_line("void run()\n{\n    int x;\n    call();\n    if (x) {\n        call();\n    }\n}")
        self.assertEqual(found[3][0].block, found[4][0].block)
        self.assertNotEqual(found[4][0].block, found[6][0].block)


if __name__ == "__main__":
    unittest.main()
