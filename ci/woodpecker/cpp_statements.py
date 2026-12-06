#!/usr/bin/env python3
"""Split C++ source into statements for the diff-line coverage gate.

gcov reports a statement on some of its lines only, and it reports nothing for
text that never runs: a class head, a member variable, a prototype. The gate
must tell those apart from code that was not measured. This module answers one
question per source line: which statements is it part of, and can they run?

It reads tokens, not types, so it cannot decide every case. When it is unsure
it answers CODE, and the gate then asks for a measurement.
"""

from __future__ import annotations

from dataclasses import dataclass, field
import re

# The statement can run. Without a measurement the line counts as missing.
CODE = "code"
# No code of its own: class and namespace heads, members, prototypes, aliases,
# enumerators, data with a constant initializer, "else", "try", "do".
DECLARATION = "declaration"
# No code of its own either, but only a measured neighbour in the same block
# or a descendant block
# proves that the block was compiled: "int x;", "case 1:", "(void)x;",
# compile-time selection and unconditional loop heads.
LOCAL = "local"

_LITERAL = re.compile(
    r"""(?P<comment>//(?:[^\\\n]|\\.|\\\n)*|/\*.*?\*/)
      |(?P<raw>(?:u8|[uUL])?R"(?P<tag>[^()\\\s]{0,16})\(.*?\)(?P=tag)")
      |(?P<string>(?:\b(?:u8|[uUL]))?"(?:[^"\\\n]|\\.|\\\n)*")
      |(?P<number>\b\d(?:[\w.]|'(?=\w))*)
      |(?P<char>'(?:[^'\\\n]|\\.)+')""",
    re.DOTALL | re.VERBOSE,
)
_TOKEN = re.compile(r"[A-Za-z_]\w*|\d+|::|->|\S")
_IDENTIFIER = re.compile(r"[A-Za-z_]\w*")
_MACRO = re.compile(r"[A-Z][A-Z0-9_]+")
_OPEN = {"(": 1, "[": 1, ")": -1, "]": -1}
_TYPE_KEYWORDS = {"class", "struct", "union", "enum"}
_ACCESS = {"public", "private", "protected", "signals", "slots", "Q_SIGNALS", "Q_SLOTS"}
_NEVER_RUNS = {"using", "typedef", "friend", "static_assert"}
_BARE_HEADS = {"else", "try", "do"}
_AFTER_PARAMETERS = {")", "const", "noexcept", "override", "final", "mutable", "&", "try", "}"}
_RUNS = {
    "return", "break", "continue", "goto", "throw", "delete", "new",
    "co_return", "co_await", "co_yield", "if", "for", "while", "switch",
}
_CONSTANTS = {"true", "false", "nullptr", "default", "delete", "-", ",", "{", "}", "::"}


@dataclass(eq=False)
class Statement:
    """One statement, or the head of one that has a body."""

    block: int
    ancestors: tuple[int, ...] = ()
    kind: str = CODE
    lines: set[int] = field(default_factory=set)
    tokens: list[str] = field(default_factory=list)
    token_lines: list[int] = field(default_factory=list)
    depth: int = 0
    # Nesting depth at which a lambda introducer still waits for its body.
    lambdas: set[int] = field(default_factory=set)


@dataclass
class _Scope:
    kind: str  # namespace, class, enum, code
    block: int
    # The statement that continues after a lambda's closing brace.
    resume: Statement | None = None


def _blank(match: re.Match[str]) -> str:
    """Replace a literal by digits and a comment by spaces, keeping newlines."""
    fill = " " if match.lastgroup == "comment" else "0"
    return re.sub(r"[^\n]", fill, match.group())


def _tokens(text: str):
    """Yield (line number, token); conditionals come as #if, #else, #endif."""
    continued = False
    for number, line in enumerate(_LITERAL.sub(_blank, text).split("\n"), 1):
        directive = re.match(r"\s*#\s*(\w*)", line)
        if directive and not continued:
            name = directive[1]
            if name.startswith("if"):
                yield number, "#if"
            elif name.startswith("el"):
                yield number, "#else"
            elif name == "endif":
                yield number, "#endif"
        if directive or continued:
            continued = line.rstrip().endswith("\\")
            continue
        for token in _TOKEN.findall(line):
            yield number, token


def _without_prefix(tokens: list[str]) -> list[str]:
    """Drop leading [[attributes]] and template<...> clauses."""
    while tokens:
        if tokens[:2] == ["[", "["]:
            pair, step = ("[", "]"), 0
        elif tokens[0] == "template" and tokens[1:2] == ["<"]:
            pair, step = ("<", ">"), 1
        else:
            break
        depth = 0
        for index in range(step, len(tokens)):
            depth += (tokens[index] == pair[0]) - (tokens[index] == pair[1])
            if depth == 0:
                tokens = tokens[index + 1:]
                break
        else:
            return tokens
    return tokens


