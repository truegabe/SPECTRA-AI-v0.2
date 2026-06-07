"""
SPECTRA semantic analyzer.
Validates AST before code generation:
  - variables defined before use
  - function call argument counts (basic)
  - basic type inference/propagation
  - return type matching (basic)
"""
from .ast_nodes import (
    Node, Program, ImportStmt, FuncDef, Param, TypeAnnot, StructDef, FieldDef,
    Block, Assignment, AugAssignment, ReturnStmt,
    IfStmt, WaveIfStmt, ForStmt, WaveForStmt, WhileStmt, MatchStmt, MatchCase,
    ExprStmt, BinaryOp, UnaryOp, CallExpr, IndexExpr, AttributeExpr, MethodCall,
    Identifier, IntLiteral, FloatLiteral, StringLiteral, BoolLiteral, NullLiteral,
    SpectFixedLiteral, SpectRangeLiteral, SpectWaveLiteral,
    ArrayLiteral, AllocExpr, FreeStmt, CInlineBlock, CollapseExpr, SpreadExpr, RangeExpr,
)
from typing import Dict, List, Optional


class SemanticError(Exception):
    def __init__(self, msg: str, node: Node):
        line = getattr(node, 'line', 0)
        super().__init__(f"Semantic error at line {line}: {msg}")
        self.node = node


class Scope:
    """A single lexical scope holding name→type mappings."""

    def __init__(self, parent: Optional['Scope'] = None):
        self.parent = parent
        self.symbols: Dict[str, str] = {}   # name → type string

    def define(self, name: str, type_str: str) -> None:
        self.symbols[name] = type_str

    def lookup(self, name: str) -> Optional[str]:
        """Walk up the parent chain to resolve *name*."""
        scope: Optional[Scope] = self
        while scope is not None:
            if name in scope.symbols:
                return scope.symbols[name]
            scope = scope.parent
        return None


# Built-in functions with their expected argument counts (-1 = variadic / flexible).
_BUILTINS: Dict[str, int] = {
    "print": 1,
    "range": -1,   # 1 or 2
    "zeros": 1,
    "ones": 1,
    "random_wave": 1,
    "sizeof": 1,
    "len": 1,
}

# Built-in methods on Specton values.
_SPECT_METHODS = {
    "collapse", "observe", "peak", "entropy", "normalize",
    "amplify", "attenuate", "invert", "to_wave", "to_fixed",
    "spread", "interfere", "resonate", "weight_at", "print_wave",
    "states",
}

# Built-in methods on array/matrix values.
_ARRAY_METHODS = {"shape", "batches", "dot"}


def _type_from_annot(annot: Optional[TypeAnnot]) -> str:
    """Turn a TypeAnnot node into a type string (or 'spect' if None)."""
    if annot is None:
        return "spect"
    if annot.is_pointer:
        return f"*{annot.name}"
    return annot.name


