from enum import Enum, auto
from dataclasses import dataclass
from typing import List, Optional, Dict, Any


class TokenType(Enum):
    # Literals
    INT_LIT = auto()
    FLOAT_LIT = auto()
    STRING_LIT = auto()
    SPECT_WAVE_LIT = auto()    # ~{...}~
    SPECT_RANGE_LIT = auto()   # |[...]|

    # Keywords
    FUNC = auto()
    STRUCT = auto()
    IF = auto()
    ELIF = auto()
    ELSE = auto()
    FOR = auto()
    WHILE = auto()
    RETURN = auto()
    IMPORT = auto()
    FROM = auto()
    AS = auto()
    MATCH = auto()
    WAVE_IF = auto()
    AT_KW = auto()        # 'at' keyword (inside wave_if)
    IN = auto()
    AND = auto()
    OR = auto()
    NOT = auto()
    TRUE = auto()
    FALSE = auto()
    ALLOC = auto()
    FREE = auto()
    NULL = auto()
    VOID = auto()
    SELF = auto()
    # QFV / prediction keywords
    VAR = auto()
    SUPER = auto()
    PREDICT = auto()
    SHOW = auto()
    MEASURE = auto()
    HIGHLIGHT = auto()
    FADE = auto()
    OBJECT = auto()
    DIMENSIONS = auto()

    # Type keywords
    SPECT = auto()
    DECINT = auto()
    WAVFLOAT = auto()
    BOOL = auto()
    STR = auto()
    INT = auto()
    FLOAT = auto()
    BYTE = auto()

    # Special operators
    COLLAPSE = auto()     # ~>
    SPREAD_OP = auto()    # <~
    INTERFERE = auto()    # ><
    RESONATE = auto()     # <>
    OBSERVE = auto()      # ?
    FUZZY_EQ = auto()     # ~=
    ARROW = auto()        # ->
    DOTDOT = auto()       # .. (used inside range literals)
    POWER = auto()        # **
    MATMUL = auto()       # @ used as operator (matrix mul)

    # Standard operators
    PLUS = auto()
    MINUS = auto()
    STAR = auto()
    SLASH = auto()
    PERCENT = auto()
    EQ = auto()           # ==
    NEQ = auto()          # !=
    LT = auto()
    GT = auto()
    LTE = auto()          # <=
    GTE = auto()          # >=
    ASSIGN = auto()       # =
    PLUS_ASSIGN = auto()  # +=
    MINUS_ASSIGN = auto() # -=
    STAR_ASSIGN = auto()  # *=

    # Delimiters
    LPAREN = auto()
    RPAREN = auto()
    LBRACKET = auto()
    RBRACKET = auto()
    LBRACE = auto()
    RBRACE = auto()
    COMMA = auto()
    DOT = auto()
    COLON = auto()
    SEMICOLON = auto()
    STAR_PTR = auto()     # * used as pointer type prefix
    AMP = auto()          # &

    # Structure
    DECORATOR = auto()    # @name (decorator application)
    C_INLINE_START = auto()  # @c_inline:
    NEWLINE = auto()
    INDENT = auto()
    DEDENT = auto()
    EOF = auto()
    IDENTIFIER = auto()
    COMMENT = auto()