def _split_initializer(tokens: list[str]) -> tuple[list[str], list[str] | None]:
    """Split at the first "=" or "{" that is outside parentheses."""
    depth = 0
    for index, token in enumerate(tokens):
        depth += _OPEN.get(token, 0)
        if depth == 0 and token in {"=", "{"} and "operator" not in tokens[:index]:
            return tokens[:index], tokens[index:]
    return tokens, None


def _is_constant(tokens: list[str]) -> bool:
    return all(token in _CONSTANTS or token == "=" or token.isdigit() for token in tokens)


def _is_name(token: str) -> bool:
    return bool(_IDENTIFIER.fullmatch(token)) and token not in _RUNS


def _is_prototype(tokens: list[str]) -> bool:
    """A function declaration, and not an object built from arguments."""
    start = tokens.index("(")
    if start < 2:
        return False  # NAME(...): a macro or a constructor call
    depth = 0
    for end in range(start, len(tokens)):
        depth += _OPEN.get(tokens[end], 0)
        if depth == 0:
            break
    arguments = tokens[start + 1:end]
    if not arguments or tokens[0] == "void" or "const" in arguments:
        return True
    return any(
        _is_name(second) and (_is_name(first) or first in {">", "&", "*"}) and index > 0
        for index, (first, second) in enumerate(zip(["", *arguments], arguments))
    )


def _declares_variable(tokens: list[str]) -> bool:
    """A local variable without an initializer: "Type<X>& name"."""
    if len(tokens) < 2 or not all(_is_name(t) or t in {"::", "<", ">", "*", "&", ","} for t in tokens):
        return False
    return _is_name(tokens[0]) and _is_name(tokens[-1]) and (
        _is_name(tokens[-2]) or tokens[-2] in {">", "*", "&"}
    )


def _classify(tokens: list[str], scope: str, end: str) -> str:
    tokens = _without_prefix(tokens)
    if scope == "enum" or not tokens or tokens[0] in _NEVER_RUNS:
        return DECLARATION
    # These heads evaluate no runtime condition. GCC emits counters for their
    # bodies, not the head itself. Still require a measured neighbour, so an
    # entirely uninstantiated template cannot masquerade as covered code.
    if tokens[:2] == ["if", "constexpr"] or tokens in (
        ["while", "(", "true", ")"],
        ["for", "(", ";", ";", ")"],
    ):
        return LOCAL
    if tokens[0] in _RUNS:
        return CODE
    if end == "{":
        return DECLARATION if tokens[-1] in _BARE_HEADS and len(tokens) == 1 else CODE
    if end == ":":
        return DECLARATION if scope == "class" else LOCAL
    head, initializer = _split_initializer(tokens)
    if tokens[0] in _TYPE_KEYWORDS and len(tokens) == 2:
        return DECLARATION  # forward declaration
    if scope == "code":
        if re.fullmatch(r"static_cast < void > \( \w+ \)|\( void \) \w+", " ".join(tokens)):
            return LOCAL
        return LOCAL if _declares_variable(tokens) else CODE
    if initializer is not None:
        return DECLARATION if _is_constant(initializer) else CODE
    if "(" not in head:
        return DECLARATION
    if _MACRO.fullmatch(head[0]) and head[1] == "(":
        return CODE
    if scope == "class" or _is_prototype(head):
        return DECLARATION
    return CODE


def _opens(statement: Statement, scope: str) -> str | None:
    """What a "{" starts: a scope kind, "lambda", or None for an initializer."""
    if statement.depth in statement.lambdas:
        return "lambda"
    if statement.depth:
        return None
    tokens = _without_prefix(statement.tokens)
    if not tokens:
        return "code" if scope == "code" else None
    if "namespace" in tokens[:2] or (tokens[0] == "extern" and tokens[1:] and tokens[1].isdigit()):
        return "namespace"
    last, before = tokens[-1], tokens[-2] if len(tokens) > 1 else ""
    if last in _AFTER_PARAMETERS or last in _BARE_HEADS:
        return "code"
    head = [token for token in tokens if token != "="]
    if head == tokens and (tokens[0] in _TYPE_KEYWORDS or (tokens[0] == "typedef" and tokens[1] in _TYPE_KEYWORDS)):
        return "enum" if "enum" in tokens[:2] else "class"
    if before == ")" and _is_name(last):
        return "code"  # a macro after the parameter list
    if "->" in tokens:
        result = tokens[len(tokens) - tokens[::-1].index("->"):]
        if all(_is_name(t) or t in {"::", "<", ">", "*", "&", ","} for t in result):
            return "code"  # trailing return type
    return None