class SemanticAnalyzer:
    def __init__(self):
        self.scope: Scope = Scope()
        self.errors: List[SemanticError] = []
        self.current_func_return: Optional[str] = None
        # Map of function name → (param_count, return_type)
        self._func_sigs: Dict[str, tuple] = {}

    # ------------------------------------------------------------------ #
    # Public entry                                                         #
    # ------------------------------------------------------------------ #

    def analyze(self, program: Program) -> bool:
        """Run analysis. Returns True if no errors were found."""
        self.visit_program(program)
        return len(self.errors) == 0

    # ------------------------------------------------------------------ #
    # Scope helpers                                                        #
    # ------------------------------------------------------------------ #

    def push_scope(self) -> None:
        self.scope = Scope(parent=self.scope)

    def pop_scope(self) -> None:
        if self.scope.parent is not None:
            self.scope = self.scope.parent

    def error(self, msg: str, node: Node) -> None:
        err = SemanticError(msg, node)
        self.errors.append(err)

    # ------------------------------------------------------------------ #
    # Visitor dispatch                                                     #
    # ------------------------------------------------------------------ #

    def visit(self, node: Node) -> None:
        """Dispatch to the appropriate visit_* method, ignoring unknown nodes."""
        if node is None:
            return
        method_name = "visit_" + type(node).__name__.lower()
        method = getattr(self, method_name, None)
        if method is not None:
            method(node)
        # Unknown node types are silently skipped.

    def visit_program(self, node: Program) -> None:
        # First pass: register all top-level function signatures so forward
        # calls work.
        for stmt in node.body:
            if isinstance(stmt, FuncDef):
                param_count = len(stmt.params)
                ret_type = _type_from_annot(stmt.return_type)
                self._func_sigs[stmt.name] = (param_count, ret_type)
                self.scope.define(stmt.name, "func")
            elif isinstance(stmt, StructDef):
                self.scope.define(stmt.name, "struct")

        # Second pass: full analysis.
        for stmt in node.body:
            self.visit(stmt)

    def visit_importstmt(self, node: ImportStmt) -> None:
        # Define the imported name(s) in scope as "module".
        if node.is_from:
            for name in node.names:
                self.scope.define(name, "module")
        else:
            alias = node.alias or node.module.split(".")[0]
            self.scope.define(alias, "module")

    def visit_funcdef(self, node: FuncDef) -> None:
        # Already registered in the first pass for top-level; re-register here
        # in case this is a nested function.
        param_count = len(node.params)
        ret_type = _type_from_annot(node.return_type)
        self._func_sigs[node.name] = (param_count, ret_type)
        self.scope.define(node.name, "func")

        saved_return = self.current_func_return
        self.current_func_return = ret_type

        self.push_scope()
        for param in node.params:
            ptype = _type_from_annot(param.type_annot)
            self.scope.define(param.name, ptype)
        for stmt in node.body:
            self.visit(stmt)
        self.pop_scope()

        self.current_func_return = saved_return

    def visit_structdef(self, node: StructDef) -> None:
        self.scope.define(node.name, "struct")
        self.push_scope()
        for field in node.fields:
            ftype = _type_from_annot(field.type_annot)
            self.scope.define(field.name, ftype)
        for method in node.methods:
            self.visit_funcdef(method)
        self.pop_scope()

    def visit_assignment(self, node: Assignment) -> None:
        val_type = self.visit_expr(node.value)
        annot_type = _type_from_annot(node.type_annot)

        # Determine target name
        target_name: Optional[str] = None
        if isinstance(node.target, Identifier):
            target_name = node.target.name
        elif isinstance(node.target, AttributeExpr):
            # struct field assignment — base must be defined
            self.visit_expr(node.target.obj)
            return
        elif isinstance(node.target, IndexExpr):
            self.visit_expr(node.target.obj)
            self.visit_expr(node.target.index)
            return

        if target_name is not None:
            effective_type = annot_type if annot_type != "spect" or node.type_annot else val_type
            self.scope.define(target_name, effective_type or "spect")

    def visit_augassignment(self, node: AugAssignment) -> None:
        if isinstance(node.target, Identifier):
            if self.scope.lookup(node.target.name) is None:
                self.error(f"Undefined variable '{node.target.name}'", node)
        self.visit_expr(node.value)

    def visit_returnstmt(self, node: ReturnStmt) -> None:
        if node.value is not None:
            ret_type = self.visit_expr(node.value)
            if self.current_func_return and self.current_func_return != "void":
                # Very basic check: just warn if types are obviously incompatible.
                if (self.current_func_return in ("int", "float") and
                        ret_type == "spect"):
                    self.error(
                        f"Return type mismatch: expected '{self.current_func_return}' "
                        f"but expression is 'spect'",
                        node,
                    )
        else:
            if (self.current_func_return and
                    self.current_func_return not in ("void", "spect")):
                pass  # bare return in non-void function — warn lightly
                # (not a hard error for now)

    def visit_ifstmt(self, node: IfStmt) -> None:
        self.visit_expr(node.condition)
        self.push_scope()
        for stmt in node.then_body:
            self.visit(stmt)
        self.pop_scope()
        for cond, body in node.elif_clauses:
            self.visit_expr(cond)
            self.push_scope()
            for stmt in body:
                self.visit(stmt)
            self.pop_scope()
        if node.else_body:
            self.push_scope()
            for stmt in node.else_body:
                self.visit(stmt)
            self.pop_scope()

    def visit_waveifstmt(self, node: WaveIfStmt) -> None:
        self.visit_expr(node.subject)
        for _state_val, body in node.at_clauses:
            self.push_scope()
            for stmt in body:
                self.visit(stmt)
            self.pop_scope()
        if node.else_body:
            self.push_scope()
            for stmt in node.else_body:
                self.visit(stmt)
            self.pop_scope()

    def visit_forstmt(self, node: ForStmt) -> None:
        self.visit_expr(node.iterable)
        self.push_scope()
        self.scope.define(node.target, "int")
        for stmt in node.body:
            self.visit(stmt)
        self.pop_scope()

    def visit_waveforstmt(self, node: WaveForStmt) -> None:
        self.visit_expr(node.subject)
        self.push_scope()
        self.scope.define(node.state_var, "int")
        self.scope.define(node.weight_var, "float")
        for stmt in node.body:
            self.visit(stmt)
        self.pop_scope()

    def visit_whilestmt(self, node: WhileStmt) -> None:
        self.visit_expr(node.condition)
        self.push_scope()
        for stmt in node.body:
            self.visit(stmt)
        self.pop_scope()

    def visit_matchstmt(self, node: MatchStmt) -> None:
        self.visit_expr(node.subject)
        for case in node.cases:
            self.visit_matchcase(case)

    def visit_matchcase(self, node: MatchCase) -> None:
        self.push_scope()
        # Bind pattern variables
        pattern = node.pattern
        if pattern == "Fixed" and node.bindings:
            self.scope.define(node.bindings[0], "byte")
        elif pattern == "Range" and len(node.bindings) >= 2:
            self.scope.define(node.bindings[0], "byte")
            self.scope.define(node.bindings[1], "byte")
        elif pattern == "Wave" and node.bindings:
            self.scope.define(node.bindings[0], "spect")
        for stmt in node.body:
            self.visit(stmt)
        self.pop_scope()

    def visit_exprstmt(self, node: ExprStmt) -> None:
        self.visit_expr(node.expr)

    def visit_freestmt(self, node: FreeStmt) -> None:
        self.visit_expr(node.target)

    def visit_cinlineblock(self, node: CInlineBlock) -> None:
        pass  # raw C — nothing to check

    def visit_block(self, node: Block) -> None:
        self.push_scope()
        for stmt in node.stmts:
            self.visit(stmt)
        self.pop_scope()

    # ------------------------------------------------------------------ #
    # Expression visitor — returns inferred type string                   #
    # ------------------------------------------------------------------ #

    def visit_expr(self, node: Node) -> str:
        """Visit an expression node and return its inferred type string."""
        if node is None:
            return "void"

        if isinstance(node, IntLiteral):
            return "int"
        if isinstance(node, FloatLiteral):
            return "float"
        if isinstance(node, StringLiteral):
            return "str"
        if isinstance(node, BoolLiteral):
            return "bool"
        if isinstance(node, NullLiteral):
            return "void"
        if isinstance(node, SpectFixedLiteral):
            return "spect"
        if isinstance(node, SpectRangeLiteral):
            return "spect"
        if isinstance(node, SpectWaveLiteral):
            return "spect"
        if isinstance(node, ArrayLiteral):
            return self._visit_array_literal(node)
        if isinstance(node, Identifier):
            return self._visit_identifier(node)
        if isinstance(node, BinaryOp):
            return self.visit_binary_op(node)
        if isinstance(node, UnaryOp):
            return self._visit_unary_op(node)
        if isinstance(node, CallExpr):
            return self.visit_call_expr(node)
        if isinstance(node, MethodCall):
            return self._visit_method_call(node)
        if isinstance(node, AttributeExpr):
            return self._visit_attribute_expr(node)
        if isinstance(node, IndexExpr):
            return self._visit_index_expr(node)
        if isinstance(node, AllocExpr):
            return _type_from_annot(node.type_annot)
        if isinstance(node, CollapseExpr):
            self.visit_expr(node.source)
            return "byte"
        if isinstance(node, SpreadExpr):
            self.visit_expr(node.source)
            if node.target:
                self.visit_expr(node.target)
            return "spect"
        if isinstance(node, RangeExpr):
            if node.start:
                self.visit_expr(node.start)
            self.visit_expr(node.stop)
            if node.step:
                self.visit_expr(node.step)
            return "range"

        # Unknown expression node — skip gracefully
        return "spect"

    def _visit_identifier(self, node: Identifier) -> str:
        t = self.scope.lookup(node.name)
        if t is None:
            self.error(f"Undefined variable '{node.name}'", node)
            return "spect"
        return t

    def visit_binary_op(self, node: BinaryOp) -> str:
        lt = self.visit_expr(node.left)
        rt = self.visit_expr(node.right)
        op = node.op

        # Logical operators always return bool
        if op in ("and", "or"):
            return "bool"
        if op == "not":
            return "bool"

        # Comparison operators
        if op in ("==", "!=", "<", ">", "<=", ">=", "~="):
            return "bool"

        # Collapse/observe
        if op in ("~>",):
            return "byte"
        if op == "?":
            return "byte"

        # Matrix multiply
        if op == "@":
            return "SpectMatrix"

        # Interference / resonance stay spect
        if op in ("><", "<>"):
            return "spect"

        # Arithmetic: if either side is spect the result is spect
        if lt == "spect" or rt == "spect":
            return "spect"
        if lt == "float" or rt == "float":
            return "float"
        return "int"

    def _visit_unary_op(self, node: UnaryOp) -> str:
        ot = self.visit_expr(node.operand)
        if node.op == "not":
            return "bool"
        if node.op == "-":
            return ot
        if node.op == "~":
            return "spect"
        return ot

    def visit_call_expr(self, node: CallExpr) -> str:
        # Resolve callee type
        if isinstance(node.callee, Identifier):
            name = node.callee.name
            # Check built-ins first
            if name in _BUILTINS:
                expected = _BUILTINS[name]
                if expected != -1 and len(node.args) != expected:
                    # range allows 1 or 2 args
                    if not (name == "range" and len(node.args) in (1, 2)):
                        self.error(
                            f"Built-in '{name}' expects {expected} argument(s), "
                            f"got {len(node.args)}",
                            node,
                        )
                for arg in node.args:
                    self.visit_expr(arg)
                return _builtin_return_type(name)

            # User-defined function
            if name in self._func_sigs:
                param_count, ret_type = self._func_sigs[name]
                if len(node.args) != param_count:
                    self.error(
                        f"Function '{name}' expects {param_count} argument(s), "
                        f"got {len(node.args)}",
                        node,
                    )
                for arg in node.args:
                    self.visit_expr(arg)
                return ret_type

            # Unknown — might be a C function or forward reference; warn softly
            for arg in node.args:
                self.visit_expr(arg)
            return "spect"

        # Callee is an expression (e.g. function pointer)
        self.visit_expr(node.callee)
        for arg in node.args:
            self.visit_expr(arg)
        return "spect"

    def _visit_method_call(self, node: MethodCall) -> str:
        obj_type = self.visit_expr(node.obj)
        for arg in node.args:
            self.visit_expr(arg)
        method = node.method
        if method in ("collapse", "observe", "peak"):
            return "byte"
        if method in ("entropy", "weight_at"):
            return "float"
        if method == "shape":
            return "int"
        if method == "states":
            return "range"
        # Most spect methods return spect
        return "spect"

    def _visit_attribute_expr(self, node: AttributeExpr) -> str:
        self.visit_expr(node.obj)
        return "spect"

    def _visit_index_expr(self, node: IndexExpr) -> str:
        self.visit_expr(node.obj)
        self.visit_expr(node.index)
        return "spect"

    def _visit_array_literal(self, node: ArrayLiteral) -> str:
        for elem in node.elements:
            self.visit_expr(elem)
        return "SpectArray"


def _builtin_return_type(name: str) -> str:
    mapping = {
        "print": "void",
        "range": "range",
        "zeros": "SpectArray",
        "ones": "SpectArray",
        "random_wave": "SpectArray",
        "sizeof": "int",
        "len": "int",
    }
    return mapping.get(name, "spect")