# Map keyword strings to their TokenType
KEYWORDS: Dict[str, TokenType] = {
    "func":     TokenType.FUNC,
    "struct":   TokenType.STRUCT,
    "if":       TokenType.IF,
    "elif":     TokenType.ELIF,
    "else":     TokenType.ELSE,
    "for":      TokenType.FOR,
    "while":    TokenType.WHILE,
    "return":   TokenType.RETURN,
    "import":   TokenType.IMPORT,
    "from":     TokenType.FROM,
    "as":       TokenType.AS,
    "match":    TokenType.MATCH,
    "wave_if":  TokenType.WAVE_IF,
    "at":       TokenType.AT_KW,
    "in":       TokenType.IN,
    "and":      TokenType.AND,
    "or":       TokenType.OR,
    "not":      TokenType.NOT,
    "true":     TokenType.TRUE,
    "false":    TokenType.FALSE,
    "alloc":    TokenType.ALLOC,
    "free":     TokenType.FREE,
    "null":     TokenType.NULL,
    "void":     TokenType.VOID,
    "self":     TokenType.SELF,
    # QFV / prediction keywords
    "var":        TokenType.VAR,
    "super":      TokenType.SUPER,
    "predict":    TokenType.PREDICT,
    "show":       TokenType.SHOW,
    "measure":    TokenType.MEASURE,
    "highlight":  TokenType.HIGHLIGHT,
    "fade":       TokenType.FADE,
    "object":     TokenType.OBJECT,
    "dimensions": TokenType.DIMENSIONS,
    "spect":    TokenType.SPECT,
    "decint":   TokenType.DECINT,
    "wavfloat": TokenType.WAVFLOAT,
    "bool":     TokenType.BOOL,
    "str":      TokenType.STR,
    "int":      TokenType.INT,
    "float":    TokenType.FLOAT,
    "byte":     TokenType.BYTE,
}


@dataclass
class Token:
    type: TokenType
    value: Any        # str, int, float, dict (for wave), tuple (for range)
    line: int
    col: int

    def __repr__(self):
        return f"Token({self.type.name}, {self.value!r}, {self.line}:{self.col})"


class LexerError(Exception):
    def __init__(self, msg: str, line: int, col: int):
        super().__init__(f"Lexer error at {line}:{col}: {msg}")
        self.line = line
        self.col = col