class _Splitter:
    def __init__(self) -> None:
        self.statements: list[Statement] = []
        self.blocks = 0
        self.scopes = [_Scope("namespace", 0)]
        self.current = Statement(0)
        self.conditionals: list[tuple[list[_Scope], int]] = []

    def open_scope(self, kind: str, resume: Statement | None = None) -> None:
        self.blocks += 1
        self.scopes.append(_Scope(kind, self.blocks, resume))
        self.current = Statement(self.blocks)

    def close_statement(self, end: str, kind: str | None = None) -> None:
        if self.current.tokens:
            statement = self.current
            statement.kind = kind or _classify(statement.tokens, self.scopes[-1].kind, end)
            statement.lines = set(statement.token_lines)
            statement.ancestors = tuple(scope.block for scope in self.scopes)
            self.statements.append(statement)
        self.current = Statement(self.scopes[-1].block)

    def add(self, number: int, token: str) -> None:
        statement = self.current
        if token == "[":
            previous = statement.tokens[-1] if statement.tokens else ""
            if previous == "return" or not (_is_name(previous) or previous.isdigit() or previous in {"]", ")", "["}):
                statement.lambdas.add(statement.depth)
        statement.tokens.append(token)
        statement.token_lines.append(number)
        statement.depth = max(0, statement.depth + _OPEN.get(token, 0))

    def open_brace(self, number: int) -> None:
        statement = self.current
        kind = _opens(statement, self.scopes[-1].kind)
        if kind == "lambda":
            statement.lambdas.discard(statement.depth)
            self.open_scope("code", statement)
        elif kind is None:
            self.add(number, "{")
            statement.depth += 1
        else:
            self.close_statement("{", None if kind == "code" else DECLARATION)
            self.open_scope(kind)

    def close_brace(self, number: int) -> None:
        if self.current.depth and "{" in self.current.tokens:
            self.current.depth -= 1
            self.add(number, "}")
            return
        self.close_statement("}")
        if len(self.scopes) == 1:
            return
        scope = self.scopes.pop()
        if scope.resume is None:
            self.current = Statement(self.scopes[-1].block)
            return
        self.current = scope.resume
        self.add(number, "}")

    def ends_macro_line(self, number: int, token: str) -> bool:
        """NAME(...) or Q_OBJECT alone on its line, without a semicolon."""
        statement = self.current
        return (
            not statement.depth
            and bool(statement.tokens)
            and bool(_MACRO.fullmatch(statement.tokens[0]))
            and (len(statement.tokens) == 1 or (statement.tokens[1] == "(" and statement.tokens[-1] == ")"))
            and number > statement.token_lines[-1]
            and (bool(_IDENTIFIER.fullmatch(token)) or token in {"}", "~"})
            and self.scopes[-1].kind != "enum"
        )

    def feed(self, number: int, token: str) -> None:
        if token == "#if":
            self.conditionals.append((list(self.scopes), self.current.depth))
        elif token == "#else" and self.conditionals:
            # Both branches start from the same nesting.
            scopes, depth = self.conditionals[-1]
            self.scopes = list(scopes)
            self.current.depth = depth
        elif token == "#endif" and self.conditionals:
            self.conditionals.pop()
        if token.startswith("#"):
            return
        if self.ends_macro_line(number, token):
            single = len(self.current.tokens) == 1
            self.close_statement(";", DECLARATION if single else CODE)
        statement = self.current
        if token == "{":
            self.open_brace(number)
        elif token == "}":
            self.close_brace(number)
        elif token == ";" and not statement.depth:
            self.close_statement(";")
        elif token == ":" and not statement.depth and statement.tokens and (
            statement.tokens[0] in {"case", "default"} or set(statement.tokens) <= _ACCESS
        ):
            self.close_statement(":")
        else:
            self.add(number, token)


def statements_by_line(text: str) -> dict[int, list[Statement]]:
    """Map each source line to the statements on it.

    A line that is missing from the map holds no statement text: a comment, a
    preprocessor directive, or a brace.
    """
    splitter = _Splitter()
    for number, token in _tokens(text):
        splitter.feed(number, token)
    splitter.close_statement(";")
    result: dict[int, list[Statement]] = {}
    for statement in splitter.statements:
        for number in statement.lines:
            result.setdefault(number, []).append(statement)
    return result
