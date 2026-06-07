import sys
from typing import List, Optional, Tuple, Any, Dict
from .lexer import Token, TokenType
from .ast_nodes import *


class ParseError(Exception):
    def __init__(self, msg: str, token: Token):
        super().__init__(
            f"Parse error at {token.line}:{token.col} "
            f"({token.type.name} '{token.value}'): {msg}"
        )
        self.token = token


class Parser:
    def __init__(self, tokens: List[Token]):
        # Strip comments; keep everything else (including NEWLINEs, INDENT, DEDENT)
        self.tokens = [t for t in tokens if t.type != TokenType.COMMENT]
        self.pos = 0

    # ── Cursor helpers ───────────────────────────────────────────────────────

    def peek(self, offset: int = 0) -> Token:
        """Return the token at pos+offset without consuming it."""
        idx = self.pos + offset
        if idx >= len(self.tokens):
            return self.tokens[-1]  # EOF token
        return self.tokens[idx]

    def advance(self) -> Token:
        """Consume and return the current token."""
        tok = self.tokens[self.pos]
        if self.pos < len(self.tokens) - 1:
            self.pos += 1
        return tok

    def check(self, *types: TokenType) -> bool:
        """Return True if the current token is one of the given types."""
        return self.peek().type in types

    def expect(self, type: TokenType) -> Token:
        """Consume the current token if it matches type, else raise ParseError."""
        tok = self.peek()
        if tok.type != type:
            raise ParseError(f"expected {type.name}", tok)
        return self.advance()

    def match(self, *types: TokenType) -> Optional[Token]:
        """If the current token matches one of types, consume and return it; else None."""
        if self.peek().type in types:
            return self.advance()
        return None

    def skip_newlines(self) -> None:
        """Consume any consecutive NEWLINE tokens."""
        while self.check(TokenType.NEWLINE):
            self.advance()

    # ── Top-level ────────────────────────────────────────────────────────────

    def parse(self) -> Program:
        """Entry point: parse the entire token stream into a Program node."""
        tok = self.peek()
        program = Program(line=tok.line, col=tok.col)
        self.skip_newlines()
        while not self.check(TokenType.EOF):
            node = self.parse_top_level()
            if node is not None:
                program.body.append(node)
            self.skip_newlines()
        return program

    def parse_top_level(self) -> Optional[Node]:
        """Parse one top-level construct: import, func, struct, object, or a statement."""
        self.skip_newlines()
        tok = self.peek()

        if tok.type == TokenType.EOF:
            return None

        if tok.type == TokenType.OBJECT:
            return self.parse_object()

        # Decorator(s) may precede func/struct
        if tok.type == TokenType.DECORATOR:
            decorators = self.parse_decorators()
            self.skip_newlines()
            if self.check(TokenType.FUNC):
                return self.parse_func(decorators=decorators)
            elif self.check(TokenType.STRUCT):
                return self.parse_struct(decorators=decorators)
            else:
                raise ParseError(
                    "decorator must be followed by 'func' or 'struct'", self.peek()
                )

        if tok.type == TokenType.IMPORT:
            return self.parse_import()
        if tok.type == TokenType.FROM:
            return self.parse_import()
        if tok.type == TokenType.FUNC:
            return self.parse_func()
        if tok.type == TokenType.STRUCT:
            return self.parse_struct()

        return self.parse_stmt()

    # ── Imports ──────────────────────────────────────────────────────────────

    def parse_import(self) -> ImportStmt:
        """
        import a.b.c
        import a.b.c as x
        from a.b import x, y
        """
        tok = self.peek()

        if self.match(TokenType.FROM):
            # from a.b.c import x, y
            module = self._parse_dotted_name()
            self.expect(TokenType.IMPORT)
            names: List[str] = []
            names.append(self.expect(TokenType.IDENTIFIER).value)
            while self.match(TokenType.COMMA):
                self.skip_newlines()
                names.append(self.expect(TokenType.IDENTIFIER).value)
            self.match(TokenType.NEWLINE)
            return ImportStmt(
                line=tok.line, col=tok.col,
                module=module, names=names, is_from=True
            )
        else:
            # import a.b.c [as x]
            self.expect(TokenType.IMPORT)
            module = self._parse_dotted_name()
            alias: Optional[str] = None
            if self.match(TokenType.AS):
                alias = self.expect(TokenType.IDENTIFIER).value
            self.match(TokenType.NEWLINE)
            return ImportStmt(
                line=tok.line, col=tok.col,
                module=module, alias=alias, is_from=False
            )

    def _parse_dotted_name(self) -> str:
        """Parse a.b.c and return as string."""
        parts = [self.expect(TokenType.IDENTIFIER).value]
        while self.check(TokenType.DOT):
            # peek ahead: only consume if followed by identifier
            if self.peek(1).type == TokenType.IDENTIFIER:
                self.advance()  # consume DOT
                parts.append(self.expect(TokenType.IDENTIFIER).value)
            else:
                break
        return ".".join(parts)

    # ── Decorators ───────────────────────────────────────────────────────────

    def parse_decorators(self) -> List[str]:
        """Collect one or more @name decorator tokens."""
        decorators: List[str] = []
        while self.check(TokenType.DECORATOR):
            tok = self.advance()  # the DECORATOR token; value is the decorator name
            decorators.append(tok.value)
            self.skip_newlines()
        return decorators

    # ── Functions ────────────────────────────────────────────────────────────

    def parse_func(
        self, decorators: Optional[List[str]] = None, is_method: bool = False
    ) -> FuncDef:
        """
        func name(params) -> type:
            block
        func<T> name(params) -> type:
            block
        """
        tok = self.expect(TokenType.FUNC)
        if decorators is None:
            decorators = []

        # Optional generic type params: func<T, U>
        type_params: List[str] = []
        if self.check(TokenType.LT):
            self.advance()  # consume <
            type_params.append(self.expect(TokenType.IDENTIFIER).value)
            while self.match(TokenType.COMMA):
                type_params.append(self.expect(TokenType.IDENTIFIER).value)
            self.expect(TokenType.GT)

        name_tok = self.expect(TokenType.IDENTIFIER)
        self.expect(TokenType.LPAREN)
        params = self.parse_params()
        self.expect(TokenType.RPAREN)

        # Optional return type: -> type
        return_type: Optional[TypeAnnot] = None
        if self.match(TokenType.ARROW):
            return_type = self.parse_type()

        self.expect(TokenType.COLON)
        self.match(TokenType.NEWLINE)
        body = self.parse_block()

        return FuncDef(
            line=tok.line, col=tok.col,
            name=name_tok.value,
            params=params,
            return_type=return_type,
            body=body,
            decorators=decorators,
            is_method=is_method,
            type_params=type_params,
        )

    def parse_params(self) -> List[Param]:
        """Parse a comma-separated list of parameters (may be empty)."""
        params: List[Param] = []
        self.skip_newlines()
        if self.check(TokenType.RPAREN):
            return params
        params.append(self.parse_param())
        while self.match(TokenType.COMMA):
            self.skip_newlines()
            if self.check(TokenType.RPAREN):
                break
            params.append(self.parse_param())
        return params

    def parse_param(self) -> Param:
        """
        name
        name: type
        name: type = default
        self
        """
        tok = self.peek()

        # 'self' parameter
        if self.check(TokenType.SELF):
            self.advance()
            return Param(line=tok.line, col=tok.col, name="self")

        name_tok = self.expect(TokenType.IDENTIFIER)
        type_annot: Optional[TypeAnnot] = None
        default: Optional[Node] = None

        if self.match(TokenType.COLON):
            type_annot = self.parse_type()

        if self.match(TokenType.ASSIGN):
            default = self.parse_expr()

        return Param(
            line=name_tok.line, col=name_tok.col,
            name=name_tok.value,
            type_annot=type_annot,
            default=default,
        )

    # ── Structs ──────────────────────────────────────────────────────────────

    def parse_struct(self, decorators: Optional[List[str]] = None) -> StructDef:
        """
        struct Name:
            field: type
            field: type = default
            func method(self, ...):
                block
        """
        tok = self.expect(TokenType.STRUCT)
        if decorators is None:
            decorators = []

        name_tok = self.expect(TokenType.IDENTIFIER)
        self.expect(TokenType.COLON)
        self.match(TokenType.NEWLINE)
        self.expect(TokenType.INDENT)

        fields: List[FieldDef] = []
        methods: List[FuncDef] = []

        self.skip_newlines()
        while not self.check(TokenType.DEDENT) and not self.check(TokenType.EOF):
            member = self.parse_field_or_method()
            if isinstance(member, FieldDef):
                fields.append(member)
            elif isinstance(member, FuncDef):
                methods.append(member)
            self.skip_newlines()

        self.expect(TokenType.DEDENT)

        return StructDef(
            line=tok.line, col=tok.col,
            name=name_tok.value,
            fields=fields,
            methods=methods,
        )

    def parse_field_or_method(self) -> Node:
        """Parse either a field definition or a method inside a struct body."""
        # Collect any decorators
        decorators: List[str] = []
        while self.check(TokenType.DECORATOR):
            decorators.extend(self.parse_decorators())

        if self.check(TokenType.FUNC):
            return self.parse_func(decorators=decorators, is_method=True)

        # Otherwise it's a field: name: type [= default]
        tok = self.peek()
        name_tok = self.expect(TokenType.IDENTIFIER)
        self.expect(TokenType.COLON)
        type_annot = self.parse_type()
        default: Optional[Node] = None
        if self.match(TokenType.ASSIGN):
            default = self.parse_expr()
        self.match(TokenType.NEWLINE)

        return FieldDef(
            line=tok.line, col=tok.col,
            name=name_tok.value,
            type_annot=type_annot,
            default=default,
        )

    # ── Types ────────────────────────────────────────────────────────────────

    # Keyword token types that map to base type names
    _TYPE_KEYWORDS = {
        TokenType.SPECT:     "spect",
        TokenType.INT:       "int",
        TokenType.FLOAT:     "float",
        TokenType.STR:       "str",
        TokenType.VOID:      "void",
        TokenType.BOOL:      "bool",
        TokenType.BYTE:      "byte",
        TokenType.DECINT:    "decint",
        TokenType.WAVFLOAT:  "wavfloat",
    }

    def parse_type(self) -> TypeAnnot:
        """
        Parse a type annotation:
          int | float | str | void | bool | byte | spect | decint | wavfloat
          Name[param, ...]     e.g. SpectMatrix[256, 256]
          *type                (pointer)
          func(type, ...) -> type
        """
        tok = self.peek()

        # Pointer type
        if self.check(TokenType.STAR):
            self.advance()
            inner = self.parse_type()
            return TypeAnnot(
                line=tok.line, col=tok.col,
                name=inner.name,
                params=inner.params,
                is_pointer=True,
            )

        # func type: func(type,...) -> type
        if self.check(TokenType.FUNC):
            self.advance()
            self.expect(TokenType.LPAREN)
            param_types: List[TypeAnnot] = []
            if not self.check(TokenType.RPAREN):
                param_types.append(self.parse_type())
                while self.match(TokenType.COMMA):
                    param_types.append(self.parse_type())
            self.expect(TokenType.RPAREN)
            ret: Optional[TypeAnnot] = None
            if self.match(TokenType.ARROW):
                ret = self.parse_type()
            # Encode as TypeAnnot with name "func"
            all_params = param_types + ([ret] if ret else [])
            return TypeAnnot(
                line=tok.line, col=tok.col,
                name="func",
                params=all_params,
            )

        # Keyword type names
        if tok.type in self._TYPE_KEYWORDS:
            self.advance()
            name = self._TYPE_KEYWORDS[tok.type]
            # No subscript for primitive types
            return TypeAnnot(line=tok.line, col=tok.col, name=name)

        # Named type (identifier), possibly with [...] subscripts
        name_tok = self.expect(TokenType.IDENTIFIER)
        type_params: List[TypeAnnot] = []
        if self.check(TokenType.LBRACKET):
            self.advance()
            # Params may be integer sizes or type names
            type_params.append(self._parse_type_param())
            while self.match(TokenType.COMMA):
                type_params.append(self._parse_type_param())
            self.expect(TokenType.RBRACKET)

        return TypeAnnot(
            line=name_tok.line, col=name_tok.col,
            name=name_tok.value,
            params=type_params,
        )

    def _parse_type_param(self) -> TypeAnnot:
        """Parse a type parameter inside [...]; can be an integer size or a type."""
        tok = self.peek()
        if tok.type == TokenType.INT_LIT:
            self.advance()
            # Represent numeric dim as TypeAnnot with name=str(value)
            return TypeAnnot(line=tok.line, col=tok.col, name=str(tok.value))
        return self.parse_type()

    # ── Blocks ───────────────────────────────────────────────────────────────

    def parse_block(self) -> List[Node]:
        """
        Expect INDENT, read statements until DEDENT, then consume DEDENT.
        Returns a list of statement nodes.
        """
        self.expect(TokenType.INDENT)
        stmts: List[Node] = []
        self.skip_newlines()
        while not self.check(TokenType.DEDENT) and not self.check(TokenType.EOF):
            stmt = self.parse_stmt()
            stmts.append(stmt)
            self.skip_newlines()
        self.expect(TokenType.DEDENT)
        return stmts

    # ── Statements ───────────────────────────────────────────────────────────

    def parse_stmt(self) -> Node:
        """Dispatch to the correct statement parser based on the current token."""
        self.skip_newlines()
        tok = self.peek()

        if tok.type == TokenType.IF:
            return self.parse_if()
        if tok.type == TokenType.WAVE_IF:
            return self.parse_wave_if()
        if tok.type == TokenType.FOR:
            return self.parse_for()
        if tok.type == TokenType.WHILE:
            return self.parse_while()
        if tok.type == TokenType.MATCH:
            return self.parse_match()
        if tok.type == TokenType.RETURN:
            return self.parse_return()
        if tok.type == TokenType.FREE:
            return self.parse_free()
        if tok.type == TokenType.FUNC:
            return self.parse_func()
        if tok.type == TokenType.STRUCT:
            return self.parse_struct()
        if tok.type == TokenType.IMPORT:
            return self.parse_import()
        if tok.type == TokenType.FROM:
            return self.parse_import()
        if tok.type == TokenType.C_INLINE_START:
            return self.parse_c_inline()
        # QFV / prediction statements
        if tok.type == TokenType.VAR:
            return self.parse_var()
        if tok.type == TokenType.SUPER:
            return self.parse_super()
        if tok.type == TokenType.PREDICT:
            return self.parse_predict()
        if tok.type == TokenType.SHOW:
            return self.parse_show()
        if tok.type == TokenType.OBJECT:
            return self.parse_object()
        # "observe" is an identifier (not a keyword) recognised by value
        if tok.type == TokenType.IDENTIFIER and tok.value == "observe":
            return self.parse_observe()
        if tok.type == TokenType.DECORATOR:
            decorators = self.parse_decorators()
            self.skip_newlines()
            if self.check(TokenType.FUNC):
                return self.parse_func(decorators=decorators)
            elif self.check(TokenType.STRUCT):
                return self.parse_struct(decorators=decorators)
            else:
                raise ParseError(
                    "decorator must be followed by 'func' or 'struct'", self.peek()
                )

        return self.parse_assignment_or_expr()

    def parse_if(self) -> IfStmt:
        """
        if condition:
            block
        [elif condition:
            block]*
        [else:
            block]
        """
        tok = self.expect(TokenType.IF)
        condition = self.parse_expr()
        self.expect(TokenType.COLON)
        self.match(TokenType.NEWLINE)
        then_body = self.parse_block()

        elif_clauses: List[Tuple[Node, List[Node]]] = []
        else_body: Optional[List[Node]] = None

        self.skip_newlines()
        while self.check(TokenType.ELIF):
            self.advance()
            elif_cond = self.parse_expr()
            self.expect(TokenType.COLON)
            self.match(TokenType.NEWLINE)
            elif_body = self.parse_block()
            elif_clauses.append((elif_cond, elif_body))
            self.skip_newlines()

        if self.check(TokenType.ELSE):
            self.advance()
            self.expect(TokenType.COLON)
            self.match(TokenType.NEWLINE)
            else_body = self.parse_block()

        return IfStmt(
            line=tok.line, col=tok.col,
            condition=condition,
            then_body=then_body,
            elif_clauses=elif_clauses,
            else_body=else_body,
        )

    def parse_wave_if(self) -> WaveIfStmt:
        """
        wave_if expr:
            at N:
                body
            at M:
                body
            else:
                body
        """
        tok = self.expect(TokenType.WAVE_IF)
        subject = self.parse_expr()
        self.expect(TokenType.COLON)
        self.match(TokenType.NEWLINE)
        self.expect(TokenType.INDENT)

        at_clauses: List[Tuple[int, List[Node]]] = []
        else_body: Optional[List[Node]] = None

        self.skip_newlines()
        while not self.check(TokenType.DEDENT) and not self.check(TokenType.EOF):
            if self.check(TokenType.AT_KW):
                self.advance()
                state_tok = self.expect(TokenType.INT_LIT)
                state_val = int(state_tok.value)
                self.expect(TokenType.COLON)
                self.match(TokenType.NEWLINE)
                body = self.parse_block()
                at_clauses.append((state_val, body))
            elif self.check(TokenType.ELSE):
                self.advance()
                self.expect(TokenType.COLON)
                self.match(TokenType.NEWLINE)
                else_body = self.parse_block()
            else:
                raise ParseError(
                    "expected 'at' or 'else' inside wave_if", self.peek()
                )
            self.skip_newlines()

        self.expect(TokenType.DEDENT)

        return WaveIfStmt(
            line=tok.line, col=tok.col,
            subject=subject,
            at_clauses=at_clauses,
            else_body=else_body,
        )

    def parse_for(self) -> Node:
        """
        for i in iterable:       -> ForStmt
        for s, w in expr:        -> WaveForStmt
        """
        tok = self.expect(TokenType.FOR)
        first_tok = self.expect(TokenType.IDENTIFIER)
        first_name = first_tok.value

        if self.match(TokenType.COMMA):
            # WaveForStmt: for state_var, weight_var in subject:
            second_tok = self.expect(TokenType.IDENTIFIER)
            self.expect(TokenType.IN)
            subject = self.parse_expr()
            self.expect(TokenType.COLON)
            self.match(TokenType.NEWLINE)
            body = self.parse_block()
            return WaveForStmt(
                line=tok.line, col=tok.col,
                state_var=first_name,
                weight_var=second_tok.value,
                subject=subject,
                body=body,
            )
        else:
            # Regular ForStmt: for target in iterable:
            self.expect(TokenType.IN)
            iterable = self.parse_expr()
            self.expect(TokenType.COLON)
            self.match(TokenType.NEWLINE)
            body = self.parse_block()
            return ForStmt(
                line=tok.line, col=tok.col,
                target=first_name,
                iterable=iterable,
                body=body,
            )

    def parse_while(self) -> WhileStmt:
        """while condition: block"""
        tok = self.expect(TokenType.WHILE)
        condition = self.parse_expr()
        self.expect(TokenType.COLON)
        self.match(TokenType.NEWLINE)
        body = self.parse_block()
        return WhileStmt(line=tok.line, col=tok.col, condition=condition, body=body)

    def parse_match(self) -> MatchStmt:
        """
        match expr:
            Fixed(v):
                body
            Range(lo, hi):
                body
            Wave(w):
                body
        """
        tok = self.expect(TokenType.MATCH)
        subject = self.parse_expr()
        self.expect(TokenType.COLON)
        self.match(TokenType.NEWLINE)
        self.expect(TokenType.INDENT)

        cases: List[MatchCase] = []
        self.skip_newlines()
        while not self.check(TokenType.DEDENT) and not self.check(TokenType.EOF):
            case = self._parse_match_case()
            cases.append(case)
            self.skip_newlines()

        self.expect(TokenType.DEDENT)

        return MatchStmt(
            line=tok.line, col=tok.col,
            subject=subject,
            cases=cases,
        )

    def _parse_match_case(self) -> MatchCase:
        """
        PatternName(binding1, binding2, ...):
            body
        """
        tok = self.peek()
        pattern_tok = self.expect(TokenType.IDENTIFIER)
        pattern = pattern_tok.value  # "Fixed", "Range", "Wave", or any user-defined name

        bindings: List[str] = []
        self.expect(TokenType.LPAREN)
        if not self.check(TokenType.RPAREN):
            bindings.append(self.expect(TokenType.IDENTIFIER).value)
            while self.match(TokenType.COMMA):
                bindings.append(self.expect(TokenType.IDENTIFIER).value)
        self.expect(TokenType.RPAREN)

        self.expect(TokenType.COLON)
        self.match(TokenType.NEWLINE)
        body = self.parse_block()

        return MatchCase(
            line=tok.line, col=tok.col,
            pattern=pattern,
            bindings=bindings,
            body=body,
        )

    def parse_return(self) -> ReturnStmt:
        """return [expr]"""
        tok = self.expect(TokenType.RETURN)
        value: Optional[Node] = None
        # If the next meaningful token isn't a statement terminator, parse a value
        if not self.check(TokenType.NEWLINE, TokenType.EOF, TokenType.DEDENT):
            value = self.parse_expr()
        self.match(TokenType.NEWLINE)
        return ReturnStmt(line=tok.line, col=tok.col, value=value)

    def parse_assignment_or_expr(self) -> Node:
        """
        Attempt to parse:
          name = expr
          name: type = expr
          name += expr  (augmented assignment)
          expr           (expression statement)
        """
        tok = self.peek()

        # Check for typed assignment: name: type [= expr]
        # We need to look ahead: IDENTIFIER COLON
        if (
            tok.type == TokenType.IDENTIFIER
            and self.peek(1).type == TokenType.COLON
        ):
            # Could be typed assignment or slice/dict — check further
            # Peek(2) should be a type keyword or identifier to be a typed assignment
            p2 = self.peek(2)
            _type_starts = (
                TokenType.SPECT, TokenType.INT, TokenType.FLOAT, TokenType.STR,
                TokenType.VOID, TokenType.BOOL, TokenType.BYTE, TokenType.DECINT,
                TokenType.WAVFLOAT, TokenType.IDENTIFIER, TokenType.STAR,
                TokenType.FUNC,
            )
            if p2.type in _type_starts:
                name_tok = self.advance()   # IDENTIFIER
                self.advance()              # COLON
                type_annot = self.parse_type()
                value: Optional[Node] = None
                if self.match(TokenType.ASSIGN):
                    value = self.parse_expr()
                self.match(TokenType.NEWLINE)
                return Assignment(
                    line=tok.line, col=tok.col,
                    target=Identifier(line=name_tok.line, col=name_tok.col, name=name_tok.value),
                    value=value,
                    type_annot=type_annot,
                )

        # Parse as expression first, then check for assignment operators
        expr = self.parse_expr()

        # Augmented assignment: +=, -=, *=
        aug_op = self.match(
            TokenType.PLUS_ASSIGN,
            TokenType.MINUS_ASSIGN,
            TokenType.STAR_ASSIGN,
        )
        if aug_op is not None:
            rhs = self.parse_expr()
            self.match(TokenType.NEWLINE)
            return AugAssignment(
                line=tok.line, col=tok.col,
                target=expr,
                op=aug_op.value,
                value=rhs,
            )

        # Simple assignment: =
        if self.match(TokenType.ASSIGN):
            rhs = self.parse_expr()
            self.match(TokenType.NEWLINE)
            return Assignment(
                line=tok.line, col=tok.col,
                target=expr,
                value=rhs,
            )

        # Plain expression statement
        self.match(TokenType.NEWLINE)
        return ExprStmt(line=tok.line, col=tok.col, expr=expr)

    def parse_free(self) -> FreeStmt:
        """free expr"""
        tok = self.expect(TokenType.FREE)
        target = self.parse_expr()
        self.match(TokenType.NEWLINE)
        return FreeStmt(line=tok.line, col=tok.col, target=target)

    def parse_alloc(self) -> AllocExpr:
        """alloc type"""
        tok = self.expect(TokenType.ALLOC)
        type_annot = self.parse_type()
        return AllocExpr(line=tok.line, col=tok.col, type_annot=type_annot)

    # ── Expressions (precedence climbing) ────────────────────────────────────

    def parse_expr(self) -> Node:
        """Top-level expression entry point (lowest precedence: or)."""
        return self.parse_or_expr()

    def parse_or_expr(self) -> Node:
        """or-expression (lowest binary precedence)."""
        left = self.parse_and_expr()
        while self.check(TokenType.OR):
            op_tok = self.advance()
            right = self.parse_and_expr()
            left = BinaryOp(
                line=op_tok.line, col=op_tok.col,
                left=left, op="or", right=right
            )
        return left

    def parse_and_expr(self) -> Node:
        """and-expression."""
        left = self.parse_not_expr()
        while self.check(TokenType.AND):
            op_tok = self.advance()
            right = self.parse_not_expr()
            left = BinaryOp(
                line=op_tok.line, col=op_tok.col,
                left=left, op="and", right=right
            )
        return left

    def parse_not_expr(self) -> Node:
        """not-expression (unary logical negation)."""
        if self.check(TokenType.NOT):
            op_tok = self.advance()
            operand = self.parse_not_expr()
            return UnaryOp(line=op_tok.line, col=op_tok.col, op="not", operand=operand)
        return self.parse_comparison()

    _CMP_OPS = {
        TokenType.EQ:       "==",
        TokenType.NEQ:      "!=",
        TokenType.LT:       "<",
        TokenType.GT:       ">",
        TokenType.LTE:      "<=",
        TokenType.GTE:      ">=",
        TokenType.FUZZY_EQ: "~=",
    }

    def parse_comparison(self) -> Node:
        """Comparison operators: ==, !=, <, >, <=, >=, ~="""
        left = self.parse_wave_ops()
        while self.peek().type in self._CMP_OPS:
            op_tok = self.advance()
            op_str = self._CMP_OPS[op_tok.type]
            right = self.parse_wave_ops()
            left = BinaryOp(
                line=op_tok.line, col=op_tok.col,
                left=left, op=op_str, right=right
            )
        return left

    _WAVE_OPS = {
        TokenType.COLLAPSE:  "~>",
        TokenType.SPREAD_OP: "<~",
        TokenType.INTERFERE: "><",
        TokenType.RESONATE:  "<>",
    }

    def parse_wave_ops(self) -> Node:
        """Wave operators: ~>, <~, ><, <>"""
        left = self.parse_additive()
        while self.peek().type in self._WAVE_OPS:
            op_tok = self.advance()
            op_str = self._WAVE_OPS[op_tok.type]
            right = self.parse_additive()
            # Use specialised nodes for collapse/spread; BinaryOp for others
            if op_tok.type == TokenType.COLLAPSE:
                left = CollapseExpr(
                    line=op_tok.line, col=op_tok.col,
                    source=left, target=right
                )
            elif op_tok.type == TokenType.SPREAD_OP:
                left = SpreadExpr(
                    line=op_tok.line, col=op_tok.col,
                    source=left, target=right
                )
            else:
                left = BinaryOp(
                    line=op_tok.line, col=op_tok.col,
                    left=left, op=op_str, right=right
                )
        return left

    def parse_additive(self) -> Node:
        """Additive operators: +, -"""
        left = self.parse_multiplicative()
        while self.check(TokenType.PLUS, TokenType.MINUS):
            op_tok = self.advance()
            right = self.parse_multiplicative()
            left = BinaryOp(
                line=op_tok.line, col=op_tok.col,
                left=left, op=op_tok.value, right=right
            )
        return left

    def parse_multiplicative(self) -> Node:
        """Multiplicative operators: *, /, %, @"""
        left = self.parse_power()
        while self.check(
            TokenType.STAR, TokenType.SLASH, TokenType.PERCENT, TokenType.MATMUL
        ):
            op_tok = self.advance()
            right = self.parse_power()
            left = BinaryOp(
                line=op_tok.line, col=op_tok.col,
                left=left, op=op_tok.value, right=right
            )
        return left

    def parse_power(self) -> Node:
        """Power operator: ** (right-associative)"""
        base = self.parse_unary()
        if self.check(TokenType.POWER):
            op_tok = self.advance()
            # Right-associative: recurse into parse_power
            exp = self.parse_power()
            return BinaryOp(
                line=op_tok.line, col=op_tok.col,
                left=base, op="**", right=exp
            )
        return base

    def parse_unary(self) -> Node:
        """Unary operators: -, not, ? (observe)"""
        tok = self.peek()
        if self.check(TokenType.MINUS):
            self.advance()
            operand = self.parse_unary()
            return UnaryOp(line=tok.line, col=tok.col, op="-", operand=operand)
        if self.check(TokenType.NOT):
            self.advance()
            operand = self.parse_unary()
            return UnaryOp(line=tok.line, col=tok.col, op="not", operand=operand)
        if self.check(TokenType.OBSERVE):
            self.advance()
            operand = self.parse_unary()
            return UnaryOp(line=tok.line, col=tok.col, op="?", operand=operand)
        return self.parse_postfix()

    def parse_postfix(self) -> Node:
        """
        Postfix: function calls, indexing, attribute access, method calls.
          expr(args)          -> CallExpr
          expr[index]         -> IndexExpr
          expr.name           -> AttributeExpr   (if no LPAREN follows)
          expr.name(args)     -> MethodCall
          expr..              -> RangeExpr (dotdot range, parsed specially below)
        """
        node = self.parse_primary()

        while True:
            if self.check(TokenType.LPAREN):
                # Function/callable call
                call_tok = self.peek()
                args, kwargs = self.parse_call_args()
                node = CallExpr(
                    line=call_tok.line, col=call_tok.col,
                    callee=node, args=args, kwargs=kwargs
                )
            elif self.check(TokenType.LBRACKET):
                # Index expression
                idx_tok = self.advance()  # consume [
                # Multi-dimensional index: [a, b, ...]
                indices: List[Node] = [self.parse_expr()]
                while self.match(TokenType.COMMA):
                    indices.append(self.parse_expr())
                self.expect(TokenType.RBRACKET)
                index = indices[0] if len(indices) == 1 else ArrayLiteral(
                    line=idx_tok.line, col=idx_tok.col, elements=indices
                )
                node = IndexExpr(
                    line=idx_tok.line, col=idx_tok.col,
                    obj=node, index=index
                )
            elif self.check(TokenType.DOT):
                # Attribute access or method call
                # But first: check for DOTDOT (..) range operator
                if self.peek(1).type == TokenType.DOT:
                    # This is .., not .name — stop postfix chain; handled at additive level
                    # Actually DOTDOT is a single token so this shouldn't happen;
                    # but guard defensively
                    break
                dot_tok = self.advance()  # consume .
                attr_tok = self.expect(TokenType.IDENTIFIER)
                if self.check(TokenType.LPAREN):
                    # Method call
                    m_args, m_kwargs = self.parse_call_args()
                    node = MethodCall(
                        line=dot_tok.line, col=dot_tok.col,
                        obj=node, method=attr_tok.value, args=m_args
                    )
                else:
                    node = AttributeExpr(
                        line=dot_tok.line, col=dot_tok.col,
                        obj=node, attr=attr_tok.value
                    )
            elif self.check(TokenType.DOTDOT):
                # Range expression: start..stop
                range_tok = self.advance()
                stop = self.parse_primary()
                node = RangeExpr(
                    line=range_tok.line, col=range_tok.col,
                    start=node, stop=stop
                )
            else:
                break

        return node

    def parse_primary(self) -> Node:
        """
        Parse a primary expression:
          integer literal, float literal, string literal, bool literal, null,
          spect wave/range literal, identifier, parenthesised expression,
          array literal, alloc expression, c_inline block.
        """
        tok = self.peek()

        # Integer literal
        if tok.type == TokenType.INT_LIT:
            self.advance()
            return IntLiteral(line=tok.line, col=tok.col, value=int(tok.value))

        # Float literal
        if tok.type == TokenType.FLOAT_LIT:
            self.advance()
            return FloatLiteral(line=tok.line, col=tok.col, value=float(tok.value))

        # String literal
        if tok.type == TokenType.STRING_LIT:
            self.advance()
            return StringLiteral(line=tok.line, col=tok.col, value=tok.value)

        # Boolean literals
        if tok.type == TokenType.TRUE:
            self.advance()
            return BoolLiteral(line=tok.line, col=tok.col, value=True)
        if tok.type == TokenType.FALSE:
            self.advance()
            return BoolLiteral(line=tok.line, col=tok.col, value=False)

        # Null literal
        if tok.type == TokenType.NULL:
            self.advance()
            return NullLiteral(line=tok.line, col=tok.col)

        # SpectWaveLiteral: the lexer produces a dict {int: float} as value
        if tok.type == TokenType.SPECT_WAVE_LIT:
            self.advance()
            return SpectWaveLiteral(
                line=tok.line, col=tok.col,
                weights=tok.value
            )

        # SpectRangeLiteral: the lexer produces a (lo, hi) tuple as value
        if tok.type == TokenType.SPECT_RANGE_LIT:
            self.advance()
            lo, hi = tok.value
            return SpectRangeLiteral(line=tok.line, col=tok.col, lo=lo, hi=hi)

        # Array literal: [...]
        if tok.type == TokenType.LBRACKET:
            return self.parse_array_literal()

        # Alloc expression
        if tok.type == TokenType.ALLOC:
            return self.parse_alloc()

        # C inline block
        if tok.type == TokenType.C_INLINE_START:
            return self.parse_c_inline()

        # Parenthesised expression
        if tok.type == TokenType.LPAREN:
            self.advance()
            self.skip_newlines()
            expr = self.parse_expr()
            self.skip_newlines()
            self.expect(TokenType.RPAREN)
            return expr

        # 'self' as an expression
        if tok.type == TokenType.SELF:
            self.advance()
            return Identifier(line=tok.line, col=tok.col, name="self")

        # Identifier (variable reference)
        if tok.type == TokenType.IDENTIFIER:
            self.advance()
            return Identifier(line=tok.line, col=tok.col, name=tok.value)

        # Keyword that can appear as a type-name in an expression context
        # (e.g. spect as a constructor call: spect(...))
        if tok.type in self._TYPE_KEYWORDS:
            self.advance()
            name = self._TYPE_KEYWORDS[tok.type]
            return Identifier(line=tok.line, col=tok.col, name=name)

        raise ParseError("unexpected token in expression", tok)

    def parse_call_args(self) -> Tuple[List[Node], Dict[str, Node]]:
        """
        Parse the argument list of a call: (arg1, arg2, kw=val, ...)
        Returns (positional_args, kwargs_dict).
        """
        self.expect(TokenType.LPAREN)
        positional: List[Node] = []
        kwargs: Dict[str, Node] = {}

        self.skip_newlines()
        if not self.check(TokenType.RPAREN):
            self._parse_one_arg(positional, kwargs)
            while self.match(TokenType.COMMA):
                self.skip_newlines()
                if self.check(TokenType.RPAREN):
                    break
                self._parse_one_arg(positional, kwargs)

        self.skip_newlines()
        self.expect(TokenType.RPAREN)
        return positional, kwargs

    def _parse_one_arg(
        self,
        positional: List[Node],
        kwargs: Dict[str, Node],
    ) -> None:
        """Parse a single argument, appending to positional or kwargs.

        Handles both Python-style (name=value) and QLang-style (name: value)
        keyword arguments.
        """
        # keyword argument: name=value  (look-ahead: IDENTIFIER ASSIGN)
        if (
            self.peek().type == TokenType.IDENTIFIER
            and self.peek(1).type == TokenType.ASSIGN
        ):
            key_tok = self.advance()   # IDENTIFIER
            self.advance()             # ASSIGN (=)
            val = self.parse_expr()
            kwargs[key_tok.value] = val
        # QLang colon-style kwarg: name: value  (look-ahead: IDENTIFIER COLON)
        elif (
            self.peek().type == TokenType.IDENTIFIER
            and self.peek(1).type == TokenType.COLON
        ):
            key_tok = self.advance()   # IDENTIFIER
            self.advance()             # COLON (:)
            val = self.parse_expr()
            kwargs[key_tok.value] = val
        else:
            positional.append(self.parse_expr())

    def parse_array_literal(self) -> ArrayLiteral:
        """
        [expr, expr, ...]
        Supports nested arrays (for matrix literals): [[...], [...]]
        """
        tok = self.expect(TokenType.LBRACKET)
        elements: List[Node] = []

        self.skip_newlines()
        if not self.check(TokenType.RBRACKET):
            elements.append(self.parse_expr())
            while self.match(TokenType.COMMA):
                self.skip_newlines()
                if self.check(TokenType.RBRACKET):
                    break
                elements.append(self.parse_expr())

        self.skip_newlines()
        self.expect(TokenType.RBRACKET)
        return ArrayLiteral(line=tok.line, col=tok.col, elements=elements)

    # ── QFV / Prediction statements ──────────────────────────────────────────

    def parse_var(self) -> VarAssignment:
        """var name = expr  — plain scalar variable declaration."""
        tok = self.expect(TokenType.VAR)
        name_tok = self.expect(TokenType.IDENTIFIER)
        self.expect(TokenType.ASSIGN)
        value = self.parse_expr()
        self.match(TokenType.NEWLINE)
        return VarAssignment(line=tok.line, col=tok.col, name=name_tok.value, value=value)

    def parse_super(self) -> SuperAssignment:
        """super name = gaussian(...) / uniform(...) / discrete({...})"""
        tok = self.expect(TokenType.SUPER)
        name_tok = self.expect(TokenType.IDENTIFIER)
        self.expect(TokenType.ASSIGN)
        value = self.parse_expr()
        self.match(TokenType.NEWLINE)
        return SuperAssignment(line=tok.line, col=tok.col, name=name_tok.value, value=value)

    def parse_predict(self) -> PredictBlock:
        """
        predict <number> seconds, step <number>:
            body
        """
        tok = self.expect(TokenType.PREDICT)

        # Parse duration: <float|int> <unit>
        dur_tok = self.peek()
        if dur_tok.type == TokenType.FLOAT_LIT:
            duration = float(self.advance().value)
        elif dur_tok.type == TokenType.INT_LIT:
            duration = float(self.advance().value)
        else:
            raise ParseError("expected duration number after 'predict'", dur_tok)

        # Consume the time unit identifier (e.g. "seconds", "s", "minutes")
        if self.check(TokenType.IDENTIFIER):
            self.advance()   # consume "seconds" / "s" / etc — ignored, always seconds

        # Optional ", step <number>"
        step = 0.1  # default
        if self.match(TokenType.COMMA):
            # Expect identifier "step"
            if self.check(TokenType.IDENTIFIER) and self.peek().value == "step":
                self.advance()   # consume "step"
            step_tok = self.peek()
            if step_tok.type == TokenType.FLOAT_LIT:
                step = float(self.advance().value)
            elif step_tok.type == TokenType.INT_LIT:
                step = float(self.advance().value)

        self.expect(TokenType.COLON)
        self.match(TokenType.NEWLINE)
        body = self.parse_block()

        return PredictBlock(
            line=tok.line, col=tok.col,
            duration=duration,
            step=step,
            body=body,
        )

    def parse_show(self) -> ShowStmt:
        """
        show var1, var2 [, var3 ...]
        show var1, var2 as "prefix"    (optional save prefix)
        """
        tok = self.expect(TokenType.SHOW)
        variables: List[str] = []
        name_tok = self.expect(TokenType.IDENTIFIER)
        variables.append(name_tok.value)
        while self.match(TokenType.COMMA):
            self.skip_newlines()
            # Check for 'as "prefix"' sentinel — if the next token is not an
            # identifier, stop collecting variable names.
            if not self.check(TokenType.IDENTIFIER):
                break
            next_tok = self.peek()
            if next_tok.value == "as":
                self.advance()  # consume "as"
                break
            variables.append(self.advance().value)

        # Optional "as <string>" suffix: show pos_x, pos_y as "ball"
        if self.check(TokenType.AS) or (
            self.check(TokenType.IDENTIFIER) and self.peek().value == "as"
        ):
            self.advance()   # consume 'as'

        save_prefix: Optional[str] = None
        if self.check(TokenType.STRING_LIT):
            save_prefix = self.advance().value

        self.match(TokenType.NEWLINE)
        return ShowStmt(
            line=tok.line, col=tok.col,
            variables=variables,
            save_prefix=save_prefix,
        )

    def parse_object(self) -> ObjectDef:
        """
        object Name:
            dimensions:
                kinematic: pos_x = 100.0, pos_y = 50.0
                state:     bounce_coeff = gaussian(center: 0.75, spread: 0.08)
                intent:    dir = discrete(forward: 0.6, left: 0.2, right: 0.2)
            predict 3 seconds, step 0.05:
                body
        """
        tok = self.expect(TokenType.OBJECT)
        name_tok = self.expect(TokenType.IDENTIFIER)
        self.expect(TokenType.COLON)
        self.match(TokenType.NEWLINE)
        self.expect(TokenType.INDENT)
        self.skip_newlines()

        dimension_groups: list = []
        predict_block = None

        while not self.check(TokenType.DEDENT) and not self.check(TokenType.EOF):
            cur = self.peek()

            # dimensions: section
            if cur.type == TokenType.DIMENSIONS:
                self.advance()   # consume "dimensions"
                self.expect(TokenType.COLON)
                self.match(TokenType.NEWLINE)
                self.expect(TokenType.INDENT)
                self.skip_newlines()
                while not self.check(TokenType.DEDENT) and not self.check(TokenType.EOF):
                    if self.check(TokenType.IDENTIFIER):
                        dimension_groups.append(self.parse_dimension_group())
                    else:
                        break
                    self.skip_newlines()
                self.expect(TokenType.DEDENT)

            # predict block (physics)
            elif cur.type == TokenType.PREDICT:
                predict_block = self.parse_predict()

            else:
                # Skip unrecognised lines inside the object body gracefully
                self.parse_stmt()

            self.skip_newlines()

        self.expect(TokenType.DEDENT)
        return ObjectDef(
            line=tok.line, col=tok.col,
            name=name_tok.value,
            dimension_groups=dimension_groups,
            predict_block=predict_block,
        )

    def parse_dimension_group(self) -> DimensionGroupNode:
        """
        Parse one dimension group line:
            kinematic: pos_x = 100.0, pos_y = 50.0, vel_x = 200.0
        The group name is any identifier ("kinematic", "state", "intent", …).
        """
        tok = self.peek()
        group_name = self.advance().value   # IDENTIFIER — group name

        self.expect(TokenType.COLON)

        vars_list = []
        # Parse name = expr pairs until end of line
        while not self.check(TokenType.NEWLINE, TokenType.DEDENT, TokenType.EOF):
            name_tok = self.expect(TokenType.IDENTIFIER)
            self.expect(TokenType.ASSIGN)
            value = self.parse_expr()
            vars_list.append((name_tok.value, value))
            if not self.match(TokenType.COMMA):
                break

        self.match(TokenType.NEWLINE)
        return DimensionGroupNode(
            line=tok.line, col=tok.col,
            group_type=group_name,
            vars=vars_list,
        )

    def parse_observe(self) -> ObserveStmt:
        """
        observe ObjectName var = value, var = value spread N
        The leading 'observe' identifier has already been peeked; consume it here.
        """
        tok = self.advance()   # consume the IDENTIFIER("observe") token

        # Object name (identifier)
        object_name = ""
        if self.check(TokenType.IDENTIFIER):
            object_name = self.advance().value

        # var = expr pairs
        measurements: dict = {}
        while self.check(TokenType.IDENTIFIER):
            # "spread" signals end of measurement list
            if self.peek().value == "spread":
                break
            var_name = self.advance().value
            self.expect(TokenType.ASSIGN)
            value = self.parse_expr()
            measurements[var_name] = value
            if not self.match(TokenType.COMMA):
                break

        # Optional: spread N
        spread = 5.0
        if self.check(TokenType.IDENTIFIER) and self.peek().value == "spread":
            self.advance()   # consume "spread"
            sp_tok = self.peek()
            if sp_tok.type in (TokenType.FLOAT_LIT, TokenType.INT_LIT):
                spread = float(self.advance().value)

        self.match(TokenType.NEWLINE)
        return ObserveStmt(
            line=tok.line, col=tok.col,
            object_name=object_name,
            measurements=measurements,
            spread=spread,
        )

    def parse_c_inline(self) -> CInlineBlock:
        """
        Parse a C inline block starting with C_INLINE_START.
        The lexer is expected to produce a C_INLINE_START token whose value
        contains the raw C source text.
        """
        tok = self.expect(TokenType.C_INLINE_START)
        # The lexer stores the raw C code in tok.value
        return CInlineBlock(line=tok.line, col=tok.col, code=tok.value)