class Lexer:
    def __init__(self, source: str):
        self.source = source
        self.pos = 0
        self.line = 1
        self.col = 1
        self.tokens: List[Token] = []
        self.indent_stack = [0]    # stack of indent levels

    # ------------------------------------------------------------------
    # Core character-level helpers
    # ------------------------------------------------------------------

    def peek(self, offset: int = 0) -> str:
        """Look at character at pos+offset without consuming.
        Returns empty string if out of range."""
        idx = self.pos + offset
        if idx < len(self.source):
            return self.source[idx]
        return ""

    def advance(self) -> str:
        """Consume and return current character, updating line/col."""
        ch = self.source[self.pos]
        self.pos += 1
        if ch == "\n":
            self.line += 1
            self.col = 1
        else:
            self.col += 1
        return ch

    def match(self, expected: str) -> bool:
        """If the next len(expected) chars equal *expected*, consume them and
        return True; otherwise leave pos unchanged and return False."""
        end = self.pos + len(expected)
        if self.source[self.pos:end] == expected:
            for _ in expected:
                self.advance()
            return True
        return False

    def skip_whitespace_inline(self):
        """Skip spaces and tabs on the current line (not newlines)."""
        while self.pos < len(self.source) and self.source[self.pos] in (" ", "\t"):
            self.advance()

    # ------------------------------------------------------------------
    # Token factory
    # ------------------------------------------------------------------

    def emit(self, type: TokenType, value: Any = None) -> Token:
        """Create a Token at the *current* line/col and append it."""
        tok = Token(type=type, value=value, line=self.line, col=self.col)
        self.tokens.append(tok)
        return tok

    def _emit_at(self, type: TokenType, value: Any, line: int, col: int) -> Token:
        """Create a Token at an explicit line/col (used when we've already
        advanced past the start of the token)."""
        tok = Token(type=type, value=value, line=line, col=col)
        self.tokens.append(tok)
        return tok

    # ------------------------------------------------------------------
    # Indentation handling
    # ------------------------------------------------------------------

    def handle_indentation(self, new_indent: int):
        """Compare *new_indent* to indent_stack top.
        Emit INDENT if new_indent > top.
        Emit DEDENT(s) if new_indent < top.
        Raise LexerError if new_indent doesn't match any level on the stack.
        """
        current = self.indent_stack[-1]
        if new_indent == current:
            return
        if new_indent > current:
            self.indent_stack.append(new_indent)
            self._emit_at(TokenType.INDENT, new_indent, self.line, 1)
        else:
            # pop dedents until we find a matching level
            while self.indent_stack and self.indent_stack[-1] > new_indent:
                self.indent_stack.pop()
                self._emit_at(TokenType.DEDENT, None, self.line, 1)
            if not self.indent_stack or self.indent_stack[-1] != new_indent:
                raise LexerError(
                    f"Unindent does not match any outer indentation level "
                    f"(expected one of {self.indent_stack}, got {new_indent})",
                    self.line, 1,
                )

    # ------------------------------------------------------------------
    # String literals
    # ------------------------------------------------------------------

    def read_string(self) -> Token:
        """Read a single- or double-quoted string literal.
        Supports basic escape sequences: \\n \\t \\\\ \\' \\\".
        """
        start_line = self.line
        start_col = self.col
        quote = self.advance()   # consume opening quote
        result = []
        while self.pos < len(self.source):
            ch = self.peek()
            if ch == "\\":
                self.advance()  # consume backslash
                esc = self.advance()
                mapping = {"n": "\n", "t": "\t", "\\": "\\", "'": "'", '"': '"',
                           "r": "\r", "0": "\0"}
                result.append(mapping.get(esc, esc))
            elif ch == quote:
                self.advance()  # consume closing quote
                break
            elif ch == "\n":
                raise LexerError("Unterminated string literal", start_line, start_col)
            else:
                result.append(self.advance())
        else:
            raise LexerError("Unterminated string literal", start_line, start_col)
        tok = Token(TokenType.STRING_LIT, "".join(result), start_line, start_col)
        self.tokens.append(tok)
        return tok

    # ------------------------------------------------------------------
    # Numeric literals
    # ------------------------------------------------------------------

    def read_number(self) -> Token:
        """Read an integer or float literal (decimal, hex 0x…, octal 0o…,
        binary 0b…).  Underscores are allowed as digit separators."""
        start_line = self.line
        start_col = self.col
        is_float = False
        buf = []

        # Check for non-decimal bases
        if self.peek() == "0" and self.peek(1) in ("x", "X", "o", "O", "b", "B"):
            buf.append(self.advance())   # '0'
            base_ch = self.advance()     # 'x'/'o'/'b'
            buf.append(base_ch)
            base_ch_lower = base_ch.lower()
            if base_ch_lower == "x":
                valid = set("0123456789abcdefABCDEF_")
            elif base_ch_lower == "o":
                valid = set("01234567_")
            else:
                valid = set("01_")
            while self.pos < len(self.source) and self.source[self.pos] in valid:
                buf.append(self.advance())
            value = int("".join(buf).replace("_", ""), 0)
            tok = Token(TokenType.INT_LIT, value, start_line, start_col)
            self.tokens.append(tok)
            return tok

        # Decimal integer or float
        while self.pos < len(self.source) and (self.source[self.pos].isdigit() or self.source[self.pos] == "_"):
            buf.append(self.advance())

        if self.pos < len(self.source) and self.source[self.pos] == "." and self.peek(1) != ".":
            # It's a float – consume the dot and fractional digits
            is_float = True
            buf.append(self.advance())   # '.'
            while self.pos < len(self.source) and (self.source[self.pos].isdigit() or self.source[self.pos] == "_"):
                buf.append(self.advance())

        # Optional exponent
        if self.pos < len(self.source) and self.source[self.pos] in ("e", "E"):
            is_float = True
            buf.append(self.advance())
            if self.pos < len(self.source) and self.source[self.pos] in ("+", "-"):
                buf.append(self.advance())
            while self.pos < len(self.source) and (self.source[self.pos].isdigit() or self.source[self.pos] == "_"):
                buf.append(self.advance())

        raw = "".join(buf).replace("_", "")
        if is_float:
            tok = Token(TokenType.FLOAT_LIT, float(raw), start_line, start_col)
        else:
            tok = Token(TokenType.INT_LIT, int(raw), start_line, start_col)
        self.tokens.append(tok)
        return tok

    # ------------------------------------------------------------------
    # Identifiers and keywords
    # ------------------------------------------------------------------

    def read_identifier_or_keyword(self) -> Token:
        """Read an identifier or keyword token."""
        start_line = self.line
        start_col = self.col
        buf = []
        while self.pos < len(self.source) and (self.source[self.pos].isalnum() or self.source[self.pos] == "_"):
            buf.append(self.advance())
        word = "".join(buf)
        ttype = KEYWORDS.get(word, TokenType.IDENTIFIER)
        tok = Token(ttype, word, start_line, start_col)
        self.tokens.append(tok)
        return tok

    # ------------------------------------------------------------------
    # Specton literals
    # ------------------------------------------------------------------

    def read_wave_literal(self) -> Token:
        """Read ~{state:weight, ...}~ or ~!{state:weight, ...}~.

        Called *after* the leading '~' has been consumed.  The caller
        must verify that the next character is '{' or '!' (followed by '{').

        Returns a SPECT_WAVE_LIT token whose value is a dict {int: float}.
        When the ~!{...}~ form is used the weights are normalized so they
        sum to 1.0 (auto_normalize=True semantics – the dict itself already
        holds normalized values when returned).
        """
        start_line = self.line
        start_col = self.col - 1   # account for the already-consumed '~'

        auto_normalize = False
        if self.peek() == "!":
            self.advance()         # consume '!'
            auto_normalize = True

        if self.peek() != "{":
            raise LexerError("Expected '{' after '~' in wave literal", start_line, start_col)
        self.advance()             # consume '{'

        weights: Dict[int, float] = {}

        # Parse comma-separated state:weight pairs
        while True:
            self._skip_ws_and_newlines()
            if self.peek() == "}":
                break
            if self.pos >= len(self.source):
                raise LexerError("Unterminated wave literal", start_line, start_col)

            # --- state (integer) ---
            if not self.peek().isdigit():
                raise LexerError(
                    f"Expected integer state in wave literal, got {self.peek()!r}",
                    self.line, self.col,
                )
            state_buf = []
            while self.peek().isdigit():
                state_buf.append(self.advance())
            state = int("".join(state_buf))

            self._skip_ws_and_newlines()
            if self.peek() != ":":
                raise LexerError("Expected ':' in wave literal pair", self.line, self.col)
            self.advance()         # consume ':'
            self._skip_ws_and_newlines()

            # --- weight (float or int) ---
            weight_buf = []
            if self.peek() in ("+", "-"):
                weight_buf.append(self.advance())
            while self.peek().isdigit() or self.peek() == "_":
                weight_buf.append(self.advance())
            if self.peek() == "." and self.peek(1) != ".":
                weight_buf.append(self.advance())
                while self.peek().isdigit() or self.peek() == "_":
                    weight_buf.append(self.advance())
            if self.peek() in ("e", "E"):
                weight_buf.append(self.advance())
                if self.peek() in ("+", "-"):
                    weight_buf.append(self.advance())
                while self.peek().isdigit():
                    weight_buf.append(self.advance())
            if not weight_buf:
                raise LexerError("Expected weight value in wave literal", self.line, self.col)
            weight = float("".join(weight_buf).replace("_", ""))
            weights[state] = weight

            self._skip_ws_and_newlines()
            if self.peek() == ",":
                self.advance()     # consume ','
            elif self.peek() == "}":
                break
            else:
                raise LexerError(
                    f"Expected ',' or '}}' in wave literal, got {self.peek()!r}",
                    self.line, self.col,
                )

        if self.peek() != "}":
            raise LexerError("Expected '}' to close wave literal", self.line, self.col)
        self.advance()             # consume '}'

        if self.peek() != "~":
            raise LexerError("Expected closing '~' after '}' in wave literal", self.line, self.col)
        self.advance()             # consume closing '~'

        # Auto-normalize: divide each weight by the total
        if auto_normalize:
            total = sum(weights.values())
            if total != 0.0:
                weights = {k: v / total for k, v in weights.items()}

        tok = Token(TokenType.SPECT_WAVE_LIT, weights, start_line, start_col)
        self.tokens.append(tok)
        return tok

    def read_range_literal(self) -> Token:
        """Read |[lo..hi]| and return a SPECT_RANGE_LIT token.

        Called *after* the leading '|' has been consumed.  The caller
        must verify that the next character is '['.

        Returns a SPECT_RANGE_LIT token whose value is a (lo, hi) tuple.
        """
        start_line = self.line
        start_col = self.col - 1   # account for already-consumed '|'

        self.advance()             # consume '['

        # --- lo ---
        self._skip_ws_and_newlines()
        if not self.peek().isdigit():
            raise LexerError(
                f"Expected integer in range literal, got {self.peek()!r}",
                self.line, self.col,
            )
        lo_buf = []
        while self.peek().isdigit():
            lo_buf.append(self.advance())
        lo = int("".join(lo_buf))

        # --- '..' separator ---
        self._skip_ws_and_newlines()
        if self.peek() != "." or self.peek(1) != ".":
            raise LexerError("Expected '..' in range literal", self.line, self.col)
        self.advance()             # first '.'
        self.advance()             # second '.'

        # --- hi ---
        self._skip_ws_and_newlines()
        if not self.peek().isdigit():
            raise LexerError(
                f"Expected integer in range literal, got {self.peek()!r}",
                self.line, self.col,
            )
        hi_buf = []
        while self.peek().isdigit():
            hi_buf.append(self.advance())
        hi = int("".join(hi_buf))

        self._skip_ws_and_newlines()
        if self.peek() != "]":
            raise LexerError("Expected ']' in range literal", self.line, self.col)
        self.advance()             # consume ']'

        if self.peek() != "|":
            raise LexerError("Expected closing '|' after ']' in range literal", self.line, self.col)
        self.advance()             # consume closing '|'

        tok = Token(TokenType.SPECT_RANGE_LIT, (lo, hi), start_line, start_col)
        self.tokens.append(tok)
        return tok

    # ------------------------------------------------------------------
    # C inline block
    # ------------------------------------------------------------------

    def read_c_inline_block(self) -> Token:
        """Read the indented C code block that follows '@c_inline:'.

        Emits a C_INLINE_START token whose value is the raw C source text.

        The block is delimited by Python-style indentation: all lines
        indented *more* than the @c_inline: line are considered part of
        the block.  The method is called after '@c_inline:' has been
        scanned (the colon has already been consumed by the caller).
        """
        start_line = self.line
        start_col = self.col

        # The base indentation is the indentation of the @c_inline: line.
        # We skip the rest of the @c_inline: line (any trailing spaces / comment).
        while self.pos < len(self.source) and self.source[self.pos] in (" ", "\t"):
            self.advance()
        # Skip optional inline comment on the @c_inline: line
        if self.pos < len(self.source) and self.source[self.pos] == "#":
            while self.pos < len(self.source) and self.source[self.pos] != "\n":
                self.advance()

        # Consume the newline ending the @c_inline: line
        if self.pos < len(self.source) and self.source[self.pos] == "\n":
            self.advance()

        # Determine the base indentation level (the current indent_stack top).
        base_indent = self.indent_stack[-1]

        # Collect lines that are indented beyond base_indent.
        c_lines = []
        while self.pos < len(self.source):
            # Measure indentation of the upcoming line
            line_start = self.pos
            indent_count = 0
            while self.pos < len(self.source) and self.source[self.pos] in (" ", "\t"):
                if self.source[self.pos] == "\t":
                    indent_count += 8 - (indent_count % 8)  # tab stop every 8
                else:
                    indent_count += 1
                self.pos += 1
                self.col += 1

            # Blank lines (only whitespace or only newline) are kept as-is
            # but don't end the block.
            if self.pos < len(self.source) and self.source[self.pos] == "\n":
                c_lines.append("")
                self.advance()   # consume newline
                continue
            if self.pos >= len(self.source):
                break

            # If this line's indentation is <= base_indent, the block is over.
            if indent_count <= base_indent:
                # Rewind pos to the start of this line so the main loop can
                # handle the indentation change normally.
                self.pos = line_start
                # Reset col to 1 for the line (line counter already correct).
                self.col = 1
                break

            # Collect the rest of the line (raw C text, preserving indentation
            # relative to the block's own indentation level).
            raw_indent = " " * indent_count
            line_buf = [raw_indent]
            while self.pos < len(self.source) and self.source[self.pos] != "\n":
                line_buf.append(self.source[self.pos])
                self.pos += 1
                self.col += 1
            c_lines.append("".join(line_buf))
            if self.pos < len(self.source) and self.source[self.pos] == "\n":
                self.advance()   # consume newline

        c_code = "\n".join(c_lines)
        tok = Token(TokenType.C_INLINE_START, c_code, start_line, start_col)
        self.tokens.append(tok)
        return tok

    # ------------------------------------------------------------------
    # Tokenize – main entry point
    # ------------------------------------------------------------------

    def tokenize(self) -> List[Token]:
        """Tokenize the entire source and return the complete token list."""
        # We process the source line-by-line to handle indentation correctly.
        # The inner loop dispatches on the current character.

        at_line_start = True   # are we at the beginning of a logical line?

        while self.pos < len(self.source):
            ch = self.source[self.pos]

            # ----------------------------------------------------------------
            # Beginning of a new line: handle indentation
            # ----------------------------------------------------------------
            if at_line_start:
                at_line_start = False
                # Measure leading whitespace
                indent_count = 0
                scan = self.pos
                while scan < len(self.source) and self.source[scan] in (" ", "\t"):
                    if self.source[scan] == "\t":
                        indent_count += 8 - (indent_count % 8)
                    else:
                        indent_count += 1
                    scan += 1

                # Skip blank lines and comment-only lines (no NEWLINE token)
                rest = self.source[scan] if scan < len(self.source) else ""
                if rest in ("\n", "") or rest == "#":
                    # blank line or comment-only – skip the whole line
                    while self.pos < len(self.source) and self.source[self.pos] != "\n":
                        self.advance()
                    if self.pos < len(self.source):
                        self.advance()   # consume '\n'
                    at_line_start = True
                    continue

                # Advance pos/col to the first real character
                while self.pos < scan:
                    self.advance()

                self.handle_indentation(indent_count)
                continue   # re-enter loop to process the actual first token

            # ----------------------------------------------------------------
            # Comments
            # ----------------------------------------------------------------
            if ch == "#":
                while self.pos < len(self.source) and self.source[self.pos] != "\n":
                    self.advance()
                continue

            # ----------------------------------------------------------------
            # Newlines
            # ----------------------------------------------------------------
            if ch == "\n":
                # Emit NEWLINE only if the last non-indent/non-comment token
                # was meaningful (avoid double NEWLINEs etc.).
                if self.tokens and self.tokens[-1].type not in (
                    TokenType.NEWLINE, TokenType.INDENT, TokenType.DEDENT
                ):
                    self._emit_at(TokenType.NEWLINE, "\n", self.line, self.col)
                self.advance()
                at_line_start = True
                continue

            # ----------------------------------------------------------------
            # Inline whitespace
            # ----------------------------------------------------------------
            if ch in (" ", "\t"):
                self.skip_whitespace_inline()
                continue

            # ----------------------------------------------------------------
            # String literals
            # ----------------------------------------------------------------
            if ch in ('"', "'"):
                self.read_string()
                continue

            # ----------------------------------------------------------------
            # Numeric literals
            # ----------------------------------------------------------------
            if ch.isdigit():
                self.read_number()
                continue

            # ----------------------------------------------------------------
            # Identifiers and keywords
            # ----------------------------------------------------------------
            if ch.isalpha() or ch == "_":
                self.read_identifier_or_keyword()
                continue

            # ----------------------------------------------------------------
            # Tilde: ~>, ~=, ~{...}~, ~!{...}~, or bare ~
            # ----------------------------------------------------------------
            if ch == "~":
                tok_line = self.line
                tok_col = self.col
                self.advance()  # consume '~'
                nxt = self.peek()
                if nxt == ">":
                    self.advance()
                    self._emit_at(TokenType.COLLAPSE, "~>", tok_line, tok_col)
                elif nxt == "=":
                    self.advance()
                    self._emit_at(TokenType.FUZZY_EQ, "~=", tok_line, tok_col)
                elif nxt == "{":
                    # wave literal (already consumed leading '~')
                    self.read_wave_literal()
                elif nxt == "!":
                    # ~!{...}~ form – read_wave_literal handles the '!'
                    self.read_wave_literal()
                else:
                    self._emit_at(TokenType.MATMUL, "~", tok_line, tok_col)
                continue

            # ----------------------------------------------------------------
            # Pipe: |[...]| (range literal) or bare | (not currently used)
            # ----------------------------------------------------------------
            if ch == "|":
                tok_line = self.line
                tok_col = self.col
                self.advance()  # consume '|'
                if self.peek() == "[":
                    self.read_range_literal()
                else:
                    # bare '|' – emit as a generic operator placeholder
                    self._emit_at(TokenType.AMP, "|", tok_line, tok_col)
                continue

            # ----------------------------------------------------------------
            # '@' – decorator or @c_inline:
            # ----------------------------------------------------------------
            if ch == "@":
                tok_line = self.line
                tok_col = self.col
                self.advance()  # consume '@'
                # Peek ahead to read the identifier
                if self.peek().isalpha() or self.peek() == "_":
                    ident_start = self.pos
                    ident_buf = []
                    while self.pos < len(self.source) and (
                        self.source[self.pos].isalnum() or self.source[self.pos] == "_"
                    ):
                        ident_buf.append(self.advance())
                    ident = "".join(ident_buf)
                    if ident == "c_inline" and self.peek() == ":":
                        self.advance()   # consume ':'
                        self.read_c_inline_block()
                    else:
                        self._emit_at(TokenType.DECORATOR, ident, tok_line, tok_col)
                else:
                    # '@' used as matrix-multiply operator
                    self._emit_at(TokenType.MATMUL, "@", tok_line, tok_col)
                continue

            # ----------------------------------------------------------------
            # Multi-char and single-char operators / delimiters
            # Checked in longest-match order to avoid ambiguity.
            # ----------------------------------------------------------------
            tok_line = self.line
            tok_col = self.col

            # ** (power) before *
            if ch == "*" and self.peek(1) == "*":
                self.advance(); self.advance()
                self._emit_at(TokenType.POWER, "**", tok_line, tok_col)
                continue

            # *= (star assign)
            if ch == "*" and self.peek(1) == "=":
                self.advance(); self.advance()
                self._emit_at(TokenType.STAR_ASSIGN, "*=", tok_line, tok_col)
                continue

            # * (star / star-ptr)
            if ch == "*":
                self.advance()
                self._emit_at(TokenType.STAR, "*", tok_line, tok_col)
                continue

            # -> (arrow)
            if ch == "-" and self.peek(1) == ">":
                self.advance(); self.advance()
                self._emit_at(TokenType.ARROW, "->", tok_line, tok_col)
                continue

            # -= (minus assign)
            if ch == "-" and self.peek(1) == "=":
                self.advance(); self.advance()
                self._emit_at(TokenType.MINUS_ASSIGN, "-=", tok_line, tok_col)
                continue

            # - (minus)
            if ch == "-":
                self.advance()
                self._emit_at(TokenType.MINUS, "-", tok_line, tok_col)
                continue

            # <~ (spread)  before < checks
            if ch == "<" and self.peek(1) == "~":
                self.advance(); self.advance()
                self._emit_at(TokenType.SPREAD_OP, "<~", tok_line, tok_col)
                continue

            # <> (resonate)
            if ch == "<" and self.peek(1) == ">":
                self.advance(); self.advance()
                self._emit_at(TokenType.RESONATE, "<>", tok_line, tok_col)
                continue

            # <= (lte)
            if ch == "<" and self.peek(1) == "=":
                self.advance(); self.advance()
                self._emit_at(TokenType.LTE, "<=", tok_line, tok_col)
                continue

            # < (lt)
            if ch == "<":
                self.advance()
                self._emit_at(TokenType.LT, "<", tok_line, tok_col)
                continue

            # >< (interfere) before > checks
            if ch == ">" and self.peek(1) == "<":
                self.advance(); self.advance()
                self._emit_at(TokenType.INTERFERE, "><", tok_line, tok_col)
                continue

            # >= (gte)
            if ch == ">" and self.peek(1) == "=":
                self.advance(); self.advance()
                self._emit_at(TokenType.GTE, ">=", tok_line, tok_col)
                continue

            # > (gt)
            if ch == ">":
                self.advance()
                self._emit_at(TokenType.GT, ">", tok_line, tok_col)
                continue

            # == (eq)
            if ch == "=" and self.peek(1) == "=":
                self.advance(); self.advance()
                self._emit_at(TokenType.EQ, "==", tok_line, tok_col)
                continue

            # = (assign)
            if ch == "=":
                self.advance()
                self._emit_at(TokenType.ASSIGN, "=", tok_line, tok_col)
                continue

            # != (neq)
            if ch == "!" and self.peek(1) == "=":
                self.advance(); self.advance()
                self._emit_at(TokenType.NEQ, "!=", tok_line, tok_col)
                continue

            # += (plus assign)
            if ch == "+" and self.peek(1) == "=":
                self.advance(); self.advance()
                self._emit_at(TokenType.PLUS_ASSIGN, "+=", tok_line, tok_col)
                continue

            # + (plus)
            if ch == "+":
                self.advance()
                self._emit_at(TokenType.PLUS, "+", tok_line, tok_col)
                continue

            # / (slash)
            if ch == "/":
                self.advance()
                self._emit_at(TokenType.SLASH, "/", tok_line, tok_col)
                continue

            # % (percent)
            if ch == "%":
                self.advance()
                self._emit_at(TokenType.PERCENT, "%", tok_line, tok_col)
                continue

            # .. (dotdot) before single .
            if ch == "." and self.peek(1) == ".":
                self.advance(); self.advance()
                self._emit_at(TokenType.DOTDOT, "..", tok_line, tok_col)
                continue

            # . (dot)
            if ch == ".":
                self.advance()
                self._emit_at(TokenType.DOT, ".", tok_line, tok_col)
                continue

            # ? (observe)
            if ch == "?":
                self.advance()
                self._emit_at(TokenType.OBSERVE, "?", tok_line, tok_col)
                continue

            # & (amp)
            if ch == "&":
                self.advance()
                self._emit_at(TokenType.AMP, "&", tok_line, tok_col)
                continue

            # Single-character delimiters
            single = {
                "(": TokenType.LPAREN,
                ")": TokenType.RPAREN,
                "[": TokenType.LBRACKET,
                "]": TokenType.RBRACKET,
                "{": TokenType.LBRACE,
                "}": TokenType.RBRACE,
                ",": TokenType.COMMA,
                ":": TokenType.COLON,
                ";": TokenType.SEMICOLON,
            }
            if ch in single:
                self.advance()
                self._emit_at(single[ch], ch, tok_line, tok_col)
                continue

            # ----------------------------------------------------------------
            # Unknown character
            # ----------------------------------------------------------------
            raise LexerError(f"Unexpected character {ch!r}", self.line, self.col)

        # --------------------------------------------------------------------
        # End of source: emit any remaining DEDENTs, then EOF
        # --------------------------------------------------------------------
        # Emit NEWLINE before DEDENTs if the last token was meaningful
        if self.tokens and self.tokens[-1].type not in (
            TokenType.NEWLINE, TokenType.INDENT, TokenType.DEDENT, TokenType.EOF
        ):
            self._emit_at(TokenType.NEWLINE, "\n", self.line, self.col)

        while len(self.indent_stack) > 1:
            self.indent_stack.pop()
            self._emit_at(TokenType.DEDENT, None, self.line, self.col)

        self._emit_at(TokenType.EOF, None, self.line, self.col)
        return self.tokens

    # ------------------------------------------------------------------
    # Internal helpers
    # ------------------------------------------------------------------

    def _skip_ws_and_newlines(self):
        """Skip whitespace including newlines (used inside multi-line literals)."""
        while self.pos < len(self.source) and self.source[self.pos] in (" ", "\t", "\n", "\r"):
            self.advance()
